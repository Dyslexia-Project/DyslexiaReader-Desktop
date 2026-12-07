#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dyslexia_reader::linux_platform {

struct ProcessResult {
    int exitCode = -1;
    bool timedOut = false;
    std::vector<std::uint8_t> standardOutput;
    std::string standardError;
    int spawnError = 0;
};

class IProcessRunner {
public:
    virtual ~IProcessRunner() = default;
    virtual ProcessResult run(
        const std::vector<std::string>& arguments,
        std::chrono::milliseconds timeout,
        std::size_t maxStandardOutputBytes) = 0;
};

class PosixProcessRunner final : public IProcessRunner {
public:
    ProcessResult run(const std::vector<std::string>& arguments,
                      std::chrono::milliseconds timeout,
                      std::size_t maxStandardOutputBytes) override;
};

}  // namespace dyslexia_reader::linux_platform
