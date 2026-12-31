#include "dyslexia_reader/common/async_executor.hpp"
#include "dyslexia_reader/common/bridge_router.hpp"
#include "dyslexia_reader/common/cloud_clients.hpp"
#include "dyslexia_reader/common/credential_store.hpp"
#include "dyslexia_reader/common/pkce_auth.hpp"
#include "dyslexia_reader/common/profile_store.hpp"
#include "dyslexia_reader/common/settings_store.hpp"
#include "dyslexia_reader/common/syllables.hpp"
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
#ifndef DYSLEXIA_PLATFORM_OPENAPI_PATH
#error "DYSLEXIA_PLATFORM_OPENAPI_PATH must be defined by CMake"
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

void test_platform_openapi_contract() {
    using Json = nlohmann::json;

    std::ifstream input(DYSLEXIA_PLATFORM_OPENAPI_PATH);
    CHECK(input.good());

    Json openapi;
    input >> openapi;

    CHECK(openapi.at("openapi").get<std::string>().rfind("3.", 0) == 0);

    const auto& operation =
        openapi.at("paths")
            .at("/api/v1/speech/synthesize")
            .at("post");

    CHECK(operation.at("operationId") == "synthesize");

    // Verify the request schema reference.
    const auto& requestSchemaRef =
        operation.at("requestBody")
            .at("content")
            .at("application/json")
            .at("schema")
            .at("$ref");

    CHECK(requestSchemaRef == "#/components/schemas/SynthesizeRequest");

    // Verify the response schema reference.
    const auto& responseContent =
        operation.at("responses").at("200").at("content");

    bool responseSchemaFound = false;
    for (const auto& mediaType : responseContent.items()) {
        const auto& value = mediaType.value();
        if (value.contains("schema") &&
            value.at("schema").value("$ref", std::string{}) ==
                "#/components/schemas/SynthesizeResponse") {
            responseSchemaFound = true;
        }
    }
    CHECK(responseSchemaFound);

    const auto& schemas = openapi.at("components").at("schemas");

    const auto check_type = [](const Json& properties,
                               const char* name,
                               const char* expectedType) {
        CHECK(properties.contains(name));
        CHECK(properties.at(name).at("type") == expectedType);
    };

    // Request: text, voiceId, speed, language.
    const auto& requestProperties =
        schemas.at("SynthesizeRequest").at("properties");

    check_type(requestProperties, "text", "string");
    check_type(requestProperties, "voiceId", "string");
    check_type(requestProperties, "speed", "number");
    check_type(requestProperties, "language", "string");

    // Response fields and their JSON types.
    const auto& responseProperties =
        schemas.at("SynthesizeResponse").at("properties");

    check_type(responseProperties, "schemaVersion", "integer");
    check_type(responseProperties, "provider", "string");
    check_type(responseProperties, "voiceId", "string");
    check_type(responseProperties, "language", "string");
    check_type(responseProperties, "speed", "number");
    check_type(responseProperties, "cacheHit", "boolean");
    check_type(responseProperties, "cacheHash", "string");
    check_type(responseProperties, "characterCount", "integer");
    check_type(responseProperties, "audioMimeType", "string");
    check_type(responseProperties, "audioBase64", "string");
    check_type(responseProperties, "timingGranularity", "string");
    check_type(responseProperties, "speechMarks", "array");

    // Timing granularity values must remain compatible with the C++ client.
    CHECK(responseProperties.at("timingGranularity").at("enum") ==
          Json::array({"WORD_AND_SENTENCE", "SENTENCE_ONLY", "NONE"}));

    // SpeechMark response structure.
    const auto& speechMarks =
        responseProperties.at("speechMarks").at("items").at("$ref");

    CHECK(speechMarks == "#/components/schemas/SpeechMark");

    const auto& markProperties = schemas.at("SpeechMark").at("properties");

    check_type(markProperties, "time", "integer");
    check_type(markProperties, "duration", "integer");
    check_type(markProperties, "type", "string");
    check_type(markProperties, "start", "integer");
    check_type(markProperties, "end", "integer");
    check_type(markProperties, "value", "string");

    CHECK(markProperties.at("time").at("format") == "int64");
    CHECK(markProperties.at("duration").at("format") == "int64");
    CHECK(markProperties.at("start").at("format") == "int32");
    CHECK(markProperties.at("end").at("format") == "int32");
}



