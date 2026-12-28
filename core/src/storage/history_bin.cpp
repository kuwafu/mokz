#include "mokz/storage/history_bin.hpp"

#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/storage_checksum.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace mokz {

namespace {

constexpr int kMaxGcTempCreateAttempts = 16;
std::atomic<uint64_t> gGcTempSeq{0};

std::filesystem::path makeRandomGcTempPath(const std::filesystem::path& targetPath) {
    const uint64_t seq = gGcTempSeq.fetch_add(1u, std::memory_order_relaxed);
    uint64_t rnd = 0u;
    try {
        std::random_device rd;
        rnd = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    } catch (...) {
        rnd = seq * 0x9e3779b97f4a7c15ULL;
    }
    std::filesystem::path tmp = targetPath;
#if defined(_WIN32)
    tmp += L".gc.tmp." + std::to_wstring(::GetCurrentProcessId()) + L"." +
           std::to_wstring(::GetTickCount64()) + L"." +
           std::to_wstring(seq) + L"." + std::to_wstring(rnd);
#else
    tmp += ".gc.tmp." + std::to_string(static_cast<unsigned long>(::getpid())) +
           "." + std::to_string(seq) + "." + std::to_string(rnd);
#endif
    return tmp;
}

bool writeGcTempFileSynced(const std::filesystem::path& targetPath,
                           const void* data,
                           size_t size,
                           std::filesystem::path& outTmpPath) noexcept {
    outTmpPath.clear();
    try {
#if defined(_WIN32)
        HANDLE h = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < kMaxGcTempCreateAttempts; ++attempt) {
            outTmpPath = makeRandomGcTempPath(targetPath);
            h = ::CreateFileW(
                outTmpPath.c_str(),
                GENERIC_WRITE,
                0,
                nullptr,
                CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr);
            if (h != INVALID_HANDLE_VALUE) break;
            if (::GetLastError() != ERROR_FILE_EXISTS) {
                outTmpPath.clear();
                return false;
            }
        }
        if (h == INVALID_HANDLE_VALUE) {
            outTmpPath.clear();
            return false;
        }
        const auto* p = static_cast<const char*>(data);
        size_t writtenTotal = 0u;
        bool wroteOk = true;
        while (writtenTotal < size) {
            const DWORD chunk = static_cast<DWORD>((std::min)(size - writtenTotal, size_t{64u * 1024u}));
            DWORD written = 0u;
            if (!::WriteFile(h, p + writtenTotal, chunk, &written, nullptr) || written == 0u) {
                wroteOk = false;
                break;
            }
            writtenTotal += static_cast<size_t>(written);
        }
        const bool flushedOk = wroteOk && (::FlushFileBuffers(h) != 0);
        ::CloseHandle(h);
        if (!wroteOk || !flushedOk) {
            ::DeleteFileW(outTmpPath.c_str());
            outTmpPath.clear();
            return false;
        }
        return true;
#else
        constexpr mode_t kPrivateFileMode = 0600;
        int fd = -1;
        for (int attempt = 0; attempt < kMaxGcTempCreateAttempts; ++attempt) {
            outTmpPath = makeRandomGcTempPath(targetPath);
            fd = ::open(outTmpPath.c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        kPrivateFileMode);
            if (fd >= 0) break;
            if (errno != EEXIST) {
                outTmpPath.clear();
                return false;
            }
        }
        if (fd < 0) {
            outTmpPath.clear();
            return false;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || ::fchmod(fd, kPrivateFileMode) != 0) {
            ::close(fd);
            ::unlink(outTmpPath.c_str());
            outTmpPath.clear();
            return false;
        }
        const auto* p = static_cast<const char*>(data);
        size_t writtenTotal = 0u;
        bool wroteOk = true;
        while (writtenTotal < size) {
            const ssize_t n = ::write(fd, p + writtenTotal, size - writtenTotal);
            if (n < 0) {
                if (errno == EINTR) continue;
                wroteOk = false;
                break;
            }
            if (n == 0) {
                wroteOk = false;
                break;
            }
            writtenTotal += static_cast<size_t>(n);
        }
        int syncRes = 0;
        if (wroteOk) {
            do {
                syncRes = ::fsync(fd);
            } while (syncRes != 0 && errno == EINTR);
        }
        const int closeRes = ::close(fd);
        if (!wroteOk || syncRes != 0 || closeRes != 0) {
            ::unlink(outTmpPath.c_str());
            outTmpPath.clear();
            return false;
        }
        return true;
#endif
    } catch (...) {
        if (!outTmpPath.empty()) {
            std::error_code rmEc;
            std::filesystem::remove(outTmpPath, rmEc);
            outTmpPath.clear();
        }
        return false;
    }
}

bool readFileHeaderBytes(const std::filesystem::path& path,
                         HistoryBinHeader& outHdr,
                         uint64_t& outFileSize,
                         bool& outExists) noexcept;

bool isValidUtf8NoCtrl(std::string_view s) noexcept {
    if (s.empty() || !KanaUtils::isValidUtf8(s)) {
        return false;
    }
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7Fu) {
            return false;
        }
    }
    return true;
}

uint16_t satAddU16(uint16_t a, uint16_t b) noexcept {
    const uint32_t sum = static_cast<uint32_t>(a) + static_cast<uint32_t>(b);
    return (sum > 65535u) ? uint16_t{65535u} : static_cast<uint16_t>(sum);
}

static_assert(std::atomic_ref<uint64_t>::is_always_lock_free,
              "atomic_ref<uint64_t> must be lock-free for cross-process mmap");
static_assert(std::atomic_ref<uint32_t>::is_always_lock_free,
              "atomic_ref<uint32_t> must be lock-free for cross-process mmap");
static_assert(std::atomic_ref<uint16_t>::is_always_lock_free,
              "atomic_ref<uint16_t> must be lock-free for cross-process mmap");
static_assert(std::atomic_ref<float>::is_always_lock_free,
              "atomic_ref<float> must be lock-free for cross-process mmap");
static_assert(std::atomic_ref<char>::is_always_lock_free,
              "atomic_ref<char> must be lock-free for cross-process mmap");

static_assert(alignof(HistoryBinHeader) >= 64u && (sizeof(HistoryBinHeader) % 64u) == 0u,
              "HistoryBinHeader must remain 64B-aligned so slot array starts 64B-aligned");
static_assert(alignof(HistoryBinSlot) >= 64u && (sizeof(HistoryBinSlot) % 64u) == 0u,
              "HistoryBinSlot must remain 64B-aligned for atomic_ref field offsets");

#define MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(StructType, FieldName)                                                \
    static_assert(                                                                                           \
        (offsetof(StructType, FieldName) %                                                                   \
         std::atomic_ref<std::remove_extent_t<decltype(StructType::FieldName)>>::required_alignment) == 0u,  \
        #StructType "::" #FieldName " must satisfy std::atomic_ref::required_alignment")

MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, magic);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, version);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, capacity);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, live_count);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, tombstone_count);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, logical_tick);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, generation);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, flags);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, reserved);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, salt);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinHeader, header_crc_and_pad);

MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, key_hash);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, seq);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, state);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, commit_count);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, undo_count);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, flags);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, last_tick);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, last_undo_tick);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, score_ema);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, yomi);
MOKZ_ASSERT_ATOMIC_FIELD_ALIGN(HistoryBinSlot, surface);

#undef MOKZ_ASSERT_ATOMIC_FIELD_ALIGN

int64_t nowSteadyMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <typename T>
T atomicLoadRelaxed(T& field) noexcept {
    return std::atomic_ref<T>(field).load(std::memory_order_relaxed);
}

template <typename T>
T atomicLoadAcquire(T& field) noexcept {
    return std::atomic_ref<T>(field).load(std::memory_order_acquire);
}

template <typename T>
void atomicStoreRelaxed(T& field, T value) noexcept {
    std::atomic_ref<T>(field).store(value, std::memory_order_relaxed);
}

template <typename T>
void atomicStoreRelease(T& field, T value) noexcept {
    std::atomic_ref<T>(field).store(value, std::memory_order_release);
}

void atomicCopyFromCharArray(char* dst, char* src, size_t n) noexcept {
    for (size_t i = 0u; i < n; ++i) {
        dst[i] = atomicLoadRelaxed(src[i]);
    }
}

