#include "dyslexia_reader/linux/screen_capturer.hpp"

#include "dyslexia_reader/domain.hpp"

#include <gio/gio.h>

#include <array>
#include <charconv>
#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#ifdef DYSLEXIA_HAS_LEPTONICA
#include <allheaders.h>
#endif

namespace dyslexia_reader::linux_platform {
namespace {

constexpr std::size_t kMaxCapturePixels = 32U * 1024U * 1024U;
constexpr std::size_t kMaxCaptureBytes = kMaxCapturePixels * 4U;
constexpr auto kCaptureTimeout = std::chrono::minutes(5);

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

class TemporaryCaptureFile final {
public:
    TemporaryCaptureFile() {
        const char* runtimeDirectory = std::getenv("XDG_RUNTIME_DIR");
        if (runtimeDirectory != nullptr && runtimeDirectory[0] == '/' &&
            create_runtime_file(runtimeDirectory)) {
            return;
        }
        create_private_directory();
    }

    ~TemporaryCaptureFile() {
        if (!path_.empty()) {
            (void)::unlink(path_.c_str());
        }
        if (!directory_.empty()) {
            (void)::rmdir(directory_.c_str());
        }
    }

    TemporaryCaptureFile(const TemporaryCaptureFile&) = delete;
    TemporaryCaptureFile& operator=(const TemporaryCaptureFile&) = delete;

    const std::string& path() const noexcept { return path_; }

    void copy_from(const std::string& sourcePath) const {
        const int source = ::open(sourcePath.c_str(), O_RDONLY | O_CLOEXEC |
                                                          O_NOFOLLOW);
        if (source < 0) {
            capture_error("Could not open portal screenshot: " +
                          std::string(std::strerror(errno)));
        }
        struct stat sourceStatus {};
        if (::fstat(source, &sourceStatus) != 0) {
            const int error = errno;
            (void)::close(source);
            capture_error("Could not inspect portal screenshot: " +
                          std::string(std::strerror(error)));
        }
        if (!S_ISREG(sourceStatus.st_mode) || sourceStatus.st_size <= 0 ||
            static_cast<std::uint64_t>(sourceStatus.st_size) >
                kMaxCaptureBytes + 1024U * 1024U) {
            (void)::close(source);
            capture_error(
                "Portal screenshot is not a supported regular file");
        }
        const int destination =
            ::open(path_.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC | O_NOFOLLOW);
        if (destination < 0) {
            const int error = errno;
            (void)::close(source);
            capture_error("Could not prepare private screenshot file: " +
                          std::string(std::strerror(error)));
        }

        std::array<std::uint8_t, 16384> buffer{};
        std::size_t copied = 0;
        for (;;) {
            const ssize_t count = ::read(source, buffer.data(), buffer.size());
            if (count == 0) {
                break;
            }
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count < 0) {
                const int error = errno;
                (void)::close(source);
                (void)::close(destination);
                capture_error("Could not read portal screenshot: " +
                              std::string(std::strerror(error)));
            }
            const auto amount = static_cast<std::size_t>(count);
            if (amount > kMaxCaptureBytes + 1024U * 1024U - copied) {
                (void)::close(source);
                (void)::close(destination);
                capture_error("Portal screenshot exceeds the supported size");
            }
            copied += amount;
            std::size_t offset = 0;
            while (offset < amount) {
                const ssize_t written = ::write(
                    destination, buffer.data() + offset, amount - offset);
                if (written < 0 && errno == EINTR) {
                    continue;
                }
                if (written <= 0) {
                    const int error = errno;
                    (void)::close(source);
                    (void)::close(destination);
                    capture_error("Could not copy portal screenshot: " +
                                  std::string(std::strerror(error)));
                }
                offset += static_cast<std::size_t>(written);
            }
        }
        if (::close(source) != 0) {
            const int error = errno;
            (void)::close(destination);
            capture_error("Could not close portal screenshot: " +
                          std::string(std::strerror(error)));
        }
        if (::close(destination) != 0) {
            capture_error("Could not close private screenshot file: " +
                          std::string(std::strerror(errno)));
        }
    }

private:
    bool create_runtime_file(const std::string& runtimeDirectory) {
        std::string pattern =
            runtimeDirectory + "/dyslexia-reader-capture-XXXXXX";
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        const int descriptor = ::mkstemp(writable.data());
        if (descriptor < 0) {
            return false;
        }
        path_ = writable.data();
        if (::fchmod(descriptor, S_IRUSR | S_IWUSR) != 0) {
            const int error = errno;
            (void)::close(descriptor);
            (void)::unlink(path_.c_str());
            path_.clear();
            capture_error("Could not secure temporary screenshot file: " +
                          std::string(std::strerror(error)));
        }
        if (::close(descriptor) != 0) {
            const int error = errno;
            (void)::unlink(path_.c_str());
            path_.clear();
            capture_error("Could not close temporary screenshot file: " +
                          std::string(std::strerror(error)));
        }
        return true;
    }

