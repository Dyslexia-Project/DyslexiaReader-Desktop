#include "dyslexia_reader/common/bridge_router.hpp"
#include "dyslexia_reader/common/cloud_clients.hpp"
#include "dyslexia_reader/common/http.hpp"
#include "dyslexia_reader/common/profile_store.hpp"
#include "dyslexia_reader/common/utf.hpp"
#include "dyslexia_reader/domain.hpp"
#include "dyslexia_reader/linux/profile_store.hpp"
#include "dyslexia_reader/linux/speech_dispatcher_engine.hpp"
#include "dyslexia_reader/ocr_service.hpp"

#include <gtk/gtk.h>
#include <nlohmann/json.hpp>
#include <webview/webview.h>

#include <atomic>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using Json = nlohmann::json;
using dyslexia_reader::PlaybackState;
using dyslexia_reader::ReaderError;
using dyslexia_reader::ReaderErrorCode;
using dyslexia_reader::ReadingDocument;
using dyslexia_reader::ReadingProfile;
using dyslexia_reader::common::BridgeRouter;
using dyslexia_reader::common::DocumentExtractionClient;
using dyslexia_reader::common::DocumentExtractionRequest;
using dyslexia_reader::common::CurlHttpTransport;
using dyslexia_reader::ApplicationSettings;
using dyslexia_reader::ReaderMode;
using dyslexia_reader::linux_platform::XdgProfileStore;
using dyslexia_reader::linux_platform::XdgSettingsStore;
using dyslexia_reader::linux_platform::LinuxSpeechEngine;

[[noreturn]] void invalid_profile(const std::string& message) {
    throw ReaderError(ReaderErrorCode::InvalidProfile, message);
}

std::string required_string(const Json& object, const char* key,
                            std::size_t maximumLength) {
    const auto& value = object.at(key);
    if (!value.is_string()) {
        invalid_profile(std::string(key) + " must be a string");
    }
    auto result = value.get<std::string>();
    if (result.size() > maximumLength) {
        invalid_profile(std::string(key) + " exceeds its size limit");
    }
    return result;
}

float profile_number(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_number()) {
        invalid_profile(std::string(key) + " must be numeric");
    }
    const double number = value.get<double>();
    if (!std::isfinite(number) ||
        number < -std::numeric_limits<float>::max() ||
        number > std::numeric_limits<float>::max()) {
        invalid_profile(std::string(key) + " must be finite");
    }
    return static_cast<float>(number);
}

ReadingProfile parse_profile(const Json& value) {
    if (!value.is_object() || value.size() != 9) {
        invalid_profile("Reading profile must match schema version 1");
    }
    const auto family = required_string(value, "fontFamily", 64);
    const auto theme = required_string(value, "theme", 64);
    const auto& version = value.at("schemaVersion");
    const auto& lineWidth = value.at("lineWidthCh");
    if (!version.is_number_integer() || version.get<int>() != 1 ||
        (!lineWidth.is_number_integer() && !lineWidth.is_number_unsigned())) {
        invalid_profile("Reading profile version or line width is invalid");
    }

    ReadingProfile profile;
    if (family == "Lexend") {
        profile.fontFamily = dyslexia_reader::FontFamily::Lexend;
    } else if (family == "Atkinson Hyperlegible") {
        profile.fontFamily =
            dyslexia_reader::FontFamily::AtkinsonHyperlegible;
    } else if (family == "OpenDyslexic") {
        profile.fontFamily = dyslexia_reader::FontFamily::OpenDyslexic;
    } else {
        invalid_profile("Unsupported font family");
    }
    if (theme == "warm-cream") {
        profile.theme = dyslexia_reader::ThemeId::WarmCream;
    } else if (theme == "sepia") {
        profile.theme = dyslexia_reader::ThemeId::Sepia;
    } else if (theme == "dark-high-contrast") {
        profile.theme = dyslexia_reader::ThemeId::DarkHighContrast;
    } else {
        invalid_profile("Unsupported color theme");
    }

    profile.fontSizePt = profile_number(value, "fontSizePt");
    profile.letterSpacingEm = profile_number(value, "letterSpacingEm");
    profile.wordSpacingEm = profile_number(value, "wordSpacingEm");
    profile.lineHeight = profile_number(value, "lineHeight");
    if (lineWidth.is_number_unsigned()) {
        const auto width = lineWidth.get<std::uint64_t>();
        if (width > std::numeric_limits<std::uint32_t>::max()) {
            invalid_profile("lineWidthCh is outside the supported range");
        }
        profile.lineWidthCh = static_cast<std::uint32_t>(width);
    } else {
        const auto width = lineWidth.get<std::int64_t>();
        if (width < 0 ||
            static_cast<std::uint64_t>(width) >
                std::numeric_limits<std::uint32_t>::max()) {
            invalid_profile("lineWidthCh is outside the supported range");
        }
        profile.lineWidthCh = static_cast<std::uint32_t>(width);
    }

    const auto& aids = value.at("aids");
    if (!aids.is_object() || aids.size() != 3 ||
        !aids.at("bionicReading").is_boolean() ||
        !aids.at("readingRuler").is_boolean() ||
        !aids.at("bimodalHighlighting").is_boolean()) {
        invalid_profile("Reading aid settings are invalid");
    }
    profile.aids.bionicReading = aids.at("bionicReading").get<bool>();
    profile.aids.readingRuler = aids.at("readingRuler").get<bool>();
    profile.aids.bimodalHighlighting =
        aids.at("bimodalHighlighting").get<bool>();
    return profile;
}

