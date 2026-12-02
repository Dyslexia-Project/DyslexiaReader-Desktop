#include "dyslexia_reader/windows/speech_synthesizer.hpp"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Core.h>
#include <winrt/Windows.Media.Playback.h>
#include <winrt/Windows.Media.SpeechSynthesis.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/base.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace dyslexia_reader::windows {
namespace {

class ApartmentScope final {
public:
    ApartmentScope() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized_ = true;
        } catch (const winrt::hresult_error& error) {
            if (error.code() != RPC_E_CHANGED_MODE) {
                throw;
            }
        }
    }

    ~ApartmentScope() {
        if (initialized_) {
            winrt::uninit_apartment();
        }
    }

    ApartmentScope(const ApartmentScope&) = delete;
    ApartmentScope& operator=(const ApartmentScope&) = delete;

private:
    bool initialized_ = false;
};

std::string hresult_message(const winrt::hresult_error& error) {
    return "Windows speech operation failed (HRESULT " +
           std::to_string(static_cast<unsigned long>(error.code())) + "): " +
           winrt::to_string(error.message());
}

void validate_rate(float rate) {
    if (!std::isfinite(rate) || rate < 0.5F || rate > 2.0F) {
        throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                          "Speech rate must be between 0.5x and 2.0x");
    }
}

struct SsmlOffsetSpan {
    TextOffset ssmlStart = 0;
    TextOffset ssmlEnd = 0;
    TextOffset origStart = 0;
    TextOffset origEnd = 0;
};

struct BuiltSsml {
    std::wstring xml;
    std::vector<SsmlOffsetSpan> spans;
};

bool is_romanian_diacritic(char16_t ch) {
    switch (ch) {
    case u'\u0102':
    case u'\u0103':  // Ă, ă
    case u'\u00C2':
    case u'\u00E2':  // Â, â
    case u'\u00CE':
    case u'\u00EE':  // Î, î
    case u'\u0218':
    case u'\u0219':  // Ș, ș
    case u'\u021A':
    case u'\u021B':  // Ț, ț
    case u'\u015E':
    case u'\u015F':  // Ş, ş
    case u'\u0162':
    case u'\u0163':  // Ţ, ţ
        return true;
    default:
        return false;
    }
}

bool is_locale_prefix(const winrt::hstring& locale, const wchar_t* prefix) {
    std::wstring s(locale.c_str());
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    return s.rfind(prefix, 0) == 0;
}

bool detect_sentence_is_romanian(std::u16string_view sentence, bool defaultRo) {
    int roScore = 0;
    int enScore = 0;

    std::string word;
    const auto scoreWord = [&](const std::string& w) {
        if (w.empty()) return;
        static const std::set<std::string> kRoWords = {
            "si", "este", "sunt", "pentru", "care", "din", "sau", "dar",
            "pe", "cu", "un", "nu", "mai", "despre", "citire", "limba",
            "romana", "ajuta", "la", "de", "se", "sa", "ca", "voce",
            "fereastra", "ecran", "textul", "cand", "doar", "intre", "cu",
            "prin", "fara", "daca", "bun", "venit", "rapid", "modul"};
        static const std::set<std::string> kEnWords = {
            "the", "and", "with", "for", "that", "this", "are", "is",
            "from", "your", "reading", "screen", "voice", "language",
            "help", "mode", "focus", "window", "to", "of", "you", "can",
            "click", "press", "when", "try", "now", "welcome", "switch",
            "text", "page", "any", "between", "automatically", "symbols"};
        if (kRoWords.count(w) > 0) roScore += 2;
        if (kEnWords.count(w) > 0) enScore += 2;
    };

    for (char16_t ch : sentence) {
        if (is_romanian_diacritic(ch)) {
            roScore += 5;
            if (!word.empty()) {
                scoreWord(word);
                word.clear();
            }
            continue;
        }
        if ((ch >= u'A' && ch <= u'Z') || (ch >= u'a' && ch <= u'z')) {
            char c = static_cast<char>(ch);
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            word.push_back(c);
        } else {
            scoreWord(word);
            word.clear();
        }
    }
    scoreWord(word);

    if (roScore == enScore) {
        return defaultRo;
    }
    return roScore > enScore;
}