void atomicWriteCharArray(char* dst, std::string_view src, size_t cap) noexcept {
    const size_t n = std::min(src.size(), cap - 1u);
    for (size_t i = 0u; i < n; ++i) {
        atomicStoreRelaxed(dst[i], src[i]);
    }
    for (size_t i = n; i < cap; ++i) {
        atomicStoreRelaxed(dst[i], '\0');
    }
}

uint32_t beginSlotWrite(HistoryBinSlot& slot) noexcept {
    const uint32_t cur = atomicLoadRelaxed(slot.seq);
    const uint32_t odd = (cur & ~1u) + 1u;
    atomicStoreRelaxed(slot.seq, odd);
    std::atomic_thread_fence(std::memory_order_release);
    return odd;
}

void endSlotWrite(HistoryBinSlot& slot, uint32_t oddSeq) noexcept {
    atomicStoreRelease(slot.seq, oddSeq + 1u);
}

HistoryBinHeader readHeaderSnapshotAtomic(HistoryBinHeader& hdr) noexcept {
    HistoryBinHeader snap{};
    atomicCopyFromCharArray(snap.magic, hdr.magic, sizeof(snap.magic));
    snap.version            = atomicLoadRelaxed(hdr.version);
    snap.capacity           = atomicLoadRelaxed(hdr.capacity);
    snap.live_count         = atomicLoadAcquire(hdr.live_count);
    snap.tombstone_count    = atomicLoadAcquire(hdr.tombstone_count);
    snap.logical_tick       = atomicLoadAcquire(hdr.logical_tick);
    snap.generation         = atomicLoadAcquire(hdr.generation);
    snap.flags              = atomicLoadAcquire(hdr.flags);
    snap.reserved           = atomicLoadRelaxed(hdr.reserved);
    snap.salt               = atomicLoadRelaxed(hdr.salt);
    snap.header_crc_and_pad = atomicLoadAcquire(hdr.header_crc_and_pad);
    return snap;
}

void stampHeaderCrcAtomic(HistoryBinHeader& hdr) noexcept {
    const HistoryBinHeader snap = readHeaderSnapshotAtomic(hdr);
    const uint32_t crc = storage::computeCrc32c(
        &snap, offsetof(HistoryBinHeader, header_crc_and_pad));
    atomicStoreRelease(hdr.header_crc_and_pad, static_cast<uint64_t>(crc));
}

void readSlotPayloadAtomic(HistoryBinSlot& s, HistoryBinSlot& out) noexcept {
    out.key_hash       = atomicLoadRelaxed(s.key_hash);
    out.state          = atomicLoadRelaxed(s.state);
    out.commit_count   = atomicLoadRelaxed(s.commit_count);
    out.undo_count     = atomicLoadRelaxed(s.undo_count);
    out.flags          = atomicLoadRelaxed(s.flags);
    out.last_tick      = atomicLoadRelaxed(s.last_tick);
    out.last_undo_tick = atomicLoadRelaxed(s.last_undo_tick);
    out.score_ema      = atomicLoadRelaxed(s.score_ema);
    atomicCopyFromCharArray(out.yomi, s.yomi, sizeof(out.yomi));
    atomicCopyFromCharArray(out.surface, s.surface, sizeof(out.surface));
}

inline void cpuSpinPause() noexcept {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
    _mm_pause();
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM))
    __yield();
#elif defined(__i386__) || defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

inline void seqlockSpinBackoff(uint32_t retry) noexcept {
    // ホットパスで OS yield/syscall を行わず、軽量 CPU スピンヒントのみで競合完了を待つ。
    // 恒久奇数スロット（書込中クラッシュ残骸）でも 32 リトライ・計 1,444 pause (~20-60us) で有限終了し、
    // 通常の短競合（retry 0..3）は 1 pause ずつ最小遅延で再試行しつつ短い IRQ / キャッシュ遅延も吸収する。
    uint32_t spins = 1u;
    if (retry >= 24u) {
        spins = 128u;
    } else if (retry >= 20u) {
        spins = 64u;
    } else if (retry >= 12u) {
        spins = 16u;
    } else if (retry >= 4u) {
        spins = 4u;
    }
    for (uint32_t i = 0u; i < spins; ++i) {
        cpuSpinPause();
    }
}

enum class SlotProbeOutcome : uint8_t {
    Empty = 0,
    Skip,
    MatchedHash,
};

SlotProbeOutcome probeSlotForHashAtomic(HistoryBinSlot& s,
                                        uint64_t expectedHash,
                                        HistoryBinSlot& outSnap) noexcept {
    for (uint32_t retry = 0u; retry < HistoryBin::kMaxSeqlockRetries; ++retry) {
        const uint32_t seq1 = atomicLoadAcquire(s.seq);
        if ((seq1 & 1u) != 0u) {
            seqlockSpinBackoff(retry);
            continue;
        }
        const uint16_t state = atomicLoadRelaxed(s.state);
        if (state == HistoryBin::kSlotEmpty) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (atomicLoadRelaxed(s.seq) != seq1) {
                seqlockSpinBackoff(retry);
                continue;
            }
            return SlotProbeOutcome::Empty;
        }
        if (state != HistoryBin::kSlotLive) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (atomicLoadRelaxed(s.seq) != seq1) {
                seqlockSpinBackoff(retry);
                continue;
            }
            return SlotProbeOutcome::Skip;
        }
        const uint64_t kh = atomicLoadRelaxed(s.key_hash);
        if (kh != expectedHash) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (atomicLoadRelaxed(s.seq) != seq1) {
                seqlockSpinBackoff(retry);
                continue;
            }
            return SlotProbeOutcome::Skip;
        }
        outSnap.key_hash       = kh;
        outSnap.seq            = seq1;
        outSnap.state          = state;
        outSnap.commit_count   = atomicLoadRelaxed(s.commit_count);
        outSnap.undo_count     = atomicLoadRelaxed(s.undo_count);
        outSnap.flags          = atomicLoadRelaxed(s.flags);
        outSnap.last_tick      = atomicLoadRelaxed(s.last_tick);
        outSnap.last_undo_tick = atomicLoadRelaxed(s.last_undo_tick);
        outSnap.score_ema      = atomicLoadRelaxed(s.score_ema);
        atomicCopyFromCharArray(outSnap.yomi, s.yomi, sizeof(outSnap.yomi));
        atomicCopyFromCharArray(outSnap.surface, s.surface, sizeof(outSnap.surface));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (atomicLoadRelaxed(s.seq) != seq1) {
            seqlockSpinBackoff(retry);
            continue;
        }
        return SlotProbeOutcome::MatchedHash;
    }
    // 有限リトライ上限超過（書込中クラッシュによる恒久奇数スロット等）は安全にスキップ
    return SlotProbeOutcome::Skip;
}

bool tryReadLiveSlotAtomic(HistoryBinSlot& s, HistoryBinSlot& outSnap) noexcept {
    for (uint32_t retry = 0u; retry < HistoryBin::kMaxSeqlockRetries; ++retry) {
        const uint32_t seq1 = atomicLoadAcquire(s.seq);
        if ((seq1 & 1u) != 0u) {
            seqlockSpinBackoff(retry);
            continue;
        }
        const uint16_t state = atomicLoadRelaxed(s.state);
        if (state != HistoryBin::kSlotLive) {
            std::atomic_thread_fence(std::memory_order_acquire);
            if (atomicLoadRelaxed(s.seq) != seq1) {
                seqlockSpinBackoff(retry);
                continue;
            }
            return false;
        }
        outSnap.seq = seq1;
        readSlotPayloadAtomic(s, outSnap);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (atomicLoadRelaxed(s.seq) != seq1) {
            seqlockSpinBackoff(retry);
            continue;
        }
        return outSnap.state == HistoryBin::kSlotLive;
    }
    return false;
}

