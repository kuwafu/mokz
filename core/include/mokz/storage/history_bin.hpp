#pragma once

#include "mokz/platform/rw_mapped_file.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mokz {

struct alignas(64) HistoryBinHeader {
    char     magic[8];          // "MKZHIST1"
    uint32_t version;           // 1
    uint32_t capacity;          // 2 の冪 (既定 16384, 最大 65536)
    uint32_t live_count;        // 有効エントリ数
    uint32_t tombstone_count;   // 削除済みスロット数
    uint64_t logical_tick;      // 確定ごとに単調増加する論理時刻
    uint64_t generation;        // GC/リサイズ世代番号
    uint32_t flags;             // 予約 (0)
    uint32_t reserved;          // 0
    uint64_t salt;              // ハッシュシード
    uint64_t header_crc_and_pad;// 下位 32bit: 先頭 56B の CRC32C
};
static_assert(sizeof(HistoryBinHeader) == 64, "HistoryBinHeader must be 64 bytes");

struct alignas(64) HistoryBinSlot {
    uint64_t key_hash;          // FNV-1a 64bit(yomi '\0' surface)
    uint32_t seq;               // 偶数=安定 / 奇数=書込中（seqlock）
    uint16_t state;             // 0=EMPTY, 1=LIVE, 2=TOMBSTONE
    uint16_t commit_count;      // 飽和加算 uint16
    uint16_t undo_count;        // 飽和加算 uint16（確定直後 BackSpace 負フィードバック）
    uint16_t flags;             // 予約 (0)
    uint32_t last_tick;         // 最終確定論理時刻
    uint32_t last_undo_tick;    // 最終 BackSpace 取消論理時刻
    float    score_ema;         // 減衰込み連続値スコア
    char     yomi[48];          // UTF-8 NUL 終端（最大 47 B）
    char     surface[48];       // UTF-8 NUL 終端（最大 47 B）
};
static_assert(sizeof(HistoryBinSlot) == 128, "HistoryBinSlot must be 128 bytes (Plan A)");

struct HistoryLookupResult {
    bool     found          = false;
    uint16_t commitCount    = 0u;
    uint16_t undoCount      = 0u;
    uint32_t lastTick       = 0u;
    uint32_t lastUndoTick   = 0u;
    float    scoreEma       = 0.0f;
    float    effectiveScore = 0.0f; // 現在の logical_tick に減衰・undo 補正を適用した値
};

struct HistorySeedEntry {
    std::string yomi;
    std::string surface;
    uint32_t    lastTick = 0u;
    float       scoreEma = 0.0f;
    uint16_t    commits  = 1u;
};

// 固定長オープンアドレス線形探査ハッシュテーブル（RW mmap, history.bin）。
// - 案 A: 128B スロット / yomi[48]+surface[48] 完全格納 / 既定 16,384 スロット (≈ 2 MiB)
// - seqlock で奇数スロットを安全スキップし、破損時は .corrupt.<ts> へ退避して新規初期化。
class HistoryBin {
public:
    static constexpr char     kMagic[8]         = {'M', 'K', 'Z', 'H', 'I', 'S', 'T', '1'};
    static constexpr uint32_t kFormatVer        = 1u;
    static constexpr uint32_t kDefaultCapacity  = 16384u;
    static constexpr uint32_t kMaxCapacity      = 65536u;
    static constexpr size_t   kMaxKeyFieldBytes = 47u; // NUL 終端を除く最大バイト長

    static constexpr uint16_t kSlotEmpty     = 0u;
    static constexpr uint16_t kSlotLive      = 1u;
    static constexpr uint16_t kSlotTombstone = 2u;

