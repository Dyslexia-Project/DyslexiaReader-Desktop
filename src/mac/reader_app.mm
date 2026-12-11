#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#import <Carbon/Carbon.h>

#include "dyslexia_reader/common/bridge_router.hpp"
#include "dyslexia_reader/common/profile_store.hpp"
#include "dyslexia_reader/domain.hpp"
#include "dyslexia_reader/ocr_service.hpp"
#include "dyslexia_reader/mac/speech_engine.hpp"
#include "dyslexia_reader/mac/cloud_speech.hpp"
#include "dyslexia_reader/common/utf.hpp"
#include <webview/webview.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <cmath>
#include <mutex>
#include <thread>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// AppKit menu actions share the same validated bridge as the reader buttons.
// This object is owned by run_app and unregistered before WebView is destroyed.
@interface DRMenuActions : NSObject {
    webview_t _reader;
    NSStatusItem* _statusItem;
    EventHandlerRef _hotKeyHandler;
    EventHotKeyRef _captureKey;
    EventHotKeyRef _clipboardKey;
    id _localMonitor;
}
- (instancetype)initWithReader:(webview_t)reader;
- (void)install;
- (void)uninstall;
- (void)showReader:(id)sender;
- (void)captureText:(id)sender;
- (void)pasteText:(id)sender;
- (void)openFile:(id)sender;
- (void)hideReader:(id)sender;
- (void)quitReader:(id)sender;
@end

namespace {
constexpr OSType kReaderHotKeySignature = 0x44595244; // DYRD
OSStatus reader_hotkey(EventHandlerCallRef, EventRef event, void* context) {
    EventHotKeyID key{};
    const auto status = GetEventParameter(event, kEventParamDirectObject,
        typeEventHotKeyID, nullptr, sizeof(key), nullptr, &key);
    if (status != noErr || key.signature != kReaderHotKeySignature)
        return eventNotHandledErr;
    DRMenuActions* actions = (__bridge DRMenuActions*)context;
    if (key.id == 1) [actions captureText:nil];
    else if (key.id == 2) [actions pasteText:nil];
    else return eventNotHandledErr;
    return noErr;
}
}

