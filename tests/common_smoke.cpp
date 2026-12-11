#include "dyslexia_reader/common/async_executor.hpp"
#include "dyslexia_reader/common/bridge_router.hpp"
#include "dyslexia_reader/common/cloud_clients.hpp"
#include "dyslexia_reader/common/profile_store.hpp"
#include "dyslexia_reader/common/settings_store.hpp"
#include "dyslexia_reader/common/utf.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <future>
#include <stdexcept>
#include <string>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                     \
            std::cerr << "CHECK failed: " #condition << " at " << __FILE__     \
                      << ":" << __LINE__ << std::endl;                        \
            std::exit(1);                                                      \
        }                                                                      \
    } while (false)

namespace {

std::filesystem::path make_temp_dir() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("dyslexia-reader-common-" +
                       std::to_string(std::rand()));
    std::filesystem::create_directories(path);
    return path;
}

void test_utf_conversions() {
    using namespace dyslexia_reader::common;
    const std::string source = "A \xF0\x9F\x91\x8B \xC8\x99";
    const auto utf16 = utf8_to_utf16(source);
    CHECK(utf16.size() == 6);
    CHECK(utf16_to_utf8(utf16) == source);
    CHECK(utf16_length(source) == utf16.size());

    bool rejectedOverlong = false;
    try {
        (void)utf8_to_utf16("\xC0\xAF");
    } catch (const std::invalid_argument&) {
        rejectedOverlong = true;
    }
    CHECK(rejectedOverlong);

    bool rejectedUnpairedSurrogate = false;
    try {
        (void)utf16_to_utf8(std::u16string(1, static_cast<char16_t>(0xD800)));
    } catch (const std::invalid_argument&) {
        rejectedUnpairedSurrogate = true;
    }
    CHECK(rejectedUnpairedSurrogate);
}

void test_strict_atomic_stores() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::common;
    const auto directory = make_temp_dir();
    const auto profilePath = directory / "reading-profile.json";
    JsonReadingProfileStore profiles(profilePath);

    ReadingProfile expected;
    expected.fontFamily = FontFamily::AtkinsonHyperlegible;
    expected.fontSizePt = 24;
    expected.aids.readingRuler = true;
    profiles.save(expected);
    const auto loaded = profiles.load();
    CHECK(loaded.has_value());
    CHECK(loaded->fontFamily == expected.fontFamily);
    CHECK(loaded->fontSizePt == expected.fontSizePt);
    CHECK(loaded->aids.readingRuler);
#ifndef _WIN32
    struct stat status {};
    CHECK(::stat(profilePath.c_str(), &status) == 0);
    CHECK((status.st_mode & 0777) == 0600);
#endif

    {
        std::ofstream invalid(profilePath, std::ios::trunc);
        invalid << R"({"schemaVersion":1,"unexpected":true})";
    }
    bool rejectedUnknownField = false;
    try {
        (void)profiles.load();
    } catch (const ReaderError& error) {
        rejectedUnknownField =
            error.code() == ReaderErrorCode::InvalidProfile;
    }
    CHECK(rejectedUnknownField);

    JsonSettingsStore settings(directory / "settings.json");
    ApplicationSettings app;
    app.mode = ReaderMode::Focus;
    app.windowWidth = 1000;
    app.preferredVoiceId = "en-US";
    settings.save(app);
    const auto loadedSettings = settings.load();
    CHECK(loadedSettings.has_value());
    CHECK(loadedSettings->mode == ReaderMode::Focus);
    CHECK(loadedSettings->windowWidth == 1000);
    CHECK(loadedSettings->preferredVoiceId == "en-US");

    std::filesystem::remove_all(directory);
}