bool readFileHeaderOnly(const std::filesystem::path& path,
                        HistoryBinHeader& outHdr,
                        uint64_t& outFileSize,
                        bool& outExists) noexcept {
    outHdr      = {};
    outFileSize = 0u;
    outExists   = false;
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(path, ec);
    if (ec || st.type() == std::filesystem::file_type::not_found) {
        return true;
    }
    outExists = true;
    if (std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
        return false;
    }
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec) {
        return false;
    }
    outFileSize = static_cast<uint64_t>(fsize);
    if (outFileSize == 0u) {
        return true;
    }
    if (outFileSize < sizeof(HistoryBinHeader)) {
        return false;
    }
#if defined(_WIN32)
    HANDLE h = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD readBytes = 0u;
    const BOOL ok = ::ReadFile(h, &outHdr, static_cast<DWORD>(sizeof(HistoryBinHeader)), &readBytes, nullptr);
    ::CloseHandle(h);
    return ok != 0 && static_cast<size_t>(readBytes) == sizeof(HistoryBinHeader);
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return false;
    }
    size_t readTotal = 0u;
    auto* dst = reinterpret_cast<char*>(&outHdr);
    while (readTotal < sizeof(HistoryBinHeader)) {
        const ssize_t n = ::read(fd, dst + readTotal, sizeof(HistoryBinHeader) - readTotal);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        readTotal += static_cast<size_t>(n);
    }
    ::close(fd);
    return readTotal == sizeof(HistoryBinHeader);
#endif
}

bool readFileHeaderBytes(const std::filesystem::path& path,
                         HistoryBinHeader& outHdr,
                         uint64_t& outFileSize,
                         bool& outExists) noexcept {
    return readFileHeaderOnly(path, outHdr, outFileSize, outExists);
}

} // namespace

bool HistoryBin::isStorableKey(std::string_view yomi, std::string_view surface) noexcept {
    if (yomi.empty() || surface.empty()) return false;
    if (yomi.size() > kMaxKeyFieldBytes || surface.size() > kMaxKeyFieldBytes) return false;
    if (surface.find("。") != std::string_view::npos ||
        surface.find("、") != std::string_view::npos) {
        return false;
    }
    return isValidUtf8NoCtrl(yomi) && isValidUtf8NoCtrl(surface);
}

uint32_t HistoryBin::computeHeaderCrc(const HistoryBinHeader& hdr) noexcept {
    // 先頭 56B (header_crc_and_pad より前) を対象にする
    return storage::computeCrc32c(&hdr, offsetof(HistoryBinHeader, header_crc_and_pad));
}

void HistoryBin::stampHeaderCrc(HistoryBinHeader& hdr) noexcept {
    hdr.header_crc_and_pad = static_cast<uint64_t>(computeHeaderCrc(hdr));
}

uint64_t HistoryBin::computeKeyHash(std::string_view yomi,
                                    std::string_view surface,
                                    uint64_t salt) noexcept {
    uint64_t h = storage::hashBytesFnv1a64(yomi.data(), yomi.size(), salt);
    const uint8_t sep = 0u;
    h ^= static_cast<uint64_t>(sep);
    h *= 1099511628211ULL;
    for (unsigned char c : surface) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return (h == 0u) ? 1u : h;
}

bool HistoryBin::slotMatches(const HistoryBinSlot& slot,
                             uint64_t hash,
                             std::string_view yomi,
                             std::string_view surface) noexcept {
    if (slot.state != kSlotLive || slot.key_hash != hash) {
        return false;
    }
    const size_t yl = ::strnlen(slot.yomi, sizeof(slot.yomi));
    if (yl != yomi.size() || std::memcmp(slot.yomi, yomi.data(), yl) != 0) {
        return false;
    }
    const size_t sl = ::strnlen(slot.surface, sizeof(slot.surface));
    return sl == surface.size() && std::memcmp(slot.surface, surface.data(), sl) == 0;
}

float HistoryBin::decayEma(float ema, uint64_t currentTick, uint32_t lastTick) noexcept {
    if (!std::isfinite(ema) || ema <= 0.0f) {
        return 0.0f;
    }
    if (currentTick <= static_cast<uint64_t>(lastTick)) {
        return ema;
    }
    const float diff = static_cast<float>(currentTick - static_cast<uint64_t>(lastTick));
    const float decay = std::exp2(-diff / kHalfLifeTicks);
    const float out = ema * decay;
    return std::isfinite(out) && out > 0.0f ? out : 0.0f;
}

float HistoryBin::computeEffectiveScore(const HistoryBinSlot& slot, uint64_t currentTick) noexcept {
    if (slot.state != kSlotLive) {
        return 0.0f;
    }
    // 負フィードバック (-kUndoLinearPenalty) は recordUndo() 時に score_ema へ直接反映済み。
    // 参照時に再減算すると二重減算になるため、ここでは時間減衰後の score_ema のみを返す。
    const float decayed = decayEma(slot.score_ema, currentTick, slot.last_tick);
    return std::isfinite(decayed) && decayed > 0.0f ? decayed : 0.0f;
}

HistoryBin::HeaderValidationStatus HistoryBin::validateHeaderStruct(
    const HistoryBinHeader& hdr,
    uint64_t fileSize) noexcept {
    if (std::memcmp(hdr.magic, kMagic, sizeof(kMagic)) != 0 ||
        hdr.version != kFormatVer ||
        !isPowerOfTwo(hdr.capacity) ||
        hdr.capacity < kDefaultCapacity ||
        hdr.capacity > kMaxCapacity) {
        return HeaderValidationStatus::Corrupt;
    }
    if (fileSize != static_cast<uint64_t>(fileSizeForCapacity(hdr.capacity))) {
        return HeaderValidationStatus::Corrupt;
    }
    const uint32_t storedCrc = static_cast<uint32_t>(hdr.header_crc_and_pad & 0xFFFFFFFFULL);
    if ((hdr.flags & kHeaderFlagRetired) != 0u) {
        // 引退通知ビットのみ付与された正当な旧ヘッダは破損 (.corrupt.*) 扱いしない
        HistoryBinHeader unretired = hdr;
        unretired.flags &= ~kHeaderFlagRetired;
        if (storedCrc == computeHeaderCrc(unretired) || storedCrc == computeHeaderCrc(hdr)) {
            return HeaderValidationStatus::Retired;
        }
        return HeaderValidationStatus::Corrupt;
    }
    if (storedCrc != computeHeaderCrc(hdr)) {
        return HeaderValidationStatus::Corrupt;
    }
    return HeaderValidationStatus::Valid;
}

HistoryBin::HeaderValidationStatus HistoryBin::validateMappedHeaderStatusLocked() const noexcept {
    if (!file_.isOpen() || file_.size() < sizeof(HistoryBinHeader)) {
        return HeaderValidationStatus::Corrupt;
    }
    const HistoryBinHeader hdr = readHeaderSnapshotAtomic(*headerMut());
    return validateHeaderStruct(hdr, static_cast<uint64_t>(file_.size()));
}

bool HistoryBin::validateMappedHeaderLocked() const noexcept {
    return validateMappedHeaderStatusLocked() == HeaderValidationStatus::Valid;
}

void HistoryBin::touchReadProbeTimestamp() const noexcept {
    lastReadProbeMs_.store(nowSteadyMs(), std::memory_order_relaxed);
}

bool HistoryBin::needsRefreshForReadLocked(bool forceProbe) const noexcept {
    if (path_.empty() || !file_.isOpen()) {
        return false;
    }
    // 1. ホットパス 0 syscall チェック: POSIX GC 置換済み旧 inode の引退ビットを単一 atomic ロードで即時検知
    if ((atomicLoadAcquire(headerMut()->flags) & kHeaderFlagRetired) != 0u) {
        return true;
    }
    // 2. Win32 / 外部ファイル置換向けフォールバック: 明示呼出または 1000ms 経過時のみ probeFileIdentity()
    const int64_t nowMs = nowSteadyMs();
    if (!forceProbe) {
        int64_t prevMs = lastReadProbeMs_.load(std::memory_order_relaxed);
        if (nowMs - prevMs < kReadIdentityProbeIntervalMs) {
            return false;
        }
        // 競合スレッドの同時連打を防ぎ、プローブ成否に関わらず時刻を更新する
        if (!lastReadProbeMs_.compare_exchange_strong(prevMs, nowMs, std::memory_order_relaxed)) {
            return false;
        }
    } else {
        lastReadProbeMs_.store(nowMs, std::memory_order_relaxed);
    }
    const auto diskId = platform::RwMappedFile::probeFileIdentity(path_);
    return diskId.valid && diskId != file_.fileIdentity();
}