@implementation DRMenuActions
- (instancetype)initWithReader:(webview_t)reader {
    if ((self = [super init])) _reader = reader;
    return self;
}
- (void)showReader:(id)sender {
    (void)sender;
    NSWindow* window = (__bridge NSWindow*)webview_get_window(_reader);
    if ([window isMiniaturized]) [window deminiaturize:nil];
    [NSApp unhide:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
}
- (void)captureText:(id)sender {
    (void)sender;
    // Do not raise the reader before the user selects the screen region.
    webview_eval(_reader, "window.DyslexiaMacAction && window.DyslexiaMacAction('capture')");
}
- (void)pasteText:(id)sender {
    [self showReader:sender];
    webview_eval(_reader, "window.DyslexiaMacAction && window.DyslexiaMacAction('clipboard')");
}
- (void)openFile:(id)sender {
    [self showReader:sender];
    webview_eval(_reader, "window.DyslexiaMacAction && window.DyslexiaMacAction('open')");
}
- (void)hideReader:(id)sender {
    (void)sender;
    [NSApp hide:nil];
}
- (void)quitReader:(id)sender {
    (void)sender;
    webview_terminate(_reader);
}
- (void)addItem:(NSString*)title action:(SEL)action menu:(NSMenu*)menu {
    NSMenuItem* item = [menu addItemWithTitle:title action:action keyEquivalent:@""];
    [item setTarget:self];
}
- (void)install {
    EventTypeSpec eventType{kEventClassKeyboard, kEventHotKeyPressed};
    if (InstallEventHandler(GetApplicationEventTarget(), reader_hotkey, 1,
            &eventType, (__bridge void*)self, &_hotKeyHandler) == noErr) {
        if (RegisterEventHotKey(kVK_ANSI_R, cmdKey | shiftKey,
                EventHotKeyID{kReaderHotKeySignature, 1}, GetApplicationEventTarget(),
                0, &_captureKey) != noErr) _captureKey = nullptr;
        if (RegisterEventHotKey(kVK_ANSI_V, cmdKey | shiftKey,
                EventHotKeyID{kReaderHotKeySignature, 2}, GetApplicationEventTarget(),
                0, &_clipboardKey) != noErr) _clipboardKey = nullptr;
    } else _hotKeyHandler = nullptr;
    if (!_captureKey || !_clipboardKey)
        std::cerr << "Some global reader shortcuts are unavailable; use the menu bar or in-app shortcuts.\n";

    // Cmd+O is intentionally local so it does not steal Open from other apps.
    // The local monitor also supplies a fallback if a global key is occupied.
    _localMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
        handler:^NSEvent*(NSEvent* event) {
            const auto flags = [event modifierFlags] &
                (NSEventModifierFlagCommand | NSEventModifierFlagShift |
                 NSEventModifierFlagControl | NSEventModifierFlagOption);
            NSString* key = [[event charactersIgnoringModifiers] lowercaseString];
            if (flags == NSEventModifierFlagCommand && [key isEqualToString:@"o"]) {
                if (![event isARepeat]) [self openFile:nil];
                return nil;
            }
            if (flags == (NSEventModifierFlagCommand | NSEventModifierFlagShift)) {
                if (!_captureKey && [key isEqualToString:@"r"]) {
                    if (![event isARepeat]) [self captureText:nil];
                    return nil;
                }
                if (!_clipboardKey && [key isEqualToString:@"v"]) {
                    if (![event isARepeat]) [self pasteText:nil];
                    return nil;
                }
            }
            return event;
        }];

    _statusItem = [[[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength] retain];
    [[_statusItem button] setTitle:@"DR"];
    [[_statusItem button] setToolTip:@"Dyslexia Reader"];
    NSMenu* menu = [[[NSMenu alloc] initWithTitle:@"Dyslexia Reader"] autorelease];
    [menu setAutoenablesItems:NO];
    [self addItem:@"Show Reader" action:@selector(showReader:) menu:menu];
    [menu addItem:[NSMenuItem separatorItem]];
    [self addItem:(_captureKey ? @"Capture Text (⌘⇧R)" : @"Capture Text (⌘⇧R in app)")
           action:@selector(captureText:) menu:menu];
    [self addItem:(_clipboardKey ? @"Paste Clipboard Text (⌘⇧V)" : @"Paste Clipboard Text (⌘⇧V in app)")
           action:@selector(pasteText:) menu:menu];
    [self addItem:@"Open File (⌘O in app)" action:@selector(openFile:) menu:menu];
    [menu addItem:[NSMenuItem separatorItem]];
    [self addItem:@"Hide Reader" action:@selector(hideReader:) menu:menu];
    [self addItem:@"Quit Dyslexia Reader" action:@selector(quitReader:) menu:menu];
    [_statusItem setMenu:menu];
}
- (void)uninstall {
    if (_localMonitor) { [NSEvent removeMonitor:_localMonitor]; _localMonitor = nil; }
    if (_captureKey) { UnregisterEventHotKey(_captureKey); _captureKey = nullptr; }
    if (_clipboardKey) { UnregisterEventHotKey(_clipboardKey); _clipboardKey = nullptr; }
    if (_hotKeyHandler) { RemoveEventHandler(_hotKeyHandler); _hotKeyHandler = nullptr; }
    if (_statusItem) {
        [[NSStatusBar systemStatusBar] removeStatusItem:_statusItem];
        [_statusItem release]; _statusItem = nil;
    }
}
@end

namespace {
using Json = nlohmann::json;
using dyslexia_reader::ReadingProfile;
using dyslexia_reader::ReaderError;
using dyslexia_reader::ReaderErrorCode;
using dyslexia_reader::common::BridgeRouter;
using dyslexia_reader::common::JsonReadingProfileStore;

// Same schema-v1 bridge representation as the Linux reader.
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

std::filesystem::path profile_path() {
    NSString* home = NSHomeDirectory();
    const char* path = [home fileSystemRepresentation];
    if (!path) throw std::runtime_error("Cannot locate the home directory");
    return std::filesystem::path(path) / "Library" / "Application Support" /
           "DyslexiaReader" / "reading-profile.json";
}

Json document_json(const dyslexia_reader::ReadingDocument& document) {
    Json words = Json::array();
    for (const auto& word : document.reconstructedWords) {
        words.push_back({{"start", word.text.start}, {"length", word.text.length},
                         {"literalText", dyslexia_reader::common::utf16_to_utf8(word.literalText)},
                         {"reconstructedText", dyslexia_reader::common::utf16_to_utf8(word.reconstructedText)}});
    }
    return {{"text", dyslexia_reader::common::utf16_to_utf8(document.text)},
            {"reconstructedWords", std::move(words)}};
}

struct AppHost {
    JsonReadingProfileStore store{profile_path()};
    ReadingProfile profile;
    BridgeRouter router;
    webview_t window = nullptr;
    std::string message = "Capture a region or choose an image to recognize text offline (English and Romanian). Local speech uses installed macOS voices.";
    std::mutex documentMutex;
    dyslexia_reader::ReadingDocument document;
    std::thread ocrWorker;
    std::atomic<bool> busy{false};
    std::atomic<bool> closing{false};

    std::string speechState = "idle";
    std::optional<dyslexia_reader::TextRange> activeSentence, activeWord;
    dyslexia_reader::mac::MacSpeechEngine speech;
    dyslexia_reader::mac::MacCloudSpeech cloudSpeech;
    bool cloudActive = false;

    ~AppHost() { finish_worker(); }

    static Json range_json(const std::optional<dyslexia_reader::TextRange>& range) {
        if (!range) return nullptr;
        return {{"start", range->start}, {"length", range->length}};
    }
    Json speech_status() {
        cloudSpeech.poll();
        if (cloudActive) {
            return {{"state", cloudSpeech.state()}, {"sentence", range_json(cloudSpeech.sentence())},
                    {"word", range_json(cloudSpeech.word())}, {"wordTiming", cloudSpeech.word_timing()},
                    {"sentenceTiming", cloudSpeech.sentence_timing()}, {"error", cloudSpeech.error()}};
        }
        return {{"state", speechState}, {"sentence", range_json(activeSentence)},
                {"word", range_json(activeWord)}, {"wordTiming", true}, {"sentenceTiming", true}};
    }
    void speech_event(const dyslexia_reader::SpeechEvent& event) {
        using Kind = dyslexia_reader::SpeechEventKind;
        switch (event.kind) {
        case Kind::Started: case Kind::Resumed: speechState = "playing"; break;
        case Kind::Paused: speechState = "paused"; break;
        case Kind::Stopped: speechState = "stopped"; break;
        case Kind::Completed: speechState = "completed"; break;
        case Kind::Failed: speechState = "failed"; break;
        case Kind::MarkReached:
            if (event.mark) {
                if (event.mark->kind == dyslexia_reader::SpeechMarkKind::Sentence)
                    activeSentence = event.mark->text;
                else activeWord = event.mark->text;
            }
            break;
        case Kind::VoiceChanged: break;
        }
        if (speechState == "stopped" || speechState == "completed" || speechState == "failed") {
            activeSentence.reset(); activeWord.reset();
        }
    }

    void finish_worker() {
        closing = true;
        if (ocrWorker.joinable()) ocrWorker.join();
    }

    Json replace_document(dyslexia_reader::ReadingDocument next) {
        auto result = document_json(next);
        std::lock_guard<std::mutex> lock(documentMutex);
        document = std::move(next);
        return result;
    }

    Json open_image(const std::string& path) {
        if (path.empty() || path.find('\0') != std::string::npos) {
            throw std::invalid_argument("Invalid image path");
        }
        DyslexiaReader::OcrService service;
        auto next = service.recognizeDocumentFromImage(path);
        if (next.text.empty()) throw ReaderError(ReaderErrorCode::OcrFailed,
                                                 "No readable text in this image");
        return replace_document(std::move(next));
    }

    // OCR and the interactive capture wait run off the UI thread. The pinned
    // webview API's return function schedules the JS response on the UI thread.
    void start_ocr(std::string id, std::string request) {
        if (closing || busy.exchange(true)) {
            throw std::runtime_error("Another capture or image operation is in progress");
        }
        if (ocrWorker.joinable()) ocrWorker.join();
        try {
            ocrWorker = std::thread([this, id = std::move(id), request = std::move(request)] {
                @autoreleasepool {
                    const auto response = router.dispatch(request);
                    if (!closing && WEBVIEW_FAILED(webview_return(window, id.c_str(), 0, response.c_str()))) {
                        std::cerr << "Could not return OCR response\n";
                    }
                    busy = false;
                }
            });
        } catch (...) {
            busy = false;
            throw;
        }
    }

    Json read_local_text(const std::string& path) {
        if (path.empty() || path.find('\0') != std::string::npos)
            throw std::invalid_argument("Invalid file path");
        const std::filesystem::path file(path);
        if (!std::filesystem::is_regular_file(file))
            throw std::invalid_argument("Choose a regular local file");
        auto extension = file.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
            [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (extension != ".txt") {
            if (extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
                extension == ".tif" || extension == ".tiff" || extension == ".bmp" ||
                extension == ".webp") return open_image(path);
            throw std::invalid_argument("Open supports UTF-8 .txt files and PNG, JPEG, TIFF, BMP or WebP images offline");
        }
        constexpr std::size_t limit = 1024U * 1024U;
        std::ifstream input(file, std::ios::binary);
        if (!input) throw std::runtime_error("Could not open the text file");
        std::string text(limit + 1, '\0');
        input.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (input.bad()) throw std::runtime_error("Could not read the text file");
        text.resize(static_cast<std::size_t>(input.gcount()));
        if (text.size() > limit) throw std::invalid_argument("Text file exceeds 1 MiB");
        if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
        if (text.find('\0') != std::string::npos)
            throw std::invalid_argument("Text file must contain UTF-8 text");
        auto decoded = dyslexia_reader::common::utf8_to_utf16(text);
        if (decoded.empty()) throw std::invalid_argument("The text file is empty");
        dyslexia_reader::ReadingDocument next;
        next.text = std::move(decoded);
        return replace_document(std::move(next));
    }

    Json read_clipboard() {
        if (busy) throw std::runtime_error("Wait for the current capture or image operation");
        NSString* value = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (!value || [value length] == 0)
            throw std::invalid_argument("Clipboard does not contain text. Copy some text first.");
        if ([value lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > 1024U * 1024U)
            throw std::invalid_argument("Clipboard text exceeds 1 MiB");
        dyslexia_reader::ReadingDocument next;
        next.text.resize([value length]);
        // NSString indices and the reader document both use UTF-16 units.
        static_assert(sizeof(char16_t) == sizeof(unichar));
        // Copy via a correctly typed buffer, avoiding aliasing char16_t storage.
        std::vector<unichar> units([value length]);
        [value getCharacters:units.data() range:NSMakeRange(0, [value length])];
        std::copy(units.begin(), units.end(), next.text.begin());
        return replace_document(std::move(next));
    }

    void register_commands() {
        try {
            if (const auto saved = store.load()) profile = *saved;
        } catch (const std::exception& e) {
            message += std::string(" Saved profile unavailable: ") + e.what();
        }
        router.register_command("reader-get-state", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            std::lock_guard<std::mutex> lock(documentMutex);
            auto state = document_json(document);
            state["mode"] = "floating";
            state["profile"] = profile_json(profile);
            state["message"] = message;
            return state;
        });
        router.register_command("reader-save-profile", [this](const Json& payload) {
            auto next = parse_profile(payload.at("profile"));
            store.save(next);
            profile = std::move(next);
            return Json{{"profile", profile_json(profile)}};
        });
        router.register_command("speech-get-voices", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            Json voices = Json::array();
            for (const auto& voice : speech.voices()) {
                voices.push_back({{"id", voice.id}, {"displayName", voice.displayName},
                                  {"locale", voice.locale}});
            }
            voices.push_back({{"id", "cloud:en-US-Neural2-F"}, {"displayName", "English (Cloud, sends text)"}, {"locale", "en-US"}});
            voices.push_back({{"id", "cloud:ro-RO-Wavenet-B"}, {"displayName", "Romanian (Cloud, sends text)"}, {"locale", "ro-RO"}});
            const auto capabilities = speech.capabilities();
            return Json{{"voices", std::move(voices)}, {"wordTiming", capabilities.wordTiming},
                        {"sentenceTiming", capabilities.sentenceTiming}};
        });
        router.register_command("speech-get-status", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            return speech_status();
        });
        router.register_command("speech-start", [this](const Json& payload) {
            dyslexia_reader::SpeechRequest request;
            request.text = dyslexia_reader::common::utf8_to_utf16(required_string(payload, "text", 1024U * 1024U));
            request.voiceId = required_string(payload, "voiceId", 512);
            request.rate = profile_number(payload, "rate");
            const bool useCloud = request.voiceId.rfind("cloud:", 0) == 0;
            if (useCloud) {
                NSAlert* alert = [[[NSAlert alloc] init] autorelease];
                [alert setMessageText:@"Send text for cloud speech?"];
                [alert setInformativeText:@"The passage will be sent to the configured Dyslexia Platform server for audio generation. Choose a local voice to keep text on this device."];
                [alert addButtonWithTitle:@"Send and play"];
                [alert addButtonWithTitle:@"Cancel"];
                if ([alert runModal] != NSAlertFirstButtonReturn)
                    throw std::runtime_error("Cloud speech canceled; no text sent");
                request.voiceId.erase(0, 6);
                if (request.voiceId != "en-US-Neural2-F" && request.voiceId != "ro-RO-Wavenet-B")
                    throw std::invalid_argument("Unsupported cloud voice");
            }
            speech.stop();
            cloudSpeech.stop();
            cloudActive = useCloud;
            speechState = "loading";
            activeSentence.reset(); activeWord.reset();
            try {
                if (cloudActive) cloudSpeech.start(request);
                else speech.start(request, [this](const dyslexia_reader::SpeechEvent& event) { speech_event(event); });
            } catch (...) {
                speechState = "failed";
                cloudActive = false;
                throw;
            }
            return speech_status();
        });
        router.register_command("speech-pause", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            if (cloudActive) cloudSpeech.pause(); else speech.pause();
            return speech_status();
        });
        router.register_command("speech-resume", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            if (cloudActive) cloudSpeech.resume(); else speech.resume();
            return speech_status();
        });
        router.register_command("speech-stop", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            speech.stop(); cloudSpeech.stop(); speechState = "stopped";
            activeSentence.reset(); activeWord.reset(); return speech_status();
        });
        router.register_command("speech-set-rate", [this](const Json& payload) {
            const auto rate = profile_number(payload, "rate");
            if (cloudActive) cloudSpeech.set_rate(rate); else speech.set_rate(rate);
            return Json{{"rate", rate}};
        });
        router.register_command("reader-capture", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            DyslexiaReader::OcrService service;
            auto next = service.captureAndRecognizeDocument();
            if (next.text.empty()) return document_json(next);
            return replace_document(std::move(next));
        });
        router.register_command("reader-open-image", [this](const Json& payload) {
            return open_image(required_string(payload, "path", 4096));
        });
        router.register_command("reader-open-file", [this](const Json& payload) {
            const auto mode = required_string(payload, "mode", 32);
            if (mode == "offline-local") return read_local_text(required_string(payload, "path", 4096));
            if (mode != "offline-image") {
                throw std::runtime_error("Cloud extraction is not connected in this macOS preview");
            }
            return open_image(required_string(payload, "path", 4096));
        });
        router.register_command("reader-read-clipboard", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            return read_clipboard();
        });
        router.register_command("reader-show-window", [this](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            NSWindow* nativeWindow = (__bridge NSWindow*)webview_get_window(window);
            if ([nativeWindow isMiniaturized]) [nativeWindow deminiaturize:nil];
            [NSApp unhide:nil];
            [NSApp activateIgnoringOtherApps:YES];
            [nativeWindow makeKeyAndOrderFront:nil];
            return Json::object();
        });
        router.register_command("reader-choose-file", [](const Json& payload) {
            if (!payload.empty()) throw std::invalid_argument("Expected empty payload");
            NSOpenPanel* panel = [NSOpenPanel openPanel];
            [panel setCanChooseFiles:YES];
            [panel setCanChooseDirectories:NO];
            [panel setAllowsMultipleSelection:NO];
            if ([panel runModal] != NSModalResponseOK) return Json{{"path", ""}};
            const char* path = [[[panel URL] path] fileSystemRepresentation];
            return Json{{"path", path ? path : ""}};
        });
        // Explicitly report unfinished features instead of returning fake success.
        for (const char* command : {"reader-set-focus"}) {
            router.register_command(command, [command](const Json&) -> Json {
                throw std::runtime_error(std::string(command) + " is not implemented in the macOS shell preview yet.");
            });
        }
    }
};

