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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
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

constexpr char kBilingualVoice[] = "auto:en+ro";
constexpr char kEnglishCloudVoice[] = "en-US-Neural2-F";
constexpr char kRomanianCloudVoice[] = "ro-RO-Wavenet-B";
constexpr char kEnglishCloudLabel[] = "English (Cloud)";
constexpr char kRomanianCloudLabel[] = "Romanian (Cloud)";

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
            "text", "page", "any", "between", "automatically", "symbols",
            "save", "open", "file", "settings"};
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
        char16_t ch = fullText[i];
        if (isRo) {
            switch (ch) {
            case u'\u015E': ch = u'\u0218'; break;
            case u'\u015F': ch = u'\u0219'; break;
            case u'\u0162': ch = u'\u021A'; break;
            case u'\u0163': ch = u'\u021B'; break;
            default: break;
            }
        }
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

template <typename AppendVoice>
void for_each_language_span(std::u16string_view text, bool defaultRo,
                            bool switchQuotedPhrases, AppendVoice appendVoice) {
    // Choose a voice at sentence boundaries, with separate detection for quoted phrases.
    std::size_t segStart = 0;
    bool prevIsRo = defaultRo;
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

        std::vector<std::pair<std::size_t, std::size_t>> quotes;
        std::u16string unquoted;
        std::size_t cursor = 0;
        constexpr std::u16string_view openingQuotes = u"\"\u201E\u201C\u00AB";
        constexpr std::u16string_view closingQuotes = u"\"\u201D\u201D\u00BB";
        if (switchQuotedPhrases) {
            for (auto open = slice.find_first_of(openingQuotes); open != slice.npos;
                 open = slice.find_first_of(openingQuotes, cursor)) {
                const auto quoteType = openingQuotes.find(slice[open]);
                const auto close = slice.find(closingQuotes[quoteType], open + 1);
                if (close == slice.npos) {
                    break;
                }
                unquoted.append(slice.substr(cursor, open - cursor));
                unquoted.push_back(u' ');
                quotes.emplace_back(open, close + 1);
                cursor = close + 1;
            }
        }
        bool segIsRo = detect_sentence_is_romanian(slice, prevIsRo);
        if (!quotes.empty()) {
            unquoted.append(slice.substr(cursor));
            segIsRo = detect_sentence_is_romanian(unquoted, segIsRo);
        }
        prevIsRo = segIsRo;

        std::size_t voiceStart = segStart;
        for (const auto& [open, end] : quotes) {
            const auto phrase = slice.substr(open + 1, end - open - 2);
            const bool phraseIsRo = detect_sentence_is_romanian(phrase, segIsRo);
            if (phraseIsRo != segIsRo) {
                appendVoice(voiceStart, segStart + open, segIsRo);
                appendVoice(segStart + open, segStart + end, phraseIsRo);
                voiceStart = segStart + end;
            }
        }
        appendVoice(voiceStart, segEnd, segIsRo);
        segStart = segEnd;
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
    out.xml += L"<speak version=\"1.0\" "
               L"xmlns=\"http://www.w3.org/2001/10/synthesis\" xml:lang=\"";
    out.xml += primaryVoice ? escape_xml_attr(primaryVoice.Language()) : L"en-US";
    out.xml += L"\">";

    if (bilingualAuto) {
        for_each_language_span(text, primaryIsRo, enVoice && roVoice,
            [&](std::size_t start, std::size_t end, bool isRo) {
                if (start == end) {
                    return;
                }
                const auto& voice = isRo ? roVoice : enVoice;
                const auto& voiceToUse = voice ? voice : primaryVoice;
                if (voiceToUse) {
                    out.xml += L"<voice name=\"";
                    out.xml += escape_xml_attr(voiceToUse.DisplayName());
                    // WinRT can keep the root language when only the voice name changes.
                    out.xml += L"\" xml:lang=\"";
                    out.xml += escape_xml_attr(voiceToUse.Language());
                    out.xml += L"\">";
                }
                append_mapped_segment_to_ssml(out, text, start, end, isRo);
                if (voiceToUse) {
                    out.xml += L"</voice>";
                }
            });
    } else {
        append_mapped_segment_to_ssml(out, text, 0, text.size(), primaryIsRo);
    }

    out.xml += L"</speak>";
    return out;
}