std::wstring escape_xml_attr(const winrt::hstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t ch : raw) {
        switch (ch) {
        case L'&': out += L"&amp;"; break;
        case L'"': out += L"&quot;"; break;
        case L'<': out += L"&lt;"; break;
        case L'>': out += L"&gt;"; break;
        default: out.push_back(ch); break;
        }
    }
    return out;
}

void append_mapped_segment_to_ssml(BuiltSsml& out, std::u16string_view fullText,
                                   std::size_t segStart, std::size_t segEnd,
                                   bool isRo) {
    const auto pushSpan = [&](TextOffset sStart, TextOffset sEnd,
                              TextOffset oStart, TextOffset oEnd) {
        if (!out.spans.empty()) {
            auto& prev = out.spans.back();
            const bool prevOneToOne =
                (prev.ssmlEnd - prev.ssmlStart) == (prev.origEnd - prev.origStart);
            const bool curOneToOne = (sEnd - sStart) == (oEnd - oStart);
            if (prevOneToOne && curOneToOne && prev.ssmlEnd == sStart &&
                prev.origEnd == oStart) {
                prev.ssmlEnd = sEnd;
                prev.origEnd = oEnd;
                return;
            }
        }
        out.spans.push_back({sStart, sEnd, oStart, oEnd});
    };

    for (std::size_t i = segStart; i < segEnd; ++i) {
        const char16_t ch = fullText[i];
        const TextOffset ssmlPos = static_cast<TextOffset>(out.xml.size());
        const TextOffset origPos = static_cast<TextOffset>(i);

        const wchar_t* subXml = nullptr;
        switch (ch) {
        case u'&':
            subXml = isRo ? L"<sub alias=\"\u0219i\">&amp;</sub>"
                          : L"<sub alias=\"and\">&amp;</sub>";
            break;
        case u'%':
            subXml = isRo ? L"<sub alias=\"la sut\u0103\">%</sub>"
                          : L"<sub alias=\"percent\">%</sub>";
            break;
        case u'@':
            subXml = isRo ? L"<sub alias=\"arond\">@</sub>"
                          : L"<sub alias=\"at\">@</sub>";
            break;
        case u'\u20AC':  // €
            subXml = L"<sub alias=\"euro\">\u20AC</sub>";
            break;
        case u'+':
            subXml = L"<sub alias=\"plus\">+</sub>";
            break;
        case u'=':
            subXml = isRo ? L"<sub alias=\"egal\">=</sub>"
                          : L"<sub alias=\"equals\">=</sub>";
            break;
        case u'<':
            subXml = L"&lt;";
            break;
        case u'>':
            subXml = L"&gt;";
            break;
        case u'"':
            subXml = L"&quot;";
            break;
        case u'\'':
            subXml = L"&apos;";
            break;
        default:
            break;
        }

        if (subXml != nullptr) {
            out.xml += subXml;
            pushSpan(ssmlPos, static_cast<TextOffset>(out.xml.size()),
                     origPos, origPos + 1);
        } else {
            out.xml.push_back(static_cast<wchar_t>(ch));
            pushSpan(ssmlPos, static_cast<TextOffset>(out.xml.size()),
                     origPos, origPos + 1);
        }
    }
}

