#include "../include/mapped_file.hpp"
#include <limits>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hp_ime {

namespace {

std::filesystem::path utf8ToPath(std::string_view utf8_path) noexcept {
    try {
        if (utf8_path.empty() || utf8_path.data() == nullptr) return {};
        // M-4: MultiByteToWideChar の int 長さオーバーフローおよび異常長パス確保を防止（Win32/POSIX 共通）
        if (utf8_path.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
            return {};
        }
#if defined(_WIN32)
        const int src_len = static_cast<int>(utf8_path.size());
        int wide_len = ::MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS,
            utf8_path.data(), src_len,
            nullptr, 0);
        if (wide_len <= 0) return {};
        std::wstring wide(static_cast<size_t>(wide_len), L'\0');
        int written = ::MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS,
            utf8_path.data(), src_len,
            wide.data(), wide_len);
        if (written != wide_len) return {};
        return std::filesystem::path(std::move(wide));
#else
        return std::filesystem::path(std::string(utf8_path));
#endif
    } catch (...) {
        return {};
    }
}

} // namespace

MappedFile::MappedFile(MappedFile&& other) noexcept
#if defined(_WIN32)
    : file_handle_(other.file_handle_),
      mapping_handle_(other.mapping_handle_),
      data_(other.data_),
      size_(other.size_)
#else
    : fd_(other.fd_),
      data_(other.data_),
      size_(other.size_)
#endif
{
#if defined(_WIN32)
    other.file_handle_    = nullptr;
    other.mapping_handle_ = nullptr;
#else
    other.fd_ = -1;
#endif
    other.data_ = nullptr;
    other.size_ = 0;
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept {
    if (this != &other) {
        close();
#if defined(_WIN32)
        file_handle_          = other.file_handle_;
        mapping_handle_       = other.mapping_handle_;
        other.file_handle_    = nullptr;
        other.mapping_handle_ = nullptr;
#else
        fd_       = other.fd_;
        other.fd_ = -1;
#endif
        data_       = other.data_;
        size_       = other.size_;
        other.data_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

bool MappedFile::openUtf8(std::string_view utf8_path, bool prefetch) noexcept {
    std::filesystem::path p = utf8ToPath(utf8_path);
    if (p.empty()) return false;
    return open(p, prefetch);
}

bool MappedFile::open(const std::filesystem::path& path, bool prefetch) noexcept {
    close();
    if (path.empty()) return false;

#if defined(_WIN32)
    HANDLE hFile = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | (prefetch ? FILE_FLAG_SEQUENTIAL_SCAN : 0),
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0) {
        ::CloseHandle(hFile);
        return false;
    }

    HANDLE hMap = ::CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (hMap == nullptr) {
        ::CloseHandle(hFile);
        return false;
    }

    void* view = ::MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr) {
        ::CloseHandle(hMap);
        ::CloseHandle(hFile);
        return false;
    }

    file_handle_    = hFile;
    mapping_handle_ = hMap;
    data_           = view;
    size_           = static_cast<size_t>(fileSize.QuadPart);

    if (prefetch) {
        WIN32_MEMORY_RANGE_ENTRY range{};
        range.VirtualAddress = data_;
        range.NumberOfBytes  = size_;
        ::PrefetchVirtualMemory(::GetCurrentProcess(), 1, &range, 0);
    }
    return true;
#else
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
        ::close(fd);
        return false;
    }

    const size_t sz = static_cast<size_t>(st.st_size);
    void* base = ::mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        ::close(fd);
        return false;
    }

    if (prefetch) {
        ::madvise(base, sz, MADV_WILLNEED);
    }

    fd_   = fd;
    data_ = base;
    size_ = sz;
    return true;
#endif
}

void MappedFile::close() noexcept {
#if defined(_WIN32)
    if (data_ != nullptr) {
        ::UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    if (mapping_handle_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(mapping_handle_));
        mapping_handle_ = nullptr;
    }
    if (file_handle_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    size_ = 0;
#else
    if (data_ != nullptr && data_ != MAP_FAILED) {
        ::munmap(data_, size_);
    }
    if (fd_ >= 0) {
        ::close(fd_);
    }
    data_ = nullptr;
    size_ = 0;
    fd_   = -1;
#endif
}

} // namespace hp_ime
