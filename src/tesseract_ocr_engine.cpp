#include "dyslexia_reader/tesseract_ocr_engine.hpp"

#ifdef DYSLEXIA_HAS_TESSERACT
#include "tesseract_ocr.hpp"
#endif

#include <utility>

namespace dyslexia_reader {

TesseractOcrEngine::TesseractOcrEngine(std::string languageTag)
    : languageTag_(std::move(languageTag)) {}

void TesseractOcrEngine::set_language_tag(std::string languageTag) {
    std::lock_guard<std::mutex> lock(mutex_);
    languageTag_ = std::move(languageTag);
}

std::string TesseractOcrEngine::language_tag() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return languageTag_;
}

OcrResult TesseractOcrEngine::recognize(const CapturedImage& image) {
#ifdef DYSLEXIA_HAS_TESSERACT
    const std::string lang = language_tag();
    return DyslexiaReader::detail::recognize_ocr_result_tesseract(image, lang);
#else
    (void)image;
    throw ReaderError(ReaderErrorCode::OcrLanguageUnavailable,
                      "Tesseract support is disabled in this build.");
#endif
}

OcrResult TesseractOcrEngine::recognize_file(const std::string& imagePath) {
#ifdef DYSLEXIA_HAS_TESSERACT
    const std::string lang = language_tag();
    return DyslexiaReader::detail::recognize_file_ocr_result_tesseract(
        imagePath, lang);
#else
    (void)imagePath;
    throw ReaderError(ReaderErrorCode::OcrLanguageUnavailable,
                      "Tesseract support is disabled in this build.");
#endif
}

}  // namespace dyslexia_reader