BuiltSsml build_symbol_and_bilingual_ssml(
    std::u16string_view text,
    const winrt::Windows::Media::SpeechSynthesis::VoiceInformation& primaryVoice,
    const winrt::Windows::Media::SpeechSynthesis::VoiceInformation& enVoice,
    const winrt::Windows::Media::SpeechSynthesis::VoiceInformation& roVoice,
    bool bilingualAuto) {
    BuiltSsml out;
    out.xml.reserve(text.size() * 2 + 256);

    const bool primaryIsRo =
        primaryVoice && is_locale_prefix(primaryVoice.Language(), L"ro");
    const std::wstring rootLang =
        primaryVoice ? escape_xml_attr(primaryVoice.Language()) : L"en-US";
    out.xml += L"<speak version=\"1.0\" "
               L"xmlns=\"http://www.w3.org/2001/10/synthesis\" xml:lang=\"";
    out.xml += rootLang;
    out.xml += L"\">";

    if (!bilingualAuto) {
        append_mapped_segment_to_ssml(out, text, 0, text.size(), primaryIsRo);
        out.xml += L"</speak>";
        return out;
    }

    // Split by sentence/newline boundaries so mixed EN + RO passages switch
    // seamlessly between the installed English and Romanian voices.
    std::size_t segStart = 0;
    bool prevIsRo = primaryIsRo;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char16_t ch = text[i];
        const bool isBreak =
            ch == u'\n' ||
            ((ch == u'.' || ch == u'!' || ch == u'?') &&
             (i + 1 == text.size() || text[i + 1] == u' ' ||
              text[i + 1] == u'\n' || text[i + 1] == u'\r'));
        if (!isBreak && i + 1 < text.size()) {
            continue;
        }
        const std::size_t segEnd = i + 1;
        const std::u16string_view slice =
            text.substr(segStart, segEnd - segStart);
        const bool segIsRo = detect_sentence_is_romanian(slice, prevIsRo);
        prevIsRo = segIsRo;

        const auto& voiceToUse =
            segIsRo ? (roVoice ? roVoice : primaryVoice)
                    : (enVoice ? enVoice : primaryVoice);
        if (voiceToUse) {
            out.xml += L"<voice name=\"";
            out.xml += escape_xml_attr(voiceToUse.DisplayName());
            out.xml += L"\">";
            append_mapped_segment_to_ssml(out, text, segStart, segEnd, segIsRo);
            out.xml += L"</voice>";
        } else {
            append_mapped_segment_to_ssml(out, text, segStart, segEnd, segIsRo);
        }
        segStart = segEnd;
    }

    out.xml += L"</speak>";
    return out;
}

std::optional<TextRange> map_ssml_range_to_original(
    const std::vector<SsmlOffsetSpan>& spans, TextOffset ssmlStart,
    TextOffset ssmlEnd, TextOffset origLength) {
    if (spans.empty()) {
        if (ssmlEnd <= origLength && ssmlEnd >= ssmlStart) {
            return TextRange{ssmlStart, ssmlEnd - ssmlStart};
        }
        return std::nullopt;
    }

    const auto mapPos = [&spans](TextOffset pos, bool isEnd) -> std::optional<TextOffset> {
        auto it = std::upper_bound(
            spans.begin(), spans.end(), pos,
            [](TextOffset value, const SsmlOffsetSpan& s) {
                return value < s.ssmlEnd;
            });
        if (it == spans.end()) {
            return spans.back().origEnd;
        }
        if (pos < it->ssmlStart) {
            return isEnd ? it->origStart : it->origStart;
        }
        const TextOffset sLen = it->ssmlEnd - it->ssmlStart;
        const TextOffset oLen = it->origEnd - it->origStart;
        if (sLen == oLen) {
            return it->origStart + (pos - it->ssmlStart);
        }
        return isEnd ? it->origEnd : it->origStart;
    };

    const auto oStart = mapPos(ssmlStart, false);
    const auto oEnd = mapPos(ssmlEnd, true);
    if (!oStart.has_value() || !oEnd.has_value() || *oStart > origLength) {
        return std::nullopt;
    }
    const TextOffset clampedEnd = std::min(origLength, std::max(*oStart, *oEnd));
    if (clampedEnd <= *oStart) {
        return TextRange{*oStart, std::min<TextOffset>(1, origLength - *oStart)};
    }
    return TextRange{*oStart, clampedEnd - *oStart};
}

}  // namespace

