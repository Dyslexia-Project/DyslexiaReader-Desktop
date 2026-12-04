#include "dyslexia_reader/linux/process.hpp"
#include "dyslexia_reader/linux/profile_store.hpp"
#include "dyslexia_reader/linux/screen_capturer.hpp"
#include "dyslexia_reader/linux/speech_dispatcher_engine.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sys/stat.h>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                     \
            std::cerr << "CHECK failed: " #condition << " at " << __FILE__     \
                      << ":" << __LINE__ << std::endl;                        \
            std::exit(1);                                                      \
        }                                                                      \
    } while (false)

namespace {

class FakeProcessRunner final
    : public dyslexia_reader::linux_platform::IProcessRunner {
public:
    explicit FakeProcessRunner(
        std::vector<dyslexia_reader::linux_platform::ProcessResult> results)
        : results_(std::move(results)) {}

    dyslexia_reader::linux_platform::ProcessResult run(
        const std::vector<std::string>& arguments, std::chrono::milliseconds,
        std::size_t) override {
        calls.push_back(arguments);
        if (!arguments.empty() &&
            arguments.back().find("dyslexia-reader-") != std::string::npos) {
            struct stat status {};
            if (::stat(arguments.back().c_str(), &status) == 0) {
                outputModes.push_back(status.st_mode & 0777);
            }
        }
        CHECK(next_ < results_.size());
        return std::move(results_[next_++]);
    }

    std::vector<std::vector<std::string>> calls;
    std::vector<mode_t> outputModes;

private:
    std::vector<dyslexia_reader::linux_platform::ProcessResult> results_;
    std::size_t next_ = 0;
};

class FakeScreenshotPortal final
    : public dyslexia_reader::linux_platform::IScreenshotPortal {
public:
    std::optional<dyslexia_reader::CapturedImage> capture_selection() override {
        ++calls;
        if (cancelled) {
            return std::nullopt;
        }
        dyslexia_reader::CapturedImage image;
        image.width = 1;
        image.height = 1;
        image.strideBytes = 4;
        image.pixelFormat = dyslexia_reader::PixelFormat::Rgba8;
        image.pixels = {12, 34, 56, 255};
        return image;
    }

    int calls = 0;
    bool cancelled = false;
};

class FakeSpeechEngine final : public dyslexia_reader::ISpeechEngine {
public:
    std::vector<dyslexia_reader::VoiceInfo> voices() const override {
        if (failVoices) {
            throw dyslexia_reader::ReaderError(
                dyslexia_reader::ReaderErrorCode::SpeechUnavailable,
                "provider unavailable");
        }
        return availableVoices;
    }

    dyslexia_reader::SpeechCapabilities capabilities() const override {
        return reportedCapabilities;
    }

    void start(const dyslexia_reader::SpeechRequest& request,
               dyslexia_reader::SpeechEventHandler) override {
        ++startCalls;
        lastRequest = request;
        if (failStart) {
            throw dyslexia_reader::ReaderError(
                dyslexia_reader::ReaderErrorCode::SpeechUnavailable,
                "provider failed to start");
        }
    }

    void pause() override {}
    void resume() override {}
    void stop() override {}
    void set_rate(float rate) override { lastRate = rate; }

    std::vector<dyslexia_reader::VoiceInfo> availableVoices;
    dyslexia_reader::SpeechCapabilities reportedCapabilities;
    mutable bool failVoices = false;
    bool failStart = false;
    int startCalls = 0;
    float lastRate = 1.0F;
    dyslexia_reader::SpeechRequest lastRequest;
};

std::vector<std::uint8_t> as_bytes(const std::string& value) {
    return {value.begin(), value.end()};
}

void test_process_runner() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::linux_platform;
    PosixProcessRunner runner;
    const auto literal = runner.run(
        {"/usr/bin/printf", "literal:%s", "$HOME; do-not-run"},
        std::chrono::seconds(2), 128);
    CHECK(literal.exitCode == 0);
    CHECK(std::string(literal.standardOutput.begin(),
                      literal.standardOutput.end()) ==
          "literal:$HOME; do-not-run");

    const auto timeout =
        runner.run({"/bin/sleep", "1"}, std::chrono::milliseconds(30), 128);
    CHECK(timeout.timedOut);

    const auto descendantTimeout = runner.run(
        {"/bin/sh", "-c", "(sleep 5) & exit 0"},
        std::chrono::milliseconds(30), 128);
    CHECK(descendantTimeout.timedOut);

    bool rejectedOversizedOutput = false;
    try {
        (void)runner.run({"/usr/bin/printf", "%1000s", "x"},
                         std::chrono::seconds(2), 32);
    } catch (const ReaderError& error) {
        rejectedOversizedOutput =
            error.code() == ReaderErrorCode::CaptureFailed;
    }
    CHECK(rejectedOversizedOutput);
}

