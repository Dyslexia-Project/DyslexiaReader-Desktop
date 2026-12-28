#include "dyslexia_reader/common/syllables.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dyslexia_reader::common {
namespace {

struct CodePointSlice {
    std::uint32_t cp = 0;
    std::size_t byteOffset = 0;
    std::size_t byteLen = 0;
};

std::vector<CodePointSlice> decode_utf8(std::string_view input) {
    std::vector<CodePointSlice> out;
    out.reserve(input.size());
    std::size_t i = 0;
    while (i < input.size()) {
        const unsigned char c0 = static_cast<unsigned char>(input[i]);
        std::uint32_t cp = c0;
        std::size_t len = 1;
        if ((c0 & 0x80U) == 0U) {
            cp = c0;
            len = 1;
        } else if ((c0 & 0xE0U) == 0xC0U && i + 1 < input.size()) {
            const unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
            cp = ((static_cast<std::uint32_t>(c0 & 0x1FU)) << 6U) |
                 static_cast<std::uint32_t>(c1 & 0x3FU);
            len = 2;
        } else if ((c0 & 0xF0U) == 0xE0U && i + 2 < input.size()) {
            const unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
            cp = ((static_cast<std::uint32_t>(c0 & 0x0FU)) << 12U) |
                 ((static_cast<std::uint32_t>(c1 & 0x3FU)) << 6U) |
                 static_cast<std::uint32_t>(c2 & 0x3FU);
            len = 3;
        } else if ((c0 & 0xF8U) == 0xF0U && i + 3 < input.size()) {
            const unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
            const unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
            const unsigned char c3 = static_cast<unsigned char>(input[i + 3]);
            cp = ((static_cast<std::uint32_t>(c0 & 0x07U)) << 18U) |
                 ((static_cast<std::uint32_t>(c1 & 0x3FU)) << 12U) |
                 ((static_cast<std::uint32_t>(c2 & 0x3FU)) << 6U) |
                 static_cast<std::uint32_t>(c3 & 0x3FU);
            len = 4;
        }
        out.push_back(CodePointSlice{cp, i, len});
        i += len;
    }
    return out;
}

std::uint32_t lower_cp(std::uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + ('a' - 'A');
    if (cp == 0x0102U) return 0x0103U;  // Ă -> ă
    if (cp == 0x00C2U) return 0x00E2U;  // Â -> â
    if (cp == 0x00CEU) return 0x00EEU;  // Î -> î
    if (cp == 0x0218U) return 0x0219U;  // Ș -> ș
    if (cp == 0x021AU) return 0x021BU;  // Ț -> ț
    if (cp == 0x015EU) return 0x015FU;  // Ş -> ş
    if (cp == 0x0162U) return 0x0163U;  // Ţ -> ţ
    return cp;
}

bool is_vowel(std::uint32_t cp) {
    const std::uint32_t lo = lower_cp(cp);
    return lo == 'a' || lo == 'e' || lo == 'i' || lo == 'o' || lo == 'u' ||
           lo == 'y' || lo == 0x0103U || lo == 0x00E2U || lo == 0x00EEU;
}

bool is_onset_cluster(std::uint32_t a, std::uint32_t b) {
    const std::uint32_t la = lower_cp(a);
    const std::uint32_t lb = lower_cp(b);
    if (la > 0x7FU || lb > 0x7FU) return false;
    const char c0 = static_cast<char>(la);
    const char c1 = static_cast<char>(lb);
    if (c1 == 'h' && (c0 == 'c' || c0 == 's' || c0 == 't' || c0 == 'p' ||
                      c0 == 'g' || c0 == 'w')) {
        return true;
    }
    if (c0 == 'c' && c1 == 'k') return true;
    if (c1 == 'r' && (c0 == 't' || c0 == 'p' || c0 == 'b' || c0 == 'c' ||
                      c0 == 'd' || c0 == 'f' || c0 == 'g')) {
        return true;
    }
    if (c1 == 'l' && (c0 == 'p' || c0 == 'b' || c0 == 'c' || c0 == 'g' ||
                      c0 == 'f')) {
        return true;
    }
    if (c0 == 's' && (c1 == 't' || c1 == 'c' || c1 == 'p')) return true;
    return false;
}

}  // namespace

std::vector<std::string> split_syllables_utf8(std::string_view word) {
    if (word.empty()) {
        return {};
    }
    const auto cps = decode_utf8(word);
    if (cps.size() <= 3) {
        return {std::string(word)};
    }

    struct Nucleus {
        std::size_t start = 0;
        std::size_t end = 0;
    };
    std::vector<Nucleus> nuclei;
    std::size_t i = 0;
    while (i < cps.size()) {
        if (is_vowel(cps[i].cp)) {
            const std::size_t start = i;
            while (i < cps.size() && is_vowel(cps[i].cp)) {
                ++i;
            }
            const bool silentTrailingE =
                (i == cps.size() && start == cps.size() - 1 &&
                 lower_cp(cps[start].cp) == 'e' && !nuclei.empty() &&
                 !(start >= 2 && lower_cp(cps[start - 1].cp) == 'l' &&
                   !is_vowel(cps[start - 2].cp)));
            if (!silentTrailingE) {
                nuclei.push_back(Nucleus{start, i});
            }
        } else {
            ++i;
        }
    }

    if (nuclei.size() <= 1) {
        return {std::string(word)};
    }

    std::vector<std::string> result;
    std::size_t sliceStart = 0;
    for (std::size_t n = 0; n + 1 < nuclei.size(); ++n) {
        const std::size_t consStart = nuclei[n].end;
        const std::size_t nextStart = nuclei[n + 1].start;
        const std::size_t consCount = nextStart - consStart;
        std::size_t splitAt = nextStart;
        if (consCount == 0) {
            splitAt = nextStart;
        } else if (consCount == 1) {
            splitAt = consStart;
        } else if (consCount == 2) {
            splitAt = is_onset_cluster(cps[consStart].cp, cps[consStart + 1].cp)
                          ? consStart
                          : consStart + 1;
        } else {
            splitAt = is_onset_cluster(cps[nextStart - 2].cp, cps[nextStart - 1].cp)
                          ? nextStart - 2
                          : consStart + 1;
        }
        if (splitAt > sliceStart && splitAt < cps.size()) {
            const std::size_t bStart = cps[sliceStart].byteOffset;
            const std::size_t bEnd = cps[splitAt].byteOffset;
            result.emplace_back(word.substr(bStart, bEnd - bStart));
            sliceStart = splitAt;
        }
    }
    const std::size_t tailStart = cps[sliceStart].byteOffset;
    if (tailStart < word.size()) {
        result.emplace_back(word.substr(tailStart));
    }
    return result;
}

std::string format_syllables_utf8(std::string_view word,
                                  std::string_view separator) {
    const auto parts = split_syllables_utf8(word);
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out.append(separator);
        }
        out.append(parts[i]);
    }
    return out;
}

}  // namespace dyslexia_reader::common
