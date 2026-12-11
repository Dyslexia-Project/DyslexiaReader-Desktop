#include "tesseract_ocr.hpp"

#include "dyslexia_reader/interfaces.hpp"
#include "dyslexia_reader/paragraph_rebuilder.hpp"
#include "ocr_build_paths.hpp"

#include <leptonica/allheaders.h>
#include <tesseract/baseapi.h>
#include <tesseract/resultiterator.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace DyslexiaReader::detail {
namespace {

#ifdef _WIN32
std::filesystem::path executable_directory() {
    std::vector<wchar_t> buffer(32768);
    const DWORD written = GetModuleFileNameW(
        nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (written == 0 || written >= buffer.size()) {
        return {};
    }
    return std::filesystem::path(std::wstring(buffer.data(), written))
        .parent_path();
}
#elif defined(__APPLE__)
std::filesystem::path executable_directory() {
    std::uint32_t size = 0;
    char small[1];
    size = sizeof(small);
    if (_NSGetExecutablePath(small, &size) == 0) return {};
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) return {};
    return std::filesystem::path(buffer.data()).parent_path();
}
#endif

std::vector<std::string> tessdata_candidates() {
    namespace fs = std::filesystem;
    std::vector<std::string> candidates;
    const auto addIfValid = [&candidates](const fs::path& candidate) {
        if (candidate.empty()) {
            return;
        }
        std::error_code ec;
        if (!fs::exists(candidate / "eng.traineddata", ec) &&
            !fs::exists(candidate / "ron.traineddata", ec)) {
            return;
        }
        const std::string normalized = fs::weakly_canonical(candidate, ec).string();
        const std::string value = ec ? candidate.string() : normalized;
        if (std::find(candidates.begin(), candidates.end(), value) == candidates.end()) {
            candidates.push_back(value);
        }
    };

#ifdef _WIN32
    const fs::path exeDir = executable_directory();
    if (!exeDir.empty()) {
        addIfValid(exeDir / "tessdata");
        addIfValid(exeDir.parent_path() / "tessdata");
    }
#elif defined(__APPLE__)
    const fs::path exeDir = executable_directory();
    if (!exeDir.empty()) {
        addIfValid(exeDir.parent_path() / "Resources" / "tessdata");
        addIfValid(exeDir / "tessdata");
    }
#endif
    addIfValid(fs::path(".") / "tessdata");
    addIfValid(fs::path("..") / "tessdata");
    addIfValid(fs::path(kBuildTessdataDir));
    return candidates;
}

std::string to_tesseract_language(std::string_view languageTag) {
    if (languageTag.empty() || languageTag == "en" || languageTag == "en-US" ||
        languageTag == "en_US" || languageTag == "en-GB" ||
        languageTag == "en_GB" || languageTag == "eng") {
        return "eng";
    }
    if (languageTag == "ro" || languageTag == "ro-RO" ||
        languageTag == "ro_RO" || languageTag == "ron") {
        return "ron";
    }
    if (languageTag == "en+ro" || languageTag == "ro+en" ||
        languageTag == "eng+ron" || languageTag == "ron+eng" ||
        languageTag == "bilingual" || languageTag == "bilingual-en-ro") {
        return "ron+eng";
    }
    throw dyslexia_reader::ReaderError(
        dyslexia_reader::ReaderErrorCode::OcrLanguageUnavailable,
        "Unsupported OCR language '" + std::string(languageTag) +
            "'; supported languages are English, Romanian, and bilingual EN/RO.");
}

std::string normalize_bcp47_tag(std::string_view languageTag) {
    if (languageTag.empty() || languageTag == "eng" || languageTag == "en" ||
        languageTag == "en-US" || languageTag == "en-GB") {
        return "en-US";
    }
    if (languageTag == "ron" || languageTag == "ro" ||
        languageTag == "ro_RO" || languageTag == "ro-RO") {
        return "ro-RO";
    }
    if (languageTag == "eng+ron" || languageTag == "ron+eng" ||
        languageTag == "en+ro" || languageTag == "ro+en" ||
        languageTag == "bilingual" || languageTag == "bilingual-en-ro") {
        return "bilingual-en-ro";
    }
    return std::string(languageTag);
}

std::u16string normalize_romanian_diacritics(std::u16string text) {
    for (char16_t& ch : text) {
        switch (ch) {
        case u'\u015F':  // legacy ş -> ș
            ch = u'\u0219';
            break;
        case u'\u015E':  // legacy Ş -> Ș
            ch = u'\u0218';
            break;
        case u'\u0163':  // legacy ţ -> ț
            ch = u'\u021B';
            break;
        case u'\u0162':  // legacy Ţ -> Ț
            ch = u'\u021A';
            break;
        default:
            break;
        }
    }
    return text;
}

bool init_tesseract(tesseract::TessBaseAPI& tess,
                    const std::string& tesseractLang,
                    std::string* initializedLanguage = nullptr) {
    for (const auto& candidate : tessdata_candidates()) {
        if (tess.Init(candidate.c_str(), tesseractLang.c_str()) == 0) {
            if (initializedLanguage != nullptr) {
                *initializedLanguage = tesseractLang;
            }
            return true;
        }
        tess.End();
    }
    if (tess.Init(nullptr, tesseractLang.c_str()) == 0) {
        if (initializedLanguage != nullptr) {
            *initializedLanguage = tesseractLang;
        }
        return true;
    }
    tess.End();
    if (tesseractLang == "ron+eng" || tesseractLang == "eng+ron") {
        for (const auto& candidate : tessdata_candidates()) {
            if (tess.Init(candidate.c_str(), "ron") == 0) {
                if (initializedLanguage != nullptr) {
                    *initializedLanguage = "ron";
                }
                return true;
            }
            tess.End();
            if (tess.Init(candidate.c_str(), "eng") == 0) {
                if (initializedLanguage != nullptr) {
                    *initializedLanguage = "eng";
                }
                return true;
            }
            tess.End();
        }
    }
    return false;
}

using PixPtr = std::unique_ptr<Pix, void (*)(Pix*)>;

PixPtr make_pix_ptr(Pix* raw) {
    auto destroyPix = [](Pix* pix) {
        if (pix != nullptr) {
            pixDestroy(&pix);
        }
    };
    return PixPtr(raw, destroyPix);
}

PixPtr read_pix(const std::string& imagePath) {
    return make_pix_ptr(pixRead(imagePath.c_str()));
}

PixPtr captured_image_to_pix32(const dyslexia_reader::CapturedImage& image) {
    if (image.pixelFormat != dyslexia_reader::PixelFormat::Bgra8 &&
        image.pixelFormat != dyslexia_reader::PixelFormat::Rgba8) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Unsupported pixel format passed to Tesseract OCR engine.");
    }
    const auto width = static_cast<std::size_t>(image.width);
    const auto height = static_cast<std::size_t>(image.height);
    if (width == 0 || height == 0 ||
        width > static_cast<std::size_t>(std::numeric_limits<l_int32>::max()) ||
        height > static_cast<std::size_t>(std::numeric_limits<l_int32>::max()) ||
        width > std::numeric_limits<std::size_t>::max() / 4 ||
        !std::isfinite(image.scaleX) || image.scaleX <= 0.0F ||
        !std::isfinite(image.scaleY) || image.scaleY <= 0.0F) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Captured image has invalid dimensions or scale.");
    }
    const std::size_t rowBytes = width * 4;
    if (static_cast<std::size_t>(image.strideBytes) < rowBytes ||
        height > std::numeric_limits<std::size_t>::max() /
                     static_cast<std::size_t>(image.strideBytes)) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Captured image has invalid dimensions or stride.");
    }
    const std::size_t requiredBytes =
        static_cast<std::size_t>(image.strideBytes) * height;
    if (image.pixels.size() < requiredBytes) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Captured image buffer is smaller than width * height * stride.");
    }

    PixPtr pix = make_pix_ptr(
        pixCreate(static_cast<l_int32>(image.width),
                  static_cast<l_int32>(image.height), 32));
    if (!pix) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Could not allocate Leptonica image buffer for OCR.");
    }

    const std::size_t srcStride = static_cast<std::size_t>(image.strideBytes);
    const bool isBgra =
        image.pixelFormat == dyslexia_reader::PixelFormat::Bgra8;

    l_uint32* dstData = pixGetData(pix.get());
    const l_int32 dstWpl = pixGetWpl(pix.get());
    for (std::size_t y = 0; y < height; ++y) {
        const std::uint8_t* srcRow = image.pixels.data() + y * srcStride;
        l_uint32* dstRow = dstData + static_cast<std::ptrdiff_t>(y) * dstWpl;
        for (std::size_t x = 0; x < width; ++x) {
            const l_int32 r = isBgra ? srcRow[x * 4 + 2] : srcRow[x * 4 + 0];
            const l_int32 g = srcRow[x * 4 + 1];
            const l_int32 b = isBgra ? srcRow[x * 4 + 0] : srcRow[x * 4 + 2];
            composeRGBPixel(r, g, b, dstRow + x);
        }
    }
    return pix;
}

