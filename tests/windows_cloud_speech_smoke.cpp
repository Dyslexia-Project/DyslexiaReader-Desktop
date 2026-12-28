#include "dyslexia_reader/caching_cloud_speech_client.hpp"
#include "dyslexia_reader/windows/cloud_speech_client.hpp"
#include "dyslexia_reader/windows/speech_synthesizer.hpp"

#include <windows.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "CHECK failed: " #cond " at " << __FILE__ << ":"   \
                      << __LINE__ << std::endl;                              \
            std::exit(1);                                                    \
        }                                                                    \
    } while (false)

namespace {

HRESULT default_audio_endpoint_status() {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) {
        return initialized;
    }
    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&enumerator));
    if (SUCCEEDED(result)) {
        IMMDevice* device = nullptr;
        result = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (device) device->Release();
        enumerator->Release();
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}

struct TempDirGuard {
    std::filesystem::path dir;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

class RecordingCloudSpeechClient final : public dyslexia_reader::ICloudSpeechClient {
public:
    dyslexia_reader::CloudSpeechResult synthesize(
        const dyslexia_reader::CloudSpeechRequest& request) override {
        requests.push_back(request);
        // 250 ms of silent, mono PCM at 16 kHz, with a standard WAV header.
        std::vector<std::uint8_t> bytes{
            'R','I','F','F', 0x64,0x1f,0,0, 'W','A','V','E',
            'f','m','t',' ', 16,0,0,0, 1,0,1,0, 0x80,0x3e,0,0,
            0,0x7d,0,0, 2,0,16,0, 'd','a','t','a', 0x40,0x1f,0,0};
        bytes.resize(44 + 8000);
        return {{{"audio/wav", std::move(bytes)}},
                {{dyslexia_reader::SpeechMarkKind::Word, {0, 1}, 30}}, true, false};
    }

    std::vector<dyslexia_reader::CloudSpeechRequest> requests;
};

}  // namespace

