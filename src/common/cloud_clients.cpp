#include "dyslexia_reader/common/cloud_clients.hpp"

#include "dyslexia_reader/common/pkce_auth.hpp"
#include "dyslexia_reader/common/utf.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

namespace dyslexia_reader::common {
namespace {

using Json = nlohmann::json;
constexpr std::size_t kMaxSpeechResponseBytes = 128U * 1024U * 1024U;
constexpr std::size_t kMaxAudioBytes = 64U * 1024U * 1024U;
constexpr std::size_t kMaxDocumentBytes = 20U * 1024U * 1024U;
constexpr std::size_t kMaxDocumentResponseBytes = 32U * 1024U * 1024U;

[[noreturn]] void network_error(const std::string& message) {
    throw ReaderError(ReaderErrorCode::NetworkFailed, message);
}

[[noreturn]] void profile_error(const std::string& message) {
    throw ReaderError(ReaderErrorCode::InvalidProfile, message);
}

std::string normalize_base_url(std::string baseUrl) {
    CURLU* raw = curl_url();
    if (raw == nullptr) {
        network_error("Could not allocate URL parser");
    }
    const auto release = [](CURLU* url) { curl_url_cleanup(url); };
    std::unique_ptr<CURLU, decltype(release)> url(raw, release);
    if (curl_url_set(url.get(), CURLUPART_URL, baseUrl.c_str(),
                     CURLU_DISALLOW_USER) != CURLUE_OK) {
        network_error("Service base URL is invalid");
    }
    char* schemeRaw = nullptr;
    char* hostRaw = nullptr;
    if (curl_url_get(url.get(), CURLUPART_SCHEME, &schemeRaw, 0) != CURLUE_OK ||
        curl_url_get(url.get(), CURLUPART_HOST, &hostRaw, 0) != CURLUE_OK) {
        curl_free(schemeRaw);
        curl_free(hostRaw);
        network_error("Service base URL must include a scheme and host");
    }
    std::string scheme(schemeRaw);
    std::string host(hostRaw);
    curl_free(schemeRaw);
    curl_free(hostRaw);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    if (scheme != "https" &&
        !(scheme == "http" &&
          (host == "localhost" || host == "127.0.0.1" || host == "[::1]" ||
           host == "::1"))) {
        network_error("Service URL must use HTTPS except for loopback HTTP");
    }
    for (const auto part : {CURLUPART_USER, CURLUPART_PASSWORD,
                            CURLUPART_QUERY, CURLUPART_FRAGMENT}) {
        char* value = nullptr;
        const CURLUcode result = curl_url_get(url.get(), part, &value, 0);
        const bool present = result == CURLUE_OK;
        curl_free(value);
        if (present) {
            network_error(
                "Service base URL must not contain credentials, query, or fragment");
        }
    }
    auto normalized = std::move(baseUrl);
    while (!normalized.empty() && normalized.back() == '/') {
        normalized.pop_back();
    }
    return normalized;
}

void add_authorization(HttpRequest& request,
                       const BearerTokenProvider& tokenProvider) {
    request.headers.emplace("Accept", "application/json");
    if (tokenProvider) {
        const std::string token = tokenProvider();
        if (token.empty() || token.find_first_of("\r\n") != std::string::npos) {
            network_error("Bearer token provider returned an invalid token");
        }
        request.headers.emplace("Authorization", "Bearer " + token);
    }
}

HttpResponse send_json(IHttpTransport& transport, HttpRequest request,
                       const BearerTokenProvider& tokenProvider,
                       std::size_t maxResponseBytes) {
    add_authorization(request, tokenProvider);
    request.headers.emplace("Content-Type", "application/json; charset=utf-8");
    request.maxResponseBytes = maxResponseBytes;
    auto response = transport.send(request);
    if (response.body.size() > maxResponseBytes) {
        network_error("Service response exceeded the configured size limit");
    }
    if (response.statusCode < 200 || response.statusCode >= 300) {
        network_error("Service returned HTTP " +
                      std::to_string(response.statusCode));
    }
    return response;
}

std::string encode_base64(const std::vector<std::uint8_t>& bytes) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t first = bytes[i];
        const std::uint32_t second = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const std::uint32_t third = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const std::uint32_t block = (first << 16) | (second << 8) | third;
        output.push_back(alphabet[(block >> 18) & 0x3F]);
        output.push_back(alphabet[(block >> 12) & 0x3F]);
        output.push_back(i + 1 < bytes.size() ? alphabet[(block >> 6) & 0x3F]
                                               : '=');
        output.push_back(i + 2 < bytes.size() ? alphabet[block & 0x3F] : '=');
    }
    return output;
}

