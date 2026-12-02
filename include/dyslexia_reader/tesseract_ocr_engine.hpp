#pragma once

#include "dyslexia_reader/interfaces.hpp"

#include <mutex>
#include <string>

namespace dyslexia_reader {

class TesseractOcrEngine final : public IOcrEngine {
public:
    explicit TesseractOcrEngine(std::string languageTag = "en-US");

    OcrResult recognize(const CapturedImage& image) override;
    OcrResult recognize_file(const std::string& imagePath);

    void set_language_tag(std::string languageTag);
    std::string language_tag() const;

private:
    mutable std::mutex mutex_;
    std::string languageTag_;
};

}  // namespace dyslexia_reader