int run_contract_and_cache_tests() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::windows;
    namespace fs = std::filesystem;

    // 1. Endpoint validation: HTTPS & localhost HTTP allowed; plain remote HTTP rejected.
    {
        WindowsCloudSpeechClient httpsClient(L"https://speech.dyslexia.example.com");
        WindowsCloudSpeechClient localhostClient(L"http://localhost:8080");
        WindowsCloudSpeechClient loopbackIpClient(L"http://127.0.0.1:8080");
        (void)httpsClient;
        (void)localhostClient;
        (void)loopbackIpClient;

        bool rejectedPlainHttp = false;
        try {
            WindowsCloudSpeechClient insecure(L"http://speech.dyslexia.example.com");
        } catch (const ReaderError& err) {
            rejectedPlainHttp = (err.code() == ReaderErrorCode::NetworkFailed);
        }
        CHECK(rejectedPlainHttp);
    }

    // 2. Request JSON matches Platform SynthesizeRequest contract (speed + language + selection slice).
    {
        CloudSpeechRequest req;
        req.text = u"Hello world!";
        req.selection = TextRange{6, 5};
        req.voiceId = "en-GB-Neural2-A";
        req.rate = 1.25F;

        const std::string json =
            WindowsCloudSpeechClient::build_synthesize_request_json(req);
        CHECK(json.find("\"text\":\"world\"") != std::string::npos);
        CHECK(json.find("\"voiceId\":\"en-GB-Neural2-A\"") != std::string::npos);
        CHECK(json.find("\"speed\":1.25") != std::string::npos);
        CHECK(json.find("\"language\":\"en-GB\"") != std::string::npos);

        req.voiceId = "ro-RO-Wavenet-B";
        const std::string roJson =
            WindowsCloudSpeechClient::build_synthesize_request_json(req);
        CHECK(roJson.find("\"language\":\"ro-RO\"") != std::string::npos);
    }

    // 3. Parse Platform speech-synthesis.schema.json response with start/end & timingGranularity.
    {
        const std::string platformResponse = R"({
            "schemaVersion": 1,
            "provider": "cloud",
            "voiceId": "en-US-Neural2-F",
            "language": "en-US",
            "speed": 1.0,
            "cacheHit": false,
            "characterCount": 13,
            "audioMimeType": "audio/mpeg",
            "audioBase64": "AQIDBA==",
            "timingGranularity": "WORD_AND_SENTENCE",
            "speechMarks": [
                { "time": 0, "duration": 900, "type": "sentence", "start": 0, "end": 13, "value": "Hello reader." },
                { "time": 0, "duration": 400, "type": "word", "start": 0, "end": 5, "value": "Hello" },
                { "time": 420, "duration": 480, "type": "word", "start": 6, "end": 13, "value": "reader." }
            ]
        })";

        const CloudSpeechResult parsed =
            WindowsCloudSpeechClient::parse_synthesize_response_json(
                platformResponse, 13, 10);
        CHECK(parsed.wordTimingReliable);
        CHECK(parsed.sentenceTimingReliable);
        CHECK(parsed.chunks.size() == 1);
        CHECK(parsed.chunks[0].mediaType == "audio/mpeg");
        CHECK(parsed.chunks[0].bytes.size() == 4);
        CHECK(parsed.chunks[0].bytes[0] == 1 && parsed.chunks[0].bytes[3] == 4);
        CHECK(parsed.marks.size() == 3);
        CHECK(parsed.marks[0].kind == SpeechMarkKind::Sentence);
        CHECK(parsed.marks[0].text.start == 10);
        CHECK(parsed.marks[0].text.length == 13);
        CHECK(parsed.marks[2].kind == SpeechMarkKind::Word);
        CHECK(parsed.marks[2].text.start == 16);
        CHECK(parsed.marks[2].text.length == 7);
        CHECK(parsed.marks[2].timeMilliseconds == 420);

        const std::string sentenceOnly = R"({
            "audioMimeType": "audio/mpeg",
            "audioBase64": "AQID",
            "timingGranularity": "SENTENCE_ONLY",
            "speechMarks": [
                { "time": 50, "type": "sentence", "start": 0, "end": 5 }
            ]
        })";
        const CloudSpeechResult sentenceParsed =
            WindowsCloudSpeechClient::parse_synthesize_response_json(
                sentenceOnly, 5, 0);
        CHECK(!sentenceParsed.wordTimingReliable);
        CHECK(sentenceParsed.sentenceTimingReliable);
        CHECK(sentenceParsed.marks.size() == 1);
        CHECK(sentenceParsed.marks[0].timeMilliseconds == 50);
    }

    // 4. Parse legacy cloud-speech-v1 response format too (backward compatibility).
    {
        const std::string legacyResponse = R"({
            "audioChunks": [{ "mediaType": "audio/wav", "dataBase64": "BQYH" }],
            "speechMarks": [{ "type": "word", "start": 0, "length": 4, "timeMilliseconds": 25 }],
            "wordTimingReliable": true,
            "sentenceTimingReliable": false
        })";
        const CloudSpeechResult legacy =
            WindowsCloudSpeechClient::parse_synthesize_response_json(
                legacyResponse, 4, 0);
        CHECK(legacy.wordTimingReliable);
        CHECK(!legacy.sentenceTimingReliable);
        CHECK(legacy.chunks.size() == 1 && legacy.chunks[0].mediaType == "audio/wav");
        CHECK(legacy.chunks[0].bytes.size() == 3);
        CHECK(legacy.marks.size() == 1 && legacy.marks[0].text.length == 4);

        bool caughtOutOfRange = false;
        try {
            const std::string badRange = R"({
                "audioMimeType": "audio/mpeg",
                "audioBase64": "AQID",
                "timingGranularity": "WORD_AND_SENTENCE",
                "speechMarks": [{ "time": 0, "type": "word", "start": 2, "end": 2 }]
            })";
            WindowsCloudSpeechClient::parse_synthesize_response_json(
                badRange, 4, 0);
        } catch (const ReaderError& err) {
            caughtOutOfRange = (err.code() == ReaderErrorCode::NetworkFailed);
        }
        CHECK(caughtOutOfRange);
    }

    // 5. WindowsAudioCache persists & loads results using SHA-256 hashed filenames.
    {
        const fs::path cacheDir =
            fs::temp_directory_path() / "dyslexia_reader_audio_cache_smoke";
        TempDirGuard guard{cacheDir};
        std::error_code ec;
        fs::remove_all(cacheDir, ec);

        WindowsAudioCache cache(cacheDir);
        const std::string secretTextKey = "SensitiveUserSentence|voice|1.0";
        CHECK(!cache.find(secretTextKey).has_value());

        CloudSpeechResult stored;
        stored.wordTimingReliable = true;
        stored.sentenceTimingReliable = true;
        stored.chunks.push_back({"audio/mpeg", {10, 20, 30, 40}});
        stored.marks.push_back({SpeechMarkKind::Word, {0, 9}, 125});

        cache.store(secretTextKey, stored);

        const auto loaded = cache.find(secretTextKey);
        CHECK(loaded.has_value());
        CHECK(loaded->wordTimingReliable);
        CHECK(loaded->chunks.size() == 1);
        CHECK(loaded->chunks[0].bytes == stored.chunks[0].bytes);
        CHECK(loaded->marks.size() == 1);
        CHECK(loaded->marks[0].timeMilliseconds == 125);

        std::size_t binFiles = 0;
        for (const auto& entry : fs::directory_iterator(cacheDir)) {
            const std::string name = entry.path().filename().string();
            CHECK(name.find("SensitiveUserSentence") == std::string::npos);
            if (entry.path().extension() == ".bin") {
                CHECK(name.size() == 68);  // 64 hex chars + ".bin"
                ++binFiles;
            }
        }
        CHECK(binFiles == 1);
    }

    // 6. Deterministic Idempotency-Key & HTTP 402/429/503 LOCAL_TTS fallback detection (#65).
    {
        CloudSpeechRequest req;
        req.text = u"Deterministic idempotency test.";
        req.voiceId = "en-US-Neural2-F";
        req.rate = 1.0F;
        const std::string key1 = WindowsCloudSpeechClient::compute_idempotency_key(req);
        const std::string key2 = WindowsCloudSpeechClient::compute_idempotency_key(req);
        CHECK(!key1.empty() && key1 == key2);

        req.idempotencyKey = "custom-retry-key-42";
        CHECK(WindowsCloudSpeechClient::compute_idempotency_key(req) == "custom-retry-key-42");

        CHECK(WindowsCloudSpeechClient::response_recommends_local_tts_fallback(402, "{}"));
        CHECK(WindowsCloudSpeechClient::response_recommends_local_tts_fallback(429, "{}"));
        CHECK(WindowsCloudSpeechClient::response_recommends_local_tts_fallback(
            400, R"({"error":"QUOTA_EXCEEDED","fallbackRecommendation":"LOCAL_TTS"})"));
        CHECK(!WindowsCloudSpeechClient::response_recommends_local_tts_fallback(
            400, R"({"error":"INVALID_REQUEST","fallbackRecommendation":"CHECK_PARAMETERS"})"));
    }

    return 0;
}

