#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>

#include "dyslexia_reader/mac/speech_engine.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

using namespace dyslexia_reader;

namespace {
std::string utf8(NSString* text) {
    const char* bytes = [text UTF8String];
    return bytes ? bytes : "";
}
NSString* native_string(const std::u16string& text) {
    static_assert(sizeof(char16_t) == sizeof(unichar));
    return [[NSString alloc] initWithCharacters:
        reinterpret_cast<const unichar*>(text.data()) length:text.size()];
}
float checked_rate(float rate) {
    if (!std::isfinite(rate) || rate < 0.5f || rate > 2.0f)
        throw std::invalid_argument("Speech rate must be between 0.5 and 2.0");
    return rate;
}
} // namespace

@interface DRMacSpeechDelegate : NSObject <AVSpeechSynthesizerDelegate> {
@public
    AVSpeechSynthesizer* synth;
    AVSpeechUtterance* active;
    AVSpeechSynthesisVoice* voice;
    NSString* text;
    SpeechEventHandler handler;
    std::vector<dyslexia_reader::TextRange> sentences;
    NSUInteger selectionOffset;
    NSUInteger cursor;
    NSUInteger utteranceOffset;
    float rate;
    float activeRate;
    bool paused;
}
- (void)emit:(SpeechEventKind)kind;
- (void)invalidateUtterance;
- (void)beginAt:(NSUInteger)offset;
- (void)deliver:(SpeechEventKind)kind utterance:(AVSpeechUtterance*)utterance;
@end

@implementation DRMacSpeechDelegate
- (instancetype)init {
    self = [super init];
    if (self) {
        synth = [[AVSpeechSynthesizer alloc] init];
        synth.delegate = self;
        rate = 1.0f;
    }
    return self;
}
- (void)emit:(SpeechEventKind)kind {
    if (handler) handler(SpeechEvent{kind, std::nullopt, {}});
}
- (void)invalidateUtterance {
    // Invalidate before canceling, so delayed callbacks from an old utterance
    // cannot alter the status or highlight of its replacement.
    active = nil;
    [synth stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
    paused = false;
}
- (void)beginAt:(NSUInteger)offset {
    if (offset >= text.length) {
        [self emit:SpeechEventKind::Completed];
        return;
    }
    utteranceOffset = cursor = offset;
    activeRate = rate;
    paused = false;
    active = [[AVSpeechUtterance alloc] initWithString:[text substringFromIndex:offset]];
    active.voice = voice;
    active.rate = std::clamp(AVSpeechUtteranceDefaultSpeechRate * rate,
                            AVSpeechUtteranceMinimumSpeechRate,
                            AVSpeechUtteranceMaximumSpeechRate);
    [synth speakUtterance:active];
}
- (void)deliver:(SpeechEventKind)kind utterance:(AVSpeechUtterance*)utterance {
    __weak DRMacSpeechDelegate* weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        DRMacSpeechDelegate* owner = weakSelf;
        if (!owner || owner->active != utterance) return;
        if (kind == SpeechEventKind::Completed || kind == SpeechEventKind::Stopped) {
            owner->active = nil;
            owner->paused = false;
        }
        // A start/resume callback queued before a pause must not undo the pause.
        if ((kind == SpeechEventKind::Started || kind == SpeechEventKind::Resumed)
            && owner->paused) return;
        if (kind == SpeechEventKind::Paused && !owner->paused) return;
        [owner emit:kind];
    });
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)sender didStartSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)sender; [self deliver:SpeechEventKind::Started utterance:utterance];
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)sender didPauseSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)sender; [self deliver:SpeechEventKind::Paused utterance:utterance];
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)sender didContinueSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)sender; [self deliver:SpeechEventKind::Resumed utterance:utterance];
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)sender didFinishSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)sender; [self deliver:SpeechEventKind::Completed utterance:utterance];
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)sender didCancelSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)sender; [self deliver:SpeechEventKind::Stopped utterance:utterance];
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)sender willSpeakRangeOfSpeechString:(NSRange)range utterance:(AVSpeechUtterance*)utterance {
    (void)sender;
    __weak DRMacSpeechDelegate* weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        DRMacSpeechDelegate* owner = weakSelf;
        if (!owner || owner->active != utterance || !owner->handler ||
            range.location == NSNotFound || !range.length) return;
        const NSUInteger start = owner->utteranceOffset + range.location;
        if (start >= owner->text.length || range.length > owner->text.length - start) return;
        owner->cursor = start;
        const auto absolute = static_cast<TextOffset>(owner->selectionOffset + start);
        for (const auto& sentence : owner->sentences) {
            if (absolute >= sentence.start && absolute - sentence.start < sentence.length) {
                owner->handler(SpeechEvent{SpeechEventKind::MarkReached,
                    SpeechMark{SpeechMarkKind::Sentence, sentence, 0}, {}});
                break;
            }
        }
        owner->handler(SpeechEvent{SpeechEventKind::MarkReached,
            SpeechMark{SpeechMarkKind::Word,
                {absolute, static_cast<TextOffset>(range.length)}, 0}, {}});
    });
}
@end

