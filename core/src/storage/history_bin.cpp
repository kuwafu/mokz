#include "mokz/storage/history_bin.hpp"

#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/storage_checksum.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <random>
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
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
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

void writeSlotSeq(uint32_t& seq, uint32_t value) noexcept {
    std::atomic_ref<uint32_t>(seq).store(value, std::memory_order_release);
}

uint32_t readSlotSeq(const uint32_t& seq) noexcept {
    return std::atomic_ref<const uint32_t>(seq).load(std::memory_order_acquire);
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

bool HistoryBin::validateMappedHeaderLocked() const noexcept {
    if (!file_.isOpen() || file_.size() < sizeof(HistoryBinHeader)) {
        return false;
    }
    const HistoryBinHeader* hdr = headerConst();
    if (std::memcmp(hdr->magic, kMagic, sizeof(kMagic)) != 0 ||
        hdr->version != kFormatVer ||
        !isPowerOfTwo(hdr->capacity) ||
        hdr->capacity < kDefaultCapacity ||
        hdr->capacity > kMaxCapacity) {
        return false;
    }
    if (file_.size() != fileSizeForCapacity(hdr->capacity)) {
        return false;
    }
    if (static_cast<uint32_t>(hdr->header_crc_and_pad & 0xFFFFFFFFULL) != computeHeaderCrc(*hdr)) {
        return false;
    }
    return true;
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
#if defined(_WIN32)
        if (!platform::ensurePrivateDirectory(parent)) {
            setWarning("history.bin: failed to prepare private directory");
            return false;
        }
#else
        std::filesystem::create_directories(parent, ec);
        ec.clear();
#endif
    }

    platform::ScopedFileLock fileLock(lockPath);
    if (!lockPath.empty() && !fileLock.isLocked()) {
        setWarning("history.bin: failed to acquire file lock during open");
        return false;
    }

    HistoryBinHeader probeHdr{};
    uint64_t existingSize = 0u;
    bool exists = false;
    const bool headerReadable = readFileHeaderBytes(path, probeHdr, existingSize, exists);

    uint32_t targetCap = initialCapacity;
    bool needQuarantine = false;
    if (exists && existingSize > 0u) {
        const bool probeValid =
            headerReadable &&
            std::memcmp(probeHdr.magic, kMagic, sizeof(kMagic)) == 0 &&
            probeHdr.version == kFormatVer &&
            isPowerOfTwo(probeHdr.capacity) &&
            probeHdr.capacity >= kDefaultCapacity &&
            probeHdr.capacity <= kMaxCapacity &&
            existingSize == static_cast<uint64_t>(fileSizeForCapacity(probeHdr.capacity)) &&
            static_cast<uint32_t>(probeHdr.header_crc_and_pad & 0xFFFFFFFFULL) == computeHeaderCrc(probeHdr);

        if (probeValid) {
            targetCap = probeHdr.capacity;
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
    } else if (!validateMappedHeaderLocked()) {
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

    path_      = path;
    lockPath_  = lockPath;
    outCreated = created;
    clearWarning();
    return true;
}

void HistoryBin::close() noexcept {
    std::unique_lock lock(mutex_);
    if (file_.isOpen()) {
        (void)file_.flush(true);
    }
    file_.close();
    commitsSinceFlush_ = 0u;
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
    return file_.isOpen() ? headerConst()->capacity : 0u;
}

uint32_t HistoryBin::liveCount() const noexcept {
    std::shared_lock lock(mutex_);
    return file_.isOpen() ? headerConst()->live_count : 0u;
}

uint32_t HistoryBin::tombstoneCount() const noexcept {
    std::shared_lock lock(mutex_);
    return file_.isOpen() ? headerConst()->tombstone_count : 0u;
}

uint64_t HistoryBin::logicalTick() const noexcept {
    std::shared_lock lock(mutex_);
    return file_.isOpen() ? headerConst()->logical_tick : 0u;
}

uint64_t HistoryBin::generation() const noexcept {
    std::shared_lock lock(mutex_);
    return file_.isOpen() ? headerConst()->generation : 0u;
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
    const uint32_t mask = hdr->capacity - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, hdr->salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;

    uint32_t firstTomb = hdr->capacity;
    for (uint32_t step = 0u; step < hdr->capacity; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot& s = slots[idx];
        const uint32_t seqVal = readSlotSeq(s.seq);
        if ((seqVal & 1u) != 0u) {
            continue;
        }
        if (s.state == kSlotEmpty) {
            const uint32_t targetIdx = (firstTomb < hdr->capacity) ? firstTomb : idx;
            HistoryBinSlot& dst = slots[targetIdx];
            const bool reusedTomb = (dst.state == kSlotTombstone);
            const uint32_t curSeq = readSlotSeq(dst.seq);
            writeSlotSeq(dst.seq, (curSeq & ~1u) + 1u);
            dst.key_hash       = hash;
            dst.state          = kSlotLive;
            dst.commit_count   = commitCount;
            dst.undo_count     = undoCount;
            dst.flags          = 0u;
            dst.last_tick      = lastTick;
            dst.last_undo_tick = lastUndoTick;
            dst.score_ema      = std::clamp(std::isfinite(scoreEma) ? scoreEma : kInitialScoreEma,
                                            0.0f, kMaxScoreEma);
            std::memset(dst.yomi, 0, sizeof(dst.yomi));
            std::memset(dst.surface, 0, sizeof(dst.surface));
            std::memcpy(dst.yomi, yomi.data(), yomi.size());
            std::memcpy(dst.surface, surface.data(), surface.size());
            writeSlotSeq(dst.seq, (curSeq & ~1u) + 2u);
            hdr->live_count += 1u;
            if (reusedTomb && hdr->tombstone_count > 0u) {
                hdr->tombstone_count -= 1u;
            }
            stampHeaderCrc(*hdr);
            return;
        }
        if (s.state == kSlotTombstone) {
            if (firstTomb == hdr->capacity) firstTomb = idx;
            continue;
        }
        if (slotMatches(s, hash, yomi, surface)) {
            writeSlotSeq(s.seq, seqVal + 1u);
            s.commit_count   = commitCount;
            s.undo_count     = undoCount;
            s.last_tick      = lastTick;
            s.last_undo_tick = lastUndoTick;
            s.score_ema      = std::clamp(std::isfinite(scoreEma) ? scoreEma : kInitialScoreEma,
                                          0.0f, kMaxScoreEma);
            writeSlotSeq(s.seq, seqVal + 2u);
            stampHeaderCrc(*hdr);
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
    HistoryBinHeader* hdr = headerMut();
    if (initialTick > hdr->logical_tick) {
        hdr->logical_tick = initialTick;
    }
    size_t inserted = 0u;
    for (const auto& e : entries) {
        if (!isStorableKey(e.yomi, e.surface)) {
            continue;
        }
        const double load = static_cast<double>(hdr->live_count + hdr->tombstone_count + 1u) /
                            static_cast<double>(hdr->capacity);
        if (load >= kGcLoadThreshold) {
            if (!compactOrResizeLocked(true)) {
                break;
            }
            hdr = headerMut();
        }
        const uint32_t tick = (e.lastTick > 0u)
                                  ? e.lastTick
                                  : static_cast<uint32_t>(std::min<uint64_t>(hdr->logical_tick, UINT32_MAX));
        upsertRawLocked(e.yomi, e.surface, tick, e.scoreEma,
                        (e.commits == 0u) ? uint16_t{1u} : e.commits, 0u, 0u);
        ++inserted;
    }
    stampHeaderCrc(*hdr);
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
    HistoryBinHeader* hdr = headerMut();
    const double load = static_cast<double>(hdr->live_count + hdr->tombstone_count + 1u) /
                        static_cast<double>(hdr->capacity);
    const double tomb = static_cast<double>(hdr->tombstone_count) /
                        static_cast<double>(hdr->capacity);
    if (load >= kGcLoadThreshold || tomb >= kGcTombstoneRatio) {
        (void)compactOrResizeLocked(true);
        hdr = headerMut();
    }

    hdr->logical_tick += 1u;
    const uint32_t curTick = static_cast<uint32_t>(std::min<uint64_t>(hdr->logical_tick, UINT32_MAX));
    HistoryBinSlot* slots = slotsMut();
    const uint32_t mask = hdr->capacity - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, hdr->salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;

    uint32_t firstTomb = hdr->capacity;
    bool updated = false;
    for (uint32_t step = 0u; step < hdr->capacity; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot& s = slots[idx];
        const uint32_t seqVal = readSlotSeq(s.seq);
        if ((seqVal & 1u) != 0u) {
            continue;
        }
        if (s.state == kSlotEmpty) {
            const uint32_t targetIdx = (firstTomb < hdr->capacity) ? firstTomb : idx;
            HistoryBinSlot& dst = slots[targetIdx];
            const bool reusedTomb = (dst.state == kSlotTombstone);
            const uint32_t curSeq = readSlotSeq(dst.seq);
            writeSlotSeq(dst.seq, (curSeq & ~1u) + 1u);
            dst.key_hash       = hash;
            dst.state          = kSlotLive;
            dst.commit_count   = 1u;
            dst.undo_count     = 0u;
            dst.flags          = 0u;
            dst.last_tick      = curTick;
            dst.last_undo_tick = 0u;
            dst.score_ema      = kInitialScoreEma;
            std::memset(dst.yomi, 0, sizeof(dst.yomi));
            std::memset(dst.surface, 0, sizeof(dst.surface));
            std::memcpy(dst.yomi, yomi.data(), yomi.size());
            std::memcpy(dst.surface, surface.data(), surface.size());
            writeSlotSeq(dst.seq, (curSeq & ~1u) + 2u);
            hdr->live_count += 1u;
            if (reusedTomb && hdr->tombstone_count > 0u) {
                hdr->tombstone_count -= 1u;
            }
            updated = true;
            break;
        }
        if (s.state == kSlotTombstone) {
            if (firstTomb == hdr->capacity) firstTomb = idx;
            continue;
        }
        if (slotMatches(s, hash, yomi, surface)) {
            const float decayed = decayEma(s.score_ema, hdr->logical_tick, s.last_tick);
            const float nextEma = std::clamp(decayed + kCommitBoostEma, 0.0f, kMaxScoreEma);
            writeSlotSeq(s.seq, seqVal + 1u);
            s.commit_count = satAddU16(s.commit_count, 1u);
            s.last_tick    = curTick;
            s.score_ema    = nextEma;
            writeSlotSeq(s.seq, seqVal + 2u);
            updated = true;
            break;
        }
    }

    stampHeaderCrc(*hdr);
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
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    const uint32_t mask = hdr->capacity - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, hdr->salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;
    const uint32_t curTick = static_cast<uint32_t>(std::min<uint64_t>(hdr->logical_tick, UINT32_MAX));

    for (uint32_t step = 0u; step < hdr->capacity; ++step) {
        const uint32_t idx = (start + step) & mask;
        HistoryBinSlot& s = slots[idx];
        const uint32_t seqVal = readSlotSeq(s.seq);
        if ((seqVal & 1u) != 0u) {
            continue;
        }
        if (s.state == kSlotEmpty) {
            break;
        }
        if (slotMatches(s, hash, yomi, surface)) {
            const float decayed = decayEma(s.score_ema, hdr->logical_tick, s.last_tick);
            const float penalized = std::max(0.0f, decayed * kUndoPenaltyFactor - kUndoLinearPenalty);
            writeSlotSeq(s.seq, seqVal + 1u);
            s.undo_count     = satAddU16(s.undo_count, 1u);
            s.last_tick      = curTick;
            s.last_undo_tick = curTick;
            s.score_ema      = penalized;
            writeSlotSeq(s.seq, seqVal + 2u);
            stampHeaderCrc(*hdr);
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
    HistoryBinHeader* hdr = headerMut();
    HistoryBinSlot* slots = slotsMut();
    size_t removed = 0u;
    for (uint32_t i = 0u; i < hdr->capacity; ++i) {
        HistoryBinSlot& s = slots[i];
        const uint32_t seqVal = readSlotSeq(s.seq);
        if ((seqVal & 1u) != 0u || s.state != kSlotLive) {
            continue;
        }
        const size_t sl = ::strnlen(s.surface, sizeof(s.surface));
        if (sl == surface.size() && std::memcmp(s.surface, surface.data(), sl) == 0) {
            writeSlotSeq(s.seq, seqVal + 1u);
            s.state = kSlotTombstone;
            writeSlotSeq(s.seq, seqVal + 2u);
            if (hdr->live_count > 0u) hdr->live_count -= 1u;
            hdr->tombstone_count += 1u;
            ++removed;
        }
    }
    if (removed > 0u) {
        stampHeaderCrc(*hdr);
        (void)file_.flush(false);
        const double tomb = static_cast<double>(hdr->tombstone_count) /
                            static_cast<double>(hdr->capacity);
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
    if (!file_.isOpen()) {
        return res;
    }
    const HistoryBinHeader* hdr = headerConst();
    const HistoryBinSlot* slots = slotsConst();
    const uint32_t mask = hdr->capacity - 1u;
    const uint64_t hash = computeKeyHash(yomi, surface, hdr->salt);
    const uint32_t start = static_cast<uint32_t>(hash) & mask;

    for (uint32_t step = 0u; step < hdr->capacity; ++step) {
        const uint32_t idx = (start + step) & mask;
        const HistoryBinSlot& s = slots[idx];
        const uint32_t seq1 = readSlotSeq(s.seq);
        if ((seq1 & 1u) != 0u) {
            // 書込中・書込中クラッシュのスロットは安全スキップ
            continue;
        }
        const uint16_t state = s.state;
        if (state == kSlotEmpty) {
            break;
        }
        if (state != kSlotLive) {
            continue;
        }
        if (!slotMatches(s, hash, yomi, surface)) {
            continue;
        }
        const uint16_t cc = s.commit_count;
        const uint16_t uc = s.undo_count;
        const uint32_t lt = s.last_tick;
        const uint32_t lu = s.last_undo_tick;
        const float ema   = s.score_ema;
        const float eff   = computeEffectiveScore(s, hdr->logical_tick);
        const uint32_t seq2 = readSlotSeq(s.seq);
        if (seq1 != seq2) {
            continue;
        }
        res.found          = true;
        res.commitCount    = cc;
        res.undoCount      = uc;
        res.lastTick       = lt;
        res.lastUndoTick   = lu;
        res.scoreEma       = ema;
        res.effectiveScore = eff;
        return res;
    }
    return res;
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

        const HistoryBinHeader* oldHdr = headerConst();
        const HistoryBinSlot* oldSlots = slotsConst();
        const uint64_t tick = oldHdr->logical_tick;
        const uint64_t nextGen = oldHdr->generation + 1u;
        const uint64_t salt = oldHdr->salt;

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
        survivors.reserve(oldHdr->live_count);
        for (uint32_t i = 0u; i < oldHdr->capacity; ++i) {
            const HistoryBinSlot& s = oldSlots[i];
            if ((readSlotSeq(s.seq) & 1u) != 0u || s.state != kSlotLive) {
                continue;
            }
            const float eff = computeEffectiveScore(s, tick);
            if (eff < kGcMinEffectiveScore) {
                if (s.undo_count == 0u) {
                    continue;
                }
                const uint64_t refTick = static_cast<uint64_t>(std::max(s.last_tick, s.last_undo_tick));
                if (tick >= refTick && (tick - refTick) >= kGcUndoRetentionTicks) {
                    continue;
                }
            }
            const size_t yl = ::strnlen(s.yomi, sizeof(s.yomi));
            const size_t sl = ::strnlen(s.surface, sizeof(s.surface));
            if (yl == 0u || sl == 0u) continue;
            survivors.push_back(Survivor{
                std::string(s.yomi, yl),
                std::string(s.surface, sl),
                s.commit_count,
                s.undo_count,
                s.last_tick,
                s.last_undo_tick,
                s.score_ema,
                eff
            });
        }

        uint32_t newCap = oldHdr->capacity;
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

        // Windows では MapViewOfFile 中のファイルへの MoveFileExW 上書きが拒否されるため、
        // 一時ファイルへ書き出し（O_EXCL/CREATE_NEW + fsync/FlushFileBuffers）-> 旧マッピングを close()
        // -> atomicReplaceFile() -> 再オープンの順で行う。
        const size_t oldSize = file_.size();
        std::filesystem::path tmpPath;
        if (!writeGcTempFileSynced(path_, buf.data(), buf.size(), tmpPath)) {
            setWarning("history.bin: GC failed to write temporary file");
            return false;
        }

        file_.close();
        bool replaced = platform::atomicReplaceFile(tmpPath, path_);
        if (!replaced) {
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
            bool dummyCreated = false;
            if (!file_.openOrCreateFixed(path_, oldSize, dummyCreated)) {
                setWarning("history.bin: GC replace failed and reopen failed");
            } else {
                setWarning("history.bin: GC replace failed; reopened previous file");
            }
            return false;
        }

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

void HistoryBin::setWarning(std::string message) noexcept {
    try {
        std::lock_guard<std::mutex> lock(warningMutex_);
        lastWarning_ = std::move(message);
    } catch (...) {}
    hasWarning_.store(true, std::memory_order_release);
}

void HistoryBin::clearWarning() noexcept {
    hasWarning_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(warningMutex_);
    lastWarning_.clear();
}

} // namespace mokz