int main(int argc, char** argv) {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::windows;

    const bool playbackOnly = argc == 2 && std::string(argv[1]) == "--playback";
    if (argc > 1 && !playbackOnly) {
        std::cerr << "Usage: windows_cloud_speech_smoke [--playback]\n";
        return 1;
    }
    if (!playbackOnly) return run_contract_and_cache_tests();

    const HRESULT endpointStatus = default_audio_endpoint_status();
    if (endpointStatus == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
        std::cout << "SKIP: no default Windows audio output device is available\n";
        return 77;
    }
    if (FAILED(endpointStatus)) {
        std::cerr << "Could not query the default audio endpoint: "
                  << std::hex << endpointStatus << std::dec << '\n';
        return 1;
    }

    // The cloud engine uses only the supplied audio. The selected word inherits
    // the voice of its source sentence and its mark points back into that document.
    {
        auto client = std::make_shared<RecordingCloudSpeechClient>();
        std::mutex mutex;
        std::condition_variable received;
        std::vector<SpeechEvent> events;
        WindowsSpeechEngine cloudEngine(client);
        const auto voices = cloudEngine.voices();
        CHECK(voices.size() == 3);
        CHECK(voices[2].id == "auto:en+ro");

        const std::u16string text = u"Apas\u0103 \u201ESave as PDF\u201D \u0219i cite\u0219te cartea.";
        const auto start = static_cast<TextOffset>(text.find(u"cartea"));
        const auto play = [&](std::optional<TextRange> range) {
            events.clear();
            client->requests.clear();
            cloudEngine.start({text, range, "auto:en+ro", 1.0F}, [&](const SpeechEvent& event) {
                std::lock_guard<std::mutex> lock(mutex);
                events.push_back(event);
                received.notify_one();
            });
            std::unique_lock<std::mutex> lock(mutex);
            CHECK(received.wait_for(lock, std::chrono::seconds(15), [&] {
                return !events.empty() && (events.back().kind == SpeechEventKind::Completed ||
                                           events.back().kind == SpeechEventKind::Failed);
            }));
            if (events.back().kind == SpeechEventKind::Failed) {
                std::cerr << events.back().message << '\n';
            }
            CHECK(events.back().kind == SpeechEventKind::Completed);
        };
        play(TextRange{start, 6});
        CHECK(client->requests.size() == 1);
        CHECK(client->requests[0].text == u"cartea");
        CHECK(client->requests[0].voiceId == "ro-RO-Wavenet-B");
        CHECK(std::any_of(events.begin(), events.end(), [&](const SpeechEvent& event) {
            return event.mark && event.mark->text.start == start;
        }));

        play(std::nullopt);
        CHECK(client->requests.size() == 3);
        CHECK(client->requests[0].voiceId == "ro-RO-Wavenet-B");
        CHECK(client->requests[1].voiceId == "en-US-Neural2-F");
        CHECK(client->requests[2].voiceId == "ro-RO-Wavenet-B");
        CHECK(client->requests[1].text == u"\u201ESave as PDF\u201D");
    }

    return 0;
}