class WindowsSpeechEngine::Impl final
    : public std::enable_shared_from_this<WindowsSpeechEngine::Impl> {
public:
    void shutdown() {
        stop();
        std::lock_guard<std::mutex> workerLock(workerMutex_);
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void start(const SpeechRequest& request, SpeechEventHandler handler) {
        if (request.text.empty()) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              "Cannot synthesize empty text");
        }
        if (request.text.size() >
            std::numeric_limits<TextOffset>::max()) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              "Speech text exceeds the supported document size");
        }
        validate_rate(request.rate);

        std::u16string text = request.text;
        TextOffset baseOffset = 0;
        if (request.selection) {
            const auto selection = *request.selection;
            const auto textLength = request.text.size();
            if (selection.length == 0 || selection.start > textLength ||
                selection.length > textLength - selection.start) {
                throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                                  "Speech selection is outside the document");
            }
            baseOffset = selection.start;
            text = request.text.substr(selection.start, selection.length);
        }
        if (text.empty()) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              "Cannot synthesize an empty text selection");
        }

        std::lock_guard<std::mutex> workerLock(workerMutex_);
        stop();
        if (worker_.joinable()) {
            worker_.join();
        }

        const auto generation =
            generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_ = true;
            rate_ = request.rate;
            handler_ = std::move(handler);
            synthesisOperation_ = nullptr;
            player_ = nullptr;
        }

        auto self = shared_from_this();
        try {
            worker_ = std::thread(
                [self = std::move(self), text = std::move(text), baseOffset,
                 voiceId = request.voiceId, generation]() mutable {
                    self->synthesize(std::move(text), baseOffset, voiceId,
                                     generation);
                });
        } catch (const std::system_error& error) {
            std::lock_guard<std::mutex> lock(mutex_);
            active_ = false;
            throw ReaderError(
                ReaderErrorCode::SpeechUnavailable,
                std::string("Could not start the Windows speech worker: ") +
                    error.what());
        }
    }

    void pause() {
        ApartmentScope apartment;
        winrt::Windows::Media::Playback::MediaPlayer player{nullptr};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            player = player_;
        }
        if (!player) {
            return;
        }
        try {
            player.Pause();
            emit_current({SpeechEventKind::Paused, std::nullopt, {}});
        } catch (const winrt::hresult_error& error) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              hresult_message(error));
        }
    }

    void resume() {
        ApartmentScope apartment;
        winrt::Windows::Media::Playback::MediaPlayer player{nullptr};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            player = player_;
        }
        if (!player) {
            return;
        }
        try {
            player.Play();
            emit_current({SpeechEventKind::Resumed, std::nullopt, {}});
        } catch (const winrt::hresult_error& error) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              hresult_message(error));
        }
    }

    void stop() {
        ApartmentScope apartment;
        winrt::Windows::Foundation::IAsyncOperation<
            winrt::Windows::Media::SpeechSynthesis::SpeechSynthesisStream>
            operation{nullptr};
        winrt::Windows::Media::Playback::MediaPlayer player{nullptr};
        SpeechEventHandler handler;
        bool wasActive = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            wasActive = active_;
            active_ = false;
            if (wasActive) {
                generation_.fetch_add(1, std::memory_order_acq_rel);
                handler = handler_;
            }
            operation = synthesisOperation_;
            player = player_;
        }
        if (operation) {
            try {
                operation.Cancel();
            } catch (const winrt::hresult_error& error) {
                OutputDebugStringA(hresult_message(error).c_str());
                OutputDebugStringA("\n");
            }
        }
        if (player) {
            try {
                player.Pause();
                player.Source(nullptr);
            } catch (const winrt::hresult_error& error) {
                OutputDebugStringA(hresult_message(error).c_str());
                OutputDebugStringA("\n");
            }
        }
        if (wasActive && handler) {
            try {
                handler({SpeechEventKind::Stopped, std::nullopt, {}});
            } catch (const std::exception& error) {
                OutputDebugStringA("Speech event handler failed: ");
                OutputDebugStringA(error.what());
                OutputDebugStringA("\n");
            }
        }
    }

    void set_rate(float rate) {
        ApartmentScope apartment;
        validate_rate(rate);
        winrt::Windows::Media::Playback::MediaPlayer player{nullptr};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rate_ = rate;
            player = player_;
        }
        if (!player) {
            return;
        }
        try {
            player.PlaybackSession().PlaybackRate(rate);
        } catch (const winrt::hresult_error& error) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              hresult_message(error));
        }
    }

