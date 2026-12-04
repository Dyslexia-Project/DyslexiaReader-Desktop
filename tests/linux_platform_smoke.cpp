#include "dyslexia_reader/linux/process.hpp"
#include "dyslexia_reader/linux/screen_capturer.hpp"
#include "dyslexia_reader/linux/speech_dispatcher_engine.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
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
        CHECK(next_ < results_.size());
        return std::move(results_[next_++]);
    }

    std::vector<std::vector<std::string>> calls;

private:
    std::vector<dyslexia_reader::linux_platform::ProcessResult> results_;
    std::size_t next_ = 0;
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

}  // namespace

int main() {
    test_process_runner();
    test_screenshot_adapter();
    test_speech_adapter_contract();
    std::cout << "linux_platform_smoke: all checks passed\n";
    return 0;
}
