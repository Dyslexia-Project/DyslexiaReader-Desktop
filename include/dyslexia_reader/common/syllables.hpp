#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace dyslexia_reader::common {

[[nodiscard]] std::vector<std::string> split_syllables_utf8(std::string_view word);

[[nodiscard]] std::string format_syllables_utf8(
    std::string_view word, std::string_view separator = "\xC2\xB7");

}  // namespace dyslexia_reader::common
