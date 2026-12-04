#include "dyslexia_reader/common/utf.hpp"

#include <cstdint>
#include <stdexcept>

namespace dyslexia_reader::common {
namespace {

std::uint32_t decode_utf8(std::string_view input, std::size_t& offset) {
    const auto byte = [&input](std::size_t index) {
        return static_cast<std::uint8_t>(input[index]);
    };
    const std::uint8_t first = byte(offset);
    std::uint32_t codePoint = 0;
    std::size_t length = 0;
    if (first <= 0x7F) {
        codePoint = first;
        length = 1;
    } else if (first >= 0xC2 && first <= 0xDF) {
        codePoint = first & 0x1F;
        length = 2;
    } else if (first >= 0xE0 && first <= 0xEF) {
        codePoint = first & 0x0F;
        length = 3;
    } else if (first >= 0xF0 && first <= 0xF4) {
        codePoint = first & 0x07;
        length = 4;
    } else {
        throw std::invalid_argument("Invalid UTF-8 leading byte");
    }

    if (length > input.size() - offset) {
        throw std::invalid_argument("Truncated UTF-8 sequence");
    }
    for (std::size_t i = 1; i < length; ++i) {
        const std::uint8_t continuation = byte(offset + i);
        if ((continuation & 0xC0) != 0x80) {
            throw std::invalid_argument("Invalid UTF-8 continuation byte");
        }
        codePoint = (codePoint << 6) | (continuation & 0x3F);
    }
    if ((length == 2 && codePoint < 0x80) ||
        (length == 3 && codePoint < 0x800) ||
        (length == 4 && codePoint < 0x10000) || codePoint > 0x10FFFF ||
        (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
        throw std::invalid_argument("Non-canonical UTF-8 sequence");
    }
    offset += length;
    return codePoint;
}

void append_utf8(std::string& output, std::uint32_t codePoint) {
    if (codePoint <= 0x7F) {
        output.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FF) {
        output.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else if (codePoint <= 0xFFFF) {
        output.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else {
        output.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

}  // namespace

std::u16string utf8_to_utf16(std::string_view input) {
    std::u16string output;
    output.reserve(input.size());
    std::size_t offset = 0;
    while (offset < input.size()) {
        const std::uint32_t codePoint = decode_utf8(input, offset);
        if (codePoint <= 0xFFFF) {
            output.push_back(static_cast<char16_t>(codePoint));
        } else {
            const std::uint32_t adjusted = codePoint - 0x10000;
            output.push_back(static_cast<char16_t>(0xD800 + (adjusted >> 10)));
            output.push_back(static_cast<char16_t>(0xDC00 + (adjusted & 0x3FF)));
        }
    }
    return output;
}

std::string utf16_to_utf8(std::u16string_view input) {
    std::string output;
    output.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        std::uint32_t codePoint = input[i];
        if (codePoint >= 0xD800 && codePoint <= 0xDBFF) {
            if (i + 1 >= input.size() || input[i + 1] < 0xDC00 ||
                input[i + 1] > 0xDFFF) {
                throw std::invalid_argument("Unpaired UTF-16 high surrogate");
            }
            codePoint = 0x10000 + ((codePoint - 0xD800) << 10) +
                        (input[++i] - 0xDC00);
        } else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF) {
            throw std::invalid_argument("Unpaired UTF-16 low surrogate");
        }
        append_utf8(output, codePoint);
    }
    return output;
}

std::size_t utf16_length(std::string_view input) {
    std::size_t offset = 0;
    std::size_t length = 0;
    while (offset < input.size()) {
        const auto codePoint = decode_utf8(input, offset);
        length += codePoint > 0xFFFF ? 2 : 1;
    }
    return length;
}

}  // namespace dyslexia_reader::common
