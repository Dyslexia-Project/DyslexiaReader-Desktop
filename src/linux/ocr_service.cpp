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
    return dyslexia_reader::common::utf16_to_utf8(
        captureAndRecognizeDocument().text);
}

dyslexia_reader::ReadingDocument OcrService::captureAndRecognizeDocument() {
    dyslexia_reader::linux_platform::PosixProcessRunner processRunner;
    dyslexia_reader::linux_platform::GioScreenshotPortal portal;
    dyslexia_reader::linux_platform::LinuxScreenCapturer capturer(
        processRunner, portal);
    auto image = capturer.capture_selection();
    if (!image) {
        return {};
    }

    dyslexia_reader::TesseractOcrEngine engine("bilingual-en-ro");
    dyslexia_reader::ParagraphRebuilder rebuilder;
    return rebuilder.rebuild(engine.recognize(*image));
}

std::string OcrService::recognizeTextFromImage(const std::string& imagePath) {
    return dyslexia_reader::common::utf16_to_utf8(
        recognizeDocumentFromImage(imagePath).text);
}

dyslexia_reader::ReadingDocument OcrService::recognizeDocumentFromImage(
    const std::string& imagePath) {
    dyslexia_reader::TesseractOcrEngine engine("bilingual-en-ro");
    dyslexia_reader::ParagraphRebuilder rebuilder;
    return rebuilder.rebuild(engine.recognize_file(imagePath));
}

}  // namespace DyslexiaReader