void test_cloud_speech_contract() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::common;
    FakeHttpTransport transport;
    transport.enqueue_response(
        {200, {}, R"({"audioChunks":[{"mediaType":"audio/ogg","dataBase64":"AQID"}],"speechMarks":[{"type":"word","start":0,"length":2,"timeMilliseconds":125}],"wordTimingReliable":true,"sentenceTimingReliable":false})"});
    CloudSpeechClient client(transport, "https://service.example.test/base",
                             [] { return "test-token"; });
    CloudSpeechRequest request;
    request.text = u"Hello \U0001F44B reader";
    request.voiceId = "en-US-Test";
    request.rate = 1.25F;
    request.selection = TextRange{6, 2};
    const auto result = client.synthesize(request);
    CHECK(result.chunks.size() == 1);
    CHECK(result.chunks[0].bytes ==
          (std::vector<std::uint8_t>{1, 2, 3}));
    CHECK(result.wordTimingReliable);
    CHECK(!result.sentenceTimingReliable);
    CHECK(result.marks.size() == 1);
    CHECK(result.marks[0].text.start == 6);
    CHECK(result.marks[0].text.length == 2);

    const auto calls = transport.requests();
    CHECK(calls.size() == 1);
    CHECK(calls[0].url ==
          "https://service.example.test/base/api/v1/speech/synthesize");
    CHECK(calls[0].headers.at("Authorization") == "Bearer test-token");
    const auto body = nlohmann::json::parse(calls[0].body);
    CHECK(body.at("text").get<std::string>() == "\xF0\x9F\x91\x8B");
    CHECK(body.at("includeAudio").get<bool>());
    CHECK(body.at("includeSpeechMarks").get<bool>());

    FakeHttpTransport platformTransport;
    platformTransport.enqueue_response({200, {},
        R"({"schemaVersion":1,"provider":"cloud","voiceId":"ro-RO-Wavenet-B","language":"ro-RO","speed":1.0,"cacheHit":false,"cacheHash":"0000000000000000000000000000000000000000000000000000000000000000","characterCount":5,"audioMimeType":"audio/mpeg","audioBase64":"AQID","timingGranularity":"WORD_AND_SENTENCE","speechMarks":[{"type":"sentence","start":0,"end":5,"time":0,"duration":250,"value":"Salut"},{"type":"word","start":0,"end":5,"time":25,"duration":200,"value":"Salut"}]})"});
    CloudSpeechClient platform(platformTransport, "http://localhost:8080", {},
                               SpeechWireFormat::PlatformV1);
    const auto platformResult = platform.synthesize(
        CloudSpeechRequest{u"Salut", std::nullopt, "ro-RO-Wavenet-B", 1.0F});
    CHECK(platformResult.chunks.size() == 1);
    CHECK(platformResult.chunks[0].mediaType == "audio/mpeg");
    CHECK(platformResult.wordTimingReliable && platformResult.sentenceTimingReliable);
    CHECK(platformResult.marks.size() == 2);
    CHECK(platformResult.marks[1].timeMilliseconds == 25);
    const auto platformBody = nlohmann::json::parse(platformTransport.requests()[0].body);
    CHECK(platformBody.at("language") == "ro-RO");
    CHECK(platformBody.at("speed") == 1.0);
    CHECK(!platformBody.contains("includeAudio"));

    platformTransport.enqueue_response({200, {},
        R"({"schemaVersion":1,"provider":"cloud","audioMimeType":"audio/mpeg","audioBase64":"AQID","timingGranularity":"WORD_AND_SENTENCE","speechMarks":[{"type":"word","start":0,"end":5,"time":0,"duration":100,"value":"Other"}]})"});
    const auto mismatch = platform.synthesize(
        CloudSpeechRequest{u"Salut", std::nullopt, "ro-RO-Wavenet-B", 1.0F});
    CHECK(mismatch.chunks.size() == 1);
    CHECK(!mismatch.wordTimingReliable && !mismatch.sentenceTimingReliable);
    CHECK(mismatch.marks.empty());

    FakeHttpTransport badTransport;
    badTransport.enqueue_response(
        {200, {}, R"({"audioChunks":[],"speechMarks":[],"wordTimingReliable":true,"sentenceTimingReliable":true})"});
    CloudSpeechClient badClient(badTransport, "https://service.example.test");
    bool rejected = false;
    try {
        (void)badClient.synthesize(
            CloudSpeechRequest{u"hello", std::nullopt, "voice", 1.0F});
    } catch (const ReaderError& error) {
        rejected = error.code() == ReaderErrorCode::NetworkFailed;
    }
    CHECK(rejected);
}

