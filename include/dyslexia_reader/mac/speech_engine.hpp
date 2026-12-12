#pragma once

#include "dyslexia_reader/interfaces.hpp"
#include <memory>

namespace dyslexia_reader::mac {

// Native AVSpeechSynthesizer adapter. Construct, call and destroy on the UI
// thread. Delegate events are also delivered on that thread.
class MacSpeechEngine final : public ISpeechEngine {
public:
    MacSpeechEngine();
    ~MacSpeechEngine() override;
    std::vector<VoiceInfo> voices() const override;
    SpeechCapabilities capabilities() const override;
    void start(const SpeechRequest& request, SpeechEventHandler handler) override;
    void pause() override;
    void resume() override;
    void stop() override;
    void set_rate(float rate) override;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dyslexia_reader::mac