std::vector<std::uint8_t> decode_base64(std::string_view input,
                                        std::size_t maxBytes) {
    if (input.empty() || input.size() % 4 != 0 ||
        input.size() > ((maxBytes + 2) / 3) * 4) {
        network_error("Service returned invalid or oversized base64 audio");
    }
    std::array<std::int16_t, 256> values{};
    values.fill(-1);
    const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (std::size_t i = 0; i < alphabet.size(); ++i) {
        values[static_cast<unsigned char>(alphabet[i])] =
            static_cast<std::int16_t>(i);
    }
    const std::size_t padding =
        input.size() >= 2 && input.substr(input.size() - 2) == "=="
            ? 2
            : (input.back() == '=' ? 1 : 0);
    std::vector<std::uint8_t> output;
    output.reserve((input.size() / 4) * 3 - padding);
    for (std::size_t i = 0; i < input.size(); i += 4) {
        std::uint32_t block = 0;
        for (std::size_t j = 0; j < 4; ++j) {
            const char ch = input[i + j];
            const bool isPadding = ch == '=';
            const bool paddingAllowed =
                i + 4 == input.size() &&
                ((j >= 2 && padding == 2) || (j == 3 && padding == 1));
            if (isPadding) {
                if (!paddingAllowed) {
                    network_error("Service returned malformed base64 audio");
                }
                block <<= 6;
            } else {
                const auto decoded = values[static_cast<unsigned char>(ch)];
                if (decoded < 0 ||
                    (i + 4 == input.size() && padding > 0 &&
                     j >= 4 - padding)) {
                    network_error("Service returned malformed base64 audio");
                }
                block = (block << 6) |
                        static_cast<std::uint32_t>(decoded);
            }
        }
        output.push_back(static_cast<std::uint8_t>((block >> 16) & 0xFF));
        if (i + 4 != input.size() || padding < 2) {
            output.push_back(static_cast<std::uint8_t>((block >> 8) & 0xFF));
        }
        if (i + 4 != input.size() || padding == 0) {
            output.push_back(static_cast<std::uint8_t>(block & 0xFF));
        }
    }
    if (output.size() > maxBytes) {
        network_error("Decoded audio exceeds the configured size limit");
    }
    return output;
}

std::string selected_utf8(const CloudSpeechRequest& request,
                          TextOffset& offset) {
    offset = 0;
    std::u16string_view text(request.text);
    if (request.selection) {
        const auto selection = *request.selection;
        if (selection.length == 0 || selection.start > text.size() ||
            selection.length > text.size() - selection.start) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              "Speech selection is outside the document");
        }
        offset = selection.start;
        text = text.substr(selection.start, selection.length);
    }
    if (text.empty() || text.size() > 2500 || request.voiceId.empty() ||
        request.voiceId.size() > 512 || !std::isfinite(request.rate) ||
        request.rate < 0.5F || request.rate > 2.0F) {
        throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                          "Cloud speech request is outside supported bounds");
    }
    return utf16_to_utf8(text);
}

void require_object_fields(const Json& value,
                           std::initializer_list<const char*> required,
                           const char* label) {
    if (!value.is_object() || value.size() != required.size()) {
        network_error(std::string("Invalid service ") + label + " object");
    }
    for (const auto* key : required) {
        if (!value.contains(key)) {
            network_error(std::string("Missing service ") + label + " field " +
                          key);
        }
    }
}

std::uint64_t unsigned_field(const Json& value, const char* key) {
    const auto& field = value.at(key);
    if (!field.is_number_integer() && !field.is_number_unsigned()) {
        network_error(std::string("Service field ") + key +
                      " must be an integer");
    }
    if (field.is_number_unsigned()) {
        return field.get<std::uint64_t>();
    }
    const auto number = field.get<std::int64_t>();
    if (number < 0) {
        network_error(std::string("Service field ") + key +
                      " cannot be negative");
    }
    return static_cast<std::uint64_t>(number);
}

float confidence_field(const Json& value, const char* key) {
    if (!value.at(key).is_number()) {
        network_error(std::string("Service field ") + key +
                      " must be numeric");
    }
    const double confidence = value.at(key).get<double>();
    if (!std::isfinite(confidence) || confidence < 0.0 || confidence > 1.0) {
        network_error(std::string("Service field ") + key +
                      " is outside [0, 1]");
    }
    return static_cast<float>(confidence);
}

