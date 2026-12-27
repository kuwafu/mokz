#pragma once

#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/decay_history.hpp"
#include "mokz/storage/history_bin.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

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

class HistoryManager {
public:
    static constexpr size_t MAX_UNI_HISTORY            = 1000;
    static constexpr size_t MAX_BI_PER_WORD            = 5;
    static constexpr size_t MAX_BIGRAM_KEYS            = 1000; // P-6: bigramHistory_ 総キー数上限
    static constexpr size_t MAX_BIGRAM_WORD_BYTES      = 24;
    static constexpr size_t MAX_LOAD_HISTORY_SIZE      = 200;
    static constexpr size_t MAX_BINARY_STRING_BYTES    = 1024; // P-6: readBinaryString 1 文字列あたりの最大長
    static constexpr size_t MAX_HISTORY_FILE_BYTES     = 512u * 1024u;       // H6: コンパクション閾値 (512 KiB)
    static constexpr size_t MAX_LOAD_HISTORY_FILE_BYTES = 4u * 1024u * 1024u; // H6: 読込前上限 (4 MiB)
    static constexpr size_t DECAY_FLUSH_EVERY_COMMITS  = 16u;                 // H6: 16 確定ごとに .decay 書出
    static constexpr std::chrono::seconds DECAY_FLUSH_INTERVAL{10};           // H6: 10 秒経過で .decay 書出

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
            historyPath_.clear();
            decayHistoryPath_.clear();
            historyBinPath_.clear();
            lockPath_.clear();
            return;
        }

        historyPath_      = userDir / "user_history.dat";
        decayHistoryPath_ = userDir / "user_history.dat.decay";
        historyBinPath_   = userDir / "history.bin";
        lockPath_         = userDir / "user_history.lock";

        if (!learningEnabled_) {
            return;
        }

        loadFromCurrentPathsLocked();
    }

    void save() const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return;
        (void)historyBin_.flush(false);
        std::lock_guard<std::mutex> flushLock(decayFlushMutex_);
        if (!decayDirty_) return;
        saveDecayLocked();
    }

    void recordUndo(std::string_view yomi, std::string_view word) {
        if (!learningEnabledAtomic_.load(std::memory_order_acquire)) return;
        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        const bool binUpdated = historyBin_.recordUndo(yomi, word);
        const auto decayOutcome = decayHistory_.recordUndo(yomi, word);

        bool shouldRemoveFromCommit = (decayOutcome == DecayHistory::UndoOutcome::Removed);
        if (!shouldRemoveFromCommit && binUpdated) {
            const auto postUndo = historyBin_.lookup(yomi, word);
            if (postUndo.found && postUndo.effectiveScore <= 0.0f) {
                shouldRemoveFromCommit = true;
            }
        }

        if (shouldRemoveFromCommit) {
            const size_t prevSize = commitHistory_.size();
            commitHistory_.erase(
                std::remove_if(commitHistory_.begin(), commitHistory_.end(),
                    [&](const auto& item) {
                        return item.first == yomi && item.second == word;
                    }),
                commitHistory_.end());
            if (commitHistory_.size() != prevSize) {
                rewriteHistoryFileLocked();
            }
        }

        if (decayOutcome != DecayHistory::UndoOutcome::NotFound) {
            std::lock_guard<std::mutex> flushLock(decayFlushMutex_);
            if (decayOutcome == DecayHistory::UndoOutcome::Removed) {
                saveDecayLocked();
            } else {
                decayDirty_ = true;
            }
        }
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
        const bool decayLearnable = DecayHistory::isLearnableWord(yomi, word);
        const bool binStorable    = HistoryBin::isStorableKey(yomi, word);
        if (!decayLearnable && !binStorable) return;

        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        if (binStorable) {
            (void)historyBin_.recordCommit(yomi, word);
        }
        // DecayHistory / user_history.dat は既存の 24B（読み 8 文字）上限とフォーマット互換を維持する。
        // 25〜47B（約 9〜15 文字）の読みは HistoryBin 側のみで学習する。
        if (!decayLearnable) return;

        decayHistory_.recordCommit(yomi, word);

        auto it = std::find_if(commitHistory_.begin(), commitHistory_.end(),
            [&](const std::pair<std::string, std::string>& entry) {
                return entry.first == yomi && entry.second == word;
            });
        if (it != commitHistory_.end()) commitHistory_.erase(it);
        commitHistory_.push_front(std::make_pair(yomi, word));
        while (commitHistory_.size() > MAX_UNI_HISTORY) commitHistory_.pop_back();

        bool addedBigram = false;
        const std::string prevWord = lastCommittedWord_;
        if (!prevWord.empty() && prevWord.size() <= MAX_BIGRAM_WORD_BYTES &&
            word.size() <= MAX_BIGRAM_WORD_BYTES) {
            addedBigram = insertBigramLocked(prevWord, word);
        }
        lastCommittedWord_ = word;

        if (!historyPath_.empty()) {
            const size_t uniBytes = 1u + 2u + yomi.size() + 2u + word.size();
            const size_t biBytes = addedBigram ? (1u + 2u + prevWord.size() + 2u + word.size()) : 0u;
            if (historyFileBytes_ + uniBytes + biBytes >= MAX_HISTORY_FILE_BYTES) {
                rewriteHistoryFileLocked();
            } else {
                platform::ScopedFileLock fileLock(lockPath_);
                if (fileLock.isLocked()) {
                    appendHistoryRecordLocked(1, yomi, word);
                    if (addedBigram) {
                        appendHistoryRecordLocked(2, prevWord, word);
                    }
                }
            }
        }

        // H6: 毎回の同期 .decay 全書換を避け、件数または時間間隔でバッチ化する
        const auto now = std::chrono::steady_clock::now();
        bool flushNow = false;
        {
            std::lock_guard<std::mutex> flushLock(decayFlushMutex_);
            if (!decayDirty_) {
                decayDirty_ = true;
                if (lastDecayFlush_ == std::chrono::steady_clock::time_point{}) {
                    lastDecayFlush_ = now;
                }
            }
            ++pendingDecayCommits_;
            if (pendingDecayCommits_ >= DECAY_FLUSH_EVERY_COMMITS ||
                (now - lastDecayFlush_) >= DECAY_FLUSH_INTERVAL) {
                flushNow = true;
            }
            if (flushNow) {
                saveDecayLocked();
            }
        }
    }

    void purgeWord(const std::string& targetWord) {
        if (targetWord.empty()) return;

        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        decayHistory_.removeEntry(targetWord);
        (void)historyBin_.removeBySurface(targetWord);
        {
            std::lock_guard<std::mutex> flushLock(decayFlushMutex_);
            saveDecayLocked();
        }

        commitHistory_.erase(
            std::remove_if(commitHistory_.begin(), commitHistory_.end(),
                [&](const auto& item) { return item.second == targetWord; }),
            commitHistory_.end());

        auto eraseKeyFromOrder = [&](const std::string& key) {
            bigramKeyOrder_.erase(
                std::remove(bigramKeyOrder_.begin(), bigramKeyOrder_.end(), key),
                bigramKeyOrder_.end());
        };

        if (bigramHistory_.erase(targetWord) > 0u) {
            eraseKeyFromOrder(targetWord);
        }
        for (auto it = bigramHistory_.begin(); it != bigramHistory_.end();) {
            auto& nextList = it->second;
            nextList.erase(std::remove(nextList.begin(), nextList.end(), targetWord), nextList.end());
            if (nextList.empty()) {
                eraseKeyFromOrder(it->first);
                it = bigramHistory_.erase(it);
            } else {
                ++it;
            }
        }

        rewriteHistoryFileLocked();
    }

    // スレッド安全な参照用 API（読み取りロック下でスナップショットを返す）
    std::vector<std::string> getDecayExact(const std::string& yomi) const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return decayHistory_.getWordsForExact(yomi);
    }

    std::vector<std::string> getDecayPrefix(const std::string& prefix) const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return decayHistory_.getWordsForPrefix(prefix);
    }

    std::vector<std::string> getCommitExact(const std::string& yomi) const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        std::vector<std::string> res;
        for (const auto& entry : commitHistory_) {
            if (entry.first == yomi) res.push_back(entry.second);
        }
        return res;
    }

    std::vector<std::string> getCommitPrefix(const std::string& prefix) const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        std::vector<std::string> res;
        for (const auto& entry : commitHistory_) {
            if (entry.first.size() > prefix.size() &&
                entry.first.size() <= prefix.size() + 12 &&
                entry.first.rfind(prefix, 0) == 0) {
                res.push_back(entry.second);
            }
        }
        return res;
    }

    std::vector<std::pair<std::string, std::string>> getCommitHistorySnapshot() const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return {commitHistory_.begin(), commitHistory_.end()};
    }

    size_t bigramKeyCount() const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return 0;
        return bigramHistory_.size();
    }

    std::string lastCommittedWord() const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return {};
        return lastCommittedWord_;
    }

    size_t historyFileBytes() const noexcept {
        std::shared_lock lock(mutex_);
        return historyFileBytes_;
    }

    bool hasPendingDecayFlush() const noexcept {
        std::lock_guard<std::mutex> flushLock(decayFlushMutex_);
        return decayDirty_;
    }

