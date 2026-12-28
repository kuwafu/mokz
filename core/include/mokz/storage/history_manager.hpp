#pragma once

#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/decay_history.hpp"
#include "mokz/storage/history_bin.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <list>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mokz {

// 学習履歴マネージャ（history.bin 単一正本構成）。
// 旧 user_history.dat / user_history.dat.decay は初回移行・破損再作成時の read-only import のみに使用し、
// 確定・Undo・削除時のディスク書込は history.bin (RW mmap) へ一本化する。
class HistoryManager {
public:
    static constexpr size_t MAX_UNI_HISTORY             = 1000u;
    static constexpr size_t MAX_LOAD_HISTORY_SIZE       = 200u;
    static constexpr size_t MAX_BINARY_STRING_BYTES     = 1024u;              // P-6: レガシー .dat 1 文字列あたりの最大長
    static constexpr size_t MAX_LOAD_HISTORY_FILE_BYTES = 4u * 1024u * 1024u; // レガシー .dat 読込上限 (4 MiB)

    ~HistoryManager() noexcept {
        try {
            save();
        } catch (...) {}
    }

    // learning = false 時は既存学習ファイルを削除せず、読込・書込・参照をすべて遮断する。
    void setLearningEnabled(bool enabled) {
        std::unique_lock lock(mutex_);
        const bool prev = learningEnabled_;
        learningEnabled_ = enabled;
        learningEnabledAtomic_.store(enabled, std::memory_order_release);
        if (!enabled) {
            clearInMemoryLocked();
        } else if (!prev && !configuredUserDir_.empty()) {
            loadFromCurrentPathsLocked();
        }
    }

    bool isLearningEnabled() const noexcept {
        return learningEnabledAtomic_.load(std::memory_order_acquire);
    }

    // 既定のユーザーデータディレクトリからロードする
    void initFromDefaultDir() {
        initFromDirectory(platform::defaultUserDataDir());
    }

    // 任意のディレクトリを指定してロードする（テスト・サーバー注入用）
    void initFromDirectory(const std::filesystem::path& userDir) {
        std::unique_lock lock(mutex_);
        clearInMemoryLocked();
        configuredUserDir_ = userDir;

        if (userDir.empty()) {
            legacyHistoryPath_.clear();
            legacyDecayPath_.clear();
            historyBinPath_.clear();
            lockPath_.clear();
            return;
        }

        legacyHistoryPath_ = userDir / "user_history.dat";
        legacyDecayPath_   = userDir / "user_history.dat.decay";
        historyBinPath_    = userDir / "history.bin";
        lockPath_          = userDir / "user_history.lock";

        if (!learningEnabled_) {
            return;
        }

        loadFromCurrentPathsLocked();
    }

    void save() const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return;
        (void)historyBin_.flush(false);
    }

    void recordUndo(std::string_view yomi, std::string_view word) {
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return;
        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        // HistoryBin::recordUndo は RW mmap への直接反映と同時に file_.flush(false) を実行する。
        (void)historyBin_.recordUndo(yomi, word);
    }

    HistoryLookupResult lookupHistoryBin(std::string_view yomi, std::string_view word) const noexcept {
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return {};
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return historyBin_.lookup(yomi, word);
    }

    const HistoryBin& historyBin() const noexcept { return historyBin_; }
    HistoryBin& historyBin() noexcept { return historyBin_; }

    std::vector<std::string> lastLoadWarnings() const {
        std::shared_lock lock(mutex_);
        return lastLoadWarnings_;
    }

    void recordCommit(const std::string& yomi, const std::string& word) {
        if (!HistoryBin::isStorableKey(yomi, word)) return;
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return;
        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        (void)historyBin_.recordCommit(yomi, word);
    }

    void purgeWord(const std::string& targetWord) {
        if (targetWord.empty()) return;
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return;
        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        (void)historyBin_.removeBySurface(targetWord);
    }

    // スレッド安全な参照用 API（history.bin 単一正本から列挙）
    std::vector<std::string> getExact(std::string_view yomi, size_t maxResults = 32u) const {
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return {};
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return historyBin_.collectExact(yomi, maxResults);
    }

    std::vector<std::string> getPrefix(std::string_view prefix, size_t maxResults = 32u) const {
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return {};
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return historyBin_.collectPrefix(prefix, maxResults);
    }

    std::vector<std::pair<std::string, std::string>> getHistorySnapshot(
        size_t maxResults = MAX_UNI_HISTORY) const {
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return {};
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return historyBin_.collectSnapshot(maxResults);
    }