WordCorrectionKind correction_kind(const std::string& value) {
    if (value == "NONE") return WordCorrectionKind::None;
    if (value == "MIRROR_REVERSAL") return WordCorrectionKind::MirrorReversal;
    if (value == "TRANSPOSITION") return WordCorrectionKind::Transposition;
    if (value == "PHONETIC_SPELLING") return WordCorrectionKind::PhoneticSpelling;
    if (value == "DIACRITIC_RESTORATION") {
        return WordCorrectionKind::DiacriticRestoration;
    }
    if (value == "LOW_CONFIDENCE") return WordCorrectionKind::LowConfidence;
    network_error("Service returned an unknown correctionKind");
}

}  // namespace

CloudSpeechClient::CloudSpeechClient(IHttpTransport& transport,
                                     std::string baseUrl,
                                     BearerTokenProvider tokenProvider, SpeechWireFormat format)
    : transport_(transport),
      endpoint_(normalize_base_url(std::move(baseUrl)) +
                "/api/v1/speech/synthesize"),
      tokenProvider_(std::move(tokenProvider)), format_(format) {}

CloudSpeechResult CloudSpeechClient::synthesize(
    const CloudSpeechRequest& request) {
    TextOffset selectionStart = 0;
    const std::string text = selected_utf8(request, selectionStart);
    Json payload{{"text", text},
                       {"voiceId", request.voiceId},
                       {"rate", request.rate},
                       {"includeAudio", true},
                       {"includeSpeechMarks", true}};
    if (format_ == SpeechWireFormat::PlatformV1) {
        const auto language = request.voiceId.substr(0, 5);
        if (language != "en-US" && language != "en-GB" && language != "ro-RO")
            network_error("Unsupported platform speech language");
        payload = {{"text", text}, {"voiceId", request.voiceId},
                   {"speed", request.rate}, {"language", language}};
    }
    HttpRequest http;
    http.method = "POST";
    http.url = endpoint_;
    http.body = payload.dump();
    const std::string idempotencyKey =
        request.idempotencyKey.empty()
            ? sha256_hex(request.voiceId + "|" + std::to_string(request.rate) +
                         "|" + text)
            : request.idempotencyKey;
    http.headers.emplace("Idempotency-Key", idempotencyKey);
    add_authorization(http, tokenProvider_);
    http.headers.emplace("Content-Type", "application/json; charset=utf-8");
    http.maxResponseBytes = kMaxSpeechResponseBytes;
    const auto response = transport_.send(http);
    if (response.body.size() > kMaxSpeechResponseBytes) {
        network_error("Service response exceeded the configured size limit");
    }
    if (response.statusCode == 402 || response.statusCode == 429 ||
        response.statusCode == 503 ||
        response.body.find("\"LOCAL_TTS\"") != std::string::npos) {
        throw ReaderError(ReaderErrorCode::QuotaExceededFallback,
                          "Cloud TTS quota or capacity reached (HTTP " +
                              std::to_string(response.statusCode) +
                              "); switching to local voice");
    }
    if (response.statusCode < 200 || response.statusCode >= 300) {
        network_error("Service returned HTTP " +
                      std::to_string(response.statusCode));
    }

    Json root;
    try {
        root = Json::parse(response.body);
    } catch (const Json::exception& exception) {
        network_error(std::string("Invalid cloud speech JSON: ") +
                      exception.what());
    }
    // The documented Platform v1 schema differs from the original portable
    // prototype. Normalize it into the existing domain representation.
    if (format_ == SpeechWireFormat::PlatformV1) {
        if (!root.is_object() || !root.contains("schemaVersion") ||
            root.at("schemaVersion") != 1 || !root.contains("provider") ||
            root.at("provider") != "cloud" ||
            !root.contains("timingGranularity") ||
            !root.contains("audioMimeType") || !root.contains("audioBase64") ||
            !root.contains("speechMarks") || !root.at("speechMarks").is_array() ||
            root.at("speechMarks").size() > 1000000 ||
            !root.at("audioMimeType").is_string() ||
            !root.at("audioBase64").is_string()) {
            network_error("Invalid Platform v1 speech response");
        }
        const auto granularity = root.at("timingGranularity");
        if (granularity != "WORD_AND_SENTENCE" && granularity != "SENTENCE_ONLY" &&
            granularity != "NONE") network_error("Unknown speech timing granularity");
        Json marks = Json::array();
        const auto submitted = utf8_to_utf16(text);
        const auto is_high_surrogate = [](char16_t ch) {
            return ch >= 0xD800 && ch <= 0xDBFF;
        };
        const auto is_low_surrogate = [](char16_t ch) {
            return ch >= 0xDC00 && ch <= 0xDFFF;
        };
        for (const auto& mark : root.at("speechMarks")) {
            if (!mark.is_object() || !mark.contains("type") ||
                !mark.contains("start") || !mark.contains("end") ||
                !mark.contains("time")) {
                network_error("Invalid Platform speech mark");
            }
            // Interpret offsets as UTF-16, as in the Windows adapter. Check
            // the reported range against the actual text before highlighting.
            const auto start = unsigned_field(mark, "start");
            const auto end = unsigned_field(mark, "end");
            if (end <= start || end > submitted.size())
                network_error("Invalid Platform speech mark range");
            if (is_low_surrogate(submitted[start]) ||
                is_high_surrogate(submitted[end - 1]) ||
                !mark.contains("value") || !mark.at("value").is_string() ||
                utf16_to_utf8(std::u16string_view(submitted).substr(start, end - start)) !=
                    mark.at("value").get<std::string>()) {
                // A differing normalization/offset convention must not produce
                // misleading highlights. Keep audio and disable timing below.
                marks = Json::array();
                break;
            }
            marks.push_back({{"type", mark.at("type")}, {"start", start},
                             {"length", end - start},
                             {"timeMilliseconds", unsigned_field(mark, "time")}});
        }
        const bool validTiming = !marks.empty();
        root = {{"audioChunks", Json::array({{{"mediaType", root.at("audioMimeType")},
                                              {"dataBase64", root.at("audioBase64")}}})},
                {"speechMarks", std::move(marks)},
                {"wordTimingReliable", validTiming && granularity == "WORD_AND_SENTENCE"},
                {"sentenceTimingReliable", validTiming && granularity != "NONE"}};
    }
    require_object_fields(root,
                          {"audioChunks", "speechMarks", "wordTimingReliable",
                           "sentenceTimingReliable"},
                          "speech response");
    if (!root.at("audioChunks").is_array() ||
        root.at("audioChunks").empty() ||
        root.at("audioChunks").size() > 1024 ||
        !root.at("speechMarks").is_array() ||
        root.at("speechMarks").size() > 1000000 ||
        !root.at("wordTimingReliable").is_boolean() ||
        !root.at("sentenceTimingReliable").is_boolean()) {
        network_error("Cloud speech response violates v1 size or type bounds");
    }
    CloudSpeechResult result;
    result.wordTimingReliable = root.at("wordTimingReliable").get<bool>();
    result.sentenceTimingReliable =
        root.at("sentenceTimingReliable").get<bool>();
    std::size_t decodedBytes = 0;
    for (const auto& chunk : root.at("audioChunks")) {
        require_object_fields(chunk, {"mediaType", "dataBase64"}, "audio chunk");
        if (!chunk.at("mediaType").is_string() ||
            !chunk.at("dataBase64").is_string()) {
            network_error("Cloud speech audio chunk fields have invalid types");
        }
        auto bytes = decode_base64(chunk.at("dataBase64").get_ref<const std::string&>(),
                                   kMaxAudioBytes - decodedBytes);
        decodedBytes += bytes.size();
        if (decodedBytes > kMaxAudioBytes) {
            network_error("Cloud speech audio exceeds 64 MiB");
        }
        result.chunks.push_back(
            {chunk.at("mediaType").get<std::string>(), std::move(bytes)});
    }
    const std::size_t submittedLength = utf16_length(text);
    for (const auto& mark : root.at("speechMarks")) {
        require_object_fields(mark,
                              {"type", "start", "length", "timeMilliseconds"},
                              "speech mark");
        if (!mark.at("type").is_string()) {
            network_error("Speech mark type must be a string");
        }
        const auto type = mark.at("type").get<std::string>();
        const auto start = unsigned_field(mark, "start");
        const auto length = unsigned_field(mark, "length");
        const auto time = unsigned_field(mark, "timeMilliseconds");
        if ((type != "word" && type != "sentence") || length == 0 ||
            start > submittedLength || length > submittedLength - start ||
            start + selectionStart > std::numeric_limits<TextOffset>::max() ||
            length > std::numeric_limits<TextOffset>::max() ||
            time > static_cast<std::uint64_t>(
                       std::numeric_limits<std::int64_t>::max())) {
            network_error("Cloud speech mark has an invalid range or type");
        }
        result.marks.push_back(
            {type == "word" ? SpeechMarkKind::Word : SpeechMarkKind::Sentence,
             {static_cast<TextOffset>(start + selectionStart),
              static_cast<TextOffset>(length)},
             time});
    }
    return result;
}