private:
    using SpeechSynthesizer =
        winrt::Windows::Media::SpeechSynthesis::SpeechSynthesizer;
    using SpeechSynthesisStream =
        winrt::Windows::Media::SpeechSynthesis::SpeechSynthesisStream;
    using MediaPlayer = winrt::Windows::Media::Playback::MediaPlayer;
    using MediaPlaybackItem =
        winrt::Windows::Media::Playback::MediaPlaybackItem;
    using TimedMetadataTrack =
        winrt::Windows::Media::Core::TimedMetadataTrack;
    using MediaCueEventArgs =
        winrt::Windows::Media::Core::MediaCueEventArgs;
    using SpeechCue = winrt::Windows::Media::Core::SpeechCue;

    void synthesize(std::u16string text, TextOffset baseOffset,
                    const std::string& voiceId, std::uint64_t generation) {
        try {
            ApartmentScope apartment;
            SpeechSynthesizer synthesizer;
            synthesizer.Options().IncludeWordBoundaryMetadata(true);
            synthesizer.Options().IncludeSentenceBoundaryMetadata(true);

            const bool bilingualAuto = (voiceId == "auto:en+ro");
            const auto availableVoices = SpeechSynthesizer::AllVoices();
            winrt::Windows::Media::SpeechSynthesis::VoiceInformation
                selectedVoice{nullptr};
            winrt::Windows::Media::SpeechSynthesis::VoiceInformation
                enVoice{nullptr};
            winrt::Windows::Media::SpeechSynthesis::VoiceInformation
                roVoice{nullptr};

            for (const auto& voice : availableVoices) {
                if (!enVoice && is_locale_prefix(voice.Language(), L"en")) {
                    enVoice = voice;
                }
                if (!roVoice && is_locale_prefix(voice.Language(), L"ro")) {
                    roVoice = voice;
                }
            }

            if (!bilingualAuto && !voiceId.empty()) {
                const auto requestedVoice = winrt::to_hstring(voiceId);
                for (const auto& voice : availableVoices) {
                    if (voice.Id() == requestedVoice) {
                        selectedVoice = voice;
                        break;
                    }
                }
                if (!selectedVoice) {
                    throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                                      "The selected Windows speech voice is "
                                      "no longer available");
                }
                synthesizer.Voice(selectedVoice);
            } else {
                selectedVoice = synthesizer.Voice();
                if (!selectedVoice && enVoice) {
                    selectedVoice = enVoice;
                } else if (!selectedVoice && roVoice) {
                    selectedVoice = roVoice;
                }
            }

            const BuiltSsml built = build_symbol_and_bilingual_ssml(
                text, selectedVoice, enVoice, roVoice, bilingualAuto);
            std::shared_ptr<std::vector<SsmlOffsetSpan>> ssmlSpans;
            SpeechSynthesisStream stream{nullptr};

            try {
                const auto ssmlInput = winrt::hstring(
                    built.xml.data(),
                    static_cast<winrt::hstring::size_type>(built.xml.size()));
                auto operation =
                    synthesizer.SynthesizeSsmlToStreamAsync(ssmlInput);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!is_current(generation)) {
                        operation.Cancel();
                        return;
                    }
                    synthesisOperation_ = operation;
                }
                stream = operation.get();
                ssmlSpans =
                    std::make_shared<std::vector<SsmlOffsetSpan>>(built.spans);
            } catch (const winrt::hresult_error& ssmlErr) {
                if (ssmlErr.code() == HRESULT_FROM_WIN32(ERROR_CANCELLED) ||
                    !is_current(generation)) {
                    throw;
                }
                // Fallback gracefully to plain text synthesis if a voice driver
                // does not accept SSML voice switching or <sub> tags.
                const auto input = winrt::hstring(
                    reinterpret_cast<const wchar_t*>(text.data()),
                    static_cast<winrt::hstring::size_type>(text.size()));
                auto operation = synthesizer.SynthesizeTextToStreamAsync(input);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!is_current(generation)) {
                        operation.Cancel();
                        return;
                    }
                    synthesisOperation_ = operation;
                }
                stream = operation.get();
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                synthesisOperation_ = nullptr;
                if (!is_current(generation)) {
                    return;
                }
            }

            auto source =
                winrt::Windows::Media::Core::MediaSource::CreateFromStream(
                    stream, stream.ContentType());
            MediaPlaybackItem item(source);
            register_timing_tracks(
                item, baseOffset, static_cast<TextOffset>(text.size()),
                std::move(ssmlSpans), generation);

            MediaPlayer player;
            player.AutoPlay(false);
            const auto weak = weak_from_this();
            player.MediaEnded(
                [weak, generation](const MediaPlayer&, const auto&) {
                    if (const auto self = weak.lock()) {
                        self->complete(generation);
                    }
                });
            player.MediaFailed(
                [weak, generation](const MediaPlayer&, const auto& args) {
                    if (const auto self = weak.lock()) {
                        self->fail(generation,
                                   winrt::to_string(args.ErrorMessage()));
                    }
                });

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!is_current(generation)) {
                    return;
                }
                player_ = player;
                player.Source(item);
                player.PlaybackSession().PlaybackRate(rate_);
                player.Play();
            }
            emit(generation, {SpeechEventKind::Started, std::nullopt, {}});
        } catch (const ReaderError& error) {
            fail(generation, error.what());
        } catch (const winrt::hresult_error& error) {
            if (error.code() != HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
                is_current(generation)) {
                fail(generation, hresult_message(error));
            }
        } catch (const std::exception& error) {
            fail(generation, error.what());
        }
    }

    void register_timing_tracks(
        const MediaPlaybackItem& item, TextOffset baseOffset,
        TextOffset inputLength,
        std::shared_ptr<std::vector<SsmlOffsetSpan>> ssmlSpans,
        std::uint64_t generation) {
        auto registeredTracks = std::make_shared<std::set<std::uint32_t>>();
        auto registeredTracksMutex = std::make_shared<std::mutex>();
        const auto weak = weak_from_this();
        const auto registerTracks =
            [weak, registeredTracks, registeredTracksMutex, baseOffset,
             inputLength, ssmlSpans, generation](
                const MediaPlaybackItem& playbackItem) {
                const auto tracks = playbackItem.TimedMetadataTracks();
                for (std::uint32_t index = 0; index < tracks.Size(); ++index) {
                    const auto track = tracks.GetAt(index);
                    const auto trackId = track.Id();
                    SpeechMarkKind kind;
                    if (trackId == L"SpeechWord") {
                        kind = SpeechMarkKind::Word;
                    } else if (trackId == L"SpeechSentence") {
                        kind = SpeechMarkKind::Sentence;
                    } else {
                        continue;
                    }

                    {
                        std::lock_guard<std::mutex> lock(
                            *registeredTracksMutex);
                        if (!registeredTracks->insert(index).second) {
                            continue;
                        }
                    }
                    track.CueEntered(
                        [weak, baseOffset, inputLength, ssmlSpans, generation,
                         kind](const TimedMetadataTrack&,
                               const MediaCueEventArgs& args) {
                            const auto self = weak.lock();
                            if (!self || !self->is_current(generation)) {
                                return;
                            }
                            const auto cue = args.Cue().try_as<SpeechCue>();
                            if (!cue) {
                                return;
                            }

                            const auto startRef = cue.StartPositionInInput();
                            const auto endRef = cue.EndPositionInInput();
                            if (!startRef || !endRef) {
                                return;
                            }
                            const std::int32_t startValue = startRef.Value();
                            const std::int32_t endValue = endRef.Value();
                            if (startValue < 0 || endValue < startValue) {
                                return;
                            }
                            const auto rawStart =
                                static_cast<TextOffset>(startValue);
                            const auto rawEnd =
                                static_cast<TextOffset>(endValue);

                            std::optional<TextRange> mapped;
                            if (ssmlSpans && !ssmlSpans->empty()) {
                                mapped = map_ssml_range_to_original(
                                    *ssmlSpans, rawStart, rawEnd, inputLength);
                            } else if (rawEnd <= inputLength) {
                                mapped = TextRange{rawStart, rawEnd - rawStart};
                            }
                            if (!mapped.has_value() ||
                                mapped->start >
                                    std::numeric_limits<TextOffset>::max() -
                                        baseOffset) {
                                return;
                            }
                            const auto ticks = cue.StartTime().count();
                            const auto milliseconds =
                                ticks <= 0
                                    ? 0
                                    : static_cast<std::uint64_t>(
                                          ticks / 10000);
                            self->emit(
                                generation,
                                {SpeechEventKind::MarkReached,
                                 SpeechMark{
                                     kind,
                                     {baseOffset + mapped->start,
                                      mapped->length},
                                     milliseconds},
                                 {}});
                        });
                    playbackItem.TimedMetadataTracks().SetPresentationMode(
                        index,
                        winrt::Windows::Media::Playback::
                            TimedMetadataTrackPresentationMode::
                                ApplicationPresented);
                }
            };

        registerTracks(item);
        item.TimedMetadataTracksChanged(
            [registerTracks](const MediaPlaybackItem& playbackItem,
                             const auto&) { registerTracks(playbackItem); });
    }

    bool is_current(std::uint64_t generation) const {
        return generation_.load(std::memory_order_acquire) == generation;
    }

    void emit(std::uint64_t generation, const SpeechEvent& event) {
        SpeechEventHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!is_current(generation)) {
                return;
            }
            handler = handler_;
        }
        if (handler) {
            try {
                handler(event);
            } catch (const std::exception& error) {
                OutputDebugStringA("Speech event handler failed: ");
                OutputDebugStringA(error.what());
                OutputDebugStringA("\n");
            }
        }
    }

    void emit_current(const SpeechEvent& event) {
        std::uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!active_) {
                return;
            }
            generation =
                generation_.load(std::memory_order_acquire);
        }
        emit(generation, event);
    }

    void complete(std::uint64_t generation) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!is_current(generation)) {
                return;
            }
            active_ = false;
        }
        emit(generation, {SpeechEventKind::Completed, std::nullopt, {}});
    }

    void fail(std::uint64_t generation, const std::string& message) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!is_current(generation)) {
                return;
            }
            active_ = false;
        }
        emit(generation, {SpeechEventKind::Failed, std::nullopt, message});
    }

    mutable std::mutex mutex_;
    std::mutex workerMutex_;
    std::thread worker_;
    std::atomic<std::uint64_t> generation_{0};
    bool active_ = false;
    float rate_ = 1.0F;
    SpeechEventHandler handler_;
    winrt::Windows::Foundation::IAsyncOperation<
        winrt::Windows::Media::SpeechSynthesis::SpeechSynthesisStream>
        synthesisOperation_{nullptr};
    winrt::Windows::Media::Playback::MediaPlayer player_{nullptr};
};