private:
    struct PairViewHash {
        size_t operator()(const std::pair<std::string_view, std::string_view>& p) const noexcept {
            const size_t h1 = std::hash<std::string_view>{}(p.first);
            const size_t h2 = std::hash<std::string_view>{}(p.second);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };

    static void appendBinaryStringToBuf(std::vector<char>& buf, const std::string& s) {
        const auto len = static_cast<std::uint16_t>(
            std::min<std::size_t>(s.size(), MAX_BINARY_STRING_BYTES));
        const size_t off = buf.size();
        buf.resize(off + sizeof(len) + len);
        std::memcpy(buf.data() + off, &len, sizeof(len));
        if (len > 0) {
            std::memcpy(buf.data() + off + sizeof(len), s.data(), len);
        }
    }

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

    static bool readHistoryFileBounded(const std::filesystem::path& path,
                                       size_t maxBytes,
                                       std::string& outRaw) {
        outRaw.clear();
#if defined(_WIN32)
        HANDLE h = ::CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(h, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            ::CloseHandle(h);
            return false;
        }
        char buf[4096];
        while (true) {
            DWORD readBytes = 0;
            if (!::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &readBytes, nullptr)) {
                ::CloseHandle(h);
                outRaw.clear();
                return false;
            }
            if (readBytes == 0) break;
            if (outRaw.size() + static_cast<size_t>(readBytes) > maxBytes) {
                ::CloseHandle(h);
                outRaw.clear();
                return false;
            }
            outRaw.append(buf, static_cast<size_t>(readBytes));
        }
        ::CloseHandle(h);
        return true;
#else
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st {};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return false;
        }
        char buf[4096];
        while (true) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                ::close(fd);
                outRaw.clear();
                return false;
            }
            if (n == 0) break;
            if (outRaw.size() + static_cast<size_t>(n) > maxBytes) {
                ::close(fd);
                outRaw.clear();
                return false;
            }
            outRaw.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        return true;
