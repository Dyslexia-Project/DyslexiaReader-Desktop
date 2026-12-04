#include "dyslexia_reader/linux/speech_dispatcher_engine.hpp"

#include "dyslexia_reader/common/utf.hpp"
#include "dyslexia_reader/domain.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
#include <speech-dispatcher/libspeechd.h>
#endif

namespace dyslexia_reader::linux_platform {
namespace {

struct SpeechCallbackState {
    std::mutex mutex;
    SpeechEventHandler handler;
    std::atomic_size_t activeMessageId{0};
    bool stoppedByUser = false;
};

#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
std::mutex registryMutex;
std::unordered_map<int, std::weak_ptr<SpeechCallbackState>> registry;

std::shared_ptr<SpeechCallbackState> callback_state(std::size_t clientId) {
    std::lock_guard<std::mutex> lock(registryMutex);
    const auto found = registry.find(static_cast<int>(clientId));
    return found == registry.end() ? nullptr : found->second.lock();
}

void emit_event(const std::shared_ptr<SpeechCallbackState>& state,
                std::size_t messageId, SpeechEventKind kind,
                const char* message = nullptr) {
    if (state == nullptr) {
        return;
    }
    SpeechEventHandler handler;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        const auto active = state->activeMessageId.load();
        if (active != 0 && active != messageId) {
            return;
        }
        handler = state->handler;
        if (kind == SpeechEventKind::Completed ||
            kind == SpeechEventKind::Stopped ||
            kind == SpeechEventKind::Failed) {
            state->handler = {};
            state->activeMessageId.store(0);
        }
    }
    if (handler) {
        try {
            handler({kind, std::nullopt, message != nullptr ? message : ""});
        } catch (const std::exception& exception) {
            std::fprintf(stderr, "Speech event callback failed: %s\n",
                         exception.what());
        } catch (...) {
            std::fprintf(stderr, "Speech event callback failed\n");
        }
    }
}

void on_begin(std::size_t messageId, std::size_t clientId,
              SPDNotificationType) {
    emit_event(callback_state(clientId), messageId, SpeechEventKind::Started);
}

void on_end(std::size_t messageId, std::size_t clientId,
            SPDNotificationType) {
    const auto state = callback_state(clientId);
    if (state == nullptr) return;
    bool stopped = false;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        stopped = state->stoppedByUser;
        state->stoppedByUser = false;
    }
    emit_event(state, messageId,
               stopped ? SpeechEventKind::Stopped
                       : SpeechEventKind::Completed);
}

void on_cancel(std::size_t messageId, std::size_t clientId,
               SPDNotificationType) {
    emit_event(callback_state(clientId), messageId, SpeechEventKind::Stopped);
}

void on_pause(std::size_t messageId, std::size_t clientId,
              SPDNotificationType) {
    emit_event(callback_state(clientId), messageId, SpeechEventKind::Paused);
}

void on_resume(std::size_t messageId, std::size_t clientId,
               SPDNotificationType) {
    emit_event(callback_state(clientId), messageId, SpeechEventKind::Resumed);
}

int speech_rate(float rate) {
    return static_cast<int>(std::lround((rate - 1.0F) * 100.0F));
}
#endif

[[noreturn]] void speech_error(const std::string& message) {
    throw ReaderError(ReaderErrorCode::SpeechUnavailable, message);
}

}  // namespace

class SpeechDispatcherSpeechEngine::Impl final {
public:
    Impl() : callbackState(std::make_shared<SpeechCallbackState>()) {}