void test_screenshot_adapter() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::linux_platform;
    const std::string ppmHeader = "P6\n2 1\n255\n";
    auto ppm = as_bytes(ppmHeader);
    ppm.insert(ppm.end(), {1, 2, 3, 4, 5, 6});
    FakeProcessRunner runner({
        {0, false, as_bytes("-1920,12 2x1\n"), ""},
        {0, false, ppm, ""},
    });
    GrimSlurpScreenCapturer capturer(runner, "test-slurp", "test-grim");
    const auto capture = capturer.capture_selection();
    CHECK(capture.has_value());
    CHECK(capture->width == 2);
    CHECK(capture->height == 1);
    CHECK(capture->pixelFormat == PixelFormat::Rgba8);
    CHECK(capture->desktopBounds.x == -1920);
    CHECK(capture->desktopBounds.y == 12);
    CHECK(capture->pixels ==
          (std::vector<std::uint8_t>{1, 2, 3, 255, 4, 5, 6, 255}));
    CHECK(runner.calls.size() == 2);
    CHECK(runner.calls[0] ==
          (std::vector<std::string>{"test-slurp"}));
    CHECK(runner.calls[1] ==
          (std::vector<std::string>{"test-grim", "-g", "-1920,12 2x1",
                                    "-t", "ppm", "-"}));

    FakeProcessRunner cancelledRunner({{1, false, {}, ""}});
    GrimSlurpScreenCapturer cancelled(cancelledRunner, "slurp", "grim");
    CHECK(!cancelled.capture_selection().has_value());
}

void test_capture_fallback_order() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::linux_platform;
    const auto env = [](bool wayland) {
        return [wayland](std::string_view name)
                   -> std::optional<std::string> {
            if (name == "WAYLAND_DISPLAY" && wayland) {
                return "wayland-test";
            }
            if (name == "DISPLAY" && !wayland) {
                return ":0";
            }
            return std::nullopt;
        };
    };

    FakeProcessRunner waylandRunner({
        {0, false, as_bytes("-10,20 2x2\n"), ""},
        {-1, false, {}, "No such file or directory", ENOENT},
        {-1, false, {}, "No such file or directory", ENOENT},
        {-1, false, {}, "No such file or directory", ENOENT},
    });
    FakeScreenshotPortal waylandPortal;
    LinuxScreenCapturer wayland(waylandRunner, waylandPortal, env(true));
    const auto waylandImage = wayland.capture_selection();
    CHECK(waylandImage.has_value());
    CHECK(waylandPortal.calls == 1);
    CHECK(waylandRunner.calls.size() == 4);
    CHECK(waylandRunner.calls[0] == (std::vector<std::string>{"slurp"}));
    CHECK(waylandRunner.calls[1][0] == "grim");
    CHECK(waylandRunner.calls[1][1] == "-g");
    CHECK(waylandRunner.calls[1][2] == "-10,20 2x2");
    CHECK(waylandRunner.calls[2][0] == "spectacle");
    CHECK(waylandRunner.calls[3][0] == "gnome-screenshot");
    CHECK(waylandRunner.outputModes.size() == 3);
    for (const mode_t mode : waylandRunner.outputModes) {
        CHECK(mode == 0600);
    }

    FakeProcessRunner x11Runner({
        {-1, false, {}, "No such file or directory", ENOENT},
        {-1, false, {}, "No such file or directory", ENOENT},
        {-1, false, {}, "No such file or directory", ENOENT},
    });
    FakeScreenshotPortal x11Portal;
    LinuxScreenCapturer x11(x11Runner, x11Portal, env(false));
    CHECK(x11.capture_selection().has_value());
    CHECK(x11Runner.calls.size() == 3);
    CHECK(x11Runner.calls[0][0] == "maim");
    CHECK(x11Runner.calls[1][0] == "spectacle");
    CHECK(x11Runner.calls[2][0] == "gnome-screenshot");
    CHECK(x11Portal.calls == 1);

    FakeProcessRunner cancelledRunner({{1, false, {}, ""}});
    FakeScreenshotPortal cancelledPortal;
    LinuxScreenCapturer cancelled(cancelledRunner, cancelledPortal, env(true));
    CHECK(!cancelled.capture_selection().has_value());
    CHECK(cancelledRunner.calls.size() == 1);
    CHECK(cancelledPortal.calls == 0);
}

