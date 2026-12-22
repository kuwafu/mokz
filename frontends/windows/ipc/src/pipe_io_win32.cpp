#include "pipe_io_win32.hpp"

#include <algorithm>
#include <limits>

namespace mokz::ipc::detail {

namespace {

// 1 回の ReadFile / WriteFile で渡す上限（64 KiB）
constexpr std::size_t kIoChunkSize = 64u * 1024u;

// 待機中にキャンセル・タイムアウトした場合に必ず未完了 I/O を回収する
void cancelAndReapOverlapped(HANDLE pipe, OVERLAPPED& ov) noexcept {
    // CancelIoEx が ERROR_NOT_FOUND を返した場合でも直前に完了している可能性があるため、
    // 無条件に GetOverlappedResult(..., TRUE) でカーネル側の完了を確定させる。
    (void)::CancelIoEx(pipe, &ov);
    DWORD dummy = 0;
    (void)::GetOverlappedResult(pipe, &ov, &dummy, TRUE);
}

PipeIoStatus waitOverlapped(HANDLE pipe,
                            HANDLE ioEvent,
                            HANDLE stopEvent,
                            OVERLAPPED& ov,
                            DWORD waitMs,
                            DWORD& outTransferred,
                            DWORD* outWinError) noexcept {
    outTransferred = 0;
    DWORD waitRes = WAIT_FAILED;
    if (stopEvent != nullptr) {
        HANDLE handles[2] = {ioEvent, stopEvent};
        waitRes = ::WaitForMultipleObjects(2, handles, FALSE, waitMs);
    } else {
        waitRes = ::WaitForSingleObject(ioEvent, waitMs);
    }

    if (waitRes == WAIT_OBJECT_0) {
        if (!::GetOverlappedResult(pipe, &ov, &outTransferred, FALSE)) {
            const DWORD err = ::GetLastError();
            if (outWinError) *outWinError = err;
            return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
        }
        return PipeIoStatus::Ok;
    }

    // WAIT_TIMEOUT / stopEvent シグナル / WAIT_FAILED いずれの場合も必ず回収する
    cancelAndReapOverlapped(pipe, ov);

    if (stopEvent != nullptr && waitRes == WAIT_OBJECT_0 + 1) {
        return PipeIoStatus::Cancelled;
    }
    if (waitRes == WAIT_TIMEOUT) {
        if (outWinError) *outWinError = ERROR_TIMEOUT;
        return PipeIoStatus::Timeout;
    }
    if (outWinError) *outWinError = ::GetLastError();
    return PipeIoStatus::Error;
}

} // namespace

bool isDisconnectWinError(DWORD err) noexcept {
    return err == ERROR_BROKEN_PIPE ||
           err == ERROR_PIPE_NOT_CONNECTED ||
           err == ERROR_NO_DATA ||
           err == ERROR_HANDLE_EOF;
}

DWORD remainingTimeoutMs(SteadyClock::time_point deadline) noexcept {
    const auto now = SteadyClock::now();
    if (now >= deadline) return 0;
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (rem <= 0) return 1;
    const auto maxDword = static_cast<long long>(std::numeric_limits<DWORD>::max() - 1);
    return static_cast<DWORD>((std::min)(rem, maxDword));
}

PipeIoStatus overlappedReadExact(HANDLE pipe,
                                 HANDLE ioEvent,
                                 HANDLE stopEvent,
                                 std::uint8_t* dst,
                                 std::size_t len,
                                 DWORD firstByteTimeoutMs,
                                 DWORD frameTimeoutMs,
                                 SteadyClock::time_point* outDeadline,
                                 DWORD* outWinError,
                                 bool* outPartialFrame) noexcept {
    if (outWinError) *outWinError = ERROR_SUCCESS;
    if (outPartialFrame) *outPartialFrame = false;
    if (len == 0) {
        if (outDeadline) *outDeadline = SteadyClock::now() + std::chrono::milliseconds(frameTimeoutMs);
        return PipeIoStatus::Ok;
    }

    const auto now = SteadyClock::now();
    const bool useSeparateFirstByteWait =
        (firstByteTimeoutMs == INFINITE) || (firstByteTimeoutMs != frameTimeoutMs);
    bool                    inFrameDeadline   = !useSeparateFirstByteWait;
    SteadyClock::time_point firstByteDeadline = (firstByteTimeoutMs == INFINITE)
                                                    ? SteadyClock::time_point{}
                                                    : (now + std::chrono::milliseconds(firstByteTimeoutMs));
    SteadyClock::time_point deadline          = now + std::chrono::milliseconds(frameTimeoutMs);

    std::size_t done = 0;
    while (done < len) {
        DWORD waitMs = INFINITE;
        if (inFrameDeadline) {
            waitMs = remainingTimeoutMs(deadline);
            if (waitMs == 0) {
                if (outWinError) *outWinError = ERROR_TIMEOUT;
                return PipeIoStatus::Timeout;
            }
        } else if (firstByteTimeoutMs != INFINITE) {
            waitMs = remainingTimeoutMs(firstByteDeadline);
            if (waitMs == 0) {
                if (outWinError) *outWinError = ERROR_TIMEOUT;
                return PipeIoStatus::Timeout;
            }
        }

        if (!::ResetEvent(ioEvent)) {
            if (outWinError) *outWinError = ::GetLastError();
            return PipeIoStatus::Error;
        }

        OVERLAPPED ov{};
        ov.hEvent = ioEvent;

        const DWORD chunk = static_cast<DWORD>((std::min)(len - done, kIoChunkSize));
        DWORD       got   = 0;

        // MSDN 推奨: OVERLAPPED 指定時は lpNumberOfBytesRead に nullptr を渡し、
        // GetOverlappedResult で転送バイト数を取得する。
        const BOOL ok = ::ReadFile(pipe, dst + done, chunk, nullptr, &ov);
        if (ok) {
            if (!::GetOverlappedResult(pipe, &ov, &got, FALSE)) {
                const DWORD err = ::GetLastError();
                if (outWinError) *outWinError = err;
                return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
            }
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                const PipeIoStatus st = waitOverlapped(pipe, ioEvent, stopEvent, ov, waitMs, got, outWinError);
                if (st != PipeIoStatus::Ok) return st;
            } else {
                if (outWinError) *outWinError = err;
                return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
            }
        }

        if (got == 0) {
            return PipeIoStatus::Disconnected;
        }
        if (!inFrameDeadline) {
            inFrameDeadline = true;
            deadline        = SteadyClock::now() + std::chrono::milliseconds(frameTimeoutMs);
        }
        done += got;
        if (outPartialFrame && done > 0) *outPartialFrame = true;
    }

