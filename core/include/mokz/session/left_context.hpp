#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stage1_engine.hpp>
#include <stage1_features.hpp>
#include <string>
#include <string_view>

namespace mokz {

// 確定済み左文脈リングバッファ（最大 64 UTF-8 文字・ゼロヒープ）。
// セッション内の直前確定テキストを保持し、Stage 2 リランカー向けの
// O(L <= 64) 特徴量と直近 16 文字コードポイント列を提供する。
class LeftContextBuffer {
public:
    static constexpr size_t kMaxStoredChars = 64;

    void clear() noexcept {
        len_ = 0;
        lastCommittedWasEnDict_ = false;
    }

    bool empty() const noexcept { return len_ == 0; }
    size_t size() const noexcept { return len_; }
    bool lastCommittedWasEnDict() const noexcept { return lastCommittedWasEnDict_; }

    void appendCommitted(std::string_view utf8, const hp_ime::Stage1Engine* stage1 = nullptr) noexcept {
        if (utf8.empty()) return;

        // 改行を含む場合は最後の改行で文脈をリセットし、それ以降のみ保持する
        const size_t lastNl = utf8.find_last_of("\r\n");
        if (lastNl != std::string_view::npos) {
            clear();
            utf8.remove_prefix(lastNl + 1);
            if (utf8.empty()) return;
        }

        // 直前確定語が en_dict に該当するか判定（末尾スペースを除去して確認）
        lastCommittedWasEnDict_ = false;
        if (stage1 != nullptr && stage1->hasEnDict()) {
            std::string_view trimmed = utf8;
            while (!trimmed.empty() && trimmed.back() == ' ') {
                trimmed.remove_suffix(1);
            }
            if (trimmed.size() >= 2 && trimmed.size() <= 32) {
                bool allAscii = true;
                for (unsigned char c : trimmed) {
                    if (c < 0x21u || c > 0x7Eu) {
                        allAscii = false;
                        break;
                    }
                }
                if (allAscii) {
                    lastCommittedWasEnDict_ = stage1->lookupEnDictExact(trimmed).found;
                }
            }
        }

        // UTF-8 コードポイントを最大 64 文字まで末尾に追加
        for (size_t pos = 0; pos < utf8.size();) {
            const uint32_t cp = hp_ime::decodeUtf8Cp(utf8.data(), utf8.size(), pos);
            if (cp == 0) continue;
            if (len_ < kMaxStoredChars) {
                cps_[len_++] = cp;
            } else {
                for (size_t i = 1; i < kMaxStoredChars; ++i) {
                    cps_[i - 1] = cps_[i];
                }
                cps_[kMaxStoredChars - 1] = cp;
            }
        }
    }

    hp_ime::LeftContextView makeView(const hp_ime::Stage1Engine* stage1 = nullptr) const noexcept {
        hp_ime::LeftContextView view{};
        if (len_ == 0) return view;

        view.features[hp_ime::LCF_HAS_CONTEXT] = 1.0f;

        const size_t win = std::min<size_t>(len_, 32);
        const size_t start = len_ - win;
        view.features[hp_ime::LCF_CTX_LEN_NORM] = static_cast<float>(win) / 32.0f;
        view.features[hp_ime::LCF_ENDS_WITH_SPACE] = (cps_[len_ - 1] == ' ') ? 1.0f : 0.0f;

        // 末尾非スペース文字の文字種
        uint8_t lastScript = hp_ime::classifyUnicodeScript(cps_[len_ - 1]);
        for (size_t i = len_; i > start; --i) {
            if (cps_[i - 1] != ' ') {
                lastScript = hp_ime::classifyUnicodeScript(cps_[i - 1]);
                break;
            }
        }
        view.features[hp_ime::LCF_LAST_CHAR_SCRIPT] = static_cast<float>(lastScript);

        size_t asciiCnt = 0;
        size_t kanjiCnt = 0;
        bool hasTechSym = false;
        bool hasEnWord  = lastCommittedWasEnDict_;

        char asciiWord[32];
        size_t wordLen = 0;
        auto flushWord = [&]() noexcept {
            if (!hasEnWord && wordLen >= 2 && stage1 != nullptr && stage1->hasEnDict()) {
                if (stage1->lookupEnDictExact(std::string_view(asciiWord, wordLen)).found) {
                    hasEnWord = true;
                }
            }
            wordLen = 0;
        };

        for (size_t i = start; i < len_; ++i) {
            const uint32_t cp = cps_[i];
            const uint8_t sc  = hp_ime::classifyUnicodeScript(cp);
            if (sc == 1) {
                ++asciiCnt;
                if (wordLen < sizeof(asciiWord)) {
                    asciiWord[wordLen++] = static_cast<char>(cp);
                }
            } else {
                flushWord();
                if (sc == 2) ++kanjiCnt;
            }
            if (cp == '_' || cp == '/' || cp == '.' || cp == '-' ||
                cp == ':' || cp == '$' || cp == '>' || cp == '#' || cp == '@') {
                hasTechSym = true;
            }
        }
        flushWord();

        const float denom = static_cast<float>(win);
        view.features[hp_ime::LCF_ASCII_RATIO_32]   = static_cast<float>(asciiCnt) / denom;
        view.features[hp_ime::LCF_KANJI_RATIO_32]   = static_cast<float>(kanjiCnt) / denom;
        view.features[hp_ime::LCF_HAS_TECH_SYMBOL]  = hasTechSym ? 1.0f : 0.0f;
        view.features[hp_ime::LCF_HAS_EN_DICT_WORD] = hasEnWord ? 1.0f : 0.0f;

        const size_t tailLen = std::min<size_t>(len_, hp_ime::kMaxLeftContextChars);
        const size_t tailStart = len_ - tailLen;
        view.trailing_len = static_cast<uint8_t>(tailLen);
        for (size_t i = 0; i < tailLen; ++i) {
            view.trailing_cps[i] = cps_[tailStart + i];
        }
        return view;
    }

    std::string textUtf8() const {
        std::string out;
        out.reserve(len_ * 3);
        for (size_t i = 0; i < len_; ++i) {
            const uint32_t cp = cps_[i];
            if (cp < 0x80u) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800u) {
                out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else if (cp < 0x10000u) {
                out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else {
                out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }
        return out;
    }

private:
    uint32_t cps_[kMaxStoredChars]{};
    size_t   len_ = 0;
    bool     lastCommittedWasEnDict_ = false;
};

} // namespace mokz