ProfileShareClient::ProfileShareClient(IHttpTransport& transport,
                                       std::string baseUrl,
                                       BearerTokenProvider tokenProvider)
    : transport_(transport),
      baseUrl_(normalize_base_url(std::move(baseUrl))),
      tokenProvider_(std::move(tokenProvider)) {}

std::string ProfileShareClient::normalize_share_code(
    const std::string& rawCode) {
    std::string result;
    result.reserve(rawCode.size());
    for (const unsigned char ch : rawCode) {
        if (std::isspace(ch) != 0) {
            continue;
        }
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9'))) {
            profile_error("Share code must contain only ASCII letters and digits");
        }
        result.push_back(static_cast<char>(std::toupper(ch)));
    }
    if (result.size() < 4 || result.size() > 16) {
        profile_error("Share code must contain 4 to 16 alphanumeric characters");
    }
    return result;
}

std::string ProfileShareClient::serialize_profile(
    const ReadingProfile& profile) {
    Json json{{"schemaVersion", profile.schemaVersion},
              {"fontSizePt", profile.fontSizePt},
              {"letterSpacingEm", profile.letterSpacingEm},
              {"wordSpacingEm", profile.wordSpacingEm},
              {"lineHeight", profile.lineHeight},
              {"lineWidthCh", profile.lineWidthCh},
              {"aids", {{"bionicReading", profile.aids.bionicReading},
                        {"readingRuler", profile.aids.readingRuler},
                        {"bimodalHighlighting",
                         profile.aids.bimodalHighlighting}}}};
    switch (profile.fontFamily) {
    case FontFamily::Lexend:
        json["fontFamily"] = "Lexend";
        break;
    case FontFamily::AtkinsonHyperlegible:
        json["fontFamily"] = "Atkinson Hyperlegible";
        break;
    case FontFamily::OpenDyslexic:
        json["fontFamily"] = "OpenDyslexic";
        break;
    default:
        profile_error("Unsupported font family");
    }
    switch (profile.theme) {
    case ThemeId::WarmCream:
        json["theme"] = "warm-cream";
        break;
    case ThemeId::Sepia:
        json["theme"] = "sepia";
        break;
    case ThemeId::DarkHighContrast:
        json["theme"] = "dark-high-contrast";
        break;
    default:
        profile_error("Unsupported theme");
    }
    if (profile.schemaVersion != 1 || !std::isfinite(profile.fontSizePt) ||
        profile.fontSizePt < 14 || profile.fontSizePt > 48 ||
        !std::isfinite(profile.letterSpacingEm) ||
        profile.letterSpacingEm < 0 || profile.letterSpacingEm > 0.2F ||
        !std::isfinite(profile.wordSpacingEm) || profile.wordSpacingEm < 0 ||
        profile.wordSpacingEm > 0.5F || !std::isfinite(profile.lineHeight) ||
        profile.lineHeight < 1 || profile.lineHeight > 2.5F ||
        profile.lineWidthCh < 35 || profile.lineWidthCh > 100) {
        profile_error("Reading profile is outside schema-v1 bounds");
    }
    return json.dump();
}

