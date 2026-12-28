#pragma once

#include "dyslexia_reader/domain.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace dyslexia_reader::windows {

class WindowsDocumentImportClient final {
public:
    explicit WindowsDocumentImportClient(std::wstring platformBaseUrl = {});

    [[nodiscard]] static std::optional<std::filesystem::path>
    open_file_dialog(HWND owner);

    [[nodiscard]] static bool is_supported_extension(
        const std::filesystem::path& path);

    [[nodiscard]] static bool is_image_extension(
        const std::filesystem::path& path);

    [[nodiscard]] static std::string mime_type_for_extension(
        const std::filesystem::path& path);

    [[nodiscard]] static ReadingDocument load_text_file_offline(
        const std::filesystem::path& path);

    [[nodiscard]] static std::vector<std::uint8_t>
    encode_captured_image_to_png(const CapturedImage& image);

    [[nodiscard]] static ReadingDocument parse_document_extract_response_json(
        const std::string& jsonText);

    static void append_document_pages(ReadingDocument& target,
                                      const ReadingDocument& incoming);

    [[nodiscard]] ReadingDocument extract_file_remote(
        const std::filesystem::path& filePath,
        const std::string& languageTag,
        const std::string& imageType,
        const std::string& bearerToken = {}) const;

    [[nodiscard]] ReadingDocument extract_bytes_remote(
        const std::string& fileName,
        const std::string& mimeType,
        const std::vector<std::uint8_t>& bytes,
        const std::string& languageTag,
        const std::string& model,
        const std::string& imageType,
        const std::string& bearerToken = {}) const;

private:
    std::wstring baseUrl_;
};

}  // namespace dyslexia_reader::windows
