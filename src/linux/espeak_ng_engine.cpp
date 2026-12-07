#include "dyslexia_reader/linux/speech_dispatcher_engine.hpp"

#include "dyslexia_reader/common/utf.hpp"
#include "dyslexia_reader/domain.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

#ifdef DYSLEXIA_HAS_ESPEAK_NG
#include <espeak-ng/speak_lib.h>
#endif

namespace dyslexia_reader::linux_platform {
namespace {

[[noreturn]] void speech_error(const std::string& message) {
    throw ReaderError(ReaderErrorCode::SpeechUnavailable, message);
}

#ifdef DYSLEXIA_HAS_ESPEAK_NG
std::mutex espeakApiMutex;
std::once_flag espeakInitialization;
int espeakSampleRate = -1;

std::size_t utf16_offset_for_codepoints(std::u16string_view text,
                                        std::size_t count) {
    std::size_t offset = 0;
    while (offset < text.size() && count > 0) {
        const char16_t first = text[offset++];
        if (first >= 0xD800 && first <= 0xDBFF && offset < text.size() &&
            text[offset] >= 0xDC00 && text[offset] <= 0xDFFF) {
            ++offset;
        }
        --count;
    }
    return offset;
}

void initialize_espeak();

struct EspeakCallbackTarget {
    virtual ~EspeakCallbackTarget() = default;
    virtual void on_espeak_event(const espeak_EVENT& event) = 0;
};

int espeak_callback(short*, int, espeak_EVENT* events) {
    if (events == nullptr) {
        return 0;
    }
    for (auto* event = events; event->type != espeakEVENT_LIST_TERMINATED;
         ++event) {
        if (event->user_data != nullptr) {
            static_cast<EspeakCallbackTarget*>(event->user_data)
                ->on_espeak_event(*event);
        }
    }
    return 0;
}
#endif

}  // namespace

class EspeakNgSpeechEngine::Impl final
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    : public EspeakCallbackTarget
#endif
{
public:
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    enum class State {
        Idle,
        Playing,
        Paused,
        Stopping
    };

    Impl() = default;
    ~Impl() { stop(); }

    void on_espeak_event(const espeak_EVENT& event) override {
        SpeechEventHandler callback;
        SpeechEvent output;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (activeMessageId != 0 &&
                event.unique_identifier != activeMessageId) {
                return;
            }
            if (event.type == espeakEVENT_MSG_TERMINATED) {
                if (state == State::Paused) {
                    return;
                }
                if (state == State::Stopping) {
                    output.kind = SpeechEventKind::Stopped;
                } else if (state == State::Playing) {
                    output.kind = SpeechEventKind::Completed;
                } else {
                    return;
                }
                callback = std::move(handler);
                handler = {};
                state = State::Idle;
                activeMessageId = 0;
            } else if (state == State::Playing &&
                       (event.type == espeakEVENT_WORD ||
                        event.type == espeakEVENT_SENTENCE)) {
                const std::size_t localStart = utf16_offset_for_codepoints(
                    chunkText,
                    static_cast<std::size_t>(
                        std::max(0, event.text_position - 1)));
                const std::size_t globalStart = chunkStart + localStart;
                std::size_t length = 0;
                SpeechMarkKind kind = SpeechMarkKind::Word;
                if (event.type == espeakEVENT_WORD) {
                    const std::size_t localEnd = utf16_offset_for_codepoints(
                        chunkText,
                        static_cast<std::size_t>(
                            std::max(0, event.text_position - 1)) +
                            static_cast<std::size_t>(std::max(0, event.length)));
                    length = localEnd >= localStart ? localEnd - localStart : 0;
                    lastWordEnd = globalStart + length;
                } else {
                    kind = SpeechMarkKind::Sentence;
                    std::size_t end = globalStart;
                    while (end < text.size()) {
                        const char16_t ch = text[end++];
                        if (ch == u'.' || ch == u'!' || ch == u'?') {
                            while (end < text.size() &&
                                   (text[end] == u'"' || text[end] == u'\'' ||
                                    text[end] == u')' || text[end] == u']' ||
                                    text[end] == u'\u201D' ||
                                    text[end] == u'\u2019')) {
                                ++end;
                            }
                            break;
                        }
                    }
                    length = end - globalStart;
                }
                if (globalStart <= text.size() &&
                    length <= text.size() - globalStart) {
                    const auto elapsed =
                        static_cast<std::uint64_t>(std::max(0, event.audio_position));
                    lastAudioPosition = elapsed;
                    output.kind = SpeechEventKind::MarkReached;
                    output.mark = SpeechMark{
                        kind,
                        {static_cast<TextOffset>(documentOffset + globalStart),
                         static_cast<TextOffset>(length)},
                        timeOffset + elapsed};
                    callback = handler;
                }
            }
        }
        if (callback) {
            try {
                callback(output);
            } catch (...) {
            }
        }
    }

