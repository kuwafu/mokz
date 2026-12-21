#pragma once

#include "mokz/platform/storage_paths.hpp"
#include "mokz/storage/decay_history.hpp"
#include <algorithm>
#include <atomic>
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
#include <utility>
#include <vector>

namespace mokz {

class HistoryManager {
public:
    static constexpr size_t MAX_UNI_HISTORY         = 1000;
    static constexpr size_t MAX_BI_PER_WORD         = 5;
    static constexpr size_t MAX_BIGRAM_KEYS         = 1000; // P-6: bigramHistory_ 総キー数上限
    static constexpr size_t MAX_BIGRAM_WORD_BYTES   = 24;
    static constexpr size_t MAX_LOAD_HISTORY_SIZE   = 200;
    static constexpr size_t MAX_BINARY_STRING_BYTES = 1024; // P-6: readBinaryString 1 文字列あたりの最大長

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
            lockPath_.clear();
            return;
        }

        historyPath_      = userDir / "user_history.dat";
        decayHistoryPath_ = userDir / "user_history.dat.decay";
        lockPath_         = userDir / "user_history.lock";

        if (!learningEnabled_) {
            return;
        }

        loadFromCurrentPathsLocked();
    }

    void save() const {
        std::shared_lock lock(mutex_);
        if (!learningEnabled_) return;
        saveDecayLocked();
    }

    void recordCommit(const std::string& yomi, const std::string& word) {
        if (!DecayHistory::isLearnableWord(yomi, word)) return;

        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        decayHistory_.recordCommit(yomi, word);

        if (!historyPath_.empty()) {
            platform::ScopedFileLock fileLock(lockPath_);
            if (fileLock.isLocked()) {
                appendHistoryRecordLocked(1, yomi, word);
            }
        }

        auto it = std::find_if(commitHistory_.begin(), commitHistory_.end(),
            [&](const std::pair<std::string, std::string>& entry) {
                return entry.first == yomi && entry.second == word;
            });
        if (it != commitHistory_.end()) commitHistory_.erase(it);
        commitHistory_.push_front(std::make_pair(yomi, word));
        while (commitHistory_.size() > MAX_UNI_HISTORY) commitHistory_.pop_back();

        if (!lastCommittedWord_.empty() && lastCommittedWord_.size() <= MAX_BIGRAM_WORD_BYTES) {
            if (insertBigramLocked(lastCommittedWord_, word)) {
                if (!historyPath_.empty()) {
                    platform::ScopedFileLock fileLock(lockPath_);
                    if (fileLock.isLocked()) {
                        appendHistoryRecordLocked(2, lastCommittedWord_, word);
                    }
                }
            }
        }

        lastCommittedWord_ = word;
        saveDecayLocked();
    }

    void purgeWord(const std::string& targetWord) {
        if (targetWord.empty()) return;

        std::unique_lock lock(mutex_);
        if (!learningEnabled_) return;
        decayHistory_.removeEntry(targetWord);
        saveDecayLocked();

        commitHistory_.erase(
            std::remove_if(commitHistory_.begin(), commitHistory_.end(),
                [&](const auto& item) { return item.second == targetWord; }),
            commitHistory_.end());

        bigramHistory_.erase(targetWord);
        for (auto it = bigramHistory_.begin(); it != bigramHistory_.end();) {
            auto& nextList = it->second;
            nextList.erase(std::remove(nextList.begin(), nextList.end(), targetWord), nextList.end());
            if (nextList.empty()) {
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

    static bool readBinaryString(std::istream& in, std::string& s, size_t maxLen = MAX_BINARY_STRING_BYTES) {
        std::uint16_t len = 0;
        if (!in.read(reinterpret_cast<char*>(&len), sizeof(len))) return false;
        if (static_cast<size_t>(len) > maxLen) return false;
        s.resize(len);
        if (len > 0 && !in.read(s.data(), static_cast<std::streamsize>(len))) return false;
        return true;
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
            (void)platform::appendPrivateFile(historyPath_, rec.data(), rec.size());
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
            (void)platform::writePrivateFileAtomically(historyPath_, buf.data(), buf.size());
        } catch (...) {}
    }

    void loadHistoryLocked() {
        if (historyPath_.empty()) return;
        std::ifstream in(historyPath_, std::ios::binary);
        if (!in) return;

        // P-6: std::list + ハッシュインデックスで重複排除・先頭移動・上限切り詰めを O(1)/件（全体 O(N)）で実行
        using EntryList = std::list<std::pair<std::string, std::string>>;
        EntryList loadedList;
        std::unordered_map<std::pair<std::string_view, std::string_view>, EntryList::iterator, PairViewHash> index;
        index.reserve(MAX_LOAD_HISTORY_SIZE * 2);

        bool purgedLong = false;
        std::uint8_t type = 0;
        while (in.read(reinterpret_cast<char*>(&type), sizeof(type))) {
            if (type == 1) {
                std::string yomi, word;
                if (!readBinaryString(in, yomi, MAX_BINARY_STRING_BYTES) ||
                    !readBinaryString(in, word, MAX_BINARY_STRING_BYTES)) {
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
                if (!readBinaryString(in, prev, MAX_BINARY_STRING_BYTES) ||
                    !readBinaryString(in, next, MAX_BINARY_STRING_BYTES)) {
                    break;
                }
                if (prev.empty() || next.empty()) continue;
                if (prev.size() > MAX_BIGRAM_WORD_BYTES || next.size() > MAX_BIGRAM_WORD_BYTES) {
                    purgedLong = true;
                    continue;
                }
                (void)insertBigramLocked(prev, next);
            } else {
                break;
            }
        }
        in.close();

        commitHistory_.assign(std::make_move_iterator(loadedList.begin()),
                              std::make_move_iterator(loadedList.end()));
        if (purgedLong) {
            rewriteHistoryFileLocked();
        }
    }

    void clearInMemoryLocked() {
        commitHistory_.clear();
        bigramHistory_.clear();
        bigramKeyOrder_.clear();
        lastCommittedWord_.clear();
        decayHistory_ = DecayHistory{};
    }

    void loadFromCurrentPathsLocked() {
        if (historyPath_.empty()) return;
        platform::ScopedFileLock fileLock(lockPath_);
        if (!fileLock.isLocked()) {
            return;
        }
        std::error_code ec;
        if (std::filesystem::exists(historyPath_, ec) && !std::filesystem::is_symlink(historyPath_, ec)) {
            loadHistoryLocked();
        }
        if (std::filesystem::exists(decayHistoryPath_, ec) && !std::filesystem::is_symlink(decayHistoryPath_, ec)) {
            decayHistory_.load(decayHistoryPath_);
        }
    }

    mutable std::shared_mutex mutex_;
    bool learningEnabled_ = true;
    std::atomic<bool> learningEnabledAtomic_{true};
    std::filesystem::path configuredUserDir_;
    std::deque<std::pair<std::string, std::string>> commitHistory_;
    std::map<std::string, std::vector<std::string>> bigramHistory_;
    std::deque<std::string> bigramKeyOrder_;
    std::string lastCommittedWord_;
    std::filesystem::path historyPath_;
    std::filesystem::path decayHistoryPath_;
    std::filesystem::path lockPath_;
    DecayHistory decayHistory_;
};

} // namespace mokz