void test_speech_adapter_contract() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::linux_platform;
    SpeechDispatcherSpeechEngine engine;
    const auto capabilities = engine.capabilities();
    CHECK(capabilities.pauseResume);
    CHECK(!capabilities.wordTiming);
    CHECK(!capabilities.sentenceTiming);

    bool rejectedEmptyText = false;
    try {
        engine.start(SpeechRequest{}, {});
    } catch (const ReaderError& error) {
        rejectedEmptyText =
            error.code() == ReaderErrorCode::SpeechUnavailable;
    }
    CHECK(rejectedEmptyText);
}

void test_speech_dispatcher_fallback() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::linux_platform;

    auto unavailableDispatcher = std::make_unique<FakeSpeechEngine>();
    unavailableDispatcher->failVoices = true;
    auto fallback = std::make_unique<FakeSpeechEngine>();
    auto* fallbackObserver = fallback.get();
    fallback->availableVoices = {{"en", "English", "en"},
                                 {"ro", "Romanian", "ro"}};
    fallback->reportedCapabilities = {true, true, true};
    LinuxSpeechEngine unavailable(std::move(unavailableDispatcher),
                                  std::move(fallback));
    CHECK(unavailable.voices().size() == 2);
    CHECK(unavailable.capabilities().wordTiming);

    auto dispatcher = std::make_unique<FakeSpeechEngine>();
    dispatcher->availableVoices = {{"default", "Default", "en"}};
    dispatcher->failStart = true;
    auto secondFallback = std::make_unique<FakeSpeechEngine>();
    auto* secondFallbackObserver = secondFallback.get();
    secondFallback->availableVoices = {{"en", "English", "en"},
                                       {"ro", "Romanian", "ro"}};
    LinuxSpeechEngine failsToOpen(std::move(dispatcher),
                                  std::move(secondFallback));
    SpeechRequest request;
    request.text = u"A sentence.";
    request.voiceId = "Romanian";
    request.rate = 1.5F;
    failsToOpen.start(request, {});
    CHECK(fallbackObserver->startCalls == 0);
    CHECK(secondFallbackObserver->startCalls == 1);
    CHECK(secondFallbackObserver->lastRequest.voiceId == "ro");
    CHECK(secondFallbackObserver->lastRequest.rate == 1.5F);
}

void test_xdg_profile_storage() {
    using namespace dyslexia_reader;
    using namespace dyslexia_reader::linux_platform;

    const auto root = std::filesystem::temp_directory_path() /
                      ("dyslexia-reader-profile-test-" +
                       std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(root);
    const auto env = [root](std::string_view name)
                         -> std::optional<std::string> {
        if (name == "XDG_CONFIG_HOME") {
            return (root / "xdg").string();
        }
        if (name == "HOME") {
            return (root / "home").string();
        }
        return std::nullopt;
    };

    XdgProfileStore profileStore(env);
    const auto expectedDirectory = root / "xdg" / "dyslexia-reader";
    CHECK(profileStore.profile_path() ==
          expectedDirectory / "reading-profile.json");
    CHECK(!profileStore.load().has_value());
    ReadingProfile profile;
    profileStore.save(profile);
    CHECK(std::filesystem::is_directory(expectedDirectory));
    const auto loaded = profileStore.load();
    CHECK(loaded.has_value());
    CHECK(loaded->fontFamily == profile.fontFamily);

    ReadingProfile invalid = profile;
    invalid.fontSizePt = 99;
    bool rejectedInvalidProfile = false;
    try {
        profileStore.save(invalid);
    } catch (const ReaderError& error) {
        rejectedInvalidProfile =
            error.code() == ReaderErrorCode::InvalidProfile;
    }
    CHECK(rejectedInvalidProfile);

    XdgSettingsStore settingsStore(env);
    CHECK(settingsStore.settings_path() ==
          expectedDirectory / "settings.json");
    ApplicationSettings settings;
    settings.mode = ReaderMode::Focus;
    settingsStore.save(settings);
    const auto loadedSettings = settingsStore.load();
    CHECK(loadedSettings.has_value());
    CHECK(loadedSettings->mode == ReaderMode::Focus);
    CHECK(settingsStore.settings_path() != profileStore.profile_path());

    const auto fallbackEnv = [root](std::string_view name)
                                  -> std::optional<std::string> {
        if (name == "XDG_CONFIG_HOME") {
            return "relative/path";
        }
        if (name == "HOME") {
            return (root / "home").string();
        }
        return std::nullopt;
    };
    CHECK(XdgProfileStore::resolve_profile_path(fallbackEnv) ==
          root / "home" / ".config" / "dyslexia-reader" /
              "reading-profile.json");
    std::filesystem::remove_all(root);
}

}  // namespace

int main() {
    test_process_runner();
    test_screenshot_adapter();
    test_capture_fallback_order();
    test_speech_adapter_contract();
    test_speech_dispatcher_fallback();
    test_xdg_profile_storage();
    std::cout << "linux_platform_smoke: all checks passed\n";
    return 0;
}