    void synthesize(std::size_t startOffset) {
        std::u16string selected;
        std::string utf8;
        std::string voiceId;
        float currentRate = 1.0F;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (startOffset > text.size()) {
                speech_error("Speech resume position is outside the text");
            }
            chunkStart = startOffset;
            chunkText = text.substr(startOffset);
            selected = chunkText;
            voiceId = voice;
            currentRate = rate;
            activeMessageId = 0;
            lastAudioPosition = 0;
        }
        if (selected.empty()) {
            speech_error("There is no remaining speech to resume");
        }
        utf8 = common::utf16_to_utf8(selected);

        std::lock_guard<std::mutex> apiLock(espeakApiMutex);
        initialize_espeak();
        char language[3] = {voiceId == "ro" ? 'r' : 'e',
                            voiceId == "ro" ? 'o' : 'n', '\0'};
        espeak_VOICE specification{};
        specification.languages = language;
        if (espeak_SetVoiceByProperties(&specification) != EE_OK ||
            espeak_SetParameter(
                espeakRATE,
                static_cast<int>(std::lround(175.0F * currentRate)), 0) !=
                EE_OK) {
            speech_error("Could not configure the requested eSpeak NG voice");
        }
        unsigned int messageId = 0;
        const espeak_ERROR result = espeak_Synth(
            utf8.c_str(), utf8.size() + 1, 0, POS_CHARACTER, 0,
            espeakCHARS_UTF8, &messageId,
            static_cast<EspeakCallbackTarget*>(this));
        if (result != EE_OK) {
            speech_error("eSpeak NG rejected the speech request");
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (state == State::Playing) {
            activeMessageId = messageId;
        }
    }

    void start_speech(const SpeechRequest& request,
                      SpeechEventHandler nextHandler) {
        if (!std::isfinite(request.rate) || request.rate < 0.5F ||
            request.rate > 2.0F || request.voiceId.size() > 512) {
            speech_error("Speech request has an invalid rate or voice id");
        }
        if (request.text.size() >
            static_cast<std::size_t>(std::numeric_limits<TextOffset>::max())) {
            speech_error("Speech text exceeds the supported range");
        }
        std::u16string spokenText = request.text;
        std::size_t nextDocumentOffset = 0;
        if (request.selection) {
            const auto selection = *request.selection;
            if (selection.length == 0 || selection.start > spokenText.size() ||
                selection.length > spokenText.size() - selection.start) {
                speech_error("Speech selection is outside the document");
            }
            nextDocumentOffset = selection.start;
            spokenText = spokenText.substr(selection.start, selection.length);
        }
        if (spokenText.empty()) {
            speech_error("Speech text cannot be empty");
        }
        stop();
        {
            std::lock_guard<std::mutex> lock(mutex);
            text = std::move(spokenText);
            documentOffset = nextDocumentOffset;
            chunkText.clear();
            chunkStart = 0;
            lastWordEnd = 0;
            timeOffset = 0;
            lastAudioPosition = 0;
            activeMessageId = 0;
            rate = request.rate;
            voice = request.voiceId.find("ro") != std::string::npos ? "ro" : "en";
            handler = std::move(nextHandler);
            state = State::Playing;
        }
        SpeechEventHandler started;
        {
            std::lock_guard<std::mutex> lock(mutex);
            started = handler;
        }
        if (started) {
            try {
                started({SpeechEventKind::Started, std::nullopt, {}});
            } catch (...) {
            }
        }
        try {
            synthesize(0);
        } catch (...) {
            finish(SpeechEventKind::Failed);
            throw;
        }
    }