Json profile_json(const ReadingProfile& profile) {
    const char* font = "Lexend";
    switch (profile.fontFamily) {
    case dyslexia_reader::FontFamily::Lexend:
        font = "Lexend";
        break;
    case dyslexia_reader::FontFamily::AtkinsonHyperlegible:
        font = "Atkinson Hyperlegible";
        break;
    case dyslexia_reader::FontFamily::OpenDyslexic:
        font = "OpenDyslexic";
        break;
    }
    const char* theme = "warm-cream";
    switch (profile.theme) {
    case dyslexia_reader::ThemeId::WarmCream:
        theme = "warm-cream";
        break;
    case dyslexia_reader::ThemeId::Sepia:
        theme = "sepia";
        break;
    case dyslexia_reader::ThemeId::DarkHighContrast:
        theme = "dark-high-contrast";
        break;
    }
    return {{"schemaVersion", profile.schemaVersion},
            {"fontFamily", font},
            {"fontSizePt", profile.fontSizePt},
            {"letterSpacingEm", profile.letterSpacingEm},
            {"wordSpacingEm", profile.wordSpacingEm},
            {"lineHeight", profile.lineHeight},
            {"lineWidthCh", profile.lineWidthCh},
            {"theme", theme},
            {"aids",
             {{"bionicReading", profile.aids.bionicReading},
              {"readingRuler", profile.aids.readingRuler},
              {"bimodalHighlighting",
               profile.aids.bimodalHighlighting}}}};
}

Json document_json(const ReadingDocument& document) {
    Json reconstructedWords = Json::array();
    for (const auto& word : document.reconstructedWords) {
        reconstructedWords.push_back(
            {{"start", word.text.start},
              {"length", word.text.length},
              {"literalText",
               dyslexia_reader::common::utf16_to_utf8(word.literalText)},
              {"reconstructedText",
               dyslexia_reader::common::utf16_to_utf8(
                   word.reconstructedText)}});
    }
    return {{"text",
              dyslexia_reader::common::utf16_to_utf8(document.text)},
            {"reconstructedWords", std::move(reconstructedWords)}};
}

Json range_json(const std::optional<dyslexia_reader::TextRange>& range) {
    if (!range) {
        return nullptr;
    }
    return {{"start", range->start}, {"length", range->length}};
}

constexpr std::size_t kMaxDocumentBytes = 20U * 1024U * 1024U;

