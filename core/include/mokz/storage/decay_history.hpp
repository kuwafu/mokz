#pragma once

#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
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

#pragma pack(push, 1)
struct HistoryRecord {
    char     yomi[128];
    char     word[128];
    uint32_t lastCommitTick;
    uint16_t score;
};
#pragma pack(pop)
static_assert(sizeof(HistoryRecord) == 262, "HistoryRecord must remain 262 bytes for binary compatibility");

class DecayHistory {
public:
    static constexpr uint32_t FILE_MAGIC          = 0x44434132;
    static constexpr size_t   MAX_CAPACITY        = 256;
    static constexpr size_t   MAX_WORD_YOMI_BYTES = 24; // 読み8文字(24バイト)以下の単語のみ学習
    static constexpr uint16_t INITIAL_SCORE       = 1000;
    static constexpr uint16_t HIT_BONUS           = 800;
    static constexpr uint16_t UNDO_LINEAR_PENALTY = 350; // HistoryBin の 0.35 減算と整合
    static constexpr uint32_t DECAY_INTERVAL_TICKS = 10;

    enum class UndoOutcome {
        NotFound,
        Decayed,
        Removed,
    };

    DecayHistory() noexcept : currentTick_(0) {}

    static bool isLearnableWord(std::string_view yomi, std::string_view word) noexcept {
        if (yomi.empty() || word.empty()) return false;
        if (yomi.size() > MAX_WORD_YOMI_BYTES || word.size() >= sizeof(HistoryRecord::word)) return false;
        if (word.find("。") != std::string_view::npos || word.find("、") != std::string_view::npos) return false;
        if (!KanaUtils::isValidUtf8(yomi) || !KanaUtils::isValidUtf8(word)) return false;
        for (char c : yomi) {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20u || uc == 0x7Fu) return false;
        }
        for (char c : word) {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20u || uc == 0x7Fu) return false;
        }
        return true;
    }

    void recordCommit(const std::string& yomi, const std::string& word) {
        if (!isLearnableWord(yomi, word)) {
            return;
        }
        ++currentTick_;

        for (auto& item : records_) {
            if (std::strcmp(item.yomi, yomi.c_str()) == 0 && std::strcmp(item.word, word.c_str()) == 0) {
                const uint32_t diff   = currentTick_ - item.lastCommitTick;
                const uint32_t shifts = diff / DECAY_INTERVAL_TICKS;
                if (shifts >= 16) item.score = 0;
                else item.score = static_cast<uint16_t>(item.score >> shifts);

                if (static_cast<uint32_t>(item.score) + HIT_BONUS > 65535u) item.score = 65535u;
                else item.score = static_cast<uint16_t>(item.score + HIT_BONUS);

                item.lastCommitTick = currentTick_;
                return;
            }
        }

        HistoryRecord rec{};
        const size_t yomiLen = std::min(yomi.size(), sizeof(rec.yomi) - 1);
        const size_t wordLen = std::min(word.size(), sizeof(rec.word) - 1);
        std::memcpy(rec.yomi, yomi.data(), yomiLen);
        std::memcpy(rec.word, word.data(), wordLen);
        rec.yomi[yomiLen]  = '\0';
        rec.word[wordLen]  = '\0';
        rec.lastCommitTick = currentTick_;
        rec.score          = INITIAL_SCORE;

        if (records_.size() < MAX_CAPACITY) {
            records_.push_back(rec);
        } else {
            auto minIt = std::min_element(records_.begin(), records_.end(),
                [this](const HistoryRecord& a, const HistoryRecord& b) {
                    const uint32_t diffA = currentTick_ - a.lastCommitTick;
                    const uint16_t scoreA = (diffA / DECAY_INTERVAL_TICKS >= 16)
                                                ? uint16_t{0}
                                                : static_cast<uint16_t>(a.score >> (diffA / DECAY_INTERVAL_TICKS));
                    const uint32_t diffB = currentTick_ - b.lastCommitTick;
                    const uint16_t scoreB = (diffB / DECAY_INTERVAL_TICKS >= 16)
                                                ? uint16_t{0}
                                                : static_cast<uint16_t>(b.score >> (diffB / DECAY_INTERVAL_TICKS));
                    return scoreA < scoreB;
                });
            if (minIt != records_.end()) {
                *minIt = rec;
            }
        }
    }

    std::vector<std::string> getWordsForExact(const std::string& yomi) const {
        if (yomi.empty()) return {};
        std::vector<std::pair<uint16_t, std::string>> matches;
        for (const auto& item : records_) {
            if (std::strcmp(item.yomi, yomi.c_str()) == 0) {
                const uint32_t diff   = currentTick_ - item.lastCommitTick;
                const uint32_t shifts = diff / DECAY_INTERVAL_TICKS;
                const uint16_t currentScore = (shifts >= 16)
                                                  ? uint16_t{0}
                                                  : static_cast<uint16_t>(item.score >> shifts);
                matches.push_back({currentScore, std::string(item.word)});
            }
        }
        std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        std::vector<std::string> res;
        for (const auto& m : matches) {
            if (std::find(res.begin(), res.end(), m.second) == res.end()) {
                res.push_back(m.second);
            }
        }
        return res;
    }

    // 前方一致は +4文字(12バイト)以内の短い単語のみを返す（長文ノイズを防止）
    std::vector<std::string> getWordsForPrefix(const std::string& prefix) const {
        if (prefix.empty()) return {};
        std::vector<std::pair<uint16_t, std::string>> matches;
        for (const auto& item : records_) {
            const size_t itemYomiLen = std::strlen(item.yomi);
            if (itemYomiLen > prefix.size() && itemYomiLen <= prefix.size() + 12 &&
                std::strncmp(item.yomi, prefix.c_str(), prefix.size()) == 0) {
                const uint32_t diff   = currentTick_ - item.lastCommitTick;
                const uint32_t shifts = diff / DECAY_INTERVAL_TICKS;
                const uint16_t currentScore = (shifts >= 16)
                                                  ? uint16_t{0}
                                                  : static_cast<uint16_t>(item.score >> shifts);
                matches.push_back({currentScore, std::string(item.word)});
            }
        }

        std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });

        std::vector<std::string> res;
        for (const auto& m : matches) {
            if (std::find(res.begin(), res.end(), m.second) == res.end()) {
                res.push_back(m.second);
            }
        }
        return res;
    }

    void removeEntry(const std::string& word) {
        records_.erase(std::remove_if(records_.begin(), records_.end(),
            [&word](const HistoryRecord& r) {
                return std::strcmp(r.word, word.c_str()) == 0;
            }), records_.end());
    }

    // 確定直後 BackSpace の負フィードバックを (yomi, word) 単位で反映し、0 以下になったら削除する
    UndoOutcome recordUndo(std::string_view yomi, std::string_view word) noexcept {
        if (yomi.empty() || word.empty()) return UndoOutcome::NotFound;
        for (auto it = records_.begin(); it != records_.end(); ++it) {
            const size_t yl = ::strnlen(it->yomi, sizeof(it->yomi));
            const size_t wl = ::strnlen(it->word, sizeof(it->word));
            if (yl == yomi.size() && wl == word.size() &&
                std::memcmp(it->yomi, yomi.data(), yl) == 0 &&
                std::memcmp(it->word, word.data(), wl) == 0) {
                const uint32_t diff = (currentTick_ >= it->lastCommitTick)
                                          ? (currentTick_ - it->lastCommitTick)
                                          : 0u;
                const uint32_t shifts = diff / DECAY_INTERVAL_TICKS;
                const uint16_t curScore = (shifts >= 16u)
                                              ? uint16_t{0u}
                                              : static_cast<uint16_t>(it->score >> shifts);
                const uint32_t halved = static_cast<uint32_t>(curScore) / 2u;
                if (halved <= UNDO_LINEAR_PENALTY) {
                    records_.erase(it);
                    return UndoOutcome::Removed;
                }
                it->score = static_cast<uint16_t>(halved - UNDO_LINEAR_PENALTY);
                it->lastCommitTick = currentTick_;
                return UndoOutcome::Decayed;
            }
        }
        return UndoOutcome::NotFound;
    }

    void load(const std::filesystem::path& path, bool* outCorrupt = nullptr) {
        if (outCorrupt) *outCorrupt = false;
        try {
            constexpr size_t kHeaderBytes = sizeof(uint32_t) * 3u;
            constexpr size_t kMaxFileBytes = kHeaderBytes + MAX_CAPACITY * sizeof(HistoryRecord);

            std::error_code ec;
            const auto st = std::filesystem::symlink_status(path, ec);
            if (ec || st.type() == std::filesystem::file_type::not_found) return;
            if (std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) return;

            std::string raw;
#if defined(_WIN32)
            HANDLE h = ::CreateFileW(
                path.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            BY_HANDLE_FILE_INFORMATION info{};
            if (!::GetFileInformationByHandle(h, &info) ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
                ::CloseHandle(h);
                return;
            }
            char buf[4096];
            while (true) {
                DWORD readBytes = 0;
                if (!::ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &readBytes, nullptr)) {
                    ::CloseHandle(h);
                    return;
                }
                if (readBytes == 0) break;
                if (raw.size() + static_cast<size_t>(readBytes) > kMaxFileBytes) {
                    ::CloseHandle(h);
                    return;
                }
                raw.append(buf, static_cast<size_t>(readBytes));
            }
            ::CloseHandle(h);
#else
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) return;
            struct stat fst {};
            if (::fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
                ::close(fd);
                return;
            }
            char buf[4096];
            while (true) {
                const ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    ::close(fd);
                    return;
                }
                if (n == 0) break;
                if (raw.size() + static_cast<size_t>(n) > kMaxFileBytes) {
                    ::close(fd);
                    return;
                }
                raw.append(buf, static_cast<size_t>(n));
            }
            ::close(fd);
