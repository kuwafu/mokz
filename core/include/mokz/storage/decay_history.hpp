#pragma once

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
    static constexpr uint32_t DECAY_INTERVAL_TICKS = 10;

    DecayHistory() noexcept : currentTick_(0) {}

    static bool isLearnableWord(std::string_view yomi, std::string_view word) noexcept {
        if (yomi.empty() || word.empty()) return false;
        if (yomi.size() > MAX_WORD_YOMI_BYTES || word.size() >= sizeof(HistoryRecord::word)) return false;
        if (word.find("。") != std::string_view::npos || word.find("、") != std::string_view::npos) return false;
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

    void load(const std::filesystem::path& path) {
        try {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) return;
            records_.clear();
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) return;
            uint32_t magic = 0;
            if (!ifs.read(reinterpret_cast<char*>(&magic), sizeof(magic)) || magic != FILE_MAGIC) {
                return;
            }
            if (!ifs.read(reinterpret_cast<char*>(&currentTick_), sizeof(currentTick_))) return;
            uint32_t count = 0;
            if (!ifs.read(reinterpret_cast<char*>(&count), sizeof(count))) return;
            if (count > MAX_CAPACITY) count = static_cast<uint32_t>(MAX_CAPACITY);
            std::vector<HistoryRecord> temp(count);
            if (count > 0 && !ifs.read(reinterpret_cast<char*>(temp.data()),
                                       static_cast<std::streamsize>(count * sizeof(HistoryRecord)))) {
                return;
            }

            bool purged = false;
            for (auto& r : temp) {
                r.yomi[sizeof(r.yomi) - 1] = '\0';
                r.word[sizeof(r.word) - 1] = '\0';
                if (isLearnableWord(r.yomi, r.word)) {
                    records_.push_back(r);
                } else {
                    purged = true;
                }
            }
            ifs.close();
            if (purged) {
                save(path);
            }
        } catch (...) {
            records_.clear();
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

private:
    uint32_t currentTick_;
    std::vector<HistoryRecord> records_;
};

} // namespace mokz
