#pragma once

// 内部用: FILE_FLAG_OVERLAPPED Named Pipe 上の厳格タイムアウト付きフレーム送受信。
// すべての未完了 I/O はタイムアウト・キャンセル時に必ず CancelIoEx + GetOverlappedResult(..., TRUE)
// で回収し、スタック上の OVERLAPPED およびバッファの UAF を防止する。

#include "mokz/ipc/protocol.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace mokz::ipc::detail {

enum class PipeIoStatus : std::uint8_t {
    Ok = 0,
    Disconnected,
    Timeout,
    Cancelled,
    ProtocolError,
    Error,
};

using SteadyClock = std::chrono::steady_clock;

bool isDisconnectWinError(DWORD err) noexcept;

// deadline までの残りミリ秒を返す（超過時は 0）
DWORD remainingTimeoutMs(SteadyClock::time_point deadline) noexcept;

// stopEvent は nullptr 可。
// firstByteTimeoutMs == INFINITE の場合、最初の 1 チャンクのみ無期限待機し、
// 1 バイトでも受信した後は frameTimeoutMs の期限に切り替える（アクティブセッション保持接続用）。
// firstByteTimeoutMs が有限かつ frameTimeoutMs と異なる場合は、最初の 1 チャンク受信までを
// firstByteTimeoutMs（セッション未保持接続のアイドル切断用）で待機し、受信後に frameTimeoutMs へ切り替える。
PipeIoStatus overlappedReadExact(HANDLE pipe,
                                 HANDLE ioEvent,
                                 HANDLE stopEvent,
                                 std::uint8_t* dst,
                                 std::size_t len,
                                 DWORD firstByteTimeoutMs,
                                 DWORD frameTimeoutMs,
                                 SteadyClock::time_point* outDeadline = nullptr,
                                 DWORD* outWinError = nullptr,
                                 bool* outPartialFrame = nullptr) noexcept;

// 既存の絶対期限 deadline を使って厳密に len バイト読み取る
PipeIoStatus overlappedReadExactUntil(HANDLE pipe,
                                      HANDLE ioEvent,
                                      HANDLE stopEvent,
                                      std::uint8_t* dst,
                                      std::size_t len,
                                      SteadyClock::time_point deadline,
                                      DWORD* outWinError = nullptr) noexcept;

// 厳密に len バイト書き込む（timeoutMs 内に全量完了しなければ CancelIoEx + 回収して Timeout）
PipeIoStatus overlappedWriteAll(HANDLE pipe,
                                HANDLE ioEvent,
                                HANDLE stopEvent,
                                const std::uint8_t* src,
                                std::size_t len,
                                DWORD timeoutMs,
                                DWORD* outWinError = nullptr) noexcept;

// 既に読み取った 24 byte ヘッダから検証＋ペイロード受信を行う（サーバーの初回認証後用）
PipeIoStatus readPayloadForHeader(HANDLE pipe,
                                  HANDLE ioEvent,
                                  HANDLE stopEvent,
                                  const std::uint8_t headerBuf[kFrameHeaderSize],
                                  SteadyClock::time_point deadline,
                                  FrameHeader& outHeader,
                                  std::vector<std::uint8_t>& outPayload,
                                  HeaderError* outHeaderError = nullptr,
                                  DWORD* outWinError = nullptr);

// 1 フレーム（24 byte ヘッダ + ペイロード）を受信する
PipeIoStatus readFrame(HANDLE pipe,
                       HANDLE ioEvent,
                       HANDLE stopEvent,
                       DWORD firstByteTimeoutMs,
                       DWORD frameTimeoutMs,
                       FrameHeader& outHeader,
                       std::vector<std::uint8_t>& outPayload,
                       HeaderError* outHeaderError = nullptr,
                       DWORD* outWinError = nullptr,
                       bool* outPartialFrame = nullptr);

} // namespace mokz::ipc::detail