    void pause() {
        SpeechEventHandler callback;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state != State::Playing) {
                return;
            }
            state = State::Paused;
            timeOffset += lastAudioPosition;
            callback = handler;
        }
        {
            std::lock_guard<std::mutex> apiLock(espeakApiMutex);
            if (espeak_Cancel() != EE_OK) {
                std::lock_guard<std::mutex> lock(mutex);
                state = State::Playing;
                speech_error("Could not pause eSpeak NG playback");
            }
        }
        if (callback) {
            callback({SpeechEventKind::Paused, std::nullopt, {}});
        }
    }

    void resume() {
        std::size_t resumeOffset = 0;
        std::size_t textLength = 0;
        SpeechEventHandler callback;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state != State::Paused) {
                return;
            }
            resumeOffset = lastWordEnd;
            textLength = text.size();
            state = State::Playing;
            callback = handler;
        }
        if (resumeOffset >= textLength) {
            finish(SpeechEventKind::Completed);
            return;
        }
        try {
            synthesize(resumeOffset);
        } catch (...) {
            finish(SpeechEventKind::Failed);
            throw;
        }
        if (callback) {
            callback({SpeechEventKind::Resumed, std::nullopt, {}});
        }
    }

    void stop() {
        bool active = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            active = state == State::Playing || state == State::Paused;
            if (active) {
                state = State::Stopping;
            }
        }
        if (!active) {
            return;
        }
        {
            std::lock_guard<std::mutex> apiLock(espeakApiMutex);
            if (espeak_Cancel() != EE_OK) {
                finish(SpeechEventKind::Failed);
                speech_error("Could not stop eSpeak NG playback");
            }
        }
        finish(SpeechEventKind::Stopped);
    }

    void set_rate(float nextRate) {
        if (!std::isfinite(nextRate) || nextRate < 0.5F || nextRate > 2.0F) {
            speech_error("Speech rate must be within [0.5, 2.0]");
        }
        bool active = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            rate = nextRate;
            active = state == State::Playing || state == State::Paused;
        }
        if (active) {
            std::lock_guard<std::mutex> apiLock(espeakApiMutex);
            initialize_espeak();
            if (espeak_SetParameter(
                    espeakRATE,
                    static_cast<int>(std::lround(175.0F * nextRate)), 0) !=
                EE_OK) {
                speech_error("Could not update eSpeak NG speech rate");
            }
        }
    }

    void finish(SpeechEventKind kind) {
        SpeechEventHandler callback;
        {
            std::lock_guard<std::mutex> lock(mutex);
            callback = std::move(handler);
            handler = {};
            state = State::Idle;
            activeMessageId = 0;
        }
        if (callback) {
            try {
                callback({kind, std::nullopt, {}});
            } catch (...) {
            }
        }
    }

    mutable std::mutex mutex;
    State state = State::Idle;
    SpeechEventHandler handler;
    std::u16string text;
    std::u16string chunkText;
    std::size_t documentOffset = 0;
    std::size_t chunkStart = 0;
    std::size_t lastWordEnd = 0;
    unsigned int activeMessageId = 0;
    std::uint64_t lastAudioPosition = 0;
    std::uint64_t timeOffset = 0;
    std::string voice = "en";
    float rate = 1.0F;
#else
    Impl() = default;
    ~Impl() = default;
#endif
};