    ~Impl() {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
        std::lock_guard<std::mutex> lock(connectionMutex);
        if (connection != nullptr) {
            {
                std::lock_guard<std::mutex> registryLock(registryMutex);
                registry.erase(clientId);
            }
            spd_cancel(connection);
            spd_close(connection);
            connection = nullptr;
        }
#endif
    }

#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    SPDConnection* ensure_connection() const {
        std::lock_guard<std::mutex> lock(connectionMutex);
        if (connection != nullptr) {
            return connection;
        }
        char* error = nullptr;
        SPDConnection* opened = spd_open2(
            "DyslexiaReader", "DyslexiaReader", nullptr, SPD_MODE_THREADED,
            nullptr, 0, &error);
        if (opened == nullptr) {
            const std::string detail =
                error != nullptr ? error : "no Speech Dispatcher daemon";
            std::free(error);
            speech_error("Speech Dispatcher is unavailable: " + detail);
        }
        connection = opened;
        clientId = spd_get_client_id(connection);
        if (clientId < 0) {
            spd_close(connection);
            connection = nullptr;
            speech_error("Speech Dispatcher returned an invalid client id");
        }
        connection->callback_begin = on_begin;
        connection->callback_end = on_end;
        connection->callback_cancel = on_cancel;
        connection->callback_pause = on_pause;
        connection->callback_resume = on_resume;
        {
            std::lock_guard<std::mutex> registryLock(registryMutex);
            registry[clientId] = callbackState;
        }
        if (spd_set_notification_on(connection, SPD_ALL) < 0 ||
            spd_set_voice_rate(connection, speech_rate(rate)) < 0) {
            {
                std::lock_guard<std::mutex> registryLock(registryMutex);
                registry.erase(clientId);
            }
            spd_close(connection);
            connection = nullptr;
            speech_error("Could not configure Speech Dispatcher notifications");
        }
        return connection;
    }

    std::vector<VoiceInfo> list_voices() const {
        SPDConnection* active = ensure_connection();
        std::lock_guard<std::mutex> lock(connectionMutex);
        SPDVoice** available = spd_list_synthesis_voices(active);
        if (available == nullptr) {
            return {};
        }
        std::vector<VoiceInfo> result;
        for (std::size_t i = 0; available[i] != nullptr; ++i) {
            const auto* voice = available[i];
            if (voice->name == nullptr || voice->name[0] == '\0') {
                continue;
            }
            result.push_back({voice->name,
                              voice->variant != nullptr && voice->variant[0] != '\0'
                                  ? voice->variant
                                  : voice->name,
                              voice->language != nullptr ? voice->language : ""});
        }
        free_spd_voices(available);
        return result;
    }

    void start_speech(const SpeechRequest& request,
                      SpeechEventHandler handler) {
        if (!std::isfinite(request.rate) || request.rate < 0.5F ||
            request.rate > 2.0F || request.voiceId.size() > 512) {
            speech_error("Speech request has an invalid rate or voice id");
        }
        std::u16string_view text(request.text);
        if (request.selection) {
            const auto selection = *request.selection;
            if (selection.length == 0 || selection.start > text.size() ||
                selection.length > text.size() - selection.start) {
                speech_error("Speech selection is outside the document");
            }
            text = text.substr(selection.start, selection.length);
        }
        if (text.empty()) {
            speech_error("Speech text cannot be empty");
        }
        const std::string utf8 = common::utf16_to_utf8(text);
        SPDConnection* active = ensure_connection();
        std::lock_guard<std::mutex> lock(connectionMutex);
        const auto previousId = callbackState->activeMessageId.load();
        if (previousId != 0) {
            {
                std::lock_guard<std::mutex> stateLock(callbackState->mutex);
                callbackState->stoppedByUser = true;
            }
            if (spd_cancel(active) < 0) {
                speech_error("Could not cancel previous speech");
            }
            emit_event(callbackState, previousId, SpeechEventKind::Stopped);
        }
        if (!request.voiceId.empty() &&
            spd_set_synthesis_voice(active, request.voiceId.c_str()) < 0) {
            speech_error("Requested Speech Dispatcher voice is unavailable");
        }
        if (spd_set_voice_rate(active, speech_rate(request.rate)) < 0) {
            speech_error("Could not set Speech Dispatcher speech rate");
        }
        {
            std::lock_guard<std::mutex> stateLock(callbackState->mutex);
            callbackState->handler = std::move(handler);
            callbackState->stoppedByUser = false;
            callbackState->activeMessageId.store(0);
        }
        const int messageId = spd_say(active, SPD_TEXT, utf8.c_str());
        if (messageId <= 0) {
            std::lock_guard<std::mutex> stateLock(callbackState->mutex);
            callbackState->handler = {};
            speech_error("Speech Dispatcher rejected the text");
        }
        callbackState->activeMessageId.store(
            static_cast<std::size_t>(messageId));
        rate = request.rate;
    }

    void control(int (*operation)(SPDConnection*),
                 const char* failureMessage) const {
        SPDConnection* active = ensure_connection();
        std::lock_guard<std::mutex> lock(connectionMutex);
        if (operation(active) < 0) {
            speech_error(failureMessage);
        }
    }

    mutable std::mutex connectionMutex;
    mutable SPDConnection* connection = nullptr;
    mutable int clientId = -1;
    float rate = 1.0F;