std::size_t cloud_clip_end(std::u16string_view text, std::size_t start,
                           std::size_t end) {
    // Reserve room for XML escaping and the backend's word and sentence marks.
    constexpr std::size_t ssmlBudget = 4700;
    std::size_t bytes = 100;
    std::size_t lastSpace = start;
    std::size_t i = start;
    while (i < end) {
        const char16_t ch = text[i];
        const bool pair = ch >= 0xD800 && ch <= 0xDBFF && i + 1 < end &&
                          text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF;
        const bool plainWordChar = (ch >= u'a' && ch <= u'z') ||
                                   (ch >= u'A' && ch <= u'Z') ||
                                   (ch >= u'0' && ch <= u'9');
        bytes += plainWordChar ? 1 : 30;
        if (ch == u'.' || ch == u'!' || ch == u'?' || ch == u'\r' ||
            ch == u'\n' || ch == u'&' || ch == u'%') {
            bytes += 24;
        }
        if (bytes > ssmlBudget || i - start + (pair ? 2 : 1) > 2500) {
            return lastSpace > start ? lastSpace : i;
        }
        i += pair ? 2 : 1;
        if (ch == u' ' || ch == u'\r' || ch == u'\n' || ch == u'\t') {
            lastSpace = i;
        }
    }
    return end;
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
    explicit Impl(std::shared_ptr<ICloudSpeechClient> cloudClient = {})
        : cloudClient_(std::move(cloudClient)) {}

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
            if (cloudClient_) {
                // A cloud request may still be in flight after Stop. Its generation
                // prevents it from publishing audio into the next playback session.
                std::thread([self = std::move(self), request, generation]() {
                    self->synthesize_cloud(request, generation);
                }).detach();
                return;
            }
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

    bool uses_cloud() const { return static_cast<bool>(cloudClient_); }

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
    using MediaPlaybackList = winrt::Windows::Media::Playback::MediaPlaybackList;

    MediaPlaybackItem cloud_item(const AudioChunk& audio,
                                 std::vector<SpeechMark> marks,
                                 std::uint64_t generation) {
        using namespace winrt::Windows::Media::Core;
        using namespace winrt::Windows::Storage::Streams;

        InMemoryRandomAccessStream stream;
        DataWriter writer(stream.GetOutputStreamAt(0));
        writer.WriteBytes(audio.bytes);
        writer.StoreAsync().get();
        writer.DetachStream();
        auto source = MediaSource::CreateFromStream(stream, winrt::to_hstring(audio.mediaType));
        if (marks.empty()) {
            return MediaPlaybackItem(source);
        }

        TimedMetadataTrack track(L"CloudSpeech", L"", TimedMetadataKind::Data);
        for (std::size_t i = 0; i < marks.size(); ++i) {
            DataCue cue;
            cue.Id(winrt::to_hstring(i));
            cue.StartTime(std::chrono::milliseconds(marks[i].timeMilliseconds));
            cue.Duration(std::chrono::milliseconds(100));
            DataWriter cueWriter;
            cueWriter.WriteUInt32(static_cast<std::uint32_t>(i));
            cue.Data(cueWriter.DetachBuffer());
            track.AddCue(cue);
        }
        const auto weak = weak_from_this();
        track.CueEntered([weak, marks = std::move(marks), generation](
                             const TimedMetadataTrack&, const MediaCueEventArgs& args) {
            if (const auto self = weak.lock()) {
                const auto index = std::wcstoul(args.Cue().Id().c_str(), nullptr, 10);
                if (index < marks.size()) {
                    self->emit(generation, {SpeechEventKind::MarkReached, marks[index], {}});
                }
            }
        });
        source.ExternalTimedMetadataTracks().Append(track);
        MediaPlaybackItem item(source);
        item.TimedMetadataTracks().SetPresentationMode(
            0, winrt::Windows::Media::Playback::TimedMetadataTrackPresentationMode::ApplicationPresented);
        return item;
    }

    void synthesize_cloud(const SpeechRequest& request, std::uint64_t generation) {
        try {
            ApartmentScope apartment;
            const auto start = request.selection ? request.selection->start : 0;
            const auto end = request.selection ? start + request.selection->length : request.text.size();
            struct VoiceSpan {
                std::size_t start;
                std::size_t end;
                bool romanian;
            };
            std::vector<VoiceSpan> spans;
            if (request.voiceId == kBilingualVoice) {
                // Classify the document for context, then send only the selected range.
                const bool defaultRo = detect_sentence_is_romanian(request.text, false);
                for_each_language_span(request.text, defaultRo, true,
                    [&](std::size_t lo, std::size_t hi, bool romanian) {
                        lo = std::max(lo, static_cast<std::size_t>(start));
                        hi = std::min(hi, end);
                        if (lo < hi) {
                            if (!spans.empty() && spans.back().romanian == romanian) {
                                spans.back().end = hi;
                            } else {
                                spans.push_back({lo, hi, romanian});
                            }
                        }
                    });
            } else if (request.voiceId == kRomanianCloudVoice || request.voiceId == kEnglishCloudVoice) {
                spans.push_back({start, end, request.voiceId == kRomanianCloudVoice});
            } else {
                throw ReaderError(ReaderErrorCode::SpeechUnavailable, "Select a cloud speech voice");
            }

            MediaPlaybackList playlist;
            std::vector<std::string> voiceLabels;
            std::size_t currentPos = start;
            for (const auto& span : spans) {
                for (auto pos = span.start; pos < span.end;) {
                    if (!is_current(generation)) {
                        return;
                    }
                    currentPos = pos;
                    const auto next = cloud_clip_end(request.text, pos, span.end);
                    const auto text = request.text.substr(pos, next - pos);
                    if (text.find_first_not_of(u" \t\r\n") == std::u16string::npos) {
                        pos = next;
                        continue;
                    }
                    CloudSpeechResult result;
                    try {
                        result = cloudClient_->synthesize({text, std::nullopt,
                            span.romanian ? kRomanianCloudVoice : kEnglishCloudVoice, 1.0F});
                    } catch (const ReaderError& err) {
                        if (err.code() == ReaderErrorCode::QuotaExceededFallback ||
                            err.code() == ReaderErrorCode::NetworkFailed) {
                            if (!is_current(generation)) {
                                return;
                            }
                            emit(generation, {SpeechEventKind::VoiceChanged, std::nullopt,
                                              "Local (Offline Fallback)"});
                            const std::u16string remaining =
                                request.text.substr(currentPos, end - currentPos);
                            synthesize(remaining, static_cast<TextOffset>(currentPos),
                                       "auto:en+ro", generation);
                            return;
                        }
                        throw;
                    }
                    if (!is_current(generation)) {
                        return;
                    }
                    if (result.chunks.size() != 1 || result.chunks.front().bytes.empty()) {
                        throw ReaderError(ReaderErrorCode::SpeechUnavailable,
                                          "The platform did not return a playable cloud audio clip");
                    }
                    auto& marks = result.marks;
                    marks.erase(std::remove_if(marks.begin(), marks.end(), [&](const SpeechMark& mark) {
                        return mark.kind == SpeechMarkKind::Word ? !result.wordTimingReliable
                                                                 : !result.sentenceTimingReliable;
                    }), marks.end());
                    for (auto& mark : marks) {
                        mark.text.start += static_cast<TextOffset>(pos);
                    }
                    playlist.Items().Append(cloud_item(result.chunks.front(), std::move(marks), generation));
                    voiceLabels.emplace_back(span.romanian ? kRomanianCloudLabel : kEnglishCloudLabel);
                    pos = next;
                }
            }
            if (voiceLabels.empty()) {
                throw ReaderError(ReaderErrorCode::SpeechUnavailable, "There is no text to read");
            }
            const auto weak = weak_from_this();
            playlist.CurrentItemChanged([weak, voiceLabels = std::move(voiceLabels), generation](
                                            const MediaPlaybackList& list, const auto&) {
                const auto index = list.CurrentItemIndex();
                if (const auto self = weak.lock(); self && index < voiceLabels.size()) {
                    self->emit(generation, {SpeechEventKind::VoiceChanged, std::nullopt, voiceLabels[index]});
                }
            });
            playlist.ItemFailed([weak, generation](const MediaPlaybackList&, const auto& args) {
                if (const auto self = weak.lock()) {
                    const auto error = args.Error();
                    const auto extended = error.ExtendedError();
                    self->fail(generation, "Windows could not play the cloud audio clip (error " +
                        std::to_string(static_cast<int>(error.ErrorCode())) + ", HRESULT " +
                        std::to_string(extended.value) + "): " +
                        winrt::to_string(winrt::hresult_error(extended).message()));
                }
            });
            play_source(playlist, generation);
        } catch (const winrt::hresult_error& error) {
            fail(generation, hresult_message(error));
        } catch (const std::exception& error) {
            fail(generation, error.what());
        }
    }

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
                if (bilingualAuto) {
                    const bool defaultRo = selectedVoice &&
                        is_locale_prefix(selectedVoice.Language(), L"ro");
                    const auto& fallbackVoice = detect_sentence_is_romanian(text, defaultRo)
                        ? roVoice : enVoice;
                    if (fallbackVoice) {
                        synthesizer.Voice(fallbackVoice);
                    }
                }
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

            play_source(item, generation);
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

    void play_source(const winrt::Windows::Media::Playback::IMediaPlaybackSource& source,
                     std::uint64_t generation) {
        MediaPlayer player;
        player.AutoPlay(false);
        const auto weak = weak_from_this();
        player.MediaEnded([weak, generation](const MediaPlayer&, const auto&) {
            if (const auto self = weak.lock()) {
                self->complete(generation);
            }
        });
        player.MediaFailed([weak, generation](const MediaPlayer&, const auto& args) {
            if (const auto self = weak.lock()) {
                self->fail(generation, winrt::to_string(args.ErrorMessage()));
            }
        });
        player.Source(source);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!is_current(generation) || !active_) {
                return;
            }
            player_ = player;
            player.PlaybackSession().PlaybackRate(rate_);
            player.Play();
        }
        emit(generation, {SpeechEventKind::Started, std::nullopt, {}});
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
            if (!is_current(generation) || !active_) {
                return;
            }
            active_ = false;
        }
        emit(generation, {SpeechEventKind::Completed, std::nullopt, {}});
    }

    void fail(std::uint64_t generation, const std::string& message) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!is_current(generation) || !active_) {
                return;
            }
            active_ = false;
        }
        emit(generation, {SpeechEventKind::Failed, std::nullopt, message});
    }

    const std::shared_ptr<ICloudSpeechClient> cloudClient_;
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

WindowsSpeechEngine::WindowsSpeechEngine(std::shared_ptr<ICloudSpeechClient> cloudClient)
    : impl_(std::make_shared<Impl>(std::move(cloudClient))) {}

WindowsSpeechEngine::~WindowsSpeechEngine() {
    impl_->shutdown();
}

std::vector<VoiceInfo> WindowsSpeechEngine::voices() const {
    if (impl_->uses_cloud()) {
        return {{kEnglishCloudVoice, kEnglishCloudLabel, "en-US"},
                {kRomanianCloudVoice, kRomanianCloudLabel, "ro-RO"},
                {kBilingualVoice, "Bilingual Auto (Cloud)", "mul"}};
    }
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