std::string mime_type_for_path(const std::filesystem::path& path) {
    std::string extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    if (extension == ".pdf") return "application/pdf";
    if (extension == ".docx") {
        return "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    }
    if (extension == ".txt") return "text/plain";
    if (extension == ".png") return "image/png";
    if (extension == ".jpg" || extension == ".jpeg") return "image/jpeg";
    if (extension == ".tif" || extension == ".tiff") return "image/tiff";
    if (extension == ".bmp") return "image/bmp";
    if (extension == ".webp") return "image/webp";
    throw std::invalid_argument("Unsupported file type");
}

bool is_image_mime_type(const std::string& mimeType) {
    return mimeType.rfind("image/", 0) == 0;
}

std::vector<std::uint8_t> read_file_bytes(const std::filesystem::path& path) {
    const int descriptor =
        ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not open document: " +
                              std::string(std::strerror(errno)));
    }
    struct stat status {};
    if (::fstat(descriptor, &status) != 0) {
        const int error = errno;
        (void)::close(descriptor);
        throw ReaderError(
            ReaderErrorCode::NetworkFailed,
            "Could not inspect document: " + std::string(std::strerror(error)));
    }
    if (!S_ISREG(status.st_mode) || status.st_size <= 0 ||
        static_cast<std::uint64_t>(status.st_size) > kMaxDocumentBytes) {
        (void)::close(descriptor);
        throw ReaderError(
            ReaderErrorCode::NetworkFailed,
            "Document must be a regular file no larger than 20 MiB");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(status.st_size));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t count =
            ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            const int error = errno;
            (void)::close(descriptor);
            throw ReaderError(
                ReaderErrorCode::NetworkFailed,
                error == 0 ? "Document changed while it was being read"
                           : "Could not read document: " +
                                 std::string(std::strerror(error)));
        }
        offset += static_cast<std::size_t>(count);
    }
    if (::close(descriptor) != 0) {
        throw ReaderError(ReaderErrorCode::NetworkFailed,
                          "Could not close document: " +
                              std::string(std::strerror(errno)));
    }
    return bytes;
}

const char* playback_state_name(PlaybackState state) {
    switch (state) {
    case PlaybackState::Idle:
        return "idle";
    case PlaybackState::Loading:
        return "loading";
    case PlaybackState::Playing:
        return "playing";
    case PlaybackState::Paused:
        return "paused";
    case PlaybackState::Stopped:
        return "stopped";
    case PlaybackState::Completed:
        return "completed";
    case PlaybackState::Failed:
        return "failed";
    }
    return "failed";
}

struct AppHost;

struct DeferredBridgeResponse {
    AppHost* host = nullptr;
    std::string key;
    std::string id;
    std::string response;
};

void deliver_bridge_response(webview_t webview, void* argument);

struct AppHost {
    std::string initialMessage;
    ReadingDocument document;
    XdgProfileStore profileStore;
    XdgSettingsStore settingsStore;
    ReadingProfile profile;
    ApplicationSettings settings;
    std::mutex stateMutex;
    std::atomic<PlaybackState> playbackState{PlaybackState::Idle};
    std::mutex highlightsMutex;
    std::optional<dyslexia_reader::TextRange> activeSentence;
    std::optional<dyslexia_reader::TextRange> activeWord;
    LinuxSpeechEngine speech;
    BridgeRouter router;
    webview_t webview = nullptr;
    std::mutex asyncMutex;
    std::vector<std::thread> workers;
    std::map<std::string, std::unique_ptr<DeferredBridgeResponse>>
        pendingResponses;
    std::size_t nextResponseId = 0;
    bool closing = false;

    ~AppHost() { finish_workers(); }

