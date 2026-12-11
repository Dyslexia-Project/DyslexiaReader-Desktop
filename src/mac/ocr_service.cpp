#include "dyslexia_reader/ocr_service.hpp"
#include "dyslexia_reader/common/utf.hpp"
#include "dyslexia_reader/paragraph_rebuilder.hpp"
#include "dyslexia_reader/tesseract_ocr_engine.hpp"

#include <cerrno>
#include <filesystem>
#include <spawn.h>
#include <sys/wait.h>
#include <vector>
#include <stdlib.h>
#include <unistd.h>

extern char** environ;

namespace DyslexiaReader {
namespace {
using dyslexia_reader::ReaderError;
using dyslexia_reader::ReaderErrorCode;

// A fresh private directory for each capture; remove it on every exit path.
class CaptureDirectory {
public:
    CaptureDirectory() {
        auto pattern = (std::filesystem::temp_directory_path() /
                        "dyslexia-capture-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) {
            throw ReaderError(ReaderErrorCode::CaptureFailed,
                              "Could not create a private capture directory");
        }
        path_ = buffer.data();
    }
    ~CaptureDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }
    CaptureDirectory(const CaptureDirectory&) = delete;
    CaptureDirectory& operator=(const CaptureDirectory&) = delete;
    std::filesystem::path image_path() const { return path_ / "selection.png"; }
private:
    std::filesystem::path path_;
};

bool capture_region(const std::filesystem::path& path) {
    // Let macOS map the selection to its native backing pixels. Do not
    // resample the Retina screenshot to logical point dimensions.
    std::string destination = path.string();
    char executable[] = "/usr/sbin/screencapture";
    char interactive[] = "-i";
    char silent[] = "-x";
    char format[] = "-t";
    char png[] = "png";
    char* arguments[] = {executable, interactive, silent, format, png,
                         destination.data(), nullptr};
    pid_t pid{};
    if (posix_spawn(&pid, executable, nullptr, nullptr, arguments, environ) != 0) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Could not start the macOS screen selection tool");
    }
    int status{};
    pid_t result;
    do { result = waitpid(pid, &status, 0); } while (result == -1 && errno == EINTR);
    if (result == -1 || !WIFEXITED(status)) {
        throw ReaderError(ReaderErrorCode::CaptureFailed, "Screen selection failed");
    }
    if (WEXITSTATUS(status) != 0) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
            "Screen selection canceled or failed. Check Screen Recording permission if needed.");
    }
    return std::filesystem::is_regular_file(path) &&
           std::filesystem::file_size(path) > 0;
}
} // namespace

OcrService::OcrService() = default;
OcrService::~OcrService() = default;

std::string OcrService::recognizeTextFromImage(const std::string& imagePath) {
    try {
        return dyslexia_reader::common::utf16_to_utf8(
            recognizeDocumentFromImage(imagePath).text);
    } catch (const dyslexia_reader::ReaderError&) {
        return {};
    }
}

std::string OcrService::captureAndRecognizeText() {
    try {
        return dyslexia_reader::common::utf16_to_utf8(
            captureAndRecognizeDocument().text);
    } catch (const dyslexia_reader::ReaderError&) {
        return {};
    }
}

dyslexia_reader::ReadingDocument OcrService::recognizeDocumentFromImage(
    const std::string& imagePath) {
    dyslexia_reader::TesseractOcrEngine engine("bilingual-en-ro");
    dyslexia_reader::ParagraphRebuilder rebuilder;
    return rebuilder.rebuild(engine.recognize_file(imagePath));
}

dyslexia_reader::ReadingDocument OcrService::captureAndRecognizeDocument() {
    CaptureDirectory capture;
    const auto path = capture.image_path();
    if (!capture_region(path)) return {};
    return recognizeDocumentFromImage(path.string());
}
} // namespace DyslexiaReader