    void create_private_directory() {
        std::string pattern =
            (std::filesystem::temp_directory_path() /
             "dyslexia-reader-XXXXXX")
                .string();
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        char* directory = ::mkdtemp(writable.data());
        if (directory == nullptr) {
            capture_error("Could not create a private screenshot directory: " +
                          std::string(std::strerror(errno)));
        }
        directory_ = directory;
        path_ = directory_ + "/capture";
        const int descriptor =
            ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                   S_IRUSR | S_IWUSR);
        if (descriptor < 0) {
            const int error = errno;
            (void)::rmdir(directory_.c_str());
            directory_.clear();
            capture_error("Could not create private screenshot file: " +
                          std::string(std::strerror(error)));
        }
        if (::close(descriptor) != 0) {
            const int error = errno;
            (void)::unlink(path_.c_str());
            (void)::rmdir(directory_.c_str());
            path_.clear();
            directory_.clear();
            capture_error("Could not close private screenshot file: " +
                          std::string(std::strerror(error)));
        }
    }

    std::string directory_;
    std::string path_;
};

CapturedImage decode_capture_file(const std::string& path) {
#ifdef DYSLEXIA_HAS_LEPTONICA
    std::error_code fileError;
    const auto fileSize = std::filesystem::file_size(path, fileError);
    if (fileError || fileSize == 0 ||
        fileSize > kMaxCaptureBytes + 1024U * 1024U) {
        capture_error("Captured screenshot is missing or exceeds the size limit");
    }
    PIX* source = pixRead(path.c_str());
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        const int error = errno;
        pixDestroy(&source);
        capture_error("Could not remove temporary screenshot file: " +
                      std::string(std::strerror(error)));
    }
    if (source == nullptr) {
        capture_error("Screenshot tool did not produce a readable image");
    }
    PIX* rgba = pixConvertTo32(source);
    pixDestroy(&source);
    if (rgba == nullptr) {
        capture_error("Could not convert captured screenshot pixels");
    }

    const l_int32 width = pixGetWidth(rgba);
    const l_int32 height = pixGetHeight(rgba);
    if (width <= 0 || height <= 0 ||
        static_cast<std::uint64_t>(width) *
                static_cast<std::uint64_t>(height) >
            kMaxCapturePixels) {
        pixDestroy(&rgba);
        capture_error("Captured screenshot is empty or exceeds 32 megapixels");
    }

    CapturedImage image;
    image.width = static_cast<std::uint32_t>(width);
    image.height = static_cast<std::uint32_t>(height);
    image.strideBytes = image.width * 4;
    image.pixelFormat = PixelFormat::Rgba8;
    image.desktopBounds = {0, 0, width, height};
    image.pixels.resize(static_cast<std::size_t>(width) *
                        static_cast<std::size_t>(height) * 4U);
    for (l_int32 y = 0; y < height; ++y) {
        for (l_int32 x = 0; x < width; ++x) {
            l_uint32 pixel = 0;
            l_int32 red = 0;
            l_int32 green = 0;
            l_int32 blue = 0;
            if (pixGetPixel(rgba, x, y, &pixel) != 0) {
                pixDestroy(&rgba);
                capture_error("Could not read captured screenshot pixels");
            }
            extractRGBValues(pixel, &red, &green, &blue);
            const std::size_t offset =
                (static_cast<std::size_t>(y) *
                     static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)) *
                4U;
            image.pixels[offset] = static_cast<std::uint8_t>(red);
            image.pixels[offset + 1] = static_cast<std::uint8_t>(green);
            image.pixels[offset + 2] = static_cast<std::uint8_t>(blue);
            image.pixels[offset + 3] = 255;
        }
    }
    pixDestroy(&rgba);
    return image;
#else
    (void)path;
    capture_error(
        "File-based screen capture requires the Leptonica image decoder");
#endif
}

enum class CaptureAttemptKind {
    Failed,
    Cancelled,
    Captured
};

struct CaptureAttempt {
    CaptureAttemptKind kind = CaptureAttemptKind::Failed;
    std::optional<CapturedImage> image;
};