struct PreprocessedPix {
    PixPtr pix;
    float scaleFactor = 1.0F;
    int borderPx = 0;
};

// Enhances desktop screenshots for Tesseract 5 LSTM (especially Romanian
// diacritics ă, â, î, ș, ț): converts to grayscale, auto-inverts dark-mode
// UI captures, upscales ~2.5x so 1-2px diacritics become crisp 4-5px strokes,
// and adds a white margin so border words are never clipped.
PreprocessedPix preprocess_pix_for_ocr(Pix* source, float sourceScaleHint,
                                       bool isScreenCapture) {
    PreprocessedPix out{make_pix_ptr(nullptr), 1.0F, 0};
    if (source == nullptr) {
        return out;
    }

    PixPtr gray = make_pix_ptr(nullptr);
    const l_int32 depth = pixGetDepth(source);
    if (depth == 32) {
        gray = make_pix_ptr(pixConvertRGBToGray(source, 0.299F, 0.587F, 0.114F));
    } else if (depth == 8) {
        gray = make_pix_ptr(pixClone(source));
    } else {
        gray = make_pix_ptr(pixConvertTo8(source, 0));
    }
    if (!gray) {
        out.pix = make_pix_ptr(pixClone(source));
        return out;
    }

    // Auto-invert dark-mode screenshots (light text on dark background)
    l_float32 meanGray = 255.0F;
    if (pixGetAverageMasked(gray.get(), nullptr, 0, 0, 2, L_MEAN_ABSVAL,
                            &meanGray) == 0 &&
        meanGray < 115.0F) {
        PixPtr inverted = make_pix_ptr(pixInvert(nullptr, gray.get()));
        if (inverted) {
            gray = std::move(inverted);
        }
    }

    const l_int32 srcW = pixGetWidth(gray.get());
    const l_int32 srcH = pixGetHeight(gray.get());
    float targetScale = 1.0F;
    if (isScreenCapture) {
        // Screen text at 96-144 DPI benefits strongly from ~2.5x upscaling
        // (target ~260-300 DPI equivalent) for Romanian diacritic clarity.
        const float effectiveScale =
            sourceScaleHint > 0.25F ? sourceScaleHint : 1.0F;
        targetScale = std::clamp(2.8F / effectiveScale, 1.5F, 3.0F);
    } else if (srcW > 0 && srcH > 0 && std::max(srcW, srcH) < 1200) {
        targetScale = 2.0F;
    }

    const l_int32 maxSide = std::max(srcW, srcH);
    if (maxSide > 0 && static_cast<float>(maxSide) * targetScale > 4096.0F) {
        targetScale = std::max(1.0F, 4096.0F / static_cast<float>(maxSide));
    }

    PixPtr scaled = std::move(gray);
    if (targetScale > 1.05F) {
        PixPtr up = make_pix_ptr(
            pixScaleGrayLI(scaled.get(), targetScale, targetScale));
        if (up) {
            scaled = std::move(up);
            out.scaleFactor = targetScale;
        }
    }

    // Mild unsharp mask sharpens thin curved strokes (&, %, @, ă, ș, ț)
    // on upscaled screen captures without causing binary halo artifacts.
    if (isScreenCapture) {
        PixPtr sharp =
            make_pix_ptr(pixUnsharpMaskingGray(scaled.get(), 1, 0.35F));
        if (sharp) {
            scaled = std::move(sharp);
        }
    }

    constexpr int kBorderPx = 24;
    PixPtr bordered =
        make_pix_ptr(pixAddBorder(scaled.get(), kBorderPx, 0xFF));
    if (bordered) {
        out.pix = std::move(bordered);
        out.borderPx = kBorderPx;
    } else {
        out.pix = std::move(scaled);
        out.borderPx = 0;
    }
    return out;
}