#endif
            if (raw.size() < kHeaderBytes) {
                if (outCorrupt) *outCorrupt = true;
                return;
            }

            uint32_t magic = 0;
            uint32_t loadedTick = 0;
            uint32_t count = 0;
            size_t pos = 0;
            std::memcpy(&magic, raw.data() + pos, sizeof(magic));
            pos += sizeof(magic);
            if (magic != FILE_MAGIC) {
                if (outCorrupt) *outCorrupt = true;
                return;
            }
            std::memcpy(&loadedTick, raw.data() + pos, sizeof(loadedTick));
            pos += sizeof(loadedTick);
            std::memcpy(&count, raw.data() + pos, sizeof(count));
            pos += sizeof(count);

            if (count > MAX_CAPACITY) count = static_cast<uint32_t>(MAX_CAPACITY);
            const size_t expectedRecBytes = static_cast<size_t>(count) * sizeof(HistoryRecord);
            if (raw.size() - pos < expectedRecBytes) {
                if (outCorrupt) *outCorrupt = true;
                return;
            }

            std::vector<HistoryRecord> temp(count);
            if (expectedRecBytes > 0) {
                std::memcpy(temp.data(), raw.data() + pos, expectedRecBytes);
            }

            std::vector<HistoryRecord> parsed;
            parsed.reserve(count);
            bool purged = false;
            for (auto& r : temp) {
                r.yomi[sizeof(r.yomi) - 1] = '\0';
                r.word[sizeof(r.word) - 1] = '\0';
                if (isLearnableWord(r.yomi, r.word)) {
                    parsed.push_back(r);
                } else {
                    purged = true;
                }
            }
            currentTick_ = loadedTick;
            records_.swap(parsed);
            if (purged) {
                save(path);
            }
        } catch (...) {
        }
    }

    void save(const std::filesystem::path& path) const {
        try {
            const uint32_t magic = FILE_MAGIC;
            const uint32_t count = static_cast<uint32_t>(records_.size());
            const size_t totalBytes =
                sizeof(magic) + sizeof(currentTick_) + sizeof(count) +
                static_cast<size_t>(count) * sizeof(HistoryRecord);
            std::vector<char> buf(totalBytes);
            size_t pos = 0;
            std::memcpy(buf.data() + pos, &magic, sizeof(magic));
            pos += sizeof(magic);
            std::memcpy(buf.data() + pos, &currentTick_, sizeof(currentTick_));
            pos += sizeof(currentTick_);
            std::memcpy(buf.data() + pos, &count, sizeof(count));
            pos += sizeof(count);
            if (count > 0) {
                std::memcpy(buf.data() + pos, records_.data(),
                            static_cast<size_t>(count) * sizeof(HistoryRecord));
            }
            (void)platform::writePrivateFileAtomically(path, buf.data(), buf.size());
        } catch (...) {}
    }

    uint32_t currentTick() const noexcept { return currentTick_; }
    const std::vector<HistoryRecord>& records() const noexcept { return records_; }

private:
    uint32_t currentTick_;
    std::vector<HistoryRecord> records_;
};

} // namespace mokz