ReadingProfile ProfileShareClient::parse_profile(const std::string& jsonText) {
    Json root;
    try {
        root = Json::parse(jsonText);
    } catch (const Json::exception& exception) {
        profile_error(std::string("Invalid shared profile JSON: ") +
                      exception.what());
    }
    if (!root.is_object() || root.size() != 9 || !root.contains("schemaVersion") ||
        !root.contains("fontFamily") || !root.contains("fontSizePt") ||
        !root.contains("letterSpacingEm") || !root.contains("wordSpacingEm") ||
        !root.contains("lineHeight") || !root.contains("lineWidthCh") ||
        !root.contains("theme") || !root.contains("aids")) {
        profile_error("Shared profile does not match schema-v1 fields");
    }
    ReadingProfile profile;
    const auto version = unsigned_field(root, "schemaVersion");
    if (version != 1 || !root.at("fontFamily").is_string() ||
        !root.at("theme").is_string() || !root.at("aids").is_object()) {
        profile_error("Shared profile has invalid schema version or field types");
    }
    const auto family = root.at("fontFamily").get<std::string>();
    if (family == "Lexend") {
        profile.fontFamily = FontFamily::Lexend;
    } else if (family == "Atkinson Hyperlegible") {
        profile.fontFamily = FontFamily::AtkinsonHyperlegible;
    } else if (family == "OpenDyslexic") {
        profile.fontFamily = FontFamily::OpenDyslexic;
    } else {
        profile_error("Shared profile has unsupported font family");
    }
    const auto theme = root.at("theme").get<std::string>();
    if (theme == "warm-cream") {
        profile.theme = ThemeId::WarmCream;
    } else if (theme == "sepia") {
        profile.theme = ThemeId::Sepia;
    } else if (theme == "dark-high-contrast") {
        profile.theme = ThemeId::DarkHighContrast;
    } else {
        profile_error("Shared profile has unsupported theme");
    }
    if (!root.at("fontSizePt").is_number() ||
        !root.at("letterSpacingEm").is_number() ||
        !root.at("wordSpacingEm").is_number() ||
        !root.at("lineHeight").is_number()) {
        profile_error("Shared profile typography values must be numeric");
    }
    profile.schemaVersion = 1;
    profile.fontSizePt = root.at("fontSizePt").get<float>();
    profile.letterSpacingEm = root.at("letterSpacingEm").get<float>();
    profile.wordSpacingEm = root.at("wordSpacingEm").get<float>();
    profile.lineHeight = root.at("lineHeight").get<float>();
    const auto width = unsigned_field(root, "lineWidthCh");
    if (width > std::numeric_limits<std::uint32_t>::max()) {
        profile_error("Shared profile lineWidthCh is too large");
    }
    profile.lineWidthCh = static_cast<std::uint32_t>(width);
    const auto& aids = root.at("aids");
    if (aids.size() != 3 || !aids.contains("bionicReading") ||
        !aids.contains("readingRuler") || !aids.contains("bimodalHighlighting") ||
        !aids.at("bionicReading").is_boolean() ||
        !aids.at("readingRuler").is_boolean() ||
        !aids.at("bimodalHighlighting").is_boolean()) {
        profile_error("Shared profile aids object is invalid");
    }
    profile.aids.bionicReading = aids.at("bionicReading").get<bool>();
    profile.aids.readingRuler = aids.at("readingRuler").get<bool>();
    profile.aids.bimodalHighlighting =
        aids.at("bimodalHighlighting").get<bool>();
    (void)serialize_profile(profile);
    return profile;
}