bool HistoryBin::needsRefreshUnconditionalLocked() const noexcept {
    if (path_.empty() || !file_.isOpen()) {
        return false;
    }
    if ((atomicLoadAcquire(headerMut()->flags) & kHeaderFlagRetired) != 0u) {
        return true;
    }
    touchReadProbeTimestamp();
    const auto diskId = platform::RwMappedFile::probeFileIdentity(path_);
    return diskId.valid && diskId != file_.fileIdentity();
}

bool HistoryBin::reopenExistingLocked(bool alreadyHoldingFileLock) const noexcept {
    if (path_.empty()) {
        return false;
    }
    try {
        std::optional<platform::ScopedFileLock> scopedLock;
        if (!alreadyHoldingFileLock && !lockPath_.empty()) {
            scopedLock.emplace(lockPath_);
            if (!scopedLock->isLocked()) {
                return false;
            }
        }
        if (file_.isOpen() && !needsRefreshUnconditionalLocked()) {
            return true;
        }

        for (uint32_t attempt = 0u; attempt < kMaxOpenRetiredRetries; ++attempt) {
            HistoryBinHeader probeHdr{};
            uint64_t existingSize = 0u;
            bool exists = false;
            if (!readFileHeaderBytes(path_, probeHdr, existingSize, exists) ||
                !exists || existingSize == 0u) {
                return false;
            }
            const HeaderValidationStatus probeStatus = validateHeaderStruct(probeHdr, existingSize);
            if (probeStatus == HeaderValidationStatus::Retired) {
                std::this_thread::yield();
                continue;
            }
            if (probeStatus != HeaderValidationStatus::Valid) {
                return false;
            }

            platform::RwMappedFile nextFile;
            bool created = false;
            if (!nextFile.openOrCreateFixed(path_, static_cast<size_t>(existingSize), created)) {
                return false;
            }
            if (created) {
                nextFile.close();
                return false;
            }
            const HistoryBinHeader nextHdr = readHeaderSnapshotAtomic(
                *reinterpret_cast<HistoryBinHeader*>(nextFile.data()));
            const HeaderValidationStatus mapStatus =
                validateHeaderStruct(nextHdr, static_cast<uint64_t>(nextFile.size()));
            if (mapStatus == HeaderValidationStatus::Retired) {
                nextFile.close();
                std::this_thread::yield();
                continue;
            }
            if (mapStatus != HeaderValidationStatus::Valid) {
                nextFile.close();
                setWarning("history.bin: reopened file after GC failed header validation");
                return false;
            }

            file_ = std::move(nextFile);
            touchReadProbeTimestamp();
            clearWarning();
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

void HistoryBin::ensureFreshMappingForReadLocked(
    std::shared_lock<std::shared_mutex>& readLock) const noexcept {
    if (!needsRefreshForReadLocked(false)) {
        return;
    }
    readLock.unlock();
    {
        std::unique_lock writeLock(mutex_);
        if (needsRefreshUnconditionalLocked()) {
            (void)reopenExistingLocked(false);
        }
    }
    readLock.lock();
}

void HistoryBin::ensureFreshMappingWriteLocked() noexcept {
    if (needsRefreshUnconditionalLocked()) {
        (void)reopenExistingLocked(true);
    }
}

bool HistoryBin::refreshIfReplaced() const noexcept {
    std::shared_lock lock(mutex_);
    if (path_.empty() || !file_.isOpen()) {
        return false;
    }
    if (!needsRefreshForReadLocked(true)) {
        return false;
    }
    lock.unlock();
    std::unique_lock writeLock(mutex_);
    if (!needsRefreshUnconditionalLocked()) {
        return false;
    }
    return reopenExistingLocked(false);
}

void HistoryBin::initEmptyHeaderLocked(uint32_t capacity,
                                       uint64_t generation,
                                       uint64_t tick,
                                       uint64_t salt) noexcept {
    std::memset(file_.data(), 0, file_.size());
    HistoryBinHeader* hdr = headerMut();
    std::memcpy(hdr->magic, kMagic, sizeof(kMagic));
    hdr->version         = kFormatVer;
    hdr->capacity        = capacity;
    hdr->live_count      = 0u;
    hdr->tombstone_count = 0u;
    hdr->logical_tick    = tick;
    hdr->generation      = generation;
    hdr->flags           = 0u;
    hdr->reserved        = 0u;
    hdr->salt            = salt;
    stampHeaderCrc(*hdr);
}

bool HistoryBin::quarantineCorruptFileNoexcept(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    const auto ts = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::filesystem::path backup = path;
    backup += ".corrupt." + std::to_string(ts);
    std::filesystem::rename(path, backup, ec);
    if (ec) {
        // 退避が衝突・失敗した場合は連番サフィックスで再試行
        for (int i = 1; i <= 8; ++i) {
            std::filesystem::path alt = backup;
            alt += "." + std::to_string(i);
            ec.clear();
            std::filesystem::rename(path, alt, ec);
            if (!ec) return true;
        }
        return false;
    }
    return true;
}

bool HistoryBin::openOrCreate(const std::filesystem::path& path,
                              const std::filesystem::path& lockPath,
                              bool& outCreated,
                              bool* outRecoveredFromCorruption,
                              uint32_t initialCapacity) noexcept {
    outCreated = false;
    if (outRecoveredFromCorruption) *outRecoveredFromCorruption = false;

    std::unique_lock lock(mutex_);
    file_.close();
    path_.clear();
    lockPath_.clear();
    commitsSinceFlush_ = 0u;

    if (path.empty()) {
        return false;
    }
    if (!isPowerOfTwo(initialCapacity) ||
        initialCapacity < kDefaultCapacity ||
        initialCapacity > kMaxCapacity) {
        initialCapacity = kDefaultCapacity;
    }

    std::error_code ec;
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        if (!platform::ensurePrivateDirectory(parent)) {
            setWarning("history.bin: failed to prepare private directory");
            return false;
        }
    }

    platform::ScopedFileLock fileLock(lockPath);
    if (!lockPath.empty() && !fileLock.isLocked()) {
        setWarning("history.bin: failed to acquire file lock during open");
        return false;
    }

    for (uint32_t retiredAttempt = 0u; retiredAttempt < kMaxOpenRetiredRetries; ++retiredAttempt) {
        HistoryBinHeader probeHdr{};
        uint64_t existingSize = 0u;
        bool exists = false;
        const bool headerReadable = readFileHeaderBytes(path, probeHdr, existingSize, exists);

        uint32_t targetCap = initialCapacity;
        bool needQuarantine = false;
        if (exists && existingSize > 0u) {
            const HeaderValidationStatus probeStatus =
                headerReadable ? validateHeaderStruct(probeHdr, existingSize)
                               : HeaderValidationStatus::Corrupt;
            if (probeStatus == HeaderValidationStatus::Valid) {
                targetCap = probeHdr.capacity;
            } else if (probeStatus == HeaderValidationStatus::Retired) {
                // GC 置換中／引退ビット付与済みの旧ヘッダは .corrupt.* 退避せず有限リトライで開き直す
                std::this_thread::yield();
                continue;
            } else {
                // シンボリックリンクは退避せず即拒否（セキュリティ境界維持）
                const auto st = std::filesystem::symlink_status(path, ec);
                if (!ec && std::filesystem::is_symlink(st)) {
                    return false;
                }
                needQuarantine = true;
            }
        }

        if (needQuarantine) {
            if (!quarantineCorruptFileNoexcept(path)) {
                setWarning("history.bin: failed to quarantine corrupt or incompatible file");
                return false;
            }
            setWarning("history.bin: corrupt or incompatible header quarantined and recreated");
            if (outRecoveredFromCorruption) *outRecoveredFromCorruption = true;
            targetCap = initialCapacity;
        }

        bool created = false;
        if (!file_.openOrCreateFixed(path, fileSizeForCapacity(targetCap), created)) {
            return false;
        }

        if (created) {
            initEmptyHeaderLocked(targetCap, 1u, 0u, kDefaultSalt);
            (void)file_.flush(true);
        } else {
            const HeaderValidationStatus mapStatus = validateMappedHeaderStatusLocked();
            if (mapStatus == HeaderValidationStatus::Retired) {
                file_.close();
                std::this_thread::yield();
                continue;
            }
            if (mapStatus != HeaderValidationStatus::Valid) {
                file_.close();
                if (!quarantineCorruptFileNoexcept(path)) {
                    return false;
                }
                if (outRecoveredFromCorruption) *outRecoveredFromCorruption = true;
                if (!file_.openOrCreateFixed(path, fileSizeForCapacity(initialCapacity), created)) {
                    return false;
                }
                initEmptyHeaderLocked(initialCapacity, 1u, 0u, kDefaultSalt);
                (void)file_.flush(true);
                created = true;
            }
        }

        path_      = path;
        lockPath_  = lockPath;
        outCreated = created;
        touchReadProbeTimestamp();
        clearWarning();
        return true;
    }

    setWarning("history.bin: file header remained retired after reopen retries");
    return false;
}

void HistoryBin::close() noexcept {
    std::unique_lock lock(mutex_);
    if (file_.isOpen()) {
        (void)file_.flush(true);
    }
    file_.close();
    path_.clear();
    lockPath_.clear();
    commitsSinceFlush_ = 0u;
    lastReadProbeMs_.store(0, std::memory_order_relaxed);
}

bool HistoryBin::flush(bool sync) noexcept {
    std::shared_lock lock(mutex_);
    if (!file_.isOpen()) return false;
    return file_.flush(sync);
}

bool HistoryBin::isOpen() const noexcept {
    std::shared_lock lock(mutex_);
    return file_.isOpen();
}

uint32_t HistoryBin::capacity() const noexcept {
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    return file_.isOpen() ? atomicLoadAcquire(headerMut()->capacity) : 0u;
}

uint32_t HistoryBin::liveCount() const noexcept {
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    return file_.isOpen() ? atomicLoadAcquire(headerMut()->live_count) : 0u;
}

uint32_t HistoryBin::tombstoneCount() const noexcept {
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    return file_.isOpen() ? atomicLoadAcquire(headerMut()->tombstone_count) : 0u;
}

uint64_t HistoryBin::logicalTick() const noexcept {
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    return file_.isOpen() ? atomicLoadAcquire(headerMut()->logical_tick) : 0u;
}

uint64_t HistoryBin::generation() const noexcept {
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    return file_.isOpen() ? atomicLoadAcquire(headerMut()->generation) : 0u;
}

void HistoryBin::upsertRawLocked(std::string_view yomi,
                                 std::string_view surface,
                                 uint32_t lastTick,
                                 float scoreEma,
                                 uint16_t commitCount,
                                 uint16_t undoCount,
                                 uint32_t lastUndoTick) noexcept {
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap  = atomicLoadRelaxed(hdr->capacity);
    const uint64_t salt = atomicLoadRelaxed(hdr->salt);
    const uint32_t mask = cap - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;
    const float clampedEma = std::clamp(std::isfinite(scoreEma) ? scoreEma : kInitialScoreEma,
                                        0.0f, kMaxScoreEma);

    uint32_t firstTomb = cap;
    for (uint32_t step = 0u; step < cap; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot& s = slots[idx];
        const uint32_t seqVal = atomicLoadAcquire(s.seq);
        if ((seqVal & 1u) != 0u) {
            continue;
        }
        const uint16_t state = atomicLoadRelaxed(s.state);
        if (state == kSlotEmpty) {
            const uint32_t targetIdx = (firstTomb < cap) ? firstTomb : idx;
            HistoryBinSlot& dst = slots[targetIdx];
            const bool reusedTomb = (atomicLoadRelaxed(dst.state) == kSlotTombstone);
            const uint32_t oddSeq = beginSlotWrite(dst);
            atomicStoreRelaxed(dst.key_hash, hash);
            atomicStoreRelaxed(dst.state, kSlotLive);
            atomicStoreRelaxed(dst.commit_count, commitCount);
            atomicStoreRelaxed(dst.undo_count, undoCount);
            atomicStoreRelaxed(dst.flags, uint16_t{0u});
            atomicStoreRelaxed(dst.last_tick, lastTick);
            atomicStoreRelaxed(dst.last_undo_tick, lastUndoTick);
            atomicStoreRelaxed(dst.score_ema, clampedEma);
            atomicWriteCharArray(dst.yomi, yomi, sizeof(dst.yomi));
            atomicWriteCharArray(dst.surface, surface, sizeof(dst.surface));
            endSlotWrite(dst, oddSeq);
            atomicStoreRelease(hdr->live_count, atomicLoadRelaxed(hdr->live_count) + 1u);
            if (reusedTomb) {
                const uint32_t tb = atomicLoadRelaxed(hdr->tombstone_count);
                if (tb > 0u) atomicStoreRelease(hdr->tombstone_count, tb - 1u);
            }
            stampHeaderCrcAtomic(*hdr);
            return;
        }
        if (state == kSlotTombstone) {
            if (firstTomb == cap) firstTomb = idx;
            continue;
        }
        HistoryBinSlot snap{};
        readSlotPayloadAtomic(s, snap);
        if (slotMatches(snap, hash, yomi, surface)) {
            const uint32_t oddSeq = beginSlotWrite(s);
            atomicStoreRelaxed(s.commit_count, commitCount);
            atomicStoreRelaxed(s.undo_count, undoCount);
            atomicStoreRelaxed(s.last_tick, lastTick);
            atomicStoreRelaxed(s.last_undo_tick, lastUndoTick);
            atomicStoreRelaxed(s.score_ema, clampedEma);
            endSlotWrite(s, oddSeq);
            stampHeaderCrcAtomic(*hdr);
            return;
        }
    }
}

size_t HistoryBin::seedEntries(const std::vector<HistorySeedEntry>& entries,
                               uint64_t initialTick) noexcept {
    std::unique_lock lock(mutex_);
    if (!file_.isOpen() || entries.empty()) {
        return 0u;
    }
    platform::ScopedFileLock fileLock(lockPath_);
    if (!lockPath_.empty() && !fileLock.isLocked()) {
        return 0u;
    }
    ensureFreshMappingWriteLocked();
    if (!file_.isOpen()) {
        return 0u;
    }
    HistoryBinHeader* hdr = headerMut();
    if (initialTick > atomicLoadRelaxed(hdr->logical_tick)) {
        atomicStoreRelease(hdr->logical_tick, initialTick);
    }
    size_t inserted = 0u;
    for (const auto& e : entries) {
        if (!isStorableKey(e.yomi, e.surface)) {
            continue;
        }
        const uint32_t cap = atomicLoadRelaxed(hdr->capacity);
        const uint32_t live = atomicLoadRelaxed(hdr->live_count);
        const uint32_t tomb = atomicLoadRelaxed(hdr->tombstone_count);
        const double load = static_cast<double>(live + tomb + 1u) / static_cast<double>(cap);
        if (load >= kGcLoadThreshold) {
            if (!compactOrResizeLocked(true)) {
                break;
            }
            hdr = headerMut();
        }
        const uint64_t curLogicalTick = atomicLoadRelaxed(hdr->logical_tick);
        const uint32_t tick = (e.lastTick > 0u)
                                  ? e.lastTick
                                  : static_cast<uint32_t>(std::min<uint64_t>(curLogicalTick, UINT32_MAX));
        upsertRawLocked(e.yomi, e.surface, tick, e.scoreEma,
                        (e.commits == 0u) ? uint16_t{1u} : e.commits, 0u, 0u);
        ++inserted;
    }
    stampHeaderCrcAtomic(*hdr);
    (void)file_.flush(false);
    return inserted;
}

bool HistoryBin::recordCommit(std::string_view yomi, std::string_view surface) noexcept {
    if (!isStorableKey(yomi, surface)) {
        return false;
    }
    std::unique_lock lock(mutex_);
    if (!file_.isOpen()) {
        return false;
    }
    platform::ScopedFileLock fileLock(lockPath_);
    if (!lockPath_.empty() && !fileLock.isLocked()) {
        return false;
    }
    ensureFreshMappingWriteLocked();
    if (!file_.isOpen()) {
        return false;
    }
    HistoryBinHeader* hdr = headerMut();
    const uint32_t cap0  = atomicLoadRelaxed(hdr->capacity);
    const uint32_t live0 = atomicLoadRelaxed(hdr->live_count);
    const uint32_t tomb0 = atomicLoadRelaxed(hdr->tombstone_count);
    const double load = static_cast<double>(live0 + tomb0 + 1u) / static_cast<double>(cap0);
    const double tomb = static_cast<double>(tomb0) / static_cast<double>(cap0);
    if (load >= kGcLoadThreshold || tomb >= kGcTombstoneRatio) {
        (void)compactOrResizeLocked(true);
        if (!file_.isOpen()) {
            return false;
        }
        hdr = headerMut();
    }

    const uint64_t nextTick = atomicLoadRelaxed(hdr->logical_tick) + 1u;
    atomicStoreRelease(hdr->logical_tick, nextTick);
    const uint32_t curTick = static_cast<uint32_t>(std::min<uint64_t>(nextTick, UINT32_MAX));
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap  = atomicLoadRelaxed(hdr->capacity);
    const uint64_t salt = atomicLoadRelaxed(hdr->salt);
    const uint32_t mask = cap - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;

    uint32_t firstTomb = cap;
    bool updated = false;
    for (uint32_t step = 0u; step < cap; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot& s = slots[idx];
        const uint32_t seqVal = atomicLoadAcquire(s.seq);
        if ((seqVal & 1u) != 0u) {
            continue;
        }
        const uint16_t state = atomicLoadRelaxed(s.state);
        if (state == kSlotEmpty) {
            const uint32_t targetIdx = (firstTomb < cap) ? firstTomb : idx;
            HistoryBinSlot& dst = slots[targetIdx];
            const bool reusedTomb = (atomicLoadRelaxed(dst.state) == kSlotTombstone);
            const uint32_t oddSeq = beginSlotWrite(dst);
            atomicStoreRelaxed(dst.key_hash, hash);
            atomicStoreRelaxed(dst.state, kSlotLive);
            atomicStoreRelaxed(dst.commit_count, uint16_t{1u});
            atomicStoreRelaxed(dst.undo_count, uint16_t{0u});
            atomicStoreRelaxed(dst.flags, uint16_t{0u});
            atomicStoreRelaxed(dst.last_tick, curTick);
            atomicStoreRelaxed(dst.last_undo_tick, uint32_t{0u});
            atomicStoreRelaxed(dst.score_ema, kInitialScoreEma);
            atomicWriteCharArray(dst.yomi, yomi, sizeof(dst.yomi));
            atomicWriteCharArray(dst.surface, surface, sizeof(dst.surface));
            endSlotWrite(dst, oddSeq);
            atomicStoreRelease(hdr->live_count, atomicLoadRelaxed(hdr->live_count) + 1u);
            if (reusedTomb) {
                const uint32_t tb = atomicLoadRelaxed(hdr->tombstone_count);
                if (tb > 0u) atomicStoreRelease(hdr->tombstone_count, tb - 1u);
            }
            updated = true;
            break;
        }
        if (state == kSlotTombstone) {
            if (firstTomb == cap) firstTomb = idx;
            continue;
        }
        if (atomicLoadRelaxed(s.key_hash) != hash) {
            continue;
        }
        HistoryBinSlot snap{};
        readSlotPayloadAtomic(s, snap);
        if (slotMatches(snap, hash, yomi, surface)) {
            const float decayed = decayEma(snap.score_ema, nextTick, snap.last_tick);
            const float nextEma = std::clamp(decayed + kCommitBoostEma, 0.0f, kMaxScoreEma);
            const uint32_t oddSeq = beginSlotWrite(s);
            atomicStoreRelaxed(s.commit_count, satAddU16(snap.commit_count, 1u));
            atomicStoreRelaxed(s.last_tick, curTick);
            atomicStoreRelaxed(s.score_ema, nextEma);
            endSlotWrite(s, oddSeq);
            updated = true;
            break;
        }
    }

    stampHeaderCrcAtomic(*hdr);
    ++commitsSinceFlush_;
    if (commitsSinceFlush_ >= 16u) {
        (void)file_.flush(false);
        commitsSinceFlush_ = 0u;
    }
    return updated;
}

bool HistoryBin::recordUndo(std::string_view yomi, std::string_view surface) noexcept {
    if (!isStorableKey(yomi, surface)) {
        return false;
    }
    std::unique_lock lock(mutex_);
    if (!file_.isOpen()) {
        return false;
    }
    platform::ScopedFileLock fileLock(lockPath_);
    if (!lockPath_.empty() && !fileLock.isLocked()) {
        return false;
    }
    ensureFreshMappingWriteLocked();
    if (!file_.isOpen()) {
        return false;
    }
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap  = atomicLoadRelaxed(hdr->capacity);
    const uint64_t salt = atomicLoadRelaxed(hdr->salt);
    const uint64_t logicalTickNow = atomicLoadRelaxed(hdr->logical_tick);
    const uint32_t mask = cap - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;
    const uint32_t curTick = static_cast<uint32_t>(std::min<uint64_t>(logicalTickNow, UINT32_MAX));

    for (uint32_t step = 0u; step < cap; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot& s = slots[idx];
        const uint32_t seqVal = atomicLoadAcquire(s.seq);
        if ((seqVal & 1u) != 0u) {
            continue;
        }
        const uint16_t state = atomicLoadRelaxed(s.state);
        if (state == kSlotEmpty) {
            break;
        }
        if (state != kSlotLive || atomicLoadRelaxed(s.key_hash) != hash) {
            continue;
        }
        HistoryBinSlot snap{};
        readSlotPayloadAtomic(s, snap);
        if (slotMatches(snap, hash, yomi, surface)) {
            const float decayed = decayEma(snap.score_ema, logicalTickNow, snap.last_tick);
            const float penalized = std::max(0.0f, decayed * kUndoPenaltyFactor - kUndoLinearPenalty);
            const uint32_t oddSeq = beginSlotWrite(s);
            atomicStoreRelaxed(s.undo_count, satAddU16(snap.undo_count, 1u));
            atomicStoreRelaxed(s.last_tick, curTick);
            atomicStoreRelaxed(s.last_undo_tick, curTick);
            atomicStoreRelaxed(s.score_ema, penalized);
            endSlotWrite(s, oddSeq);
            stampHeaderCrcAtomic(*hdr);
            (void)file_.flush(false);
            return true;
        }
    }
    return false;
}

size_t HistoryBin::removeBySurface(std::string_view surface) noexcept {
    if (surface.empty() || surface.size() > kMaxKeyFieldBytes) {
        return 0u;
    }
    std::unique_lock lock(mutex_);
    if (!file_.isOpen()) {
        return 0u;
    }
    platform::ScopedFileLock fileLock(lockPath_);
    if (!lockPath_.empty() && !fileLock.isLocked()) {
        return 0u;
    }
    ensureFreshMappingWriteLocked();
    if (!file_.isOpen()) {
        return 0u;
    }
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap = atomicLoadRelaxed(hdr->capacity);
    size_t removed = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        HistoryBinSlot& s = slots[i];
        const uint32_t seqVal = atomicLoadAcquire(s.seq);
        if ((seqVal & 1u) != 0u || atomicLoadRelaxed(s.state) != kSlotLive) {
            continue;
        }
        char surfBuf[sizeof(s.surface)]{};
        atomicCopyFromCharArray(surfBuf, s.surface, sizeof(surfBuf));
        const size_t sl = ::strnlen(surfBuf, sizeof(surfBuf));
        if (sl == surface.size() && std::memcmp(surfBuf, surface.data(), sl) == 0) {
            const uint32_t oddSeq = beginSlotWrite(s);
            atomicStoreRelaxed(s.state, kSlotTombstone);
            endSlotWrite(s, oddSeq);
            const uint32_t lc = atomicLoadRelaxed(hdr->live_count);
            if (lc > 0u) atomicStoreRelease(hdr->live_count, lc - 1u);
            atomicStoreRelease(hdr->tombstone_count, atomicLoadRelaxed(hdr->tombstone_count) + 1u);
            ++removed;
        }
    }
    if (removed > 0u) {
        stampHeaderCrcAtomic(*hdr);
        (void)file_.flush(false);
        const double tomb = static_cast<double>(atomicLoadRelaxed(hdr->tombstone_count)) /
                            static_cast<double>(cap);
        if (tomb >= kGcTombstoneRatio) {
            (void)compactOrResizeLocked(false);
        }
    }
    return removed;
}

HistoryLookupResult HistoryBin::lookup(std::string_view yomi,
                                       std::string_view surface) const noexcept {
    HistoryLookupResult res;
    if (yomi.empty() || surface.empty() ||
        yomi.size() > kMaxKeyFieldBytes || surface.size() > kMaxKeyFieldBytes) {
        return res;
    }
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    if (!file_.isOpen()) {
        return res;
    }
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap  = atomicLoadRelaxed(hdr->capacity);
    const uint64_t salt = atomicLoadRelaxed(hdr->salt);
    const uint32_t mask = cap - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;

    for (uint32_t step = 0u; step < cap; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot snap{};
        const SlotProbeOutcome outcome = probeSlotForHashAtomic(slots[idx], hash, snap);
        if (outcome == SlotProbeOutcome::Empty) {
            break;
        }
        if (outcome != SlotProbeOutcome::MatchedHash) {
            continue;
        }
        if (!slotMatches(snap, hash, yomi, surface)) {
            continue;
        }
        const uint64_t curTick = atomicLoadAcquire(hdr->logical_tick);
        res.found          = true;
        res.commitCount    = snap.commit_count;
        res.undoCount      = snap.undo_count;
        res.lastTick       = snap.last_tick;
        res.lastUndoTick   = snap.last_undo_tick;
        res.scoreEma       = snap.score_ema;
        res.effectiveScore = computeEffectiveScore(snap, curTick);
        return res;
    }
    return res;
}

std::vector<std::string> HistoryBin::collectExact(std::string_view yomi,
                                                  size_t maxResults) const {
    std::vector<std::string> out;
    if (yomi.empty() || yomi.size() > kMaxKeyFieldBytes || maxResults == 0u) {
        return out;
    }
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    if (!file_.isOpen()) {
        return out;
    }
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap     = atomicLoadRelaxed(hdr->capacity);
    const uint64_t curTick = atomicLoadAcquire(hdr->logical_tick);

    struct Match {
        float       eff;
        uint32_t    lastTick;
        std::string surface;
    };
    std::vector<Match> matches;
    for (uint32_t i = 0u; i < cap; ++i) {
        HistoryBinSlot snap{};
        if (!tryReadLiveSlotAtomic(slots[i], snap)) {
            continue;
        }
        const size_t yl = ::strnlen(snap.yomi, sizeof(snap.yomi));
        if (yl != yomi.size() || std::memcmp(snap.yomi, yomi.data(), yl) != 0) {
            continue;
        }
        const float eff = computeEffectiveScore(snap, curTick);
        if (eff <= 0.0f) {
            continue;
        }
        const size_t sl = ::strnlen(snap.surface, sizeof(snap.surface));
        if (sl == 0u) continue;
        matches.push_back(Match{eff, snap.last_tick, std::string(snap.surface, sl)});
    }
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        if (a.eff != b.eff) return a.eff > b.eff;
        if (a.lastTick != b.lastTick) return a.lastTick > b.lastTick;
        return a.surface < b.surface;
    });
    std::unordered_set<std::string> seen;
    seen.reserve(std::min(matches.size(), maxResults));
    out.reserve(std::min(matches.size(), maxResults));
    for (auto& m : matches) {
        if (out.size() >= maxResults) break;
        if (seen.find(m.surface) == seen.end()) {
            seen.insert(m.surface);
            out.push_back(std::move(m.surface));
        }
    }
    return out;
}

