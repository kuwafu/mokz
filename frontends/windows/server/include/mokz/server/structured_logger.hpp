#pragma once

// スレッド安全な構造化ログ出力（JSON Lines 形式 + サイズベースローテーション）。
// Windows では %LOCALAPPDATA%\Mokz\logs\mokz_server.log へ出力する。

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace mokz::server {

enum class LogLevel : int {
    Debug = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3,
};

struct LogField {
    std::string_view key;
    std::string      value;
};

class StructuredLogger {
public:
    using SteadyClock = std::chrono::steady_clock;

    static constexpr std::uint64_t kDefaultMaxFileBytes = 4u * 1024u * 1024u; // 4 MiB
    static constexpr std::size_t   kMaxRateLimitKeys    = 64u;
    static constexpr std::chrono::seconds kRotationRetryInterval{30};

    StructuredLogger() = default;
    ~StructuredLogger() noexcept;

    StructuredLogger(const StructuredLogger&) = delete;
    StructuredLogger& operator=(const StructuredLogger&) = delete;

    // 出力ファイルパスを指定して初期化（親ディレクトリは自動作成）。空パスで無効化。
    bool init(const std::filesystem::path& filePath,
              LogLevel minLevel = LogLevel::Info,
              std::uint64_t maxFileBytes = kDefaultMaxFileBytes) noexcept;

    void setMinLevel(LogLevel level) noexcept;

    void log(LogLevel level,
             std::string_view event,
             std::initializer_list<LogField> fields = {}) noexcept;

    void logSimple(LogLevel level, std::string_view event, std::string_view detail) noexcept;

    // 反復警告・エラーのフラッディング抑制（window 内の 2 件目以降を計数し、次回出力時に suppressed_count として付与）
    void logRateLimited(LogLevel level,
                        std::string_view event,
                        std::chrono::milliseconds window,
                        std::initializer_list<LogField> fields = {}) noexcept;

    void logSimpleRateLimited(LogLevel level,
                              std::string_view event,
                              std::string_view detail,
                              std::chrono::milliseconds window) noexcept;

    static std::string escapeJson(std::string_view s);
    static std::string_view levelName(LogLevel level) noexcept;

private:
    struct RateLimitState {
        SteadyClock::time_point lastLogged{};
        std::uint64_t           suppressed = 0;
    };

    bool openLogHandleLocked() noexcept;
    void closeLogHandleLocked() noexcept;
    bool rotateIfNeededLocked(std::uint64_t incomingBytes) noexcept;
    void writeLineLocked(std::string_view line) noexcept;
    void emitFormattedLocked(LogLevel level,
                             std::string_view event,
                             std::initializer_list<LogField> fields,
                             std::uint64_t suppressedCount) noexcept;

    std::mutex                                       mutex_;
    std::filesystem::path                            filePath_;
    LogLevel                                         minLevel_                   = LogLevel::Info;
    std::uint64_t                                    maxFileBytes_               = kDefaultMaxFileBytes;
    std::uint64_t                                    currentFileBytes_           = 0;
    std::uint32_t                                    pid_                        = 0;
    bool                                             enabled_                    = false;
    bool                                             rotationFailed_             = false;
    std::uint64_t                                    droppedWhileRotationBlocked_ = 0;
    SteadyClock::time_point                          nextRotationRetryAt_{};
    std::unordered_map<std::string, RateLimitState>  rateLimits_;
#if defined(_WIN32)
    void*                                            handle_                     = nullptr;
#else
    int                                              fd_                         = -1;
#endif
};

} // namespace mokz::server
