#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace mokz::platform {

// 固定長バイナリファイル（history.bin 等）をクロスプラットフォームで RW マップする薄い共通ラッパー。
// - POSIX: open(O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW, 0600) + ftruncate + mmap(MAP_SHARED) + msync
// - Win32: CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT) + CreateFileMappingW + MapViewOfFile + FlushViewOfFile
class RwMappedFile {
public:
    RwMappedFile() noexcept = default;
    ~RwMappedFile() noexcept { close(); }

    RwMappedFile(const RwMappedFile&) = delete;
    RwMappedFile& operator=(const RwMappedFile&) = delete;

    RwMappedFile(RwMappedFile&& other) noexcept;
    RwMappedFile& operator=(RwMappedFile&& other) noexcept;

    // 既存ファイルを検証オープン（サイズ不一致・非通常ファイル・シンボリックリンクは拒否）するか、
    // 未存在または 0 バイトのファイルに対して fixedSizeBytes へ拡張して zero-fill 固定長マップする。
    // 成功時は true を返し、新規作成/初期化された場合は outCreated に true を設定する。
    bool openOrCreateFixed(const std::filesystem::path& path,
                           size_t fixedSizeBytes,
                           bool& outCreated) noexcept;

    bool flush(bool sync = false) noexcept;
    void close() noexcept;

    uint8_t*       data() noexcept       { return data_; }
    const uint8_t* data() const noexcept { return data_; }
    size_t         size() const noexcept { return size_; }
    bool           isOpen() const noexcept { return data_ != nullptr && size_ > 0u; }

private:
#if defined(_WIN32)
    void* fileHandle_    = nullptr;
    void* mappingHandle_ = nullptr;
#else
    int fd_ = -1;
#endif
    uint8_t* data_ = nullptr;
    size_t   size_ = 0u;
};

} // namespace mokz::platform