    if (outDeadline) *outDeadline = deadline;
    return PipeIoStatus::Ok;
}

PipeIoStatus overlappedReadExactUntil(HANDLE pipe,
                                      HANDLE ioEvent,
                                      HANDLE stopEvent,
                                      std::uint8_t* dst,
                                      std::size_t len,
                                      SteadyClock::time_point deadline,
                                      DWORD* outWinError) noexcept {
    if (outWinError) *outWinError = ERROR_SUCCESS;
    std::size_t done = 0;
    while (done < len) {
        const DWORD waitMs = remainingTimeoutMs(deadline);
        if (waitMs == 0) {
            if (outWinError) *outWinError = ERROR_TIMEOUT;
            return PipeIoStatus::Timeout;
        }
        if (!::ResetEvent(ioEvent)) {
            if (outWinError) *outWinError = ::GetLastError();
            return PipeIoStatus::Error;
        }

        OVERLAPPED ov{};
        ov.hEvent = ioEvent;
        const DWORD chunk = static_cast<DWORD>((std::min)(len - done, kIoChunkSize));
        DWORD       got   = 0;

        const BOOL ok = ::ReadFile(pipe, dst + done, chunk, nullptr, &ov);
        if (ok) {
            if (!::GetOverlappedResult(pipe, &ov, &got, FALSE)) {
                const DWORD err = ::GetLastError();
                if (outWinError) *outWinError = err;
                return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
            }
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                const PipeIoStatus st = waitOverlapped(pipe, ioEvent, stopEvent, ov, waitMs, got, outWinError);
                if (st != PipeIoStatus::Ok) return st;
            } else {
                if (outWinError) *outWinError = err;
                return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
            }
        }

        if (got == 0) {
            return PipeIoStatus::Disconnected;
        }
        done += got;
    }
    return PipeIoStatus::Ok;
}