CaptureAttempt capture_file_with_tool(
    IProcessRunner& processRunner,
    const std::vector<std::string>& arguments,
    const TemporaryCaptureFile& temporaryFile, bool selector) {
    ProcessResult result;
    try {
        result = processRunner.run(arguments, kCaptureTimeout, 4096);
    } catch (const ReaderError&) {
        return {};
    }
    if (result.spawnError != 0 || result.timedOut) {
        return {};
    }
    if (selector && result.exitCode == 1) {
        return {CaptureAttemptKind::Cancelled, std::nullopt};
    }
    if (result.exitCode != 0) {
        return {};
    }
    try {
        return {CaptureAttemptKind::Captured,
                decode_capture_file(temporaryFile.path())};
    } catch (const ReaderError&) {
        return {};
    }
}

struct PortalResponse {
    GMainLoop* loop = nullptr;
    guint32 responseCode = 2;
    GVariant* results = nullptr;
    bool received = false;
};

void on_portal_response(GDBusConnection*, const gchar*, const gchar*,
                        const gchar*, const gchar*, GVariant* parameters,
                        gpointer userData) {
    auto& response = *static_cast<PortalResponse*>(userData);
    g_variant_get(parameters, "(u@a{sv})", &response.responseCode,
                  &response.results);
    response.received = true;
    g_main_loop_quit(response.loop);
}

gboolean on_portal_timeout(gpointer userData) {
    auto& response = *static_cast<PortalResponse*>(userData);
    g_main_loop_quit(response.loop);
    return G_SOURCE_REMOVE;
}

std::optional<std::string> screenshot_portal_uri() {
    GError* error = nullptr;
    GDBusConnection* connection =
        g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (connection == nullptr) {
        const std::string message =
            error != nullptr ? error->message : "session bus is unavailable";
        g_clear_error(&error);
        capture_error("Could not connect to XDG Desktop Portal: " + message);
    }

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "interactive",
                          g_variant_new_boolean(TRUE));
    g_variant_builder_add(&options, "{sv}", "modal",
                          g_variant_new_boolean(TRUE));
    const std::string token =
        "dyslexia_reader_" + std::to_string(::getpid()) + "_" +
        std::to_string(g_get_monotonic_time());
    g_variant_builder_add(&options, "{sv}", "handle_token",
                          g_variant_new_string(token.c_str()));

    GVariant* methodReply = g_dbus_connection_call_sync(
        connection, "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Screenshot", "Screenshot",
        g_variant_new("(s@a{sv})", "", g_variant_builder_end(&options)),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &error);
    if (methodReply == nullptr) {
        const std::string message =
            error != nullptr ? error->message : "portal request failed";
        g_clear_error(&error);
        g_object_unref(connection);
        capture_error("XDG Desktop Portal screenshot failed: " + message);
    }

    const gchar* requestPath = nullptr;
    g_variant_get(methodReply, "(&o)", &requestPath);
    const std::string requestPathValue(requestPath);
    g_variant_unref(methodReply);

    PortalResponse response;
    response.loop = g_main_loop_new(nullptr, FALSE);
    const guint subscription = g_dbus_connection_signal_subscribe(
        connection, "org.freedesktop.portal.Desktop",
        "org.freedesktop.portal.Request", "Response",
        requestPathValue.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        on_portal_response, &response, nullptr);
    GSource* timeout = g_timeout_source_new_seconds(300);
    g_source_set_callback(timeout, on_portal_timeout, &response, nullptr);
    g_source_attach(timeout, g_main_loop_get_context(response.loop));
    g_main_loop_run(response.loop);
    g_source_destroy(timeout);
    g_source_unref(timeout);
    g_dbus_connection_signal_unsubscribe(connection, subscription);

    std::optional<std::string> uri;
    if (response.responseCode == 0 && response.results != nullptr) {
        const gchar* value = nullptr;
        if (g_variant_lookup(response.results, "uri", "&s", &value) &&
            value != nullptr) {
            uri = value;
        }
    }
    if (response.results != nullptr) {
        g_variant_unref(response.results);
    }
    g_main_loop_unref(response.loop);
    g_object_unref(connection);
    if (!response.received) {
        capture_error("XDG Desktop Portal screenshot timed out");
    }
    return uri;
}

std::string local_path_from_uri(const std::string& uri) {
    GError* error = nullptr;
    gchar* path = g_filename_from_uri(uri.c_str(), nullptr, &error);
    if (path == nullptr) {
        const std::string message =
            error != nullptr ? error->message : "invalid screenshot URI";
        g_clear_error(&error);
        capture_error("XDG Desktop Portal returned an invalid screenshot URI: " +
                      message);
    }
    std::string result(path);
    g_free(path);
    return result;
}