#endif
    std::shared_ptr<SpeechCallbackState> callbackState;
};

SpeechDispatcherSpeechEngine::SpeechDispatcherSpeechEngine()
    : impl_(std::make_unique<Impl>()) {}

SpeechDispatcherSpeechEngine::~SpeechDispatcherSpeechEngine() = default;

std::vector<VoiceInfo> SpeechDispatcherSpeechEngine::voices() const {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    return impl_->list_voices();
#else
    speech_error("Speech Dispatcher development library was not available at build time");
#endif
}

SpeechCapabilities SpeechDispatcherSpeechEngine::capabilities() const {
    return {true, false, false};
}

void SpeechDispatcherSpeechEngine::start(const SpeechRequest& request,
                                         SpeechEventHandler handler) {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    impl_->start_speech(request, std::move(handler));
#else
    (void)request;
    (void)handler;
    speech_error("Speech Dispatcher development library was not available at build time");
#endif
}

void SpeechDispatcherSpeechEngine::pause() {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    impl_->control(spd_pause, "Could not pause Speech Dispatcher playback");
#else
    speech_error("Speech Dispatcher development library was not available at build time");
#endif
}

void SpeechDispatcherSpeechEngine::resume() {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    impl_->control(spd_resume, "Could not resume Speech Dispatcher playback");
#else
    speech_error("Speech Dispatcher development library was not available at build time");
#endif
}

void SpeechDispatcherSpeechEngine::stop() {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    SPDConnection* active = impl_->ensure_connection();
    std::lock_guard<std::mutex> lock(impl_->connectionMutex);
    const auto messageId = impl_->callbackState->activeMessageId.load();
    if (messageId == 0) {
        return;
    }
    {
        std::lock_guard<std::mutex> stateLock(impl_->callbackState->mutex);
        impl_->callbackState->stoppedByUser = true;
    }
    if (spd_cancel(active) < 0) {
        speech_error("Could not stop Speech Dispatcher playback");
    }
    emit_event(impl_->callbackState, messageId, SpeechEventKind::Stopped);
#else
    speech_error("Speech Dispatcher development library was not available at build time");
#endif
}

void SpeechDispatcherSpeechEngine::set_rate(float rate) {
#ifdef DYSLEXIA_HAS_SPEECH_DISPATCHER
    if (!std::isfinite(rate) || rate < 0.5F || rate > 2.0F) {
        speech_error("Speech rate must be within [0.5, 2.0]");
    }
    SPDConnection* active = impl_->ensure_connection();
    std::lock_guard<std::mutex> lock(impl_->connectionMutex);
    if (spd_set_voice_rate(active, speech_rate(rate)) < 0) {
        speech_error("Could not set Speech Dispatcher speech rate");
    }
    impl_->rate = rate;
#else
    (void)rate;
    speech_error("Speech Dispatcher development library was not available at build time");
#endif
}

}  // namespace dyslexia_reader::linux_platform