std::string ProfileShareClient::share_profile(const ReadingProfile& profile) {
    HttpRequest request;
    request.method = "POST";
    request.url = baseUrl_ + "/api/v1/profiles/share";
    request.body = serialize_profile(profile);
    const auto response = send_json(transport_, std::move(request),
                                    tokenProvider_, 512U * 1024U);
    if (response.statusCode != 200 && response.statusCode != 201) {
        network_error("Profile-share service returned HTTP " +
                      std::to_string(response.statusCode));
    }
    try {
        const Json root = Json::parse(response.body);
        if (!root.is_object() || root.size() != 1 ||
            !root.contains("code") || !root.at("code").is_string()) {
            network_error("Profile-share response must contain only a code");
        }
        return normalize_share_code(root.at("code").get<std::string>());
    } catch (const ReaderError&) {
        throw;
    } catch (const Json::exception& exception) {
        network_error(std::string("Invalid profile-share response: ") +
                      exception.what());
    }
}

ReadingProfile ProfileShareClient::fetch_profile(const std::string& shareCode) {
    HttpRequest request;
    request.method = "GET";
    request.url = baseUrl_ + "/api/v1/profiles/share/" +
                  normalize_share_code(shareCode);
    request.maxResponseBytes = 512U * 1024U;
    request.headers.emplace("Accept", "application/json");
    if (tokenProvider_) {
        const std::string token = tokenProvider_();
        if (token.empty() || token.find_first_of("\r\n") != std::string::npos) {
            network_error("Bearer token provider returned an invalid token");
        }
        request.headers.emplace("Authorization", "Bearer " + token);
    }
    const auto response = transport_.send(request);
    if (response.body.size() > request.maxResponseBytes) {
        network_error("Profile response exceeded the configured size limit");
    }
    if (response.statusCode != 200) {
        network_error("Profile service returned HTTP " +
                      std::to_string(response.statusCode));
    }
    return parse_profile(response.body);
}

SyncedProfileResult ProfileShareClient::fetch_authenticated_profile() {
    HttpRequest request;
    request.method = "GET";
    request.url = baseUrl_ + "/api/v1/profiles/me";
    request.maxResponseBytes = 512U * 1024U;
    add_authorization(request, tokenProvider_);
    const auto response = transport_.send(request);
    if (response.body.size() > request.maxResponseBytes) {
        network_error("Profile response exceeded the configured size limit");
    }
    if (response.statusCode == 404) {
        SyncedProfileResult missing;
        missing.notFound404 = true;
        return missing;
    }
    if (response.statusCode != 200) {
        network_error("Authenticated profile GET returned HTTP " +
                      std::to_string(response.statusCode));
    }
    SyncedProfileResult out;
    out.profile = parse_profile(response.body);
    if (const auto it = response.headers.find("etag");
        it != response.headers.end()) {
        out.etag = it->second;
    } else if (const auto it2 = response.headers.find("ETag");
               it2 != response.headers.end()) {
        out.etag = it2->second;
    }
    return out;
}