std::optional<std::string> system_environment(std::string_view name) {
    const std::string key(name);
    const char* value = std::getenv(key.c_str());
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    return std::string(value);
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

LinuxScreenCapturer::LinuxScreenCapturer(
    IProcessRunner& processRunner, IScreenshotPortal& portal,
    EnvironmentLookup environment)
    : processRunner_(processRunner), portal_(portal),
      environment_(environment ? std::move(environment) : system_environment) {}

std::optional<CapturedImage> LinuxScreenCapturer::capture_selection() {
    std::vector<std::string> failures;
    const auto attempt_selector =
        [this, &failures](const std::vector<std::string>& arguments) {
            TemporaryCaptureFile output;
            auto command = arguments;
            command.push_back(output.path());
            const auto result =
                capture_file_with_tool(processRunner_, command, output, true);
            if (result.kind == CaptureAttemptKind::Cancelled) {
                return CaptureAttempt{CaptureAttemptKind::Cancelled,
                                      std::nullopt};
            }
            if (result.kind == CaptureAttemptKind::Captured) {
                return result;
            }
            failures.push_back(arguments.front());
            return CaptureAttempt{};
        };
    const auto attempt_grim_slurp = [this, &failures]() {
        ProcessResult selection;
        try {
            selection = processRunner_.run({"slurp"}, kCaptureTimeout, 4096);
        } catch (const ReaderError&) {
            failures.emplace_back("slurp");
            return CaptureAttempt{};
        }
        if (selection.spawnError != 0 || selection.timedOut) {
            failures.emplace_back("slurp");
            return CaptureAttempt{};
        }
        if (selection.exitCode == 1 && selection.standardOutput.empty()) {
            return CaptureAttempt{CaptureAttemptKind::Cancelled,
                                  std::nullopt};
        }
        if (selection.exitCode != 0) {
            failures.emplace_back("slurp");
            return CaptureAttempt{};
        }
        try {
            const std::string geometryText(selection.standardOutput.begin(),
                                           selection.standardOutput.end());
            const std::string geometry = trim_ascii(geometryText);
            if (geometry.empty()) {
                capture_error("slurp returned an empty selection");
            }
            (void)parse_geometry(geometry);
            TemporaryCaptureFile output;
            return capture_file_with_tool(
                processRunner_, {"grim", "-g", geometry, output.path()},
                output, false);
        } catch (const ReaderError&) {
            failures.emplace_back("grim");
            return CaptureAttempt{};
        }
    };

    const auto wayland = environment_("WAYLAND_DISPLAY");
    const auto display = environment_("DISPLAY");
    if (wayland && !wayland->empty()) {
        auto result = attempt_grim_slurp();
        if (result.kind == CaptureAttemptKind::Cancelled ||
            result.kind == CaptureAttemptKind::Captured) {
            return result.image;
        }
    } else if (display && !display->empty()) {
        auto result = attempt_selector({"maim", "-s"});
        if (result.kind == CaptureAttemptKind::Cancelled ||
            result.kind == CaptureAttemptKind::Captured) {
            return result.image;
        }
    }

    for (const auto& arguments :
         {std::vector<std::string>{"spectacle", "--region", "--background",
                                   "--nonotify", "--output"},
          std::vector<std::string>{"gnome-screenshot", "--area", "--file"}}) {
        TemporaryCaptureFile output;
        auto command = arguments;
        command.push_back(output.path());
        const auto result =
            capture_file_with_tool(processRunner_, command, output, true);
        if (result.kind == CaptureAttemptKind::Cancelled ||
            result.kind == CaptureAttemptKind::Captured) {
            return result.image;
        }
        failures.push_back(arguments.front());
    }

    try {
        if (auto image = portal_.capture_selection()) {
            return image;
        }
        return std::nullopt;
    } catch (const ReaderError& error) {
        std::string message = "All screen capture providers failed";
        for (const auto& failure : failures) {
            message += " -> " + failure;
        }
        message += " -> XDG Desktop Portal: ";
        message += error.what();
        capture_error(message);
    }
}

std::optional<CapturedImage> GioScreenshotPortal::capture_selection() {
    const auto uri = screenshot_portal_uri();
    if (!uri) {
        return std::nullopt;
    }
    TemporaryCaptureFile privateFile;
    privateFile.copy_from(local_path_from_uri(*uri));
    return decode_capture_file(privateFile.path());
}

}  // namespace dyslexia_reader::linux_platform
