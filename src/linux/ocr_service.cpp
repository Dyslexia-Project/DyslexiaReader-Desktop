#include "dyslexia_reader/ocr_service.hpp"

#include "dyslexia_reader/common/utf.hpp"
#include "dyslexia_reader/linux/process.hpp"
#include "dyslexia_reader/linux/screen_capturer.hpp"
#include "dyslexia_reader/paragraph_rebuilder.hpp"
#include "dyslexia_reader/tesseract_ocr_engine.hpp"

namespace DyslexiaReader {

OcrService::OcrService() = default;
OcrService::~OcrService() = default;

std::string OcrService::captureAndRecognizeText() {
    dyslexia_reader::linux_platform::PosixProcessRunner processRunner;
    dyslexia_reader::linux_platform::GrimSlurpScreenCapturer capturer(
        processRunner);
    auto image = capturer.capture_selection();
    if (!image) {
        return {};
    }

    dyslexia_reader::TesseractOcrEngine engine("en-US");
    dyslexia_reader::ParagraphRebuilder rebuilder;
    return dyslexia_reader::common::utf16_to_utf8(
        rebuilder.rebuild(engine.recognize(*image)).text);
}

std::string OcrService::recognizeTextFromImage(const std::string& imagePath) {
    dyslexia_reader::TesseractOcrEngine engine("en-US");
    dyslexia_reader::ParagraphRebuilder rebuilder;
    return dyslexia_reader::common::utf16_to_utf8(
        rebuilder.rebuild(engine.recognize_file(imagePath)).text);
}

}  // namespace DyslexiaReader