    static constexpr float    kInitialScoreEma     = 1.0f;
    static constexpr float    kCommitBoostEma      = 1.0f;
    static constexpr float    kMaxScoreEma         = 1024.0f;
    static constexpr float    kHalfLifeTicks       = 64.0f;  // 64 確定で半減
    static constexpr float    kUndoPenaltyFactor   = 0.5f;   // 確定直後 BackSpace でスコア半減
    static constexpr float    kUndoLinearPenalty   = 0.35f;  // 負のフィードバック減算
    static constexpr float    kGcMinEffectiveScore = 0.02f;  // GC 時の足切り閾値
    static constexpr uint64_t kGcUndoRetentionTicks = 256u;  // 一定 tick 経過後は undo_count > 0 でも GC 回収可
    static constexpr double   kGcLoadThreshold     = 0.70;
    static constexpr double   kGcTombstoneRatio    = 0.25;
    static constexpr uint64_t kDefaultSalt         = 0xA5A55A5A3C3C9696ULL;
    static constexpr uint32_t kHeaderFlagRetired   = 1u;    // POSIX GC 置換後の旧 unlinked inode 引退通知ビット
    static constexpr uint32_t kMaxSeqlockRetries   = 32u;   // 競合時の同一スロット再試行上限（クラッシュ奇数スロット無限ループ防止）
    static constexpr uint32_t kMaxOpenRetiredRetries = 8u;  // 引退ヘッダ観測時の再オープン有限リトライ上限
    static constexpr int64_t  kReadIdentityProbeIntervalMs = 1000; // 読取側の probeFileIdentity 間引き間隔 (ms)
    static constexpr size_t   kDefaultMaxPrefixExtraBytes = 12u; // 前方一致の読み余剰バイト上限 (+4文字相当)

    HistoryBin() noexcept = default;
    ~HistoryBin() noexcept { close(); }

    HistoryBin(const HistoryBin&) = delete;
    HistoryBin& operator=(const HistoryBin&) = delete;

    static constexpr size_t fileSizeForCapacity(uint32_t capacity) noexcept {
        return sizeof(HistoryBinHeader) + static_cast<size_t>(capacity) * sizeof(HistoryBinSlot);
    }

    static bool isStorableKey(std::string_view yomi, std::string_view surface) noexcept;

    // 既存ファイルを検証して開くか新規作成する。
    // 破損ファイル検知時は <path>.corrupt.<ts> へ退避した上で新規作成し、outRecoveredFromCorruption=true を返す。
    bool openOrCreate(const std::filesystem::path& path,
                      const std::filesystem::path& lockPath,
                      bool& outCreated,
                      bool* outRecoveredFromCorruption = nullptr,
                      uint32_t initialCapacity = kDefaultCapacity) noexcept;

    void close() noexcept;
    bool flush(bool sync = false) noexcept;

    bool isOpen() const noexcept;
    uint32_t capacity() const noexcept;
    uint32_t liveCount() const noexcept;
    uint32_t tombstoneCount() const noexcept;
    uint64_t logicalTick() const noexcept;
    uint64_t generation() const noexcept;

    // 初回作成時の既存履歴（user_history.dat / .decay）からの非破壊シード投入
    size_t seedEntries(const std::vector<HistorySeedEntry>& entries, uint64_t initialTick = 0u) noexcept;

    // O(1) 確定記録（必要時は自動で GC / リサイズ）
    bool recordCommit(std::string_view yomi, std::string_view surface) noexcept;

    // O(1) 確定直後 BackSpace による負フィードバック（減衰 + undo_count 加算）
    bool recordUndo(std::string_view yomi, std::string_view surface) noexcept;

    // surface 一致エントリをすべて TOMBSTONE 化（Ctrl+D / purgeWord 用）
    size_t removeBySurface(std::string_view surface) noexcept;

    // ロック共有・atomic seqlock 保護付きの O(1) 参照
    HistoryLookupResult lookup(std::string_view yomi, std::string_view surface) const noexcept;

    // 読み完全一致・前方一致の有効エントリ列挙（effectiveScore 降順、effectiveScore <= 0 は除外）
    std::vector<std::string> collectExact(std::string_view yomi, size_t maxResults = 32u) const;
    std::vector<std::string> collectPrefix(std::string_view prefix,
                                           size_t maxResults = 32u,
                                           size_t maxExtraBytes = kDefaultMaxPrefixExtraBytes) const;
    // 有効エントリの (yomi, surface) スナップショット（lastTick 降順・effectiveScore 降順）
    std::vector<std::pair<std::string, std::string>> collectSnapshot(size_t maxResults = 1000u) const;