SyncedProfileResult ProfileShareClient::put_authenticated_profile(
    const ReadingProfile& profile, const std::string& ifMatchEtag) {
    HttpRequest request;
    request.method = "PUT";
    request.url = baseUrl_ + "/api/v1/profiles/me";
    request.body = serialize_profile(profile);
    request.maxResponseBytes = 512U * 1024U;
    add_authorization(request, tokenProvider_);
    request.headers.emplace("Content-Type", "application/json; charset=utf-8");
    if (!ifMatchEtag.empty()) {
        request.headers.emplace("If-Match", ifMatchEtag);
    }
    const auto response = transport_.send(request);
    if (response.body.size() > request.maxResponseBytes) {
        network_error("Profile response exceeded the configured size limit");
    }
    if (response.statusCode == 412) {
        SyncedProfileResult latest = fetch_authenticated_profile();
        latest.conflict412 = true;
        return latest;
    }
    if (response.statusCode < 200 || response.statusCode >= 300) {
        network_error("Authenticated profile PUT returned HTTP " +
                      std::to_string(response.statusCode));
    }
    SyncedProfileResult out;
    out.profile = response.body.empty() ? profile : parse_profile(response.body);
    if (const auto it = response.headers.find("etag");
        it != response.headers.end()) {
        out.etag = it->second;
    } else if (const auto it2 = response.headers.find("ETag");
               it2 != response.headers.end()) {
        out.etag = it2->second;
    }
    return out;
}

namespace {

DocumentExtractionResult parse_document_extraction_json(
    const std::string& body) {
    Json root;
    try {
        root = Json::parse(body);
    } catch (const Json::exception& exception) {
        network_error(std::string("Invalid document extraction JSON: ") +
                      exception.what());
    }
    const auto required = {"schemaVersion", "sourceType", "extractionEngine",
                           "language", "pageCount", "rawText",
                           "reconstructedText", "overallConfidence", "pages",
                           "wordSpans"};
    if (!root.is_object() || root.size() != 10) {
        network_error("Document extraction response has invalid object shape");
    }
    for (const char* key : required) {
        if (!root.contains(key)) {
            network_error(std::string("Document extraction response missing ") +
                          key);
        }
    }
    if (unsigned_field(root, "schemaVersion") != 1 ||
        !root.at("sourceType").is_string() ||
        !root.at("extractionEngine").is_string() ||
        !root.at("language").is_string() || !root.at("rawText").is_string() ||
        !root.at("reconstructedText").is_string() ||
        !root.at("pages").is_array() || root.at("pages").empty() ||
        !root.at("wordSpans").is_array()) {
        network_error("Document extraction response has invalid field types");
    }
    const auto pageCount = unsigned_field(root, "pageCount");
    if (pageCount == 0 || pageCount > 500 ||
        root.at("pages").size() != pageCount) {
        network_error("Document extraction response has invalid pageCount");
    }
    DocumentExtractionResult result;
    result.sourceType = root.at("sourceType").get<std::string>();
    result.extractionEngine = root.at("extractionEngine").get<std::string>();
    result.language = root.at("language").get<std::string>();
    result.pageCount = static_cast<std::uint32_t>(pageCount);
    result.rawText = root.at("rawText").get<std::string>();
    result.reconstructedText =
        root.at("reconstructedText").get<std::string>();
    result.overallConfidence = confidence_field(root, "overallConfidence");
    const std::size_t reconstructedLength =
        utf16_length(result.reconstructedText);
    for (const auto& page : root.at("pages")) {
        require_object_fields(page, {"pageNumber", "text", "confidence"},
                              "document page");
        if (!page.at("text").is_string()) {
            network_error("Document page text must be a string");
        }
        const auto number = unsigned_field(page, "pageNumber");
        if (number == 0 || number > pageCount) {
            network_error("Document page number is outside pageCount");
        }
        result.pages.push_back({static_cast<std::uint32_t>(number),
                                page.at("text").get<std::string>(),
                                confidence_field(page, "confidence")});
    }
    for (const auto& span : root.at("wordSpans")) {
        require_object_fields(span,
                              {"start", "end", "literalText",
                               "reconstructedText", "confidence",
                               "correctionKind"},
                              "reconstructed word");
        if (!span.at("literalText").is_string() ||
            !span.at("reconstructedText").is_string() ||
            !span.at("correctionKind").is_string()) {
            network_error("Reconstructed word fields have invalid types");
        }
        const auto start = unsigned_field(span, "start");
        const auto end = unsigned_field(span, "end");
        if (end <= start || end > reconstructedLength ||
            start > std::numeric_limits<TextOffset>::max() ||
            end - start > std::numeric_limits<TextOffset>::max()) {
            network_error("Reconstructed word range is outside text");
        }
        result.reconstructedWords.push_back(
            {{static_cast<TextOffset>(start),
              static_cast<TextOffset>(end - start)},
             utf8_to_utf16(span.at("literalText").get<std::string>()),
             utf8_to_utf16(span.at("reconstructedText").get<std::string>()),
             confidence_field(span, "confidence"),
             correction_kind(span.at("correctionKind").get<std::string>())});
    }
    return result;
}

}  // namespace