#ifdef DYSLEXIA_HAS_ESPEAK_NG
namespace {

void initialize_espeak() {
    std::call_once(espeakInitialization, [] {
        espeakSampleRate = espeak_Initialize(
            AUDIO_OUTPUT_PLAYBACK, 0, nullptr, espeakINITIALIZE_DONT_EXIT);
        if (espeakSampleRate > 0) {
            espeak_SetSynthCallback(espeak_callback);
        }
    });
    if (espeakSampleRate <= 0) {
        speech_error("Could not initialize eSpeak NG audio playback");
    }
}

}  // namespace
#endif

EspeakNgSpeechEngine::EspeakNgSpeechEngine() : impl_(std::make_unique<Impl>()) {}

EspeakNgSpeechEngine::~EspeakNgSpeechEngine() = default;

std::vector<VoiceInfo> EspeakNgSpeechEngine::voices() const {
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    std::lock_guard<std::mutex> apiLock(espeakApiMutex);
    initialize_espeak();
    std::vector<VoiceInfo> result;
    for (const auto& language : {std::string("en"), std::string("ro")}) {
        char languageName[3] = {language[0], language[1], '\0'};
        espeak_VOICE specification{};
        specification.languages = languageName;
        if (espeak_SetVoiceByProperties(&specification) == EE_OK) {
            result.push_back({language, language == "ro" ? "Romanian"
                                                          : "English",
                              language});
        }
    }
    return result;
#else
    speech_error("eSpeak NG development library was not available at build time");
#endif
}

SpeechCapabilities EspeakNgSpeechEngine::capabilities() const {
    return {true, true, true};
}

void EspeakNgSpeechEngine::start(const SpeechRequest& request,
                                 SpeechEventHandler handler) {
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    impl_->start_speech(request, std::move(handler));
#else
    (void)request;
    (void)handler;
    speech_error("eSpeak NG development library was not available at build time");
#endif
}

void EspeakNgSpeechEngine::pause() {
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    impl_->pause();
#else
    speech_error("eSpeak NG development library was not available at build time");
#endif
}

void EspeakNgSpeechEngine::resume() {
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    impl_->resume();
#else
    speech_error("eSpeak NG development library was not available at build time");
#endif
}

void EspeakNgSpeechEngine::stop() {
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    impl_->stop();
#else
    speech_error("eSpeak NG development library was not available at build time");
#endif
}

void EspeakNgSpeechEngine::set_rate(float rate) {
#ifdef DYSLEXIA_HAS_ESPEAK_NG
    impl_->set_rate(rate);
#else
    (void)rate;
    speech_error("eSpeak NG development library was not available at build time");
#endif
}

class LinuxSpeechEngine::Impl final {
public:
    enum class Backend {
        Unknown,
        SpeechDispatcher,
        EspeakNg
    };

    Impl(std::unique_ptr<ISpeechEngine> dispatcher,
         std::unique_ptr<ISpeechEngine> fallback)
        : speechDispatcher(std::move(dispatcher)), espeak(std::move(fallback)) {
        if (!speechDispatcher || !espeak) {
            speech_error("Linux speech providers must not be null");
        }
    }

    ISpeechEngine& select_backend() const {
        if (backend == Backend::Unknown) {
            try {
                if (!speechDispatcher->voices().empty()) {
                    backend = Backend::SpeechDispatcher;
                } else {
                    backend = Backend::EspeakNg;
                }
            } catch (const ReaderError& error) {
                if (error.code() != ReaderErrorCode::SpeechUnavailable) {
                    throw;
                }
                backend = Backend::EspeakNg;
            }
        }
        return backend == Backend::SpeechDispatcher ? *speechDispatcher
                                                   : *espeak;
    }

    std::vector<VoiceInfo> voices() const {
        std::lock_guard<std::mutex> lock(mutex);
        auto& provider = select_backend();
        if (backend == Backend::EspeakNg) {
            return provider.voices();
        }
        try {
            auto result = provider.voices();
            if (result.empty()) {
                backend = Backend::EspeakNg;
                return espeak->voices();
            }
            return result;
        } catch (const ReaderError& error) {
            if (error.code() != ReaderErrorCode::SpeechUnavailable) {
                throw;
            }
            backend = Backend::EspeakNg;
            return espeak->voices();
        }
    }