    // 手動/テスト用 GC & リサイズ実行（ロード率・tombstone 整理）
    bool compactNow(bool forceResizeIfHigh = true) noexcept;

    // 外部・別プロセスによるファイル置換を明示検知して再オープンする（置換追従成功時 true）
    bool refreshIfReplaced() const noexcept;

    // 警告状態（GC 後の再オープン失敗など）
    bool hasWarning() const noexcept;
    std::string lastWarning() const;

    // 現在の logical_tick における有効スコアを計算
    static float computeEffectiveScore(const HistoryBinSlot& slot, uint64_t currentTick) noexcept;

private:
    static bool isPowerOfTwo(uint32_t v) noexcept { return v != 0u && (v & (v - 1u)) == 0u; }
    static uint32_t computeHeaderCrc(const HistoryBinHeader& hdr) noexcept;
    static void stampHeaderCrc(HistoryBinHeader& hdr) noexcept;
    static uint64_t computeKeyHash(std::string_view yomi, std::string_view surface, uint64_t salt) noexcept;
    static bool slotMatches(const HistoryBinSlot& slot,
                            uint64_t hash,
                            std::string_view yomi,
                            std::string_view surface) noexcept;
    static float decayEma(float ema, uint64_t currentTick, uint32_t lastTick) noexcept;

    HistoryBinHeader* headerMut() const noexcept {
        return reinterpret_cast<HistoryBinHeader*>(file_.data());
    }
    const HistoryBinHeader* headerConst() const noexcept {
        return reinterpret_cast<const HistoryBinHeader*>(file_.data());
    }
    HistoryBinSlot* slotsMut() const noexcept {
        return reinterpret_cast<HistoryBinSlot*>(file_.data() + sizeof(HistoryBinHeader));
    }
    const HistoryBinSlot* slotsConst() const noexcept {
        return reinterpret_cast<const HistoryBinSlot*>(file_.data() + sizeof(HistoryBinHeader));
    }

    enum class HeaderValidationStatus : uint8_t {
        Valid = 0,
        Retired,
        Corrupt,
    };

    static HeaderValidationStatus validateHeaderStruct(const HistoryBinHeader& hdr,
                                                       uint64_t fileSize) noexcept;
    HeaderValidationStatus validateMappedHeaderStatusLocked() const noexcept;
    bool validateMappedHeaderLocked() const noexcept;
    void touchReadProbeTimestamp() const noexcept;
    bool needsRefreshForReadLocked(bool forceProbe) const noexcept;
    bool needsRefreshUnconditionalLocked() const noexcept;
    bool reopenExistingLocked(bool alreadyHoldingFileLock = false) const noexcept;
    void ensureFreshMappingForReadLocked(std::shared_lock<std::shared_mutex>& readLock) const noexcept;
    void ensureFreshMappingWriteLocked() noexcept;
    void initEmptyHeaderLocked(uint32_t capacity, uint64_t generation, uint64_t tick, uint64_t salt) noexcept;
    bool quarantineCorruptFileNoexcept(const std::filesystem::path& path) noexcept;
    bool compactOrResizeLocked(bool forceResizeIfHigh) noexcept;
    void upsertRawLocked(std::string_view yomi,
                         std::string_view surface,
                         uint32_t lastTick,
                         float scoreEma,
                         uint16_t commitCount,
                         uint16_t undoCount,
                         uint32_t lastUndoTick) noexcept;

    void setWarning(std::string message) const noexcept;
    void clearWarning() const noexcept;

    mutable std::shared_mutex      mutex_;
    mutable platform::RwMappedFile file_;
    std::filesystem::path          path_;
    std::filesystem::path          lockPath_;
    size_t                         commitsSinceFlush_ = 0u;
    mutable std::atomic<int64_t>   lastReadProbeMs_{0};
    mutable std::atomic<bool>      hasWarning_{false};
    mutable std::mutex             warningMutex_;
    mutable std::string            lastWarning_;
};

} // namespace mokz
