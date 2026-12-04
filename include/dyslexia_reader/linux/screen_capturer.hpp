#pragma once

#include "dyslexia_reader/interfaces.hpp"
#include "dyslexia_reader/linux/process.hpp"

#include <string>

namespace dyslexia_reader::linux_platform {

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