DocumentExtractionClient::DocumentExtractionClient(
    IHttpTransport& transport, std::string baseUrl,
    BearerTokenProvider tokenProvider)
    : transport_(transport),
      endpoint_(normalize_base_url(std::move(baseUrl)) +
                "/api/v1/documents/extract"),
      tokenProvider_(std::move(tokenProvider)) {}

DocumentExtractionResult DocumentExtractionClient::extract(
    const DocumentExtractionRequest& request) {
    if (request.fileName.empty() || request.fileName.size() > 255 ||
        request.mimeType.empty() || request.mimeType.size() > 128 ||
        request.language.empty() || request.language.size() > 64 ||
        request.bytes.empty() || request.bytes.size() > kMaxDocumentBytes) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Document extraction request is outside supported bounds");
    }
    const Json payload{{"fileName", request.fileName},
                       {"mimeType", request.mimeType},
                       {"language", request.language},
                       {"contentBase64", encode_base64(request.bytes)}};
    HttpRequest http;
    http.method = "POST";
    http.url = endpoint_;
    http.body = payload.dump();
    const auto response =
        send_json(transport_, std::move(http), tokenProvider_,
                  kMaxDocumentResponseBytes);
    return parse_document_extraction_json(response.body);
}

DocumentExtractionResult DocumentExtractionClient::extract_multipart(
    const DocumentExtractionRequest& request,
    const std::string& model,
    const std::string& imageType) {
    if (request.fileName.empty() || request.fileName.size() > 255 ||
        request.mimeType.empty() || request.mimeType.size() > 128 ||
        request.language.empty() || request.language.size() > 64 ||
        request.bytes.empty() || request.bytes.size() > kMaxDocumentBytes) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Document extraction request is outside supported bounds");
    }

    std::string safeFileName;
    safeFileName.reserve(request.fileName.size());
    for (const char ch : request.fileName) {
        if (ch != '"' && ch != '\r' && ch != '\n') {
            safeFileName.push_back(ch);
        }
    }
    if (safeFileName.empty()) {
        safeFileName = "document.bin";
    }

    const std::string boundary = "----DyslexiaReaderBoundary7MA4YWxkTrZu0gW";
    std::string body;
    body.reserve(request.bytes.size() + 1024U);

    auto appendField = [&](const std::string& name, const std::string& value) {
        body += "--" + boundary + "\r\n";
        body += "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n";
        body += value + "\r\n";
    };
    appendField("language", request.language);
    if (!model.empty()) {
        appendField("model", model);
    }
    if (!imageType.empty()) {
        appendField("imageType", imageType);
    }
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"" +
            safeFileName + "\"\r\n";
    body += "Content-Type: " + request.mimeType + "\r\n\r\n";
    body.append(reinterpret_cast<const char*>(request.bytes.data()),
                request.bytes.size());
    body += "\r\n--" + boundary + "--\r\n";

    HttpRequest http;
    http.method = "POST";
    http.url = endpoint_;
    http.body = std::move(body);
    http.timeoutMilliseconds = 45000;
    http.maxResponseBytes = kMaxDocumentResponseBytes;
    add_authorization(http, tokenProvider_);
    http.headers.emplace("Content-Type",
                         "multipart/form-data; boundary=" + boundary);
    std::string idempPayload =
        safeFileName + "|" + request.language + "|" + model + "|";
    idempPayload.append(reinterpret_cast<const char*>(request.bytes.data()),
                        request.bytes.size());
    http.headers.emplace("Idempotency-Key", sha256_hex(idempPayload));

    const auto response = transport_.send(http);
    if (response.body.size() > kMaxDocumentResponseBytes) {
        network_error("Service response exceeded the configured size limit");
    }
    if (response.statusCode == 402 || response.statusCode == 429) {
        throw ReaderError(ReaderErrorCode::QuotaExceededFallback,
                          "Cloud OCR quota reached (HTTP " +
                              std::to_string(response.statusCode) + ")");
    }
    if (response.statusCode < 200 || response.statusCode >= 300) {
        network_error("Document extraction returned HTTP " +
                      std::to_string(response.statusCode));
    }
    return parse_document_extraction_json(response.body);
}

}  // namespace dyslexia_reader::common
