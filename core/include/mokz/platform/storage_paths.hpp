#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace mokz::platform {

// UTF-8 文字列からネイティブ filesystem::path を安全に構築する
// (Windows では UTF-8 -> UTF-16 変換を行い、ANSI コードページ依存の文字化けを防ぐ)
std::filesystem::path pathFromUtf8(std::string_view utf8Path);

// ユーザー学習データ保存先ディレクトリ
// Linux: $HOME/.local/share/fcitx5/mokz
// Windows: %LOCALAPPDATA%\Mokz
std::filesystem::path defaultUserDataDir();

// 正本設定ファイル (config.ini) の配置ディレクトリおよびパス
// Linux: ${XDG_CONFIG_HOME:-$HOME/.config}/mokz
// Windows: %LOCALAPPDATA%\Mokz
std::filesystem::path defaultConfigDir();
std::filesystem::path defaultConfigPath();

// 既定のシステム辞書ディレクトリ
// Linux: /usr/share/fcitx5/mokz
// Windows: 実行ファイル隣接の data ディレクトリ
std::filesystem::path defaultSystemDataDir();

// ユーザー専用ディレクトリを安全に作成する（POSIX は 0700 + O_NOFOLLOW でシンボリックリンク追従を防止）
bool ensurePrivateDirectory(const std::filesystem::path& dir) noexcept;

// 一時ファイルをターゲットへアトミック置換する
// Linux: fsync(src) -> rename(2) -> fsync(parentDir)
// Windows: MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
bool atomicReplaceFile(const std::filesystem::path& srcTemp,
                       const std::filesystem::path& dstTarget) noexcept;

// 秘密データ（履歴等）を 0600 + O_CLOEXEC | O_NOFOLLOW + fsync() で原子的書き込み置換する
bool writePrivateFileAtomically(const std::filesystem::path& dstTarget,
                                const void* data,
                                size_t size) noexcept;

// 秘密データ（履歴追記ログ）を 0600 + O_CLOEXEC | O_NOFOLLOW で安全に追記する
bool appendPrivateFile(const std::filesystem::path& targetPath,
                       const void* data,
                       size_t size) noexcept;

enum class BoundedReadStatus : std::uint8_t {
    Ok = 0,
    Missing,        // ENOENT / ERROR_FILE_NOT_FOUND / ERROR_PATH_NOT_FOUND
    OpenFailed,     // その他の open / CreateFileW 失敗
    NotRegularFile, // シンボリックリンク / リパースポイント / ディレクトリ / 非通常ファイル
    TooLarge,       // maxBytes 超過
    ReadFailed,     // read / ReadFile 失敗（またはメモリ確保失敗）
};

// シンボリックリンク / リパースポイント非追従かつサイズ上限付きで通常ファイルを読み込む。
// allowMissing=true かつファイル未存在時は Ok を返し outExists=false とする。
// outOsError が非 null の場合、失敗時の errno / GetLastError() を格納する。
BoundedReadStatus readRegularFileBounded(const std::filesystem::path& path,
                                         size_t maxBytes,
                                         bool allowMissing,
                                         std::string& outBytes,
                                         bool& outExists,
                                         std::uint32_t* outOsError = nullptr) noexcept;

// プロセス間・パス別スレッド再入対応の排他ファイルロック
class ScopedFileLock {
public:
    explicit ScopedFileLock(const std::filesystem::path& lockPath);
    ~ScopedFileLock();

    ScopedFileLock(const ScopedFileLock&) = delete;
    ScopedFileLock& operator=(const ScopedFileLock&) = delete;

    bool isLocked() const noexcept { return counted_; }

private:
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
    std::filesystem::path::string_type lockKey_;
    bool acquired_ = false;
    bool counted_  = false;
};

} // namespace mokz::platform