    SpeechCapabilities capabilities() const {
        std::lock_guard<std::mutex> lock(mutex);
        return select_backend().capabilities();
    }

    void start(const SpeechRequest& request, SpeechEventHandler handler) {
        if (!std::isfinite(request.rate) || request.rate < 0.5F ||
            request.rate > 2.0F || request.voiceId.size() > 512 ||
            request.text.empty()) {
            speech_error("Speech request has an invalid rate, voice, or text");
        }
        if (request.selection &&
            (request.selection->length == 0 ||
             request.selection->start > request.text.size() ||
             request.selection->length >
                 request.text.size() - request.selection->start)) {
            speech_error("Speech selection is outside the document");
        }
        std::lock_guard<std::mutex> lock(mutex);
        auto& provider = select_backend();
        if (backend == Backend::SpeechDispatcher) {
            try {
                provider.start(request, handler);
                return;
            } catch (const ReaderError& error) {
                if (error.code() != ReaderErrorCode::SpeechUnavailable) {
                    throw;
                }
                backend = Backend::EspeakNg;
            }
        }
        SpeechRequest fallbackRequest = request;
        if (fallbackRequest.voiceId.find("ro") != std::string::npos ||
            fallbackRequest.voiceId.find("Roman") != std::string::npos ||
            fallbackRequest.voiceId.find("roman") != std::string::npos) {
            fallbackRequest.voiceId = "ro";
        } else {
            fallbackRequest.voiceId = "en";
        }
        espeak->start(fallbackRequest, std::move(handler));
    }

    void control(void (ISpeechEngine::*operation)()) {
        std::lock_guard<std::mutex> lock(mutex);
        (select_backend().*operation)();
    }

    void set_rate(float rate) {
        if (!std::isfinite(rate) || rate < 0.5F || rate > 2.0F) {
            speech_error("Speech rate must be within [0.5, 2.0]");
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (backend != Backend::Unknown) {
            select_backend().set_rate(rate);
        }
    }

    mutable std::mutex mutex;
    mutable Backend backend = Backend::Unknown;
    mutable std::unique_ptr<ISpeechEngine> speechDispatcher;
    mutable std::unique_ptr<ISpeechEngine> espeak;
};

LinuxSpeechEngine::LinuxSpeechEngine()
    : LinuxSpeechEngine(std::make_unique<SpeechDispatcherSpeechEngine>(),
                        std::make_unique<EspeakNgSpeechEngine>()) {}

LinuxSpeechEngine::LinuxSpeechEngine(
    std::unique_ptr<ISpeechEngine> speechDispatcher,
    std::unique_ptr<ISpeechEngine> fallback)
    : impl_(std::make_unique<Impl>(std::move(speechDispatcher),
                                   std::move(fallback))) {}

LinuxSpeechEngine::~LinuxSpeechEngine() = default;

std::vector<VoiceInfo> LinuxSpeechEngine::voices() const {
    return impl_->voices();
}

SpeechCapabilities LinuxSpeechEngine::capabilities() const {
    return impl_->capabilities();
}

void LinuxSpeechEngine::start(const SpeechRequest& request,
                              SpeechEventHandler handler) {
    impl_->start(request, std::move(handler));
}

void LinuxSpeechEngine::pause() {
    impl_->control(&ISpeechEngine::pause);
}

void LinuxSpeechEngine::resume() {
    impl_->control(&ISpeechEngine::resume);
}

void LinuxSpeechEngine::stop() {
    impl_->control(&ISpeechEngine::stop);
}

void LinuxSpeechEngine::set_rate(float rate) {
    impl_->set_rate(rate);
}

}  // namespace dyslexia_reader::linux_platform