void test_cloud_speech_contract() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::common;

    // Test the existing provisional speech format.
    FakeHttpTransport transport;
    transport.enqueue_response({
        200, {},
        R"({"audioChunks":[{"mediaType":"audio/ogg","dataBase64":"AQID"}],"speechMarks":[{"type":"word","start":0,"length":2,"timeMilliseconds":125}],"wordTimingReliable":true,"sentenceTimingReliable":false})"
    });

    CloudSpeechClient client(
        transport,
        "https://service.example.test/base",
        [] { return "test-token"; }
    );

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
    CHECK(calls[0].method == "POST");
    CHECK(calls[0].url ==
          "https://service.example.test/base/api/v1/speech/synthesize");
    CHECK(calls[0].headers.at("Authorization") == "Bearer test-token");

    const auto body = nlohmann::json::parse(calls[0].body);
    CHECK(body.at("text").get<std::string>() == "\xF0\x9F\x91\x8B");
    CHECK(body.at("includeAudio").get<bool>());
    CHECK(body.at("includeSpeechMarks").get<bool>());

    // Test the actual Platform V1 contract.
    FakeHttpTransport platformTransport;

    platformTransport.enqueue_response({
        200,
        {},
        R"({
            "schemaVersion":1,
            "provider":"cloud",
            "voiceId":"ro-RO-Wavenet-B",
            "language":"ro-RO",
            "speed":1.0,
            "cacheHit":false,
            "cacheHash":"0000000000000000000000000000000000000000000000000000000000000000",
            "characterCount":5,
            "audioMimeType":"audio/mpeg",
            "audioBase64":"AQID",
            "timingGranularity":"WORD_AND_SENTENCE",
            "speechMarks":[
                {"type":"sentence","start":0,"end":5,"time":0,"duration":250,"value":"Salut"},
                {"type":"word","start":0,"end":5,"time":25,"duration":200,"value":"Salut"}
            ]
        })"
    });

    CloudSpeechClient platform(
        platformTransport,
        "http://localhost:8080",
        {},
        SpeechWireFormat::PlatformV1
    );

    const auto platformResult = platform.synthesize(
        CloudSpeechRequest{
            u"Salut",
            std::nullopt,
            "ro-RO-Wavenet-B",
            1.0F,
            ""
        }
    );

    CHECK(platformResult.chunks.size() == 1);
    CHECK(platformResult.chunks[0].mediaType == "audio/mpeg");
    CHECK(platformResult.chunks[0].bytes ==
          (std::vector<std::uint8_t>{1, 2, 3}));

    CHECK(platformResult.wordTimingReliable);
    CHECK(platformResult.sentenceTimingReliable);
    CHECK(platformResult.marks.size() == 2);

    CHECK(platformResult.marks[0].kind == SpeechMarkKind::Sentence);
    CHECK(platformResult.marks[1].kind == SpeechMarkKind::Word);
    CHECK(platformResult.marks[1].timeMilliseconds == 25);

    // Verify the actual HTTP request sent by the Platform V1 client.
    const auto platformCalls = platformTransport.requests();

    CHECK(platformCalls.size() == 1);
    CHECK(platformCalls[0].method == "POST");
    CHECK(platformCalls[0].url ==
          "http://localhost:8080/api/v1/speech/synthesize");

    const auto platformBody =
        nlohmann::json::parse(platformCalls[0].body);

    CHECK(platformBody.is_object());
    CHECK(platformBody.at("text") == "Salut");
    CHECK(platformBody.at("voiceId") == "ro-RO-Wavenet-B");
    CHECK(platformBody.at("language") == "ro-RO");
    CHECK(platformBody.at("speed") == 1.0);

    CHECK(!platformBody.contains("includeAudio"));
    CHECK(!platformBody.contains("includeSpeechMarks"));

    // Invalid speech-mark text must disable unreliable highlighting.
    platformTransport.enqueue_response({
        200,
        {},
        R"({
            "schemaVersion":1,
            "provider":"cloud",
            "voiceId":"ro-RO-Wavenet-B",
            "language":"ro-RO",
            "speed":1.0,
            "cacheHit":false,
            "cacheHash":"0000000000000000000000000000000000000000000000000000000000000000",
            "characterCount":5,
            "audioMimeType":"audio/mpeg",
            "audioBase64":"AQID",
            "timingGranularity":"WORD_AND_SENTENCE",
            "speechMarks":[
                {"type":"word","start":0,"end":5,"time":0,"duration":100,"value":"Other"}
            ]
        })"
    });

    const auto mismatch = platform.synthesize(
        CloudSpeechRequest{
            u"Salut",
            std::nullopt,
            "ro-RO-Wavenet-B",
            1.0F,
            ""
        }
    );

    CHECK(mismatch.chunks.size() == 1);
    CHECK(!mismatch.wordTimingReliable);
    CHECK(!mismatch.sentenceTimingReliable);
    CHECK(mismatch.marks.empty());

    // Offsets splitting a UTF-16 surrogate pair must disable timing rather than throwing.
    platformTransport.enqueue_response({
        200,
        {},
        R"({
            "schemaVersion":1,
            "provider":"cloud",
            "voiceId":"en-US-Neural2-F",
            "language":"en-US",
            "speed":1.0,
            "cacheHit":false,
            "cacheHash":"0000000000000000000000000000000000000000000000000000000000000000",
            "characterCount":2,
            "audioMimeType":"audio/mpeg",
            "audioBase64":"AQID",
            "timingGranularity":"WORD_AND_SENTENCE",
            "speechMarks":[
                {"type":"word","start":0,"end":1,"time":0,"duration":100,"value":"\uD83D\uDC4B"}
            ]
        })"
    });
    const auto splitSurrogate = platform.synthesize(
        CloudSpeechRequest{
            u"\U0001F44B!",
            std::nullopt,
            "en-US-Neural2-F",
            1.0F,
            ""
        }
    );
    CHECK(splitSurrogate.chunks.size() == 1);
    CHECK(!splitSurrogate.wordTimingReliable);
    CHECK(!splitSurrogate.sentenceTimingReliable);
    CHECK(splitSurrogate.marks.empty());

    // Malformed Platform v1 speech mark elements must throw ReaderError::NetworkFailed.
    platformTransport.enqueue_response({
        200,
        {},
        R"({
            "schemaVersion":1,
            "provider":"cloud",
            "voiceId":"en-US-Neural2-F",
            "language":"en-US",
            "speed":1.0,
            "cacheHit":false,
            "cacheHash":"0000000000000000000000000000000000000000000000000000000000000000",
            "characterCount":5,
            "audioMimeType":"audio/mpeg",
            "audioBase64":"AQID",
            "timingGranularity":"WORD_AND_SENTENCE",
            "speechMarks":[null]
        })"
    });
    bool rejectedMalformedMark = false;
    try {
        (void)platform.synthesize(
            CloudSpeechRequest{u"Salut", std::nullopt, "en-US-Neural2-F", 1.0F, ""});
    } catch (const ReaderError& error) {
        rejectedMalformedMark = error.code() == ReaderErrorCode::NetworkFailed;
    }
    CHECK(rejectedMalformedMark);

    // Invalid provisional responses must still be rejected.
    FakeHttpTransport badTransport;

    badTransport.enqueue_response({
        200,
        {},
        R"({"audioChunks":[],"speechMarks":[],"wordTimingReliable":true,"sentenceTimingReliable":true})"
    });

    CloudSpeechClient badClient(
        badTransport,
        "https://service.example.test"
    );

    bool rejected = false;

    try {
        (void)badClient.synthesize(
            CloudSpeechRequest{
                u"hello",
                std::nullopt,
                "voice",
                1.0F,
                ""
            }
        );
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

void test_pkce_etag_quota_fallback_and_syllables() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::common;

    // RFC 7636 Appendix B SHA-256 PKCE test vector.
    CHECK(compute_pkce_s256_challenge(
              "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
          "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");

    // Portable credential store JSON round-trip.
    PortableAuthSession session;
    session.accessToken = "jwt-access-1";
    session.refreshToken = "refresh-opaque-1";
    session.expiresAtEpochSec = 1900000000;
    session.email = "reader@example.com";
    session.displayName = "Reader";
    session.deviceId = "dev-42";
    session.baseUrl = "https://platform.example.test";
    const auto serializedSession =
        SecureCredentialStore::serialize_session(session);
    const auto parsedSession =
        SecureCredentialStore::parse_session(serializedSession);
    CHECK(parsedSession.has_value());
    CHECK(parsedSession->accessToken == session.accessToken);
    CHECK(parsedSession->refreshToken == session.refreshToken);
    CHECK(parsedSession->expiresAtEpochSec == session.expiresAtEpochSec);
    CHECK(parsedSession->deviceId == session.deviceId);

    // PKCE exchange and refresh_token rotation.
    FakeHttpTransport authTransport;
    authTransport.enqueue_response(
        {200,
         {},
         R"({"accessToken":"jwt-a","refreshToken":"ref-a","expiresIn":900,"user":{"email":"u@test.org","displayName":"U"},"deviceId":"d1"})"});
    authTransport.enqueue_response(
        {200,
         {},
         R"({"accessToken":"jwt-b","refreshToken":"ref-b","expiresIn":900,"user":{"email":"u@test.org","displayName":"U"},"deviceId":"d1"})"});
    PkceAuthClient authClient(authTransport, "https://platform.example.test");
    const auto exchanged = authClient.exchange_code(
        "code-123", "verifier-123", "http://127.0.0.1:43210/callback",
        "Linux Desktop", "linux");
    CHECK(exchanged.accessToken == "jwt-a");
    CHECK(exchanged.refreshToken == "ref-a");
    CHECK(exchanged.deviceId == "d1");
    CHECK(exchanged.email == "u@test.org");
    CHECK(exchanged.displayName == "U");
    const auto refreshed = authClient.refresh_session(exchanged);
    CHECK(refreshed.has_value());
    CHECK(refreshed->accessToken == "jwt-b");
    CHECK(refreshed->refreshToken == "ref-b");

    // PKCE exchange handles user.name fallback, null optional fields, and invalid JSON.
    authTransport.enqueue_response(
        {200,
         {},
         R"({"accessToken":"jwt-c","refreshToken":null,"expiresIn":null,"user":{"email":"u2@test.org","name":"User Two"},"deviceId":null})"});
    const auto exchangedFallback = authClient.exchange_code(
        "code-456", "verifier-456", "http://127.0.0.1:43210/callback",
        "Linux Desktop", "linux");
    CHECK(exchangedFallback.accessToken == "jwt-c");
    CHECK(exchangedFallback.refreshToken.empty());
    CHECK(exchangedFallback.email == "u2@test.org");
    CHECK(exchangedFallback.displayName == "User Two");

    authTransport.enqueue_response({200, {}, "{invalid-json"});
    bool rejectedInvalidAuthJson = false;
    try {
        (void)authClient.exchange_code(
            "code-789", "verifier-789", "http://127.0.0.1:43210/callback",
            "Linux Desktop", "linux");
    } catch (const ReaderError& err) {
        rejectedInvalidAuthJson = err.code() == ReaderErrorCode::NetworkFailed;
    }
    CHECK(rejectedInvalidAuthJson);

    // CloudSpeechClient Idempotency-Key + 402 QuotaExceededFallback.
    FakeHttpTransport quotaTransport;
    quotaTransport.enqueue_response({402, {}, R"({"error":"quota_exceeded"})"});
    CloudSpeechClient quotaClient(quotaTransport, "https://platform.example.test",
                                  [] { return "jwt-b"; },
                                  SpeechWireFormat::PlatformV1);
    bool gotQuotaFallback = false;
    try {
        (void)quotaClient.synthesize(
            CloudSpeechRequest{u"Hello", std::nullopt, "en-US-Neural2-F", 1.0F, ""});
    } catch (const ReaderError& err) {
        gotQuotaFallback =
            err.code() == ReaderErrorCode::QuotaExceededFallback;
    }
    CHECK(gotQuotaFallback);
    const auto quotaCalls = quotaTransport.requests();
    CHECK(quotaCalls.size() == 1);
    CHECK(quotaCalls[0].headers.count("Idempotency-Key") == 1);
    CHECK(!quotaCalls[0].headers.at("Idempotency-Key").empty());

    // ProfileShareClient authenticated GET/PUT with ETag & 412 conflict.
    FakeHttpTransport syncTransport;
    ReadingProfile baseProfile;
    const auto profileJson = ProfileShareClient::serialize_profile(baseProfile);
    syncTransport.enqueue_response({200, {{"ETag", "\"etag-v1\""}}, profileJson});
    syncTransport.enqueue_response({412, {}, R"({"error":"precondition_failed"})"});
    syncTransport.enqueue_response({200, {{"ETag", "\"etag-v2\""}}, profileJson});
    ProfileShareClient syncClient(syncTransport, "https://platform.example.test",
                                  [] { return "jwt-b"; });
    const auto fetched = syncClient.fetch_authenticated_profile();
    CHECK(!fetched.conflict412);
    CHECK(!fetched.notFound404);
    CHECK(fetched.etag == "\"etag-v1\"");
    const auto conflicted =
        syncClient.put_authenticated_profile(baseProfile, "\"etag-v0\"");
    CHECK(conflicted.conflict412);
    CHECK(conflicted.etag == "\"etag-v2\"");
    const auto syncCalls = syncTransport.requests();
    CHECK(syncCalls.size() == 3);
    CHECK(syncCalls[1].headers.at("If-Match") == "\"etag-v0\"");

    // Multipart document extraction client.
    FakeHttpTransport multipartTransport;
    multipartTransport.enqueue_response(
        {200,
         {},
         R"({"schemaVersion":1,"sourceType":"PDF","extractionEngine":"pdfbox-layout","language":"ro-RO","pageCount":2,"rawText":"Pagina 1\n\nPagina 2","reconstructedText":"Pagina 1\n\nPagina 2","overallConfidence":0.99,"pages":[{"pageNumber":1,"text":"Pagina 1","confidence":0.99},{"pageNumber":2,"text":"Pagina 2","confidence":0.99}],"wordSpans":[]})"});
    DocumentExtractionClient multipartClient(
        multipartTransport, "https://platform.example.test",
        [] { return "jwt-b"; });
    DocumentExtractionRequest mpReq;
    mpReq.fileName = "lecture.pdf";
    mpReq.mimeType = "application/pdf";
    mpReq.language = "ro-RO";
    mpReq.bytes = {'%', 'P', 'D', 'F'};
    const auto mpRes = multipartClient.extract_multipart(mpReq);
    CHECK(mpRes.pageCount == 2);
    CHECK(mpRes.pages.size() == 2);
    const auto mpCalls = multipartTransport.requests();
    CHECK(mpCalls.size() == 1);
    CHECK(mpCalls[0].headers.at("Content-Type").find("multipart/form-data; boundary=") == 0);
    CHECK(mpCalls[0].body.find("filename=\"lecture.pdf\"") != std::string::npos);

    // EN/RO UTF-8 syllable splitting.
    const auto enSyllables = split_syllables_utf8("reading");
    CHECK(enSyllables.size() == 2);
    const auto roSyllables = split_syllables_utf8("universitate");
    CHECK(roSyllables.size() >= 4);
    const auto roDiacritic =
        format_syllables_utf8("cuno\xC8\x99tin\xC8\x9B" "e", "-");
    CHECK(roDiacritic.find('-') != std::string::npos);
}

}  // namespace

int main() {
    test_utf_conversions();
    test_strict_atomic_stores();
    test_platform_openapi_contract();
    test_cloud_speech_contract();
    test_profile_share_and_document_clients();
    test_bridge_and_async_executor();
    test_pkce_etag_quota_fallback_and_syllables();
    std::cout << "common_smoke: all checks passed\n";
    return 0;
}
