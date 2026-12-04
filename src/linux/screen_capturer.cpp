#include "dyslexia_reader/linux/screen_capturer.hpp"

#include "dyslexia_reader/domain.hpp"

#include <charconv>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

namespace dyslexia_reader::linux_platform {
namespace {

constexpr std::size_t kMaxCapturePixels = 32U * 1024U * 1024U;
constexpr std::size_t kMaxCaptureBytes = kMaxCapturePixels * 4U;

[[noreturn]] void capture_error(const std::string& message) {
    throw ReaderError(ReaderErrorCode::CaptureFailed, message);
}

std::string trim_ascii(std::string value) {
    while (!value.empty() &&
           std::isspace(static_cast<unsigned char>(value.back())) != 0) {
        value.pop_back();
    }
    std::size_t first = 0;
    while (first < value.size() &&
           std::isspace(static_cast<unsigned char>(value[first])) != 0) {
        ++first;
    }
    return value.substr(first);
}

template <typename Number>
Number parse_number(std::string_view text, const char* field) {
    Number value{};
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
        capture_error(std::string("Invalid slurp selection ") + field);
    }
    return value;
}

ScreenRect parse_geometry(std::string_view geometry) {
    const auto comma = geometry.find(',');
    const auto space = geometry.find(' ');
    const auto xSeparator = geometry.find('x', space);
    if (comma == std::string_view::npos || space == std::string_view::npos ||
        xSeparator == std::string_view::npos || comma >= space ||
        xSeparator <= space || geometry.find_first_of(" \t\r\n", space + 1) !=
                                   std::string_view::npos) {
        capture_error("slurp returned an invalid selection geometry");
    }
    ScreenRect result;
    result.x = parse_number<std::int32_t>(geometry.substr(0, comma), "x");
    result.y = parse_number<std::int32_t>(
        geometry.substr(comma + 1, space - comma - 1), "y");
    result.width =
        parse_number<std::int32_t>(geometry.substr(space + 1,
                                                   xSeparator - space - 1),
                                   "width");
    result.height = parse_number<std::int32_t>(
        geometry.substr(xSeparator + 1), "height");
    if (result.width <= 0 || result.height <= 0 ||
        static_cast<std::uint64_t>(result.width) *
                static_cast<std::uint64_t>(result.height) >
            kMaxCapturePixels) {
        capture_error("slurp selection is empty or exceeds 32 megapixels");
    }
    return result;
}

void skip_ppm_whitespace_and_comments(const std::vector<std::uint8_t>& bytes,
                                     std::size_t& offset) {
    for (;;) {
        while (offset < bytes.size() &&
               std::isspace(bytes[offset]) != 0) {
            ++offset;
        }
        if (offset >= bytes.size() || bytes[offset] != '#') {
            return;
        }
        while (offset < bytes.size() && bytes[offset] != '\n') {
            ++offset;
        }
    }
}

std::string_view read_ppm_token(const std::vector<std::uint8_t>& bytes,
                                std::size_t& offset) {
    skip_ppm_whitespace_and_comments(bytes, offset);
    const std::size_t start = offset;
    while (offset < bytes.size() &&
           std::isspace(bytes[offset]) == 0 && bytes[offset] != '#') {
        ++offset;
    }
    if (offset == start) {
        capture_error("grim returned a truncated PPM image header");
    }
    return {reinterpret_cast<const char*>(bytes.data() + start),
            offset - start};
}

CapturedImage decode_ppm(const std::vector<std::uint8_t>& bytes,
                         const ScreenRect& bounds) {
    std::size_t offset = 0;
    if (read_ppm_token(bytes, offset) != "P6") {
        capture_error("grim did not return a binary PPM capture");
    }
    const auto widthToken = read_ppm_token(bytes, offset);
    const auto heightToken = read_ppm_token(bytes, offset);
    const auto maxToken = read_ppm_token(bytes, offset);
    const auto width =
        parse_number<std::uint32_t>(widthToken, "image width");
    const auto height =
        parse_number<std::uint32_t>(heightToken, "image height");
    if (maxToken != "255" || width == 0 || height == 0 ||
        static_cast<std::uint64_t>(width) * height > kMaxCapturePixels) {
        capture_error("grim returned unsupported PPM dimensions or depth");
    }
    if (offset >= bytes.size() ||
        std::isspace(bytes[offset]) == 0) {
        capture_error("grim returned an invalid PPM raster delimiter");
    }
    if (bytes[offset++] == '\r' && offset < bytes.size() &&
        bytes[offset] == '\n') {
        ++offset;
    }
    const std::size_t pixels = static_cast<std::size_t>(width) * height;
    if (pixels > (std::numeric_limits<std::size_t>::max() / 4) ||
        pixels > (bytes.size() - offset) / 3 ||
        bytes.size() - offset != pixels * 3) {
        capture_error("grim returned a truncated or oversized PPM raster");
    }

    CapturedImage image;
    image.width = width;
    image.height = height;
    image.strideBytes = width * 4;
    image.pixelFormat = PixelFormat::Rgba8;
    image.scaleX = static_cast<float>(width) / bounds.width;
    image.scaleY = static_cast<float>(height) / bounds.height;
    image.desktopBounds = bounds;
    image.pixels.resize(pixels * 4);
    for (std::size_t i = 0; i < pixels; ++i) {
        image.pixels[i * 4] = bytes[offset + i * 3];
        image.pixels[i * 4 + 1] = bytes[offset + i * 3 + 1];
        image.pixels[i * 4 + 2] = bytes[offset + i * 3 + 2];
        image.pixels[i * 4 + 3] = 255;
    }
    return image;
}

}  // namespace

GrimSlurpScreenCapturer::GrimSlurpScreenCapturer(
    IProcessRunner& processRunner, std::string slurpExecutable,
    std::string grimExecutable)
    : processRunner_(processRunner),
      slurpExecutable_(std::move(slurpExecutable)),
      grimExecutable_(std::move(grimExecutable)) {
    if (slurpExecutable_.empty() || grimExecutable_.empty()) {
        capture_error("Capture tool executable names cannot be empty");
    }
}

std::optional<CapturedImage> GrimSlurpScreenCapturer::capture_selection() {
    const auto selection = processRunner_.run(
        {slurpExecutable_}, std::chrono::minutes(5), 4096);
    if (selection.exitCode == 1 && selection.standardOutput.empty()) {
        return std::nullopt;
    }
    if (selection.exitCode != 0) {
        capture_error("slurp failed: " + selection.standardError);
    }
    const std::string geometryText(
        selection.standardOutput.begin(), selection.standardOutput.end());
    const auto geometry = trim_ascii(geometryText);
    if (geometry.empty()) {
        capture_error("slurp returned an empty selection");
    }
    const ScreenRect bounds = parse_geometry(geometry);
    auto capture = processRunner_.run(
        {grimExecutable_, "-g", geometry, "-t", "ppm", "-"},
        std::chrono::seconds(30), kMaxCaptureBytes + 1024);
    if (capture.exitCode != 0) {
        capture_error("grim failed: " + capture.standardError);
    }
    return decode_ppm(capture.standardOutput, bounds);
}

}  // namespace dyslexia_reader::linux_platform
