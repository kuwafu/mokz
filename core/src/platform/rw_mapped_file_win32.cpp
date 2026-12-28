#include "mokz/platform/rw_mapped_file.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <limits>

namespace mokz::platform {

namespace {

void closeWinHandle(void*& h) noexcept {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        ::CloseHandle(static_cast<HANDLE>(h));
    }
    h = nullptr;
}

} // namespace

RwMappedFile::RwMappedFile(RwMappedFile&& other) noexcept
    : fileHandle_(other.fileHandle_),
      mappingHandle_(other.mappingHandle_),
      data_(other.data_),
      size_(other.size_),
      identity_(other.identity_) {
    other.fileHandle_    = nullptr;
    other.mappingHandle_ = nullptr;
    other.data_          = nullptr;
    other.size_          = 0u;
    other.identity_      = {};
}

RwMappedFile& RwMappedFile::operator=(RwMappedFile&& other) noexcept {
    if (this != &other) {
        close();
        fileHandle_          = other.fileHandle_;
        mappingHandle_       = other.mappingHandle_;
        data_                = other.data_;
        size_                = other.size_;
        identity_            = other.identity_;
        other.fileHandle_    = nullptr;
        other.mappingHandle_ = nullptr;
        other.data_          = nullptr;
        other.size_          = 0u;
        other.identity_      = {};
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
    if (fixedSizeBytes > static_cast<size_t>((std::numeric_limits<LONGLONG>::max)())) {
        return false;
    }

    HANDLE fh = ::CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        return false;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(fh, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        ::CloseHandle(fh);
        return false;
    }

    LARGE_INTEGER currentSize{};
    if (!::GetFileSizeEx(fh, &currentSize)) {
        ::CloseHandle(fh);
        return false;
    }

    const LONGLONG targetSize = static_cast<LONGLONG>(fixedSizeBytes);
    bool created = false;
    if (currentSize.QuadPart == 0) {
        LARGE_INTEGER endPos{};
        endPos.QuadPart = targetSize;
        if (!::SetFilePointerEx(fh, endPos, nullptr, FILE_BEGIN) || !::SetEndOfFile(fh)) {
            ::CloseHandle(fh);
            return false;
        }
        created = true;
    } else if (currentSize.QuadPart != targetSize) {
        ::CloseHandle(fh);
        return false;
    }

    const uint64_t sizeU64 = static_cast<uint64_t>(fixedSizeBytes);
    const DWORD sizeHigh = static_cast<DWORD>(sizeU64 >> 32u);
    const DWORD sizeLow  = static_cast<DWORD>(sizeU64 & 0xFFFFFFFFu);

    HANDLE mh = ::CreateFileMappingW(fh, nullptr, PAGE_READWRITE, sizeHigh, sizeLow, nullptr);
    if (mh == nullptr) {
        ::CloseHandle(fh);
        return false;
    }

    void* mapped = ::MapViewOfFile(mh, FILE_MAP_ALL_ACCESS, 0, 0, fixedSizeBytes);
    if (mapped == nullptr) {
        ::CloseHandle(mh);
        ::CloseHandle(fh);
        return false;
    }

    fileHandle_    = fh;
    mappingHandle_ = mh;
    data_          = static_cast<uint8_t*>(mapped);
    size_          = fixedSizeBytes;
    identity_      = FileIdentity{
        true,
        static_cast<uint64_t>(info.dwVolumeSerialNumber),
        (static_cast<uint64_t>(info.nFileIndexHigh) << 32u) |
            static_cast<uint64_t>(info.nFileIndexLow),
    };
    outCreated     = created;
    return true;
}

RwMappedFile::FileIdentity RwMappedFile::probeFileIdentity(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return {};
    }
    HANDLE h = ::CreateFileW(
        path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return {};
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = ::GetFileInformationByHandle(h, &info);
    ::CloseHandle(h);
    if (!ok || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        return {};
    }
    return FileIdentity{
        true,
        static_cast<uint64_t>(info.dwVolumeSerialNumber),
        (static_cast<uint64_t>(info.nFileIndexHigh) << 32u) |
            static_cast<uint64_t>(info.nFileIndexLow),
    };
}

bool RwMappedFile::flush(bool sync) noexcept {
    if (!isOpen()) {
        return false;
    }
    if (!::FlushViewOfFile(data_, size_)) {
        return false;
    }
    if (sync && fileHandle_ != nullptr && fileHandle_ != INVALID_HANDLE_VALUE) {
        return ::FlushFileBuffers(static_cast<HANDLE>(fileHandle_)) != 0;
    }
    return true;
}

void RwMappedFile::close() noexcept {
    if (data_ != nullptr) {
        ::UnmapViewOfFile(data_);
    }
    closeWinHandle(mappingHandle_);
    closeWinHandle(fileHandle_);
    data_     = nullptr;
    size_     = 0u;
    identity_ = {};
}

} // namespace mokz::platform