std::vector<std::string> HistoryBin::collectPrefix(std::string_view prefix,
                                                   size_t maxResults,
                                                   size_t maxExtraBytes) const {
    std::vector<std::string> out;
    if (prefix.empty() || prefix.size() >= kMaxKeyFieldBytes || maxResults == 0u) {
        return out;
    }
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    if (!file_.isOpen()) {
        return out;
    }
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap     = atomicLoadRelaxed(hdr->capacity);
    const uint64_t curTick = atomicLoadAcquire(hdr->logical_tick);
    const size_t maxYomiBytes =
        (maxExtraBytes > kMaxKeyFieldBytes - prefix.size())
            ? kMaxKeyFieldBytes
            : (prefix.size() + maxExtraBytes);

    struct Match {
        float       eff;
        uint32_t    lastTick;
        std::string surface;
    };
    std::vector<Match> matches;
    for (uint32_t i = 0u; i < cap; ++i) {
        HistoryBinSlot snap{};
        if (!tryReadLiveSlotAtomic(slots[i], snap)) {
            continue;
        }
        const size_t yl = ::strnlen(snap.yomi, sizeof(snap.yomi));
        if (yl <= prefix.size() || yl > maxYomiBytes ||
            std::memcmp(snap.yomi, prefix.data(), prefix.size()) != 0) {
            continue;
        }
        const float eff = computeEffectiveScore(snap, curTick);
        if (eff <= 0.0f) {
            continue;
        }
        const size_t sl = ::strnlen(snap.surface, sizeof(snap.surface));
        if (sl == 0u) continue;
        matches.push_back(Match{eff, snap.last_tick, std::string(snap.surface, sl)});
    }
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        if (a.eff != b.eff) return a.eff > b.eff;
        if (a.lastTick != b.lastTick) return a.lastTick > b.lastTick;
        return a.surface < b.surface;
    });
    std::unordered_set<std::string> seen;
    seen.reserve(std::min(matches.size(), maxResults));
    out.reserve(std::min(matches.size(), maxResults));
    for (auto& m : matches) {
        if (out.size() >= maxResults) break;
        if (seen.find(m.surface) == seen.end()) {
            seen.insert(m.surface);
            out.push_back(std::move(m.surface));
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> HistoryBin::collectSnapshot(
    size_t maxResults) const {
    std::vector<std::pair<std::string, std::string>> out;
    if (maxResults == 0u) {
        return out;
    }
    std::shared_lock lock(mutex_);
    ensureFreshMappingForReadLocked(lock);
    if (!file_.isOpen()) {
        return out;
    }
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t cap     = atomicLoadRelaxed(hdr->capacity);
    const uint64_t curTick = atomicLoadAcquire(hdr->logical_tick);

    struct Row {
        uint32_t    lastTick;
        float       eff;
        std::string yomi;
        std::string surface;
    };
    std::vector<Row> rows;
    rows.reserve(atomicLoadAcquire(hdr->live_count));
    for (uint32_t i = 0u; i < cap; ++i) {
        HistoryBinSlot snap{};
        if (!tryReadLiveSlotAtomic(slots[i], snap)) {
            continue;
        }
        const float eff = computeEffectiveScore(snap, curTick);
        if (eff <= 0.0f) {
            continue;
        }
        const size_t yl = ::strnlen(snap.yomi, sizeof(snap.yomi));
        const size_t sl = ::strnlen(snap.surface, sizeof(snap.surface));
        if (yl == 0u || sl == 0u) continue;
        rows.push_back(Row{snap.last_tick, eff, std::string(snap.yomi, yl), std::string(snap.surface, sl)});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.lastTick != b.lastTick) return a.lastTick > b.lastTick;
        if (a.eff != b.eff) return a.eff > b.eff;
        if (a.yomi != b.yomi) return a.yomi < b.yomi;
        return a.surface < b.surface;
    });
    const size_t takeCount = std::min(rows.size(), maxResults);
    out.reserve(takeCount);
    for (size_t i = 0u; i < takeCount; ++i) {
        out.emplace_back(std::move(rows[i].yomi), std::move(rows[i].surface));
    }
    return out;
}

