#pragma once
#include "dyslexia_reader/domain.hpp"
#include <memory>
#include <string>

namespace dyslexia_reader::mac {
// UI-thread player. HTTP runs asynchronously; poll consumes results and
// reports actual audio-clock positions. Stop invalidates pending playback.
class MacCloudSpeech final {
public:
    MacCloudSpeech();
    ~MacCloudSpeech();
    void start(const SpeechRequest& request);
    void poll();
    void pause();
    void resume();
    void stop();
    void set_rate(float rate);
    std::string state() const;
    std::string error() const;
    std::optional<TextRange> sentence() const;
    std::optional<TextRange> word() const;
    bool word_timing() const;
    bool sentence_timing() const;
    bool quota_fallback_triggered() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace dyslexia_reader::mac
