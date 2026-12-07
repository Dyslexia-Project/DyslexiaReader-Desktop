#include "dyslexia_reader/linux/process.hpp"

#include "dyslexia_reader/domain.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <string_view>

extern char** environ;

namespace dyslexia_reader::linux_platform {
namespace {

class FileDescriptor final {
public:
    FileDescriptor() = default;
    explicit FileDescriptor(int descriptor) : descriptor_(descriptor) {}
    ~FileDescriptor() { reset(); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept
        : descriptor_(other.descriptor_) {
        other.descriptor_ = -1;
    }
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) {
            reset(other.descriptor_);
            other.descriptor_ = -1;
        }
        return *this;
    }

    int get() const noexcept { return descriptor_; }
    int release() noexcept {
        const int descriptor = descriptor_;
        descriptor_ = -1;
        return descriptor;
    }
    void reset(int next = -1) noexcept {
        if (descriptor_ >= 0) {
            ::close(descriptor_);
        }
        descriptor_ = next;
    }

private:
    int descriptor_ = -1;
};

class ChildProcess final {
public:
    explicit ChildProcess(pid_t child) : child_(child) {}
    ~ChildProcess() {
        if (!reaped_) {
            ::kill(-child_, SIGKILL);
            while (::waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
    }
    void mark_reaped() noexcept { reaped_ = true; }

private:
    pid_t child_;
    bool reaped_ = false;
};

[[noreturn]] void process_error(const std::string& operation, int error) {
    throw ReaderError(ReaderErrorCode::CaptureFailed,
                      operation + ": " + std::strerror(error));
}

void make_pipe(FileDescriptor& readEnd, FileDescriptor& writeEnd) {
    int descriptors[2]{};
    if (::pipe(descriptors) != 0) {
        process_error("Creating subprocess pipe", errno);
    }
    readEnd.reset(descriptors[0]);
    writeEnd.reset(descriptors[1]);
    for (const int descriptor : descriptors) {
        const int flags = ::fcntl(descriptor, F_GETFD);
        if (flags < 0 ||
            ::fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) != 0) {
            process_error("Configuring subprocess pipe", errno);
        }
    }
}

void set_nonblocking(int descriptor) {
    const int flags = ::fcntl(descriptor, F_GETFL);
    if (flags < 0 || ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) != 0) {
        process_error("Configuring subprocess output", errno);
    }
}

bool drain(FileDescriptor& descriptor, std::vector<std::uint8_t>* bytes,
           std::string* text, std::size_t maximum, bool& exceeded) {
    std::array<char, 8192> buffer{};
    bool closed = false;
    for (;;) {
        const ssize_t count =
            ::read(descriptor.get(), buffer.data(), buffer.size());
        if (count > 0) {
            const auto amount = static_cast<std::size_t>(count);
            if (bytes != nullptr) {
                if (amount > maximum - bytes->size()) {
                    exceeded = true;
                } else {
                    const auto* start =
                        reinterpret_cast<const std::uint8_t*>(buffer.data());
                    bytes->insert(bytes->end(), start, start + amount);
                }
            } else if (text != nullptr && text->size() < maximum) {
                const std::size_t keep =
                    std::min(amount, maximum - text->size());
                text->append(buffer.data(), keep);
            }
            continue;
        }
        if (count == 0) {
            descriptor.reset();
            closed = true;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        process_error("Reading subprocess output", errno);
    }
    return closed;
}

}  // namespace

ProcessResult PosixProcessRunner::run(
    const std::vector<std::string>& arguments,
    std::chrono::milliseconds timeout, std::size_t maxStandardOutputBytes) {
    if (arguments.empty() || arguments.front().empty() ||
        timeout <= std::chrono::milliseconds::zero() ||
        maxStandardOutputBytes == 0 ||
        timeout.count() > std::numeric_limits<int>::max()) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Subprocess arguments or limits are invalid");
    }
    for (const auto& argument : arguments) {
        if (argument.find('\0') != std::string::npos) {
            throw ReaderError(ReaderErrorCode::CaptureFailed,
                              "Subprocess arguments cannot contain NUL bytes");
        }
    }

