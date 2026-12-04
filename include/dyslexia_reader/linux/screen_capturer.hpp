#pragma once

#include "dyslexia_reader/interfaces.hpp"
#include "dyslexia_reader/linux/process.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dyslexia_reader::linux_platform {

class IScreenshotPortal {
public:
    virtual ~IScreenshotPortal() = default;
    virtual std::optional<CapturedImage> capture_selection() = 0;
};

class GioScreenshotPortal final : public IScreenshotPortal {
public:
    std::optional<CapturedImage> capture_selection() override;
};

using EnvironmentLookup =
    std::function<std::optional<std::string>(std::string_view)>;

class LinuxScreenCapturer final : public IScreenCapturer {
public:
    LinuxScreenCapturer(IProcessRunner& processRunner,
                        IScreenshotPortal& portal,
                        EnvironmentLookup environment = {});

    std::optional<CapturedImage> capture_selection() override;

private:
    IProcessRunner& processRunner_;
    IScreenshotPortal& portal_;
    EnvironmentLookup environment_;
};

class GrimSlurpScreenCapturer final : public IScreenCapturer {
public:
    explicit GrimSlurpScreenCapturer(IProcessRunner& processRunner,
                                     std::string slurpExecutable = "slurp",
                                     std::string grimExecutable = "grim");

    std::optional<CapturedImage> capture_selection() override;

private:
    IProcessRunner& processRunner_;
    std::string slurpExecutable_;
    std::string grimExecutable_;
};

}  // namespace dyslexia_reader::linux_platform