    Json replace_document(ReadingDocument nextDocument) {
        Json response = document_json(nextDocument);
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            document = std::move(nextDocument);
        }
        return response;
    }

    void submit_deferred(std::string id, std::string request) {
        std::lock_guard<std::mutex> lock(asyncMutex);
        if (closing) {
            throw std::runtime_error("Reader window is closing");
        }
        workers.emplace_back(
            [this, id = std::move(id), request = std::move(request)] {
                queue_response(id, router.dispatch(request));
            });
    }

    void finish_workers() {
        std::vector<std::thread> active;
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            closing = true;
            active.swap(workers);
        }
        for (auto& worker : active) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    void queue_response(const std::string& id, std::string response) {
        std::lock_guard<std::mutex> lock(asyncMutex);
        if (closing) {
            return;
        }
        const auto key = std::to_string(++nextResponseId);
        auto completion = std::make_unique<DeferredBridgeResponse>();
        completion->host = this;
        completion->key = key;
        completion->id = id;
        completion->response = std::move(response);
        auto* rawCompletion = completion.get();
        pendingResponses.emplace(key, std::move(completion));
        if (WEBVIEW_FAILED(webview_dispatch(
                webview, deliver_bridge_response, rawCompletion))) {
            pendingResponses.erase(key);
            std::cerr << "Could not dispatch a reader bridge response\n";
        }
    }

    void register_commands() {
        router.register_command("reader-get-state", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("State request payload must be empty");
            }
            std::lock_guard<std::mutex> lock(stateMutex);
            auto state = document_json(document);
            state["message"] = initialMessage;
            state["mode"] =
                settings.mode == ReaderMode::Focus ? "focus" : "floating";
            state["profile"] = profile_json(profile);
            return state;
        });
        router.register_command("reader-capture", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("Capture payload must be empty");
            }
            DyslexiaReader::OcrService service;
            return replace_document(service.captureAndRecognizeDocument());
        });
        router.register_command("reader-open-image",
                                [this](const Json& payload) {
            const auto path = required_string(payload, "path", 4096);
            if (path.empty()) {
                throw std::invalid_argument("Image path cannot be empty");
            }
            DyslexiaReader::OcrService service;
            auto nextDocument = service.recognizeDocumentFromImage(path);
            if (nextDocument.text.empty()) {
                throw ReaderError(ReaderErrorCode::OcrFailed,
                                  "No readable text was found in the image");
            }
            return replace_document(std::move(nextDocument));
        });
        router.register_command("reader-open-file",
                                [this](const Json& payload) {
            const auto pathText = required_string(payload, "path", 4096);
            const auto mode = required_string(payload, "mode", 32);
            if (pathText.empty()) {
                throw std::invalid_argument("File path cannot be empty");
            }
            const std::filesystem::path path(pathText);
            const auto mimeType = mime_type_for_path(path);
            if (mode == "offline-image") {
                if (!is_image_mime_type(mimeType)) {
                    throw std::invalid_argument(
                        "Offline OCR accepts image files only");
                }
                DyslexiaReader::OcrService service;
                auto nextDocument = service.recognizeDocumentFromImage(pathText);
                if (nextDocument.text.empty()) {
                    throw ReaderError(ReaderErrorCode::OcrFailed,
                                      "No readable text was found in the image");
                }
                return replace_document(std::move(nextDocument));
            }
            if (mode != "cloud") {
                throw std::invalid_argument("Unsupported file open mode");
            }
            const auto& confirmed = payload.at("confirmed");
            if (!confirmed.is_boolean() || !confirmed.get<bool>()) {
                throw std::invalid_argument(
                    "Cloud extraction requires explicit user confirmation");
            }
            const char* baseUrl =
                std::getenv("DYSLEXIA_PLATFORM_API_BASE_URL");
            if (baseUrl == nullptr || baseUrl[0] == '\0') {
                throw ReaderError(
                    ReaderErrorCode::NetworkFailed,
                    "Set DYSLEXIA_PLATFORM_API_BASE_URL to configure cloud extraction");
            }
            CurlHttpTransport transport;
            const auto tokenProvider = [] {
                const char* token = std::getenv("DYSLEXIA_PLATFORM_API_TOKEN");
                return token != nullptr ? std::string(token) : std::string{};
            };
            DocumentExtractionClient client(transport, baseUrl, tokenProvider);
            DocumentExtractionRequest request;
            request.fileName = path.filename().string();
            request.mimeType = mimeType;
            request.language = "bilingual-en-ro";
            request.bytes = read_file_bytes(path);
            const auto extracted = client.extract(request);
            ReadingDocument nextDocument;
            nextDocument.text =
                dyslexia_reader::common::utf8_to_utf16(
                    extracted.reconstructedText);
            nextDocument.reconstructedWords = extracted.reconstructedWords;
            if (nextDocument.text.empty()) {
                throw ReaderError(ReaderErrorCode::OcrFailed,
                                  "Cloud extraction returned no readable text");
            }
            return replace_document(std::move(nextDocument));
        });
        router.register_command("reader-choose-file",
                                [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument(
                    "File chooser request payload must be empty");
            }
            auto* parent = GTK_WINDOW(webview_get_window(webview));
            GtkFileChooserNative* chooser = gtk_file_chooser_native_new(
                "Open a reading document", parent, GTK_FILE_CHOOSER_ACTION_OPEN,
                "_Open", "_Cancel");
            if (chooser == nullptr) {
                throw ReaderError(ReaderErrorCode::OcrFailed,
                                  "Could not create the file chooser");
            }
            const int result =
                gtk_native_dialog_run(GTK_NATIVE_DIALOG(chooser));
            std::string selectedPath;
            if (result == GTK_RESPONSE_ACCEPT) {
                char* filename =
                    gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser));
                if (filename != nullptr) {
                    selectedPath = filename;
                    g_free(filename);
                }
            }
            g_object_unref(chooser);
            return Json{{"path", std::move(selectedPath)}};
        });
        router.register_command("reader-save-profile",
                                [this](const Json& payload) {
            auto nextProfile = parse_profile(payload.at("profile"));
            profileStore.save(nextProfile);
            std::lock_guard<std::mutex> lock(stateMutex);
            profile = std::move(nextProfile);
            return Json{{"profile", profile_json(profile)}};
        });
        router.register_command("reader-set-focus", [this](const Json& payload) {
            const auto& enabled = payload.at("enabled");
            if (!enabled.is_boolean()) {
                throw std::invalid_argument("enabled must be boolean");
            }
            ApplicationSettings nextSettings;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                nextSettings = settings;
            }
            nextSettings.mode = enabled.get<bool>() ? ReaderMode::Focus
                                                     : ReaderMode::Floating;
            settingsStore.save(nextSettings);
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                settings = nextSettings;
            }
            auto* window =
                GTK_WINDOW(webview_get_window(webview));
            if (enabled.get<bool>()) {
                gtk_window_fullscreen(window);
            } else {
                gtk_window_unfullscreen(window);
            }
            return Json{{"enabled", enabled}};
        });
        router.register_command("speech-get-voices", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("Voice request payload must be empty");
            }
            Json voices = Json::array();
            for (const auto& voice : speech.voices()) {
                voices.push_back({{"id", voice.id},
                                  {"displayName", voice.displayName},
                                  {"locale", voice.locale}});
            }
            const auto capabilities = speech.capabilities();
            return Json{{"voices", std::move(voices)},
                        {"wordTiming", capabilities.wordTiming},
                        {"sentenceTiming", capabilities.sentenceTiming}};
        });
        router.register_command("speech-get-status", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("Speech status payload must be empty");
            }
            Json sentence;
            Json word;
            {
                std::lock_guard<std::mutex> lock(highlightsMutex);
                sentence = range_json(activeSentence);
                word = range_json(activeWord);
            }
            return Json{{"state",
                         playback_state_name(playbackState.load())},
                        {"sentence", std::move(sentence)},
                        {"word", std::move(word)}};
        });
        router.register_command("speech-start", [this](const Json& payload) {
            const auto text = required_string(payload, "text", 1024U * 1024U);
            const auto voice = required_string(payload, "voiceId", 512);
            const auto& rateValue = payload.at("rate");
            if (!rateValue.is_number()) {
                throw std::invalid_argument("Speech rate must be numeric");
            }
            dyslexia_reader::SpeechRequest request;
            request.text = dyslexia_reader::common::utf8_to_utf16(text);
            request.voiceId = voice;
            request.rate = static_cast<float>(rateValue.get<double>());
            playbackState.store(PlaybackState::Loading);
            {
                std::lock_guard<std::mutex> lock(highlightsMutex);
                activeSentence.reset();
                activeWord.reset();
            }
            try {
                speech.start(
                    request,
                    [this](const dyslexia_reader::SpeechEvent& event) {
                        switch (event.kind) {
                        case dyslexia_reader::SpeechEventKind::Started:
                        case dyslexia_reader::SpeechEventKind::Resumed:
                            playbackState.store(PlaybackState::Playing);
                            break;
                        case dyslexia_reader::SpeechEventKind::Paused:
                            playbackState.store(PlaybackState::Paused);
                            break;
                        case dyslexia_reader::SpeechEventKind::Stopped:
                            playbackState.store(PlaybackState::Stopped);
                            break;
                        case dyslexia_reader::SpeechEventKind::Completed:
                            playbackState.store(PlaybackState::Completed);
                            break;
                        case dyslexia_reader::SpeechEventKind::Failed:
                            playbackState.store(PlaybackState::Failed);
                            break;
                        case dyslexia_reader::SpeechEventKind::VoiceChanged:
                            break;
                        case dyslexia_reader::SpeechEventKind::MarkReached:
                            if (event.mark) {
                                std::lock_guard<std::mutex> lock(
                                    highlightsMutex);
                                if (event.mark->kind ==
                                    dyslexia_reader::SpeechMarkKind::Sentence) {
                                    activeSentence = event.mark->text;
                                } else {
                                    activeWord = event.mark->text;
                                }
                            }
                            break;
                        }
                    });
            } catch (...) {
                playbackState.store(PlaybackState::Failed);
                throw;
            }
            return Json{{"state", playback_state_name(playbackState.load())}};
        });
        router.register_command("speech-pause", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("Speech pause payload must be empty");
            }
            speech.pause();
            playbackState.store(PlaybackState::Paused);
            return Json{{"state", "paused"}};
        });
        router.register_command("speech-resume", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("Speech resume payload must be empty");
            }
            speech.resume();
            playbackState.store(PlaybackState::Playing);
            return Json{{"state", "playing"}};
        });
        router.register_command("speech-stop", [this](const Json& payload) {
            if (!payload.empty()) {
                throw std::invalid_argument("Speech stop payload must be empty");
            }
            speech.stop();
            playbackState.store(PlaybackState::Stopped);
            return Json{{"state", "stopped"}};
        });
        router.register_command("speech-set-rate", [this](const Json& payload) {
            const auto& value = payload.at("rate");
            if (!value.is_number()) {
                throw std::invalid_argument("Speech rate must be numeric");
            }
            const float rate = static_cast<float>(value.get<double>());
            speech.set_rate(rate);
            return Json{{"rate", rate}};
        });
    }
};

