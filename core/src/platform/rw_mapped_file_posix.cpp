#include "mokz/platform/rw_mapped_file.hpp"

#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace mokz::platform {

namespace {

constexpr mode_t kPrivateFileMode = 0600;

void closeFdNoexcept(int fd) noexcept {
    if (fd >= 0) {
        ::close(fd);
    }
}

} // namespace

RwMappedFile::RwMappedFile(RwMappedFile&& other) noexcept
    : fd_(other.fd_), data_(other.data_), size_(other.size_), identity_(other.identity_) {
    other.fd_       = -1;
    other.data_     = nullptr;
    other.size_     = 0u;
    other.identity_ = {};
}

RwMappedFile& RwMappedFile::operator=(RwMappedFile&& other) noexcept {
    if (this != &other) {
        close();
        fd_             = other.fd_;
        data_           = other.data_;
        size_           = other.size_;
        identity_       = other.identity_;
        other.fd_       = -1;
        other.data_     = nullptr;
        other.size_     = 0u;
        other.identity_ = {};
    }
    return *this;
}

bool RwMappedFile::openOrCreateFixed(const std::filesystem::path& path,
                                     size_t fixedSizeBytes,
                                     bool& outCreated) noexcept {
    outCreated = false;
    close();

    if (path.empty() || fixedSizeBytes == 0u) {
        return false;
    }
    if (fixedSizeBytes > static_cast<size_t>((std::numeric_limits<off_t>::max)())) {
        return false;
    }

    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, kPrivateFileMode);
    if (fd < 0) {
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        closeFdNoexcept(fd);
        return false;
    }

    const off_t targetSize = static_cast<off_t>(fixedSizeBytes);
    bool created = false;
    if (st.st_size == 0) {
#if defined(__linux__)
        // 実ブロックを事前確保し、容量不足時の SIGBUS を可能な限り回避する
        const int fallocErr = ::posix_fallocate(fd, 0, targetSize);
        if (fallocErr != 0) {
            if (fallocErr == EOPNOTSUPP || fallocErr == EINVAL) {
                while (::ftruncate(fd, targetSize) != 0) {
                    if (errno != EINTR) {
                        closeFdNoexcept(fd);
                        return false;
                    }
                }
            } else {
                closeFdNoexcept(fd);
                return false;
            }
        }
#else
        while (::ftruncate(fd, targetSize) != 0) {
            if (errno != EINTR) {
                closeFdNoexcept(fd);
                return false;
            }
        }
#endif
        if (::fchmod(fd, kPrivateFileMode) != 0) {
            closeFdNoexcept(fd);
            return false;
        }
        created = true;
    } else if (st.st_size != targetSize) {
        closeFdNoexcept(fd);
        return false;
    }

    void* mapped = ::mmap(nullptr, fixedSizeBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED || mapped == nullptr) {
        closeFdNoexcept(fd);
        return false;
    }

    fd_        = fd;
    data_      = static_cast<uint8_t*>(mapped);
    size_      = fixedSizeBytes;
    identity_  = FileIdentity{
        true,
        static_cast<uint64_t>(st.st_dev),
        static_cast<uint64_t>(st.st_ino),
    };
    outCreated = created;
    return true;
}

RwMappedFile::FileIdentity RwMappedFile::probeFileIdentity(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return {};
    }
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return {};
    }
    return FileIdentity{
        true,
        static_cast<uint64_t>(st.st_dev),
        static_cast<uint64_t>(st.st_ino),
    };
}

bool RwMappedFile::flush(bool sync) noexcept {
    if (!isOpen()) {
        return false;
    }
    const int flags = sync ? MS_SYNC : MS_ASYNC;
    return ::msync(data_, size_, flags) == 0;
}

void RwMappedFile::close() noexcept {
    if (data_ != nullptr && size_ > 0u) {
        ::munmap(data_, size_);
    }
    closeFdNoexcept(fd_);
    fd_       = -1;
    data_     = nullptr;
    size_     = 0u;
    identity_ = {};
}

} // namespace mokz::platform