void bridge_callback(const char* id, const char* request, void* context) {
    auto& host = *static_cast<AppHost*>(context);
    std::string response;
    try {
        const auto args = Json::parse(request);
        if (!args.is_array() || args.size() != 2 || !args[0].is_string() ||
            !args[1].is_object()) {
            throw std::invalid_argument("Invalid bridge arguments");
        }
        const auto command = args[0].get<std::string>();
        const auto requestJson = Json{{"command", args[0]}, {"payload", args[1]}}.dump();
        if (command == "reader-capture" || command == "reader-open-image" || command == "reader-open-file") {
            host.start_ocr(id, requestJson);
            return;
        }
        response = host.router.dispatch(requestJson);
    } catch (const std::exception& e) {
        response = Json{{"ok", false}, {"error", e.what()}}.dump();
    }
    if (WEBVIEW_FAILED(webview_return(host.window, id, 0, response.c_str()))) {
        std::cerr << "Could not return bridge response\n";
    }
}

void check_webview(webview_error_t error, const char* operation) {
    if (WEBVIEW_FAILED(error)) {
        throw std::runtime_error(std::string(operation) + " failed: " +
                                 std::to_string(static_cast<int>(error)));
    }
}

// Use the native view to grant read access only to the packaged UI and fonts.
WKWebView* find_webview(NSView* view) {
    if ([view isKindOfClass:[WKWebView class]]) return (WKWebView*)view;
    for (NSView* child in [view subviews]) {
        if (WKWebView* found = find_webview(child)) return found;
    }
    return nil;
}

