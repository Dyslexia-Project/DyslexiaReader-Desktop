#pragma once

#include <filesystem>
#include <string>

namespace dyslexia_reader::common::detail {

std::string read_json_file(const std::filesystem::path& path);
void write_json_file_atomic(const std::filesystem::path& path,
                            const std::string& contents);

}  // namespace dyslexia_reader::common::detail