void deliver_bridge_response(webview_t webview, void* argument) {
    auto* completion = static_cast<DeferredBridgeResponse*>(argument);
    auto& host = *completion->host;
    const auto key = completion->key;
    const auto id = completion->id;
    const auto response = completion->response;
    if (WEBVIEW_FAILED(
            webview_return(webview, id.c_str(), 0, response.c_str()))) {
        std::cerr << "Could not return a response to the reader UI\n";
    }
    std::lock_guard<std::mutex> lock(host.asyncMutex);
    host.pendingResponses.erase(key);
}

std::string error_response(const std::string& message) {
    return Json{{"ok", false}, {"error", message}}.dump();
}

void bridge_callback(const char* id, const char* request, void* argument) {
    auto& host = *static_cast<AppHost*>(argument);
    std::string response;
    try {
        const Json arguments = Json::parse(request);
        if (!arguments.is_array() || arguments.size() != 2 ||
            !arguments.at(0).is_string() || !arguments.at(1).is_object()) {
            throw std::invalid_argument("Invalid native bridge arguments");
        }
        const Json bridgeRequest{
            {"command", arguments.at(0)},
            {"payload", arguments.at(1)}};
        const auto command = arguments.at(0).get<std::string>();
        if (command == "reader-capture" || command == "reader-open-image" ||
            command == "reader-open-file") {
            host.submit_deferred(id, bridgeRequest.dump());
            return;
        }
        response = host.router.dispatch(bridgeRequest.dump());
    } catch (const std::exception& exception) {
        response = error_response(exception.what());
    } catch (...) {
        response = error_response("Unknown native bridge error");
    }
    if (WEBVIEW_FAILED(
            webview_return(host.webview, id, 0, response.c_str()))) {
        std::cerr << "Could not return a response to the reader UI\n";
    }
}