#endif
    }

    // P-6: bigramHistory_ の総キー数を MAX_BIGRAM_KEYS 以内に保ちつつ挿入（新規追加されたら true）
    bool insertBigramLocked(const std::string& prev, const std::string& next) {
        auto bit = bigramHistory_.find(prev);
        if (bit == bigramHistory_.end()) {
            while (bigramHistory_.size() >= MAX_BIGRAM_KEYS && !bigramKeyOrder_.empty()) {
                const std::string oldest = std::move(bigramKeyOrder_.front());
                bigramKeyOrder_.pop_front();
                bigramHistory_.erase(oldest);
            }
            if (bigramHistory_.size() >= MAX_BIGRAM_KEYS) {
                bigramHistory_.erase(bigramHistory_.begin());
            }
            auto [insertedIt, ok] = bigramHistory_.emplace(prev, std::vector<std::string>{});
            (void)ok;
            bigramKeyOrder_.push_back(prev);
            bit = insertedIt;
        }
        auto& nextWords = bit->second;
        if (std::find(nextWords.begin(), nextWords.end(), next) != nextWords.end()) {
            return false;
        }
        nextWords.push_back(next);
        while (nextWords.size() > MAX_BI_PER_WORD) nextWords.pop_back();
        return true;
    }

    void saveDecayLocked() const {
        if (decayHistoryPath_.empty()) return;
        try {
            platform::ScopedFileLock fileLock(lockPath_);
            if (!fileLock.isLocked()) return;
            decayHistory_.save(decayHistoryPath_);
            decayDirty_ = false;
            pendingDecayCommits_ = 0u;
            lastDecayFlush_ = std::chrono::steady_clock::now();
        } catch (...) {}
    }

    void appendHistoryRecordLocked(std::uint8_t type, const std::string& first, const std::string& second) const {
        if (historyPath_.empty()) return;
        try {
            std::vector<char> rec;
            rec.reserve(1 + 4 + first.size() + second.size());
            rec.push_back(static_cast<char>(type));
            appendBinaryStringToBuf(rec, first);
            appendBinaryStringToBuf(rec, second);
            if (platform::appendPrivateFile(historyPath_, rec.data(), rec.size())) {
                historyFileBytes_ += rec.size();
            }
        } catch (...) {}
    }

    void rewriteHistoryFileLocked() const {
        if (historyPath_.empty()) return;
        try {
            platform::ScopedFileLock fileLock(lockPath_);
            if (!fileLock.isLocked()) return;
            std::vector<char> buf;
            buf.reserve(commitHistory_.size() * 48 + bigramHistory_.size() * 64);
            for (const auto& entry : commitHistory_) {
                buf.push_back(static_cast<char>(1));
                appendBinaryStringToBuf(buf, entry.first);
                appendBinaryStringToBuf(buf, entry.second);
            }
            for (const auto& entry : bigramHistory_) {
                for (const auto& next : entry.second) {
                    buf.push_back(static_cast<char>(2));
                    appendBinaryStringToBuf(buf, entry.first);
                    appendBinaryStringToBuf(buf, next);
                }
            }
            if (platform::writePrivateFileAtomically(historyPath_, buf.data(), buf.size())) {
                historyFileBytes_ = buf.size();
            }
        } catch (...) {}
    }

    void loadHistoryLocked() {
        if (historyPath_.empty()) return;
        std::string raw;
        if (!readHistoryFileBounded(historyPath_, MAX_LOAD_HISTORY_FILE_BYTES, raw)) {
            return;
        }
        historyFileBytes_ = raw.size();

        // P-6: std::list + ハッシュインデックスで重複排除・先頭移動・上限切り詰めを O(1)/件（全体 O(N)）で実行
        using EntryList = std::list<std::pair<std::string, std::string>>;
        EntryList loadedList;
        std::unordered_map<std::pair<std::string_view, std::string_view>, EntryList::iterator, PairViewHash> index;
        index.reserve(MAX_LOAD_HISTORY_SIZE * 2);

        bool purgedLong = false;
        size_t pos = 0;
        while (pos < raw.size()) {
            const std::uint8_t type = static_cast<std::uint8_t>(raw[pos++]);
            if (type == 1) {
                std::string yomi, word;
                if (!readBinaryStringFromBuf(raw, pos, yomi, MAX_BINARY_STRING_BYTES) ||
                    !readBinaryStringFromBuf(raw, pos, word, MAX_BINARY_STRING_BYTES)) {
                    break;
                }
                if (yomi.empty() || word.empty()) continue;

                if (!DecayHistory::isLearnableWord(yomi, word)) {
                    purgedLong = true;
                    continue;
                }

                const std::pair<std::string_view, std::string_view> key{yomi, word};
                auto it = index.find(key);
                if (it != index.end()) {
                    loadedList.splice(loadedList.begin(), loadedList, it->second);
                } else {
                    loadedList.emplace_front(std::move(yomi), std::move(word));
                    auto frontIt = loadedList.begin();
                    index.emplace(std::pair<std::string_view, std::string_view>{frontIt->first, frontIt->second},
                                  frontIt);
                    if (loadedList.size() > MAX_LOAD_HISTORY_SIZE) {
                        const auto& tail = loadedList.back();
                        index.erase(std::pair<std::string_view, std::string_view>{tail.first, tail.second});
                        loadedList.pop_back();
                    }
                }
            } else if (type == 2) {
                std::string prev, next;
                if (!readBinaryStringFromBuf(raw, pos, prev, MAX_BINARY_STRING_BYTES) ||
                    !readBinaryStringFromBuf(raw, pos, next, MAX_BINARY_STRING_BYTES)) {
                    break;
                }
                if (prev.empty() || next.empty()) continue;
                if (prev.size() > MAX_BIGRAM_WORD_BYTES || next.size() > MAX_BIGRAM_WORD_BYTES ||
                    !DecayHistory::isLearnableWord(prev, next)) {
                    purgedLong = true;
                    continue;
                }
                (void)insertBigramLocked(prev, next);
            } else {
                break;
            }
        }

        commitHistory_.assign(std::make_move_iterator(loadedList.begin()),
                              std::make_move_iterator(loadedList.end()));
        if (purgedLong || historyFileBytes_ >= MAX_HISTORY_FILE_BYTES) {
            rewriteHistoryFileLocked();
        }
    }

    void clearInMemoryLocked() {
        commitHistory_.clear();
        bigramHistory_.clear();
        bigramKeyOrder_.clear();
        lastCommittedWord_.clear();
        decayHistory_ = DecayHistory{};
        historyBin_.close();
        historyFileBytes_ = 0u;
        lastLoadWarnings_.clear();
        std::lock_guard<std::mutex> flushLock(decayFlushMutex_);
        decayDirty_ = false;
        pendingDecayCommits_ = 0u;
        lastDecayFlush_ = {};
    }

    void loadFromCurrentPathsLocked() {
        if (historyPath_.empty()) return;
        platform::ScopedFileLock fileLock(lockPath_);
        if (!fileLock.isLocked()) {
            return;
        }
        std::error_code ec;
        const auto hst = std::filesystem::symlink_status(historyPath_, ec);
        if (!ec && std::filesystem::is_regular_file(hst) && !std::filesystem::is_symlink(hst)) {
            loadHistoryLocked();
        }
        ec.clear();
        const auto dst = std::filesystem::symlink_status(decayHistoryPath_, ec);
        if (!ec && std::filesystem::is_regular_file(dst) && !std::filesystem::is_symlink(dst)) {
            bool decayCorrupt = false;
            decayHistory_.load(decayHistoryPath_, &decayCorrupt);
            if (decayCorrupt) {
                lastLoadWarnings_.push_back(
                    "user_history.dat.decay: invalid magic or truncated file, skipped");
            }
        }
        if (!historyBinPath_.empty()) {
            bool created = false;
            bool recoveredFromCorruption = false;
            if (historyBin_.openOrCreate(
                    historyBinPath_, lockPath_, created, &recoveredFromCorruption)) {
                if (recoveredFromCorruption) {
                    lastLoadWarnings_.push_back(
                        "history.bin: corrupt or incompatible header quarantined (.corrupt.*) and recreated from legacy history");
                }
                if (created) {
                std::vector<HistorySeedEntry> seeds;
                seeds.reserve(decayHistory_.records().size() + commitHistory_.size());
                std::unordered_set<std::pair<std::string_view, std::string_view>, PairViewHash> seenKeys;
                seenKeys.reserve(decayHistory_.records().size() + commitHistory_.size());
                const uint32_t dTick = decayHistory_.currentTick();
                for (const auto& r : decayHistory_.records()) {
                    const uint32_t diff = (dTick >= r.lastCommitTick) ? (dTick - r.lastCommitTick) : 0u;
                    const uint32_t shifts = diff / DecayHistory::DECAY_INTERVAL_TICKS;
                    const uint16_t curScore = (shifts >= 16u)
                                                  ? uint16_t{0u}
                                                  : static_cast<uint16_t>(r.score >> shifts);
                    const float ema = static_cast<float>(curScore) / static_cast<float>(DecayHistory::INITIAL_SCORE);
                    // decayHistory_ の実スコア（減衰済み 0 含む）を優先し、commitHistory_ での上書き・復活を防ぐ
                    seenKeys.emplace(std::string_view(r.yomi), std::string_view(r.word));
                    if (ema <= 0.0f) continue;
                    seeds.push_back(HistorySeedEntry{
                        std::string(r.yomi), std::string(r.word), r.lastCommitTick, ema, 1u
                    });
                }
                for (const auto& entry : commitHistory_) {
                    const std::pair<std::string_view, std::string_view> key{entry.first, entry.second};
                    if (seenKeys.count(key) > 0u) {
                        continue;
                    }
                    seenKeys.emplace(key);
                    seeds.push_back(HistorySeedEntry{
                        entry.first, entry.second, dTick, HistoryBin::kInitialScoreEma, 1u
                    });
                }
                if (!seeds.empty()) {
                    (void)historyBin_.seedEntries(seeds, static_cast<uint64_t>(dTick));
                }
                }
            } else if (historyBin_.hasWarning()) {
                lastLoadWarnings_.push_back(historyBin_.lastWarning());
            }
        }
    }

    mutable std::shared_mutex mutex_;
    mutable std::mutex decayFlushMutex_;
    mutable bool decayDirty_ = false;
    mutable size_t pendingDecayCommits_ = 0u;
    mutable std::chrono::steady_clock::time_point lastDecayFlush_{};
    mutable size_t historyFileBytes_ = 0u;
    bool learningEnabled_ = true;
    std::atomic<bool> learningEnabledAtomic_{true};
    std::filesystem::path configuredUserDir_;
    std::deque<std::pair<std::string, std::string>> commitHistory_;
    std::map<std::string, std::vector<std::string>> bigramHistory_;
    std::deque<std::string> bigramKeyOrder_;
    std::string lastCommittedWord_;
    std::filesystem::path historyPath_;
    std::filesystem::path decayHistoryPath_;
    std::filesystem::path historyBinPath_;
    std::filesystem::path lockPath_;
    DecayHistory decayHistory_;
    std::vector<std::string> lastLoadWarnings_;
    mutable HistoryBin historyBin_;
};

} // namespace mokz