std::u16string trim_word_text(std::u16string_view text) {
    const auto isSpace = [](char16_t ch) {
        return ch == u' ' || ch == u'\t' || ch == u'\r' || ch == u'\n' ||
               ch == u'\u00A0';
    };
    std::size_t start = 0;
    while (start < text.size() && isSpace(text[start])) {
        ++start;
    }
    std::size_t end = text.size();
    while (end > start && isSpace(text[end - 1])) {
        --end;
    }
    return std::u16string(text.substr(start, end - start));
}

dyslexia_reader::OcrBoundingBox expand_bounds(
    const dyslexia_reader::OcrBoundingBox& lhs,
    const dyslexia_reader::OcrBoundingBox& rhs) {
    if (lhs.width <= 0.0F || lhs.height <= 0.0F) {
        return rhs;
    }
    if (rhs.width <= 0.0F || rhs.height <= 0.0F) {
        return lhs;
    }
    const float left = std::min(lhs.x, rhs.x);
    const float top = std::min(lhs.y, rhs.y);
    const float right = std::max(lhs.x + lhs.width, rhs.x + rhs.width);
    const float bottom = std::max(lhs.y + lhs.height, rhs.y + rhs.height);
    return {left, top, right - left, bottom - top};
}

dyslexia_reader::OcrResult extract_ocr_result(tesseract::TessBaseAPI& tess,
                                                std::string_view languageTag,
                                                float scaleFactor = 1.0F,
                                                int borderPx = 0) {
    if (tess.Recognize(nullptr) != 0) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Tesseract recognition failed.");
    }

    const float invScale = scaleFactor > 0.01F ? (1.0F / scaleFactor) : 1.0F;
    const auto toOriginalBounds = [invScale, borderPx](int x1, int y1, int x2,
                                                       int y2) {
        const float ox1 = std::max(0.0F, static_cast<float>(x1 - borderPx) * invScale);
        const float oy1 = std::max(0.0F, static_cast<float>(y1 - borderPx) * invScale);
        const float ox2 = std::max(ox1, static_cast<float>(x2 - borderPx) * invScale);
        const float oy2 = std::max(oy1, static_cast<float>(y2 - borderPx) * invScale);
        return dyslexia_reader::OcrBoundingBox{ox1, oy1, ox2 - ox1, oy2 - oy1};
    };

    dyslexia_reader::OcrResult result;
    result.languageTag = normalize_bcp47_tag(languageTag);

    std::unique_ptr<tesseract::ResultIterator> it(tess.GetIterator());
    if (!it) {
        return result;
    }

    dyslexia_reader::OcrLine currentLine;
    bool hasOpenLine = false;
    const auto flushLine = [&]() {
        if (hasOpenLine && !currentLine.words.empty()) {
            result.lines.push_back(std::move(currentLine));
        }
        currentLine = dyslexia_reader::OcrLine{};
        hasOpenLine = false;
    };

    do {
        if (it->IsAtBeginningOf(tesseract::RIL_TEXTLINE)) {
            flushLine();
            int lx1 = 0;
            int ly1 = 0;
            int lx2 = 0;
            int ly2 = 0;
            if (it->BoundingBox(tesseract::RIL_TEXTLINE, &lx1, &ly1, &lx2,
                                &ly2)) {
                currentLine.bounds = toOriginalBounds(lx1, ly1, lx2, ly2);
            }
            hasOpenLine = true;
        }

        if (!it->Empty(tesseract::RIL_WORD)) {
            hasOpenLine = true;
            std::unique_ptr<char[]> utf8Word(
                it->GetUTF8Text(tesseract::RIL_WORD));
            std::u16string trimmed = utf8Word
                                         ? normalize_romanian_diacritics(
                                               trim_word_text(
                                                   dyslexia_reader::utf8_to_utf16(
                                                       utf8Word.get())))
                                         : std::u16string{};
            if (!trimmed.empty()) {
                int wx1 = 0;
                int wy1 = 0;
                int wx2 = 0;
                int wy2 = 0;
                dyslexia_reader::OcrBoundingBox wordBounds{};
                if (it->BoundingBox(tesseract::RIL_WORD, &wx1, &wy1, &wx2,
                                    &wy2)) {
                    wordBounds = toOriginalBounds(wx1, wy1, wx2, wy2);
                }
                if (currentLine.bounds.width <= 0.0F ||
                    currentLine.bounds.height <= 0.0F) {
                    currentLine.bounds =
                        expand_bounds(currentLine.bounds, wordBounds);
                }
                if (!currentLine.text.empty()) {
                    currentLine.text.push_back(u' ');
                }
                currentLine.text += trimmed;

                dyslexia_reader::OcrWord word;
                word.text = std::move(trimmed);
                word.bounds = wordBounds;
                word.confidence = std::clamp(
                    it->Confidence(tesseract::RIL_WORD) / 100.0F, 0.0F, 1.0F);
                currentLine.words.push_back(std::move(word));
            }
        }

        if (it->IsAtFinalElement(tesseract::RIL_TEXTLINE, tesseract::RIL_WORD)) {
            flushLine();
        }
    } while (it->Next(tesseract::RIL_WORD));

    flushLine();
    return result;
}