private:
    struct PairViewHash {
        size_t operator()(const std::pair<std::string_view, std::string_view>& p) const noexcept {
            const size_t h1 = std::hash<std::string_view>{}(p.first);
            const size_t h2 = std::hash<std::string_view>{}(p.second);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };

    static bool readBinaryStringFromBuf(const std::string& raw,
                                        size_t& pos,
                                        std::string& s,
                                        size_t maxLen = MAX_BINARY_STRING_BYTES) {
        std::uint16_t len = 0;
        if (raw.size() - pos < sizeof(len)) return false;
        std::memcpy(&len, raw.data() + pos, sizeof(len));
        pos += sizeof(len);
        if (static_cast<size_t>(len) > maxLen || raw.size() - pos < static_cast<size_t>(len)) {
            return false;
        }
        s.assign(raw.data() + pos, static_cast<size_t>(len));
        pos += static_cast<size_t>(len);
        return true;
    }

    // 初回移行・破損再作成時専用の旧 user_history.dat 読取（厳格 read-only・書戻し一切なし）
    static std::vector<std::pair<std::string, std::string>> loadLegacyCommitHistoryReadOnly(
        const std::filesystem::path& path) {
        std::vector<std::pair<std::string, std::string>> out;
        if (path.empty()) return out;

        std::string raw;
        bool exists = false;
        if (platform::readRegularFileBounded(
                path, MAX_LOAD_HISTORY_FILE_BYTES, false, raw, exists, nullptr) !=
                platform::BoundedReadStatus::Ok ||
            !exists) {
            return out;
        }

        // P-6: std::list + ハッシュインデックスで重複排除・先頭移動・上限切り詰めを O(N) で実行
        using EntryList = std::list<std::pair<std::string, std::string>>;
        EntryList loadedList;
        std::unordered_map<std::pair<std::string_view, std::string_view>, EntryList::iterator, PairViewHash> index;
        index.reserve(MAX_LOAD_HISTORY_SIZE * 2u);

        size_t pos = 0u;
        while (pos < raw.size()) {
            const std::uint8_t type = static_cast<std::uint8_t>(raw[pos++]);
            if (type == 1u) {
                std::string yomi, word;
                if (!readBinaryStringFromBuf(raw, pos, yomi, MAX_BINARY_STRING_BYTES) ||
                    !readBinaryStringFromBuf(raw, pos, word, MAX_BINARY_STRING_BYTES)) {
                    break;
                }
                if (!HistoryBin::isStorableKey(yomi, word)) {
                    continue;
                }

                const std::pair<std::string_view, std::string_view> key{yomi, word};
                auto it = index.find(key);
                if (it != index.end()) {
                    loadedList.splice(loadedList.begin(), loadedList, it->second);
                } else {
                    loadedList.emplace_front(std::move(yomi), std::move(word));
                    auto frontIt = loadedList.begin();
                    index.emplace(
                        std::pair<std::string_view, std::string_view>{frontIt->first, frontIt->second},
                        frontIt);
                    if (loadedList.size() > MAX_LOAD_HISTORY_SIZE) {
                        const auto& tail = loadedList.back();
                        index.erase(std::pair<std::string_view, std::string_view>{tail.first, tail.second});
                        loadedList.pop_back();
                    }
                }
            } else if (type == 2u) {
                // 廃止済み bigram レコードは既存 user_history.dat 互換のため読み飛ばす
                std::string prev, next;
                if (!readBinaryStringFromBuf(raw, pos, prev, MAX_BINARY_STRING_BYTES) ||
                    !readBinaryStringFromBuf(raw, pos, next, MAX_BINARY_STRING_BYTES)) {
                    break;
                }
            } else {
                break;
            }
        }

        out.assign(std::make_move_iterator(loadedList.begin()),
                   std::make_move_iterator(loadedList.end()));
        return out;
    }

    void importLegacyHistoryToBinLocked() {
        DecayHistory legacyDecay;
        std::error_code ec;
        if (!legacyDecayPath_.empty()) {
            const auto dst = std::filesystem::symlink_status(legacyDecayPath_, ec);
            if (!ec && std::filesystem::is_regular_file(dst) && !std::filesystem::is_symlink(dst)) {
                bool decayCorrupt = false;
                legacyDecay.load(legacyDecayPath_, &decayCorrupt);
                if (decayCorrupt) {
                    lastLoadWarnings_.push_back(
                        "user_history.dat.decay: invalid magic or truncated file, skipped");
                }
            }
        }

        std::vector<std::pair<std::string, std::string>> legacyCommits;
        ec.clear();
        if (!legacyHistoryPath_.empty()) {
            const auto hst = std::filesystem::symlink_status(legacyHistoryPath_, ec);
            if (!ec && std::filesystem::is_regular_file(hst) && !std::filesystem::is_symlink(hst)) {
                legacyCommits = loadLegacyCommitHistoryReadOnly(legacyHistoryPath_);
            }
        }

        if (legacyDecay.records().empty() && legacyCommits.empty()) {
            return;
        }

        // 旧 .decay の tick = 0xFFFFFFFF 折返し・飽和や二重減衰を防ぐため、
        // 移行時点で減衰済みスコアを計算し、history.bin 側は小さな正規化 tick (1..baseTick) から開始する。
        const uint32_t baseTick = static_cast<uint32_t>(
            std::max<size_t>(1u, legacyCommits.size()));

        std::vector<HistorySeedEntry> seeds;
        seeds.reserve(legacyDecay.records().size() + legacyCommits.size());
        std::unordered_set<std::pair<std::string_view, std::string_view>, PairViewHash> seenKeys;
        seenKeys.reserve(legacyDecay.records().size() + legacyCommits.size());

        const uint32_t dTick = legacyDecay.currentTick();
        for (const auto& r : legacyDecay.records()) {
            const uint32_t diff = DecayHistory::safeTickDiff(dTick, r.lastCommitTick);
            const uint32_t shifts = diff / DecayHistory::DECAY_INTERVAL_TICKS;
            const uint16_t curScore = (shifts >= 16u)
                                          ? uint16_t{0u}
                                          : static_cast<uint16_t>(r.score >> shifts);
            const float ema = static_cast<float>(curScore) /
                              static_cast<float>(DecayHistory::INITIAL_SCORE);
            // legacyDecay の実スコア（減衰済み 0 含む）を優先し、user_history.dat による復活・上書きを防ぐ
            seenKeys.emplace(std::string_view(r.yomi), std::string_view(r.word));
            if (ema <= 0.0f) continue;
            seeds.push_back(HistorySeedEntry{
                std::string(r.yomi), std::string(r.word), baseTick, ema, 1u
            });
        }

        for (size_t i = 0u; i < legacyCommits.size(); ++i) {
            const auto& entry = legacyCommits[i];
            const std::pair<std::string_view, std::string_view> key{entry.first, entry.second};
            if (seenKeys.count(key) > 0u) {
                continue;
            }
            seenKeys.emplace(key);
            // 先頭ほど新しい順序を lastTick に反映する (baseTick .. 1)
            const uint32_t recTick = baseTick - static_cast<uint32_t>(i);
            seeds.push_back(HistorySeedEntry{
                entry.first, entry.second, recTick, HistoryBin::kInitialScoreEma, 1u
            });
        }

        if (!seeds.empty()) {
            (void)historyBin_.seedEntries(seeds, static_cast<uint64_t>(baseTick));
        }
    }

    void clearInMemoryLocked() {
        historyBin_.close();
        lastLoadWarnings_.clear();
    }

    void loadFromCurrentPathsLocked() {
        if (historyBinPath_.empty()) return;
        platform::ScopedFileLock fileLock(lockPath_);
        if (!fileLock.isLocked()) {
            return;
        }
        bool created = false;
        bool recoveredFromCorruption = false;
        if (!historyBin_.openOrCreate(
                historyBinPath_, lockPath_, created, &recoveredFromCorruption)) {
            if (historyBin_.hasWarning()) {
                lastLoadWarnings_.push_back(historyBin_.lastWarning());
            }
            return;
        }
        if (recoveredFromCorruption) {
            lastLoadWarnings_.push_back(
                "history.bin: corrupt or incompatible header quarantined (.corrupt.*) and recreated from legacy history");
        }
        if (created) {
            importLegacyHistoryToBinLocked();
        }
    }

    mutable std::shared_mutex mutex_;
    bool learningEnabled_ = true;
    std::atomic<bool> learningEnabledAtomic_{true};
    std::filesystem::path configuredUserDir_;
    std::filesystem::path legacyHistoryPath_;
    std::filesystem::path legacyDecayPath_;
    std::filesystem::path historyBinPath_;
    std::filesystem::path lockPath_;
    std::vector<std::string> lastLoadWarnings_;
    mutable HistoryBin historyBin_;
};

} // namespace mokz
