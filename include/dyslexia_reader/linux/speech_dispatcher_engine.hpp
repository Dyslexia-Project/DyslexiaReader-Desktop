#pragma once

#include "dyslexia_reader/interfaces.hpp"

#include <memory>

namespace dyslexia_reader::linux_platform {

class SpeechDispatcherSpeechEngine final : public ISpeechEngine {
public:
    SpeechDispatcherSpeechEngine();
    ~SpeechDispatcherSpeechEngine() override;
    SpeechDispatcherSpeechEngine(const SpeechDispatcherSpeechEngine&) = delete;
    SpeechDispatcherSpeechEngine& operator=(
        const SpeechDispatcherSpeechEngine&) = delete;

    std::vector<VoiceInfo> voices() const override;
    SpeechCapabilities capabilities() const override;
    void start(const SpeechRequest& request, SpeechEventHandler handler) override;
    void pause() override;
    void resume() override;
    void stop() override;
    void set_rate(float rate) override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dyslexia_reader::linux_platform
