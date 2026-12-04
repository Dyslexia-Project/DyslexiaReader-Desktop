#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace dyslexia_reader::common {

std::u16string utf8_to_utf16(std::string_view input);
std::string utf16_to_utf8(std::u16string_view input);
std::size_t utf16_length(std::string_view input);

}  // namespace dyslexia_reader::common