int run_app() {
    AppHost host;
    host.register_commands();
    NSURL* resources = [[NSBundle mainBundle] resourceURL];
    if (!resources) throw std::runtime_error("Missing bundle resources");
    NSURL* html = [resources URLByAppendingPathComponent:@"ui/index.html"];
    if (![[NSFileManager defaultManager] fileExistsAtPath:[html path]]) {
        throw std::runtime_error("Missing packaged reader UI");
    }
    host.window = webview_create(0, nullptr);
    if (!host.window) throw std::runtime_error("Could not create macOS WebView");
    DRMenuActions* menu = [[DRMenuActions alloc] initWithReader:host.window];
    try {
        check_webview(webview_set_title(host.window, "Dyslexia Reader"), "Set title");
        check_webview(webview_set_size(host.window, 1000, 700, WEBVIEW_HINT_NONE), "Set size");
        check_webview(webview_bind(host.window, "readerBridge", bridge_callback, &host), "Bind bridge");
        NSWindow* window = (__bridge NSWindow*)webview_get_window(host.window);
        WKWebView* browser = find_webview([window contentView]);
        if (!browser) throw std::runtime_error("Cannot locate native WKWebView");
        [browser loadFileURL:html allowingReadAccessToURL:resources];
        [menu install];
        check_webview(webview_run(host.window), "Run reader");
    } catch (...) {
        [menu uninstall];
        [menu release];
        host.finish_worker();
        webview_destroy(host.window);
        throw;
    }
    [menu uninstall];
    [menu release];
    host.finish_worker();
    webview_destroy(host.window);
    return 0;
}
} // namespace

int main() {
    @autoreleasepool {
        try {
            return run_app();
        } catch (const std::exception& e) {
            std::cerr << "Dyslexia Reader: " << e.what() << '\n';
            return 1;
        }
    }
}