    FileDescriptor stdoutRead;
    FileDescriptor stdoutWrite;
    FileDescriptor stderrRead;
    FileDescriptor stderrWrite;
    make_pipe(stdoutRead, stdoutWrite);
    make_pipe(stderrRead, stderrWrite);
    FileDescriptor nullInput(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    if (nullInput.get() < 0) {
        process_error("Opening /dev/null", errno);
    }

    posix_spawn_file_actions_t actions;
    int spawnError = ::posix_spawn_file_actions_init(&actions);
    if (spawnError != 0) {
        process_error("Initializing subprocess actions", spawnError);
    }
    const auto destroyActions = [&actions] {
        ::posix_spawn_file_actions_destroy(&actions);
    };
    spawnError = ::posix_spawn_file_actions_adddup2(
        &actions, nullInput.get(), STDIN_FILENO);
    if (spawnError == 0) {
        spawnError = ::posix_spawn_file_actions_adddup2(
            &actions, stdoutWrite.get(), STDOUT_FILENO);
    }
    if (spawnError == 0) {
        spawnError = ::posix_spawn_file_actions_adddup2(
            &actions, stderrWrite.get(), STDERR_FILENO);
    }
    for (const int descriptor :
         {stdoutRead.get(), stdoutWrite.get(), stderrRead.get(),
          stderrWrite.get(), nullInput.get()}) {
        if (spawnError == 0 && descriptor > STDERR_FILENO) {
            spawnError =
                ::posix_spawn_file_actions_addclose(&actions, descriptor);
        }
    }
    if (spawnError != 0) {
        destroyActions();
        process_error("Configuring subprocess actions", spawnError);
    }

    posix_spawnattr_t attributes;
    spawnError = ::posix_spawnattr_init(&attributes);
    if (spawnError != 0) {
        destroyActions();
        process_error("Initializing subprocess attributes", spawnError);
    }
    spawnError = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    if (spawnError == 0) {
        spawnError = ::posix_spawnattr_setpgroup(&attributes, 0);
    }
    if (spawnError != 0) {
        ::posix_spawnattr_destroy(&attributes);
        destroyActions();
        process_error("Configuring subprocess process group", spawnError);
    }

    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument : arguments) {
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    pid_t child = -1;
    spawnError = ::posix_spawnp(&child, argv[0], &actions, &attributes,
                                argv.data(), environ);
    ::posix_spawnattr_destroy(&attributes);
    destroyActions();
    if (spawnError != 0) {
        ProcessResult result;
        result.spawnError = spawnError;
        result.standardError = std::strerror(spawnError);
        return result;
    }
    ChildProcess childProcess(child);

    stdoutWrite.reset();
    stderrWrite.reset();
    nullInput.reset();
    set_nonblocking(stdoutRead.get());
    set_nonblocking(stderrRead.get());

    ProcessResult result;
    bool outputExceeded = false;
    bool childExited = false;
    int childStatus = 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!childExited || stdoutRead.get() >= 0 || stderrRead.get() >= 0) {
        if (!childExited) {
            const pid_t waited = ::waitpid(child, &childStatus, WNOHANG);
            if (waited == child) {
                childExited = true;
                childProcess.mark_reaped();
            } else if (waited < 0 && errno != EINTR) {
                process_error("Waiting for subprocess", errno);
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (!result.timedOut && now >= deadline &&
            (!childExited || stdoutRead.get() >= 0 ||
             stderrRead.get() >= 0)) {
            result.timedOut = true;
            ::kill(-child, SIGKILL);
        }
        if (outputExceeded) {
            ::kill(-child, SIGKILL);
        }

        std::array<pollfd, 2> pollDescriptors{};
        nfds_t count = 0;
        if (stdoutRead.get() >= 0) {
            pollDescriptors[count++] = {stdoutRead.get(), POLLIN | POLLHUP, 0};
        }
        if (stderrRead.get() >= 0) {
            pollDescriptors[count++] = {stderrRead.get(), POLLIN | POLLHUP, 0};
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now);
        const int waitMilliseconds =
            childExited || result.timedOut || outputExceeded
                ? 10
                : static_cast<int>(
                      std::clamp<std::int64_t>(remaining.count(), 0, 25));
        const int polled =
            ::poll(pollDescriptors.data(), count, waitMilliseconds);
        if (polled < 0 && errno != EINTR) {
            process_error("Waiting for subprocess output", errno);
        }
        if (stdoutRead.get() >= 0) {
            (void)drain(stdoutRead, &result.standardOutput, nullptr,
                        maxStandardOutputBytes, outputExceeded);
        }
        if (stderrRead.get() >= 0) {
            (void)drain(stderrRead, nullptr, &result.standardError,
                        64U * 1024U, outputExceeded);
        }
        if ((result.timedOut || outputExceeded) && !childExited) {
            const pid_t waited = ::waitpid(child, &childStatus, WNOHANG);
            if (waited == child) {
                childExited = true;
                childProcess.mark_reaped();
            }
        }
    }

    if (!childExited) {
        pid_t waited;
        do {
            waited = ::waitpid(child, &childStatus, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            process_error("Waiting for subprocess", errno);
        }
        childProcess.mark_reaped();
    }
    if (outputExceeded) {
        throw ReaderError(ReaderErrorCode::CaptureFailed,
                          "Subprocess output exceeded configured limits");
    }
    if (WIFEXITED(childStatus)) {
        result.exitCode = WEXITSTATUS(childStatus);
    } else if (WIFSIGNALED(childStatus)) {
        result.exitCode = 128 + WTERMSIG(childStatus);
    }
    return result;
}

}  // namespace dyslexia_reader::linux_platform