WindowsSpeechEngine::WindowsSpeechEngine() : impl_(std::make_shared<Impl>()) {}

WindowsSpeechEngine::~WindowsSpeechEngine() {
    impl_->shutdown();
}

std::vector<VoiceInfo> WindowsSpeechEngine::voices() const {
    try {
        ApartmentScope apartment;
        std::vector<VoiceInfo> result;
        const auto allVoices =
            winrt::Windows::Media::SpeechSynthesis::SpeechSynthesizer::
                AllVoices();
        result.reserve(allVoices.Size());
        for (const auto& voice : allVoices) {
            result.push_back({winrt::to_string(voice.Id()),
                              winrt::to_string(voice.DisplayName()),
                              winrt::to_string(voice.Language())});
        }
        if (result.empty()) {
            throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                              "No local Windows speech voices are installed");
        }
        return result;
    } catch (const ReaderError&) {
        throw;
    } catch (const winrt::hresult_error& error) {
        throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                          hresult_message(error));
    }
}

SpeechCapabilities WindowsSpeechEngine::capabilities() const {
    return {true, true, true};
}

void WindowsSpeechEngine::start(const SpeechRequest& request,
                                SpeechEventHandler handler) {
    impl_->start(request, std::move(handler));
}

void WindowsSpeechEngine::pause() { impl_->pause(); }

void WindowsSpeechEngine::resume() { impl_->resume(); }

void WindowsSpeechEngine::stop() { impl_->stop(); }

void WindowsSpeechEngine::set_rate(float rate) { impl_->set_rate(rate); }

}  // namespace dyslexia_reader::windows