void check_webview(webview_error_t error, const char* operation) {
    if (WEBVIEW_FAILED(error)) {
        throw std::runtime_error(std::string(operation) +
                                 " failed with WebView error " +
                                 std::to_string(static_cast<int>(error)));
    }
}

std::string file_uri(const std::filesystem::path& path) {
    const std::string bytes = std::filesystem::absolute(path).u8string();
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result = "file://";
    for (const unsigned char byte : bytes) {
        if (std::isalnum(byte) != 0 || byte == '/' || byte == '-' ||
            byte == '_' || byte == '.' || byte == '~') {
            result.push_back(static_cast<char>(byte));
        } else {
            result.push_back('%');
            result.push_back(hex[byte >> 4]);
            result.push_back(hex[byte & 0x0F]);
        }
    }
    return result;
}

void print_usage(const char* executable) {
    std::cout << "Usage: " << executable
              << " [--capture | --file IMAGE_PATH]\n"
                 "  --capture       Capture a screen selection and OCR it\n"
                 "  --file PATH     OCR an existing image before opening the reader\n"
                 "  --help          Show this help\n";
}

std::optional<ReadingDocument> startup_document(int argc, char* argv[],
                                                std::string& message) {
    bool capture = false;
    std::optional<std::string> imagePath;
    for (int index = 1; index < argc; ++index) {
        const std::string argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            print_usage(argv[0]);
            std::exit(0);
        }
        if (argument == "--capture") {
            if (capture || imagePath) {
                throw std::invalid_argument(
                    "Choose either --capture or --file, not both");
            }
            capture = true;
        } else if (argument == "--file") {
            if (capture || imagePath || index + 1 >= argc) {
                throw std::invalid_argument(
                    "--file requires exactly one image path");
            }
            imagePath = argv[++index];
        } else {
            throw std::invalid_argument("Unknown argument: " + argument);
        }
    }
    if (!capture && !imagePath) {
        return std::nullopt;
    }

    DyslexiaReader::OcrService service;
    try {
        auto document = capture ? service.captureAndRecognizeDocument()
                                : service.recognizeDocumentFromImage(*imagePath);
        if (document.text.empty()) {
            message = capture ? "Capture was canceled or contained no text."
                              : "No readable text was found in the image.";
            return std::nullopt;
        }
        return document;
    } catch (const std::exception& exception) {
        message = exception.what();
        return std::nullopt;
    }
}