namespace dyslexia_reader::mac {
struct MacSpeechEngine::Impl {
    DRMacSpeechDelegate* native = [[DRMacSpeechDelegate alloc] init];
};
MacSpeechEngine::MacSpeechEngine() : impl_(std::make_unique<Impl>()) {}
MacSpeechEngine::~MacSpeechEngine() {
    auto* n = impl_->native;
    n->handler = {};
    n->synth.delegate = nil;
    [n invalidateUtterance];
}
std::vector<VoiceInfo> MacSpeechEngine::voices() const {
    std::vector<VoiceInfo> result;
    for (AVSpeechSynthesisVoice* item in [AVSpeechSynthesisVoice speechVoices]) {
        result.push_back({utf8(item.identifier), utf8(item.name), utf8(item.language)});
    }
    // English/Romanian are the app's primary languages. Keep all other voices.
    const auto priority = [](const VoiceInfo& v) {
        if (v.locale.rfind("en", 0) == 0) return 0;
        if (v.locale.rfind("ro", 0) == 0) return 1;
        return 2;
    };
    std::stable_sort(result.begin(), result.end(), [&](const VoiceInfo& a, const VoiceInfo& b) {
        return priority(a) < priority(b);
    });
    return result;
}
SpeechCapabilities MacSpeechEngine::capabilities() const { return {true, true, true}; }
void MacSpeechEngine::start(const SpeechRequest& request, SpeechEventHandler callback) {
    auto* n = impl_->native;
    const float rate = checked_rate(request.rate);
    const auto size = request.text.size();
    if (size > std::numeric_limits<TextOffset>::max()) throw std::invalid_argument("Speech text too long");
    const auto selection = request.selection.value_or(
    dyslexia_reader::TextRange{0, static_cast<TextOffset>(size)});
    if (selection.start > size || selection.length > size - selection.start || !selection.length)
        throw std::invalid_argument("Empty or invalid speech selection");
    NSString* identifier = [[NSString alloc] initWithBytes:request.voiceId.data()
        length:request.voiceId.size() encoding:NSUTF8StringEncoding];
    AVSpeechSynthesisVoice* selected = request.voiceId.empty()
        ? [AVSpeechSynthesisVoice voiceWithLanguage:nil]
        : [AVSpeechSynthesisVoice voiceWithIdentifier:identifier];
    if (!selected) throw ReaderError(ReaderErrorCode::SpeechUnavailable, "Selected macOS voice is unavailable");
    NSString* passage = native_string(request.text.substr(selection.start, selection.length));
    if (!passage || !passage.length) throw std::invalid_argument("Empty speech text");
    [n invalidateUtterance];
    n->handler = std::move(callback);
    n->text = passage;
    n->voice = selected;
    n->rate = rate;
    n->selectionOffset = selection.start;
    n->sentences.clear();
    auto* ranges = &n->sentences;
    const TextOffset base = selection.start;
    [passage enumerateSubstringsInRange:NSMakeRange(0, passage.length)
        options:NSStringEnumerationBySentences | NSStringEnumerationSubstringNotRequired
        usingBlock:^(NSString* substring, NSRange range, NSRange enclosing, BOOL* stop) {
            (void)substring; (void)enclosing; (void)stop;
            ranges->push_back({static_cast<TextOffset>(base + range.location), static_cast<TextOffset>(range.length)});
        }];
    [n beginAt:0];
}
void MacSpeechEngine::pause() {
    auto* n = impl_->native;
    if (n->active && !n->paused && [n->synth pauseSpeakingAtBoundary:AVSpeechBoundaryImmediate]) {
        n->paused = true;
        [n emit:SpeechEventKind::Paused];
    }
}
void MacSpeechEngine::resume() {
    auto* n = impl_->native;
    if (!n->active || !n->paused) return;
    if (n->rate != n->activeRate) {
        const auto offset = n->cursor;
        [n invalidateUtterance];
        [n beginAt:offset];
        [n emit:SpeechEventKind::Resumed];
    } else if ([n->synth continueSpeaking]) {
        n->paused = false;
        [n emit:SpeechEventKind::Resumed];
    }
}
void MacSpeechEngine::stop() {
    auto* n = impl_->native;
    [n invalidateUtterance];
    [n emit:SpeechEventKind::Stopped];
    n->handler = {};
    n->text = nil;
    n->sentences.clear();
}
void MacSpeechEngine::set_rate(float rate) {
    auto* n = impl_->native;
    n->rate = checked_rate(rate);
    // AVSpeechUtterance rate is fixed once queued. Restart from the last real
    // word boundary, not the beginning. A paused passage stays paused.
    if (n->active && !n->paused && n->rate != n->activeRate) {
        const auto offset = n->cursor;
        [n invalidateUtterance];
        [n beginAt:offset];
    }
}
} // namespace dyslexia_reader::mac
