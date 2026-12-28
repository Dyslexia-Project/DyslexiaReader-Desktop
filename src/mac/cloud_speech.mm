#import <AVFoundation/AVFoundation.h>
#include "dyslexia_reader/mac/cloud_speech.hpp"
#include "dyslexia_reader/common/cloud_clients.hpp"
#include "dyslexia_reader/common/credential_store.hpp"
#include "dyslexia_reader/common/pkce_auth.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <stdexcept>

namespace dyslexia_reader::mac {
namespace {
float checked_rate(float rate) {
    if (!std::isfinite(rate) || rate < 0.5f || rate > 2.0f)
        throw std::invalid_argument("Speech rate must be between 0.5 and 2.0");
    return rate;
}
std::string env(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}
}
struct MacCloudSpeech::Impl {
    std::future<CloudSpeechResult> pending;
    AVAudioPlayer* __strong player = nil;
    CloudSpeechResult result;
    std::string state = "idle", error;
    std::optional<dyslexia_reader::TextRange> word, sentence;
    std::size_t nextMark = 0;
    float rate = 1.0f;
    bool discarded = false;
    bool quotaFallback = false;
    void clear_audio() {
        [player stop]; player = nil;
        result = {}; nextMark = 0; word.reset(); sentence.reset();
    }
};
MacCloudSpeech::MacCloudSpeech() : impl_(std::make_unique<Impl>()) {}
MacCloudSpeech::~MacCloudSpeech() { stop(); } // future joins bounded HTTP on destruction
void MacCloudSpeech::start(const SpeechRequest& request) {
    poll();
    auto& p = *impl_;
    if (p.pending.valid()) throw std::runtime_error("Previous cloud request is still finishing. Try again shortly.");
    stop();
    p.rate = checked_rate(request.rate);
    if (request.text.empty() || request.text.size() > 2500)
        throw std::invalid_argument("Cloud speech supports 1–2500 UTF-16 units per request. Use a shorter passage or local speech.");
    auto base = env("DYSLEXIA_PLATFORM_API_BASE_URL");
    if (base.empty()) base = env("DYSLEXIA_PLATFORM_URL");
    if (base.empty()) base = "http://localhost:8080";
    auto token = env("DYSLEXIA_PLATFORM_API_TOKEN");
    common::SecureCredentialStore credStore;
    if (token.empty()) {
        if (auto saved = credStore.load()) {
            common::CurlHttpTransport refreshTransport;
            common::PkceAuthClient authClient(
                refreshTransport, saved->baseUrl.empty() ? base : saved->baseUrl);
            if (auto fresh = authClient.refresh_if_needed(*saved)) {
                if (fresh->accessToken != saved->accessToken) {
                    (void)credStore.save(*fresh);
                }
                token = fresh->accessToken;
            } else {
                credStore.clear();
            }
        }
    }
    // Synthesize at normal rate, then adjust playback rate on the native
    // audio clock. Speech marks stay aligned when the user changes speed.
    CloudSpeechRequest input{request.text, request.selection, request.voiceId, 1.0f, ""};
    p.discarded = false;
    p.quotaFallback = false;
    p.error.clear();
    p.pending = std::async(std::launch::async,
        [base = std::move(base), token = std::move(token), input = std::move(input)] {
            common::CurlHttpTransport transport;
            common::BearerTokenProvider auth;
            if (!token.empty()) auth = [token] { return token; };
            common::CloudSpeechClient client(transport, base, std::move(auth),
                                              common::SpeechWireFormat::PlatformV1);
            return client.synthesize(input);
        });
    p.state = "loading";
}
void MacCloudSpeech::poll() {
    auto& p = *impl_;
    if (p.pending.valid() && p.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            auto result = p.pending.get();
            if (!p.discarded) {
                if (result.chunks.size() != 1 || result.chunks.front().bytes.empty())
                    throw std::runtime_error("Expected a single playable Platform audio stream");
                const auto& bytes = result.chunks.front().bytes;
                NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
                NSError* error = nil;
                p.player = [[AVAudioPlayer alloc] initWithData:data error:&error];
                if (!p.player) throw std::runtime_error("macOS could not decode the cloud audio");
                p.player.enableRate = YES;
                p.player.rate = p.rate;
                p.result = std::move(result);
                std::stable_sort(p.result.marks.begin(), p.result.marks.end(),
                    [](const auto& a, const auto& b) { return a.timeMilliseconds < b.timeMilliseconds; });
                if (![p.player prepareToPlay] || ![p.player play])
                    throw std::runtime_error("macOS could not play the cloud audio");
                p.state = "playing";
            }
        } catch (const ReaderError& e) {
            if (!p.discarded) {
                p.clear_audio();
                p.state = "failed";
                p.error = e.what();
                p.quotaFallback =
                    (e.code() == ReaderErrorCode::QuotaExceededFallback ||
                     e.code() == ReaderErrorCode::NetworkFailed);
            }
        } catch (const std::exception& e) {
            if (!p.discarded) {
                p.clear_audio();
                p.state = "failed";
                p.error = e.what();
                p.quotaFallback = true;
            }
        }
    }
    if (p.state != "playing" || !p.player) return;
    if (!p.player.isPlaying) {
        p.clear_audio(); p.state = "completed"; return;
    }
    const auto now = p.player.currentTime * 1000.0;
    while (p.nextMark < p.result.marks.size() &&
           p.result.marks[p.nextMark].timeMilliseconds <= now) {
        const auto& mark = p.result.marks[p.nextMark++];
        if (mark.kind == SpeechMarkKind::Word && p.result.wordTimingReliable) p.word = mark.text;
        if (mark.kind == SpeechMarkKind::Sentence && p.result.sentenceTimingReliable) p.sentence = mark.text;
    }
}
void MacCloudSpeech::pause() { auto& p=*impl_; if (p.state=="playing") { [p.player pause]; p.state="paused"; } }
void MacCloudSpeech::resume() { auto& p=*impl_; if (p.state=="paused") { if ([p.player play]) p.state="playing"; else { p.clear_audio(); p.state="failed"; p.error="Could not resume cloud audio"; } } }
void MacCloudSpeech::stop() { auto& p=*impl_; p.discarded=true; p.clear_audio(); p.state="stopped"; p.error.clear(); }
void MacCloudSpeech::set_rate(float rate) { auto& p=*impl_; p.rate=checked_rate(rate); if(p.player) p.player.rate=p.rate; }
std::string MacCloudSpeech::state() const { return impl_->state; }
std::string MacCloudSpeech::error() const { return impl_->error; }
std::optional<dyslexia_reader::TextRange> MacCloudSpeech::sentence() const { return impl_->sentence; }
std::optional<dyslexia_reader::TextRange> MacCloudSpeech::word() const { return impl_->word; }
bool MacCloudSpeech::word_timing() const { return impl_->result.wordTimingReliable; }
bool MacCloudSpeech::sentence_timing() const { return impl_->result.sentenceTimingReliable; }
bool MacCloudSpeech::quota_fallback_triggered() const { return impl_->quotaFallback; }
} // namespace dyslexia_reader::mac