bool HistoryBin::compactOrResizeLocked(bool forceResizeIfHigh) noexcept {
    if (!file_.isOpen() || path_.empty()) {
        return false;
    }
    try {
        platform::ScopedFileLock fileLock(lockPath_);
        if (!lockPath_.empty() && !fileLock.isLocked()) {
            return false;
        }
        ensureFreshMappingWriteLocked();
        if (!file_.isOpen()) {
            return false;
        }

        HistoryBinHeader* oldHdr = headerMut();
        HistoryBinSlot* oldSlots = slotsMut();
        const uint32_t oldCap  = atomicLoadRelaxed(oldHdr->capacity);
        const uint32_t oldLive = atomicLoadRelaxed(oldHdr->live_count);
        const uint64_t tick    = atomicLoadRelaxed(oldHdr->logical_tick);
        const uint64_t nextGen = atomicLoadRelaxed(oldHdr->generation) + 1u;
        const uint64_t salt    = atomicLoadRelaxed(oldHdr->salt);

        // 減衰閾値を満たす有効エントリだけ抽出（ヒープ確保）
        struct Survivor {
            std::string yomi;
            std::string surface;
            uint16_t    commitCount;
            uint16_t    undoCount;
            uint32_t    lastTick;
            uint32_t    lastUndoTick;
            float       scoreEma;
            float       eff;
        };
        std::vector<Survivor> survivors;
        survivors.reserve(oldLive);
        for (uint32_t i = 0u; i < oldCap; ++i) {
            HistoryBinSlot snap{};
            if (!tryReadLiveSlotAtomic(oldSlots[i], snap)) {
                continue;
            }
            const float eff = computeEffectiveScore(snap, tick);
            if (eff < kGcMinEffectiveScore) {
                if (snap.undo_count == 0u) {
                    continue;
                }
                const uint64_t refTick = static_cast<uint64_t>(std::max(snap.last_tick, snap.last_undo_tick));
                if (tick >= refTick && (tick - refTick) >= kGcUndoRetentionTicks) {
                    continue;
                }
            }
            const size_t yl = ::strnlen(snap.yomi, sizeof(snap.yomi));
            const size_t sl = ::strnlen(snap.surface, sizeof(snap.surface));
            if (yl == 0u || sl == 0u) continue;
            survivors.push_back(Survivor{
                std::string(snap.yomi, yl),
                std::string(snap.surface, sl),
                snap.commit_count,
                snap.undo_count,
                snap.last_tick,
                snap.last_undo_tick,
                snap.score_ema,
                eff
            });
        }

        uint32_t newCap = oldCap;
        if (forceResizeIfHigh &&
            static_cast<double>(survivors.size()) / static_cast<double>(newCap) >= 0.65 &&
            newCap < kMaxCapacity) {
            newCap *= 2u;
        }

        // 容量上限に達してもまだ溢れる場合は有効スコア上位 65% に絞る
        const size_t maxAllowed = static_cast<size_t>(static_cast<double>(newCap) * 0.65);
        if (survivors.size() > maxAllowed) {
            std::sort(survivors.begin(), survivors.end(),
                      [](const Survivor& a, const Survivor& b) {
                          return a.eff > b.eff;
                      });
            survivors.resize(maxAllowed);
        }

        const size_t totalBytes = fileSizeForCapacity(newCap);
        std::vector<uint8_t> buf(totalBytes, 0u);
        auto* newHdr = reinterpret_cast<HistoryBinHeader*>(buf.data());
        auto* newSlots = reinterpret_cast<HistoryBinSlot*>(buf.data() + sizeof(HistoryBinHeader));

        std::memcpy(newHdr->magic, kMagic, sizeof(kMagic));
        newHdr->version         = kFormatVer;
        newHdr->capacity        = newCap;
        newHdr->live_count      = 0u;
        newHdr->tombstone_count = 0u;
        newHdr->logical_tick    = tick;
        newHdr->generation      = nextGen;
        newHdr->flags           = 0u;
        newHdr->reserved        = 0u;
        newHdr->salt            = salt;

        const uint32_t mask = newCap - 1u;
        for (const auto& sv : survivors) {
            const uint64_t hash = computeKeyHash(sv.yomi, sv.surface, salt);
            const uint32_t start = static_cast<uint32_t>(hash) & mask;
            for (uint32_t step = 0u; step < newCap; ++step) {
                const uint32_t idx = (start + step) & mask;
                HistoryBinSlot& dst = newSlots[idx];
                if (dst.state == kSlotEmpty) {
                    dst.key_hash       = hash;
                    dst.seq            = 0u;
                    dst.state          = kSlotLive;
                    dst.commit_count   = sv.commitCount;
                    dst.undo_count     = sv.undoCount;
                    dst.flags          = 0u;
                    dst.last_tick      = sv.lastTick;
                    dst.last_undo_tick = sv.lastUndoTick;
                    dst.score_ema      = sv.scoreEma;
                    std::memcpy(dst.yomi, sv.yomi.data(), sv.yomi.size());
                    std::memcpy(dst.surface, sv.surface.data(), sv.surface.size());
                    newHdr->live_count += 1u;
                    break;
                }
            }
        }
        stampHeaderCrc(*newHdr);

        std::filesystem::path tmpPath;
        if (!writeGcTempFileSynced(path_, buf.data(), buf.size(), tmpPath)) {
            setWarning("history.bin: GC failed to write temporary file");
            return false;
        }

#if !defined(_WIN32)
        // POSIX では旧マッピングを退避保持したまま atomicReplaceFile し、
        // 置換成功後（旧 inode が unlink 済みになった後）のみ旧ヘッダへ kHeaderFlagRetired を立てて
        // 他プロセスのホットパス読取（0 syscall）へ即時通知する。失敗時は旧ファイルに一切触れず復元する。
        platform::RwMappedFile oldFile = std::move(file_);
        const bool replaced = platform::atomicReplaceFile(tmpPath, path_);
        if (!replaced) {
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
            file_ = std::move(oldFile);
            setWarning("history.bin: GC replace failed; kept previous mapping");
            return false;
        }
        if (oldFile.isOpen()) {
            auto* oldHdrMut = reinterpret_cast<HistoryBinHeader*>(oldFile.data());
            const uint32_t prevFlags = atomicLoadRelaxed(oldHdrMut->flags);
            atomicStoreRelease(oldHdrMut->flags, prevFlags | kHeaderFlagRetired);
        }
        oldFile.close();
#else
        // Windows では MapViewOfFile 中のファイルへの MoveFileExW 上書きが拒否されるため、
        // 旧マッピングを close() -> atomicReplaceFile() -> 再オープンの順で行う。
        const size_t oldSize = file_.size();
        file_.close();
        const bool replaced = platform::atomicReplaceFile(tmpPath, path_);
        if (!replaced) {
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
            bool dummyCreated = false;
            if (!file_.openOrCreateFixed(path_, oldSize, dummyCreated)) {
                setWarning("history.bin: GC replace failed and reopen failed");
            } else {
                touchReadProbeTimestamp();
                setWarning("history.bin: GC replace failed; reopened previous file");
            }
            return false;
        }
#endif

        bool created = false;
        if (!file_.openOrCreateFixed(path_, totalBytes, created)) {
            setWarning("history.bin: GC replaced file but reopen failed");
            return false;
        }
        commitsSinceFlush_ = 0u;
        if (!validateMappedHeaderLocked()) {
            setWarning("history.bin: GC reopened file failed header validation");
            return false;
        }
        touchReadProbeTimestamp();
        clearWarning();
        return true;
    } catch (...) {
        setWarning("history.bin: unexpected exception during GC");
        return false;
    }
}

bool HistoryBin::compactNow(bool forceResizeIfHigh) noexcept {
    std::unique_lock lock(mutex_);
    return compactOrResizeLocked(forceResizeIfHigh);
}

bool HistoryBin::hasWarning() const noexcept {
    return hasWarning_.load(std::memory_order_acquire);
}

std::string HistoryBin::lastWarning() const {
    std::lock_guard<std::mutex> lock(warningMutex_);
    return lastWarning_;
}

void HistoryBin::setWarning(std::string message) const noexcept {
    try {
        std::lock_guard<std::mutex> lock(warningMutex_);
        lastWarning_ = std::move(message);
    } catch (...) {}
    hasWarning_.store(true, std::memory_order_release);
}

void HistoryBin::clearWarning() const noexcept {
    hasWarning_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(warningMutex_);
    lastWarning_.clear();
}

} // namespace mokz