PipeIoStatus overlappedWriteAll(HANDLE pipe,
                                HANDLE ioEvent,
                                HANDLE stopEvent,
                                const std::uint8_t* src,
                                std::size_t len,
                                DWORD timeoutMs,
                                DWORD* outWinError) noexcept {
    if (outWinError) *outWinError = ERROR_SUCCESS;
    if (len == 0) return PipeIoStatus::Ok;

    const SteadyClock::time_point deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs);
    std::size_t done = 0;

    while (done < len) {
        const DWORD waitMs = remainingTimeoutMs(deadline);
        if (waitMs == 0) {
            if (outWinError) *outWinError = ERROR_TIMEOUT;
            return PipeIoStatus::Timeout;
        }
        if (!::ResetEvent(ioEvent)) {
            if (outWinError) *outWinError = ::GetLastError();
            return PipeIoStatus::Error;
        }

        OVERLAPPED ov{};
        ov.hEvent = ioEvent;
        const DWORD chunk   = static_cast<DWORD>((std::min)(len - done, kIoChunkSize));
        DWORD       written = 0;

        const BOOL ok = ::WriteFile(pipe, src + done, chunk, nullptr, &ov);
        if (ok) {
            if (!::GetOverlappedResult(pipe, &ov, &written, FALSE)) {
                const DWORD err = ::GetLastError();
                if (outWinError) *outWinError = err;
                return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
            }
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_IO_PENDING) {
                const PipeIoStatus st = waitOverlapped(pipe, ioEvent, stopEvent, ov, waitMs, written, outWinError);
                if (st != PipeIoStatus::Ok) return st;
            } else {
                if (outWinError) *outWinError = err;
                return isDisconnectWinError(err) ? PipeIoStatus::Disconnected : PipeIoStatus::Error;
            }
        }

        if (written == 0) {
            return PipeIoStatus::Disconnected;
        }
        done += written;
    }
    return PipeIoStatus::Ok;
}

PipeIoStatus readPayloadForHeader(HANDLE pipe,
                                  HANDLE ioEvent,
                                  HANDLE stopEvent,
                                  const std::uint8_t headerBuf[kFrameHeaderSize],
                                  SteadyClock::time_point deadline,
                                  FrameHeader& outHeader,
                                  std::vector<std::uint8_t>& outPayload,
                                  HeaderError* outHeaderError,
                                  DWORD* outWinError) {
    outHeader = FrameHeader{};
    outPayload.clear();
    if (outHeaderError) *outHeaderError = HeaderError::None;
    if (outWinError) *outWinError = ERROR_SUCCESS;

    const HeaderError herr = decodeFrameHeader(headerBuf, kFrameHeaderSize, outHeader);
    if (herr != HeaderError::None) {
        if (outHeaderError) *outHeaderError = herr;
        return PipeIoStatus::ProtocolError;
    }

    if (outHeader.payloadSize == 0) {
        return PipeIoStatus::Ok;
    }

    outPayload.resize(outHeader.payloadSize);
    const PipeIoStatus st = overlappedReadExactUntil(
        pipe, ioEvent, stopEvent, outPayload.data(), outPayload.size(), deadline, outWinError);
    if (st != PipeIoStatus::Ok) {
        outPayload.clear();
        return st;
    }
    return PipeIoStatus::Ok;
}

PipeIoStatus readFrame(HANDLE pipe,
                       HANDLE ioEvent,
                       HANDLE stopEvent,
                       DWORD firstByteTimeoutMs,
                       DWORD frameTimeoutMs,
                       FrameHeader& outHeader,
                       std::vector<std::uint8_t>& outPayload,
                       HeaderError* outHeaderError,
                       DWORD* outWinError,
                       bool* outPartialFrame) {
    outHeader = FrameHeader{};
    outPayload.clear();
    if (outHeaderError) *outHeaderError = HeaderError::None;
    if (outWinError) *outWinError = ERROR_SUCCESS;
    if (outPartialFrame) *outPartialFrame = false;

    std::uint8_t            hdrBuf[kFrameHeaderSize] = {};
    SteadyClock::time_point deadline{};
    const PipeIoStatus hdrSt = overlappedReadExact(
        pipe, ioEvent, stopEvent, hdrBuf, kFrameHeaderSize,
        firstByteTimeoutMs, frameTimeoutMs, &deadline, outWinError, outPartialFrame);
    if (hdrSt != PipeIoStatus::Ok) {
        return hdrSt;
    }
    if (outPartialFrame) *outPartialFrame = true;

    return readPayloadForHeader(
        pipe, ioEvent, stopEvent, hdrBuf, deadline,
        outHeader, outPayload, outHeaderError, outWinError);
}

} // namespace mokz::ipc::detail