void configure_tesseract_for_reading(tesseract::TessBaseAPI& tess) {
    tess.SetPageSegMode(tesseract::PSM_AUTO);
    tess.SetVariable("preserve_interword_spaces", "1");
}

}  // namespace

std::string recognize_text_from_image_tesseract(const std::string& imagePath) {
    tesseract::TessBaseAPI tess;
    if (!init_tesseract(tess, "eng")) {
        std::cerr << "[Tesseract] Could not initialize tessdata for 'eng'."
                  << std::endl;
        return "";
    }

    PixPtr image = read_pix(imagePath);
    if (!image) {
        std::cerr << "[Tesseract] Could not read image: " << imagePath
                  << std::endl;
        return "";
    }

    configure_tesseract_for_reading(tess);
    tess.SetImage(image.get());
    std::unique_ptr<char[]> outText(tess.GetUTF8Text());
    if (!outText) {
        return "";
    }
    return std::string(outText.get());
}

dyslexia_reader::OcrResult recognize_ocr_result_tesseract(
    const dyslexia_reader::CapturedImage& image, std::string_view languageTag) {
    PixPtr rawPix = captured_image_to_pix32(image);
    const PreprocessedPix pre =
        preprocess_pix_for_ocr(rawPix.get(), image.scaleX, true);
    if (!pre.pix) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Failed to preprocess screenshot for OCR.");
    }

    tesseract::TessBaseAPI tess;
    const std::string tessLang = to_tesseract_language(languageTag);
    std::string initializedLanguage;
    if (!init_tesseract(tess, tessLang, &initializedLanguage)) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrLanguageUnavailable,
            "Could not initialize Tesseract language model '" + tessLang + "'.");
    }

    configure_tesseract_for_reading(tess);
    tess.SetImage(pre.pix.get());
    const double scale = image.scaleX > 0.25F ? image.scaleX : 1.0F;
    const auto estimatedDpi = std::clamp(
        96.0 * scale * static_cast<double>(pre.scaleFactor), 150.0, 600.0);
    const int dpi = static_cast<int>(std::lround(estimatedDpi));
    tess.SetSourceResolution(dpi);

    return extract_ocr_result(tess, initializedLanguage, pre.scaleFactor,
                              pre.borderPx);
}

dyslexia_reader::OcrResult recognize_file_ocr_result_tesseract(
    const std::string& imagePath, std::string_view languageTag) {
    tesseract::TessBaseAPI tess;
    const std::string tessLang = to_tesseract_language(languageTag);
    std::string initializedLanguage;
    if (!init_tesseract(tess, tessLang, &initializedLanguage)) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrLanguageUnavailable,
            "Could not initialize Tesseract language model '" + tessLang + "'.");
    }

    PixPtr image = read_pix(imagePath);
    if (!image) {
        throw dyslexia_reader::ReaderError(
            dyslexia_reader::ReaderErrorCode::OcrFailed,
            "Could not load image file '" + imagePath + "' for OCR.");
    }

    const PreprocessedPix pre = preprocess_pix_for_ocr(image.get(), 1.0F, false);
    configure_tesseract_for_reading(tess);
    if (pre.pix) {
        tess.SetImage(pre.pix.get());
        tess.SetSourceResolution(300);
        return extract_ocr_result(tess, initializedLanguage, pre.scaleFactor,
                                  pre.borderPx);
    }
    tess.SetImage(image.get());
    return extract_ocr_result(tess, initializedLanguage);
}

}  // namespace DyslexiaReader::detail
