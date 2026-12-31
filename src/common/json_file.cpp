#include "json_file.hpp"

#include "dyslexia_reader/domain.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dyslexia_reader::common::detail {
namespace {

constexpr std::size_t kMaxJsonBytes = 1024U * 1024U;

[[noreturn]] void io_error(const char* operation, const std::string& reason) {
    throw ReaderError(ReaderErrorCode::CacheFailed,
                      std::string(operation) + ": " + reason);
}

#ifndef _WIN32
void write_all(int fd, const std::string& contents) {
    std::size_t offset = 0;
    while (offset < contents.size()) {
        const ssize_t written =
            ::write(fd, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            io_error("Writing JSON file", std::strerror(errno));
        }
        offset += static_cast<std::size_t>(written);
    }
}
#endif

}  // namespace

std::string read_json_file(const std::filesystem::path& path) {
#ifdef _WIN32
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        io_error("Opening JSON file", path.string());
    }
    std::string contents((std::istreambuf_iterator<char>(input)),
                         std::istreambuf_iterator<char>());
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        io_error("Opening JSON file", std::strerror(errno));
    }
    struct stat status {};
    if (::fstat(fd, &status) != 0) {
        const int error = errno;
        ::close(fd);
        io_error("Reading JSON file", std::strerror(error));
    }
    if (!S_ISREG(status.st_mode) || status.st_size < 0 ||
        static_cast<std::uint64_t>(status.st_size) > kMaxJsonBytes) {
        ::close(fd);
        io_error("Reading JSON file", "not a regular file or exceeds 1 MiB");
    }
    std::string contents;
    contents.resize(static_cast<std::size_t>(status.st_size));
    std::size_t offset = 0;
    while (offset < contents.size()) {
        const ssize_t count =
            ::read(fd, contents.data() + offset, contents.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            const int error = errno;
            ::close(fd);
            io_error("Reading JSON file",
                     error == 0 ? "unexpected end of file"
                                : std::strerror(error));
        }
        offset += static_cast<std::size_t>(count);
    }
    if (::close(fd) != 0) {
        io_error("Closing JSON file", std::strerror(errno));
    }
#endif
    if (contents.size() > kMaxJsonBytes) {
        io_error("Reading JSON file", "file exceeds 1 MiB");
    }
    return contents;
}

void write_json_file_atomic(const std::filesystem::path& path,
                            const std::string& contents) {
    if (contents.size() > kMaxJsonBytes) {
        io_error("Writing JSON file", "contents exceed 1 MiB");
    }
    std::error_code ec;
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            io_error("Creating JSON directory", ec.message());
        }
    }

#ifdef _WIN32
    static std::atomic_uint64_t sequence{0};
    auto temporary = path;
    temporary += ".tmp." + std::to_string(sequence.fetch_add(1));
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            io_error("Opening temporary JSON file", temporary.string());
        }
        output.write(contents.data(),
                     static_cast<std::streamsize>(contents.size()));
        output.flush();
        if (!output) {
            std::filesystem::remove(temporary, ec);
            io_error("Writing temporary JSON file", temporary.string());
        }
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const auto error = GetLastError();
        std::filesystem::remove(temporary, ec);
        io_error("Replacing JSON file",
                 std::to_string(static_cast<unsigned long>(error)));
    }
#else
    static std::atomic_uint64_t sequence{0};
    const auto temporary =
        path.string() + ".tmp." + std::to_string(static_cast<long long>(::getpid())) +
        "." + std::to_string(sequence.fetch_add(1));
    int fd = ::open(temporary.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                    S_IRUSR | S_IWUSR);
    if (fd < 0) {
        io_error("Creating temporary JSON file", std::strerror(errno));
    }
    try {
        write_all(fd, contents);
        if (::fsync(fd) != 0) {
            io_error("Flushing temporary JSON file", std::strerror(errno));
        }
        const int closed = ::close(fd);
        fd = -1;
        if (closed != 0) {
            io_error("Closing temporary JSON file", std::strerror(errno));
        }
    } catch (...) {
        if (fd >= 0) {
            ::close(fd);
        }
        ::unlink(temporary.c_str());
        throw;
    }
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        const int error = errno;
        ::unlink(temporary.c_str());
        io_error("Replacing JSON file", std::strerror(error));
    }
    const std::string parentPath = parent.empty() ? "." : parent.string();
    const int directoryFd = ::open(parentPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (directoryFd < 0) {
        io_error("Opening JSON directory", std::strerror(errno));
    }
    if (::fsync(directoryFd) != 0) {
        const int error = errno;
        ::close(directoryFd);
        io_error("Flushing JSON directory", std::strerror(error));
    }
    if (::close(directoryFd) != 0) {
        io_error("Closing JSON directory", std::strerror(errno));
    }
#endif
}

}  // namespace dyslexia_reader::common::detail