int run_app(int argc, char* argv[]) {
    AppHost host;
    const auto initialDocument =
        startup_document(argc, argv, host.initialMessage);
    if (initialDocument) {
        host.document = *initialDocument;
    }
    try {
        const auto savedProfile = host.profileStore.load();
        if (savedProfile) {
            host.profile = *savedProfile;
        }
    } catch (const std::exception& exception) {
        if (!host.initialMessage.empty()) {
            host.initialMessage += " ";
        }
        host.initialMessage +=
            std::string("Saved profile unavailable; using defaults. ") +
            exception.what();
    }
    try {
        const auto savedSettings = host.settingsStore.load();
        if (savedSettings) {
            host.settings = *savedSettings;
        }
    } catch (const std::exception& exception) {
        if (!host.initialMessage.empty()) {
            host.initialMessage += " ";
        }
        host.initialMessage +=
            std::string("Saved settings unavailable; using defaults. ") +
            exception.what();
    }
    host.register_commands();

    std::error_code executableError;
    const auto executable =
        std::filesystem::canonical("/proc/self/exe", executableError);
    if (executableError) {
        throw std::runtime_error("Could not locate the reader executable: " +
                                 executableError.message());
    }
    const auto htmlPath = executable.parent_path() / "ui" / "index.html";
    if (!std::filesystem::is_regular_file(htmlPath)) {
        throw std::runtime_error("Reader UI files are missing beside the app");
    }

    host.webview = webview_create(0, nullptr);
    if (host.webview == nullptr) {
        throw ReaderError(ReaderErrorCode::WindowCreationFailed,
                          "Could not create the WebKitGTK reader window");
    }
    const auto destroyWebview = [&host] {
        if (host.webview != nullptr) {
            webview_destroy(host.webview);
            host.webview = nullptr;
        }
    };
    try {
        check_webview(webview_set_title(host.webview, "Dyslexia Reader"),
                      "Setting the reader title");
        gtk_window_set_default_size(
            GTK_WINDOW(webview_get_window(host.webview)),
            static_cast<int>(host.settings.windowWidth),
            static_cast<int>(host.settings.windowHeight));
        if (host.settings.mode == ReaderMode::Focus) {
            gtk_window_fullscreen(
                GTK_WINDOW(webview_get_window(host.webview)));
        }
        check_webview(
            webview_bind(host.webview, "readerBridge", bridge_callback, &host),
            "Registering the native reader bridge");
        check_webview(webview_navigate(host.webview, file_uri(htmlPath).c_str()),
                      "Loading the offline reader UI");
        check_webview(webview_run(host.webview), "Running the reader window");
    } catch (...) {
        host.finish_workers();
        destroyWebview();
        throw;
    }
    host.finish_workers();
    destroyWebview();
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        return run_app(argc, argv);
    } catch (const std::exception& exception) {
        std::cerr << "Dyslexia Reader: " << exception.what() << '\n';
        return 1;
    }
}