void test_profile_share_and_document_clients() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::common;
    CHECK(ProfileShareClient::normalize_share_code(" ab12cd34 ") ==
          "AB12CD34");
    ReadingProfile profile;
    const auto serialized = ProfileShareClient::serialize_profile(profile);
    CHECK(ProfileShareClient::parse_profile(serialized).schemaVersion == 1);

    FakeHttpTransport shareTransport;
    shareTransport.enqueue_response({201, {}, R"({"code":"abcd1234"})"});
    ProfileShareClient share(shareTransport, "https://service.example.test");
    CHECK(share.share_profile(profile) == "ABCD1234");
    const auto shareRequest = shareTransport.requests();
    CHECK(shareRequest[0].method == "POST");
    CHECK(shareRequest[0].url ==
          "https://service.example.test/api/v1/profiles/share");

    FakeHttpTransport documentTransport;
    documentTransport.enqueue_response(
        {200, {},
         R"({"schemaVersion":1,"sourceType":"PLAIN_TEXT","extractionEngine":"utf8-plain","language":"en-US","pageCount":1,"rawText":"teh word","reconstructedText":"the word","overallConfidence":0.95,"pages":[{"pageNumber":1,"text":"the word","confidence":0.95}],"wordSpans":[{"start":0,"end":3,"literalText":"teh","reconstructedText":"the","confidence":0.8,"correctionKind":"TRANSPOSITION"}]})"});
    DocumentExtractionClient document(documentTransport,
                                     "https://service.example.test");
    DocumentExtractionRequest documentRequest;
    documentRequest.fileName = "text.txt";
    documentRequest.mimeType = "text/plain";
    documentRequest.bytes = {'x'};
    const auto extracted = document.extract(documentRequest);
    CHECK(extracted.pageCount == 1);
    CHECK(extracted.reconstructedWords.size() == 1);
    CHECK(extracted.reconstructedWords[0].text.length == 3);
    CHECK(extracted.reconstructedWords[0].correctionKind ==
          WordCorrectionKind::Transposition);
    const auto documentCall = documentTransport.requests();
    const auto documentBody = nlohmann::json::parse(documentCall[0].body);
    CHECK(documentBody.at("contentBase64").get<std::string>() == "eA==");
}

void test_bridge_and_async_executor() {
    using namespace dyslexia_reader::common;
    BridgeRouter router;
    router.register_command("set-profile", [](const nlohmann::json& payload) {
        return nlohmann::json{{"fontSizePt", payload.at("fontSizePt")}};
    });
    const auto response =
        nlohmann::json::parse(router.dispatch(
            R"({"command":"set-profile","payload":{"fontSizePt":22}})"));
    CHECK(response.at("ok").get<bool>());
    CHECK(response.at("result").at("fontSizePt").get<int>() == 22);
    CHECK(!nlohmann::json::parse(router.dispatch(
               R"({"command":"unknown","payload":{}})"))
               .at("ok")
               .get<bool>());

    AsyncExecutor executor(1);
    auto task = executor.submit([](CancellationToken token) {
        return token.is_cancelled() ? 0 : 7;
    });
    CHECK(task.result.get() == 7);
    std::promise<void> release;
    auto ready = release.get_future().share();
    auto blocking = executor.submit([ready](CancellationToken) {
        ready.wait();
        return true;
    });
    auto cancelled = executor.submit([](CancellationToken token) {
        return token.is_cancelled();
    });
    cancelled.cancellation.cancel();
    release.set_value();
    CHECK(blocking.result.get());
    CHECK(cancelled.result.get());
}

}  // namespace

int main() {
    test_utf_conversions();
    test_strict_atomic_stores();
    test_cloud_speech_contract();
    test_profile_share_and_document_clients();
    test_bridge_and_async_executor();
    std::cout << "common_smoke: all checks passed\n";
    return 0;
}
