#pragma once

#include "mokz/input/kana_utils.hpp"
#include "mokz/input/romaji_converter.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mokz {

// かな 1 UTF-8 文字ごとの座標・属性ビットフラグ
enum KanaCharFlags : uint8_t {
    FLAG_NONE            = 0x00u,
    FLAG_ROMAJI_BROKEN   = 0x01u, // rule_5 リテラル吐き出し / flush 時非 'n' 単独子音
    FLAG_EXPLICIT_ASCII  = 0x02u, // Shift+大文字 / tempAsciiMode_ による直接 ASCII 挿入
    FLAG_MULTI_CHAR_CONT = 0x04u, // 1 変換単位から複数 UTF-8 文字が出た際の 2 文字目以降 (sha -> し|ゃ)
};

// 確定済みプレエディットの UTF-8 1 文字に対応する生 ASCII 座標と属性
struct KanaCharMeta {
    uint16_t raw_start = 0; // 生 ASCII バッファ上の開始バイト位置
    uint16_t raw_end   = 0; // 生 ASCII バッファ上の終了バイト位置（半開区間）
    uint8_t  flags     = FLAG_NONE;
};

// 第4段以降の変換層へ渡す軽量・読み取り専用ビュー（ゼロコピー・ゼロヒープ）
class DualBufferView {
public:
    DualBufferView() noexcept = default;
    DualBufferView(std::string_view kanaText,
                   std::string_view rawAscii,
                   const KanaCharMeta* meta,
                   size_t metaCount,
                   std::string_view pendingAscii = {},
                   std::string_view pendingRawAscii = {}) noexcept
        : kanaText_(kanaText),
          rawAscii_(rawAscii),
          meta_(meta),
          metaCount_(metaCount),
          pendingAscii_(pendingAscii),
          pendingRawAscii_(pendingRawAscii) {}

    std::string_view kanaText() const noexcept { return kanaText_; }
    std::string_view rawAscii() const noexcept { return rawAscii_; }
    size_t kanaCharCount() const noexcept { return metaCount_; }
    const KanaCharMeta* metaData() const noexcept { return meta_; }
    const KanaCharMeta& metaAt(size_t idx) const noexcept { return meta_[idx]; }

    std::string_view pendingAscii() const noexcept { return pendingAscii_; }
    std::string_view pendingRawAscii() const noexcept { return pendingRawAscii_; }

    // kana_pos が FLAG_MULTI_CHAR_CONT の途中ではなく、ASCII 境界と綺麗に切れる位置か判定
    bool isValidBoundary(size_t kana_pos) const noexcept {
        if (kana_pos > metaCount_) return false;
        if (kana_pos == 0 || kana_pos == metaCount_) return true;
        return (meta_[kana_pos].flags & FLAG_MULTI_CHAR_CONT) == 0u;
    }

    // かな区間 [kana_start, kana_end) に対応する生 ASCII 部分列を取得
    std::string_view rawSliceForKanaRange(size_t kana_start, size_t kana_end) const noexcept {
        if (kana_start >= kana_end || kana_start >= metaCount_) return {};
        const size_t clampedEnd = std::min(kana_end, metaCount_);
        const size_t rs = meta_[kana_start].raw_start;
        const size_t re = meta_[clampedEnd - 1].raw_end;
        if (rs > re || re > rawAscii_.size()) return {};
        return rawAscii_.substr(rs, re - rs);
    }

    // 区間 [kana_start, kana_end) 内にローマ字破綻文字が 1 つ以上含まれるか
    bool hasRomajiBrokenInRange(size_t kana_start, size_t kana_end) const noexcept {
        if (kana_start >= kana_end || kana_start >= metaCount_) return false;
        const size_t clampedEnd = std::min(kana_end, metaCount_);
        for (size_t i = kana_start; i < clampedEnd; ++i) {
            if ((meta_[i].flags & FLAG_ROMAJI_BROKEN) != 0u) return true;
        }
        return false;
    }

    // 区間 [kana_start, kana_end) に対応する生 ASCII に大文字 A-Z が含まれるか
    bool hasUppercaseInRange(size_t kana_start, size_t kana_end) const noexcept {
        const std::string_view slice = rawSliceForKanaRange(kana_start, kana_end);
        for (char c : slice) {
            if (c >= 'A' && c <= 'Z') return true;
        }
        return false;
    }

    // 現在の pending_ に 'n' 以外の未消化子音が残っているか
    bool hasDanglingConsonant() const noexcept {
        if (pendingAscii_.empty() || pendingAscii_ == "n") return false;
        for (size_t i = 0; i < pendingAscii_.size(); ++i) {
            const char c = pendingAscii_[i];
            const bool isTrailingN = (c == 'n' && i + 1 == pendingAscii_.size());
            if (!isTrailingN && c >= 'a' && c <= 'z' &&
                c != 'a' && c != 'i' && c != 'u' && c != 'e' && c != 'o') {
                return true;
            }
        }
        return false;
    }

private:
    std::string_view    kanaText_{};
    std::string_view    rawAscii_{};
    const KanaCharMeta* meta_ = nullptr;
    size_t              metaCount_ = 0;
    std::string_view    pendingAscii_{};
    std::string_view    pendingRawAscii_{};
};

// 座標同期つきデュアルバッファ（確定済みかな列・生 ASCII 列・文字別アライメント表）
//
// 不変条件（あらゆる編集操作後に常時成立）:
//   I1. meta_.size() == KanaUtils::countUtf8Chars(kanaText_)
//   I2. 全 i について 0 <= meta_[i].raw_start <= meta_[i].raw_end <= rawAscii_.size()
//   I3. meta_[0] は FLAG_MULTI_CHAR_CONT を持たず、全 i > 0 について:
//       - FLAG_MULTI_CHAR_CONT あり => [raw_start, raw_end) が meta_[i-1] と完全一致
//       - FLAG_MULTI_CHAR_CONT なし => meta_[i-1].raw_end <= meta_[i].raw_start（単調非減少）
class DualInputBuffer {
public:
    void clear() noexcept {
        kanaText_.clear();
        rawAscii_.clear();
        meta_.clear();
    }

    const std::string& kanaText() const noexcept { return kanaText_; }
    const std::string& rawAscii() const noexcept { return rawAscii_; }
    size_t kanaCharCount() const noexcept { return meta_.size(); }
    const std::vector<KanaCharMeta>& meta() const noexcept { return meta_; }

    DualBufferView view(std::string_view pendingAscii = {},
                        std::string_view pendingRawAscii = {}) const noexcept {
        return DualBufferView(
            kanaText_, rawAscii_, meta_.data(), meta_.size(), pendingAscii, pendingRawAscii);
    }

    bool isValidBoundary(size_t kana_pos) const noexcept {
        return view().isValidBoundary(kana_pos);
    }

    std::string_view rawSliceForKanaRange(size_t kana_start, size_t kana_end) const noexcept {
        return view().rawSliceForKanaRange(kana_start, kana_end);
    }

    bool hasRomajiBrokenInRange(size_t kana_start, size_t kana_end) const noexcept {
        return view().hasRomajiBrokenInRange(kana_start, kana_end);
    }

    bool hasUppercaseInRange(size_t kana_start, size_t kana_end) const noexcept {
        return view().hasUppercaseInRange(kana_start, kana_end);
    }

    // RomajiConverter::EmittedUnit 列を指定 UTF-8 文字位置へ挿入する
    void insertUnitsAt(int charIndex,
                       const std::vector<RomajiConverter::EmittedUnit>& units,
                       uint8_t extraFlags = FLAG_NONE) {
        if (units.empty()) return;

        const size_t totalChars = meta_.size();
        const size_t pos = static_cast<size_t>(
            std::clamp(charIndex, 0, static_cast<int>(totalChars)));

        std::string insKana;
        std::string insRaw;
        for (const auto& u : units) {
            if (u.kana.empty()) continue;
            insKana += u.kana;
            insRaw += u.raw;
        }
        if (insKana.empty()) return;

        // 挿入先の rawAscii_ バイト位置を決定する。
        // 複数文字単位（例: しゃ）の途中へ割り込む場合は、左側を元区間に残し右側を分離する。
        size_t insertRawByte = 0;
        bool splittingMultiChar = false;

        if (pos == 0) {
            insertRawByte = 0;
        } else if (pos == totalChars) {
            insertRawByte = rawAscii_.size();
        } else if ((meta_[pos].flags & FLAG_MULTI_CHAR_CONT) != 0u) {
            splittingMultiChar = true;
            insertRawByte      = meta_[pos - 1].raw_end;
        } else {
            insertRawByte = meta_[pos].raw_start;
        }

        // uint16_t オーバーフローに対する防御（通常 IME プレエディットでは到達しない）
        const size_t maxAddableRaw = (rawAscii_.size() < 0xFFFFu)
                                         ? (0xFFFFu - rawAscii_.size())
                                         : size_t{0};
        if (insRaw.size() > maxAddableRaw) {
            insRaw.resize(maxAddableRaw);
        }

        const size_t kanaBytePos = KanaUtils::charIndexToByteOffset(kanaText_, static_cast<int>(pos));
        kanaText_.insert(kanaBytePos, insKana);
        rawAscii_.insert(insertRawByte, insRaw);

        const size_t delta = insRaw.size();
        const size_t shiftedRightStart = insertRawByte + delta;

        // 既存の後続要素の raw 座標をシフト（必要なら分割された右側ユニットを切り離す）
        if (splittingMultiChar) {
            bool inSplitRight = true;
            bool firstRight = true;
            for (size_t i = pos; i < meta_.size(); ++i) {
                if (inSplitRight && (meta_[i].flags & FLAG_MULTI_CHAR_CONT) != 0u) {
                    meta_[i].raw_start = toU16(shiftedRightStart);
                    meta_[i].raw_end   = toU16(shiftedRightStart);
                    if (firstRight) {
                        meta_[i].flags &= static_cast<uint8_t>(~FLAG_MULTI_CHAR_CONT);
                        firstRight = false;
                    }
                } else {
                    inSplitRight = false;
                    meta_[i].raw_start = toU16(static_cast<size_t>(meta_[i].raw_start) + delta);
                    meta_[i].raw_end   = toU16(static_cast<size_t>(meta_[i].raw_end) + delta);
                }
            }
        } else if (delta > 0) {
            for (size_t i = pos; i < meta_.size(); ++i) {
                meta_[i].raw_start = toU16(static_cast<size_t>(meta_[i].raw_start) + delta);
                meta_[i].raw_end   = toU16(static_cast<size_t>(meta_[i].raw_end) + delta);
            }
        }

        // 新規ユニットのメタデータを構築し pos に挿入
        std::vector<KanaCharMeta> newMetas;
        size_t runningRaw = insertRawByte;
        const size_t rawLimit = insertRawByte + delta;
        for (const auto& u : units) {
            if (u.kana.empty()) continue;
            const size_t unitRawStart = std::min(runningRaw, rawLimit);
            const size_t unitRawEnd   = std::min(runningRaw + u.raw.size(), rawLimit);
            runningRaw = unitRawEnd;

            const size_t unitChars = KanaUtils::countUtf8Chars(u.kana);
            const uint8_t baseFlags = static_cast<uint8_t>(
                extraFlags | (u.romajiBroken ? FLAG_ROMAJI_BROKEN : FLAG_NONE));

            for (size_t k = 0; k < unitChars; ++k) {
                KanaCharMeta m;
                m.raw_start = toU16(unitRawStart);
                m.raw_end   = toU16(unitRawEnd);
                m.flags     = (k == 0) ? baseFlags
                                       : static_cast<uint8_t>(baseFlags | FLAG_MULTI_CHAR_CONT);
                newMetas.push_back(m);
            }
        }

        meta_.insert(meta_.begin() + static_cast<std::ptrdiff_t>(pos),
                     newMetas.begin(), newMetas.end());

        // M-3: 不正バイト同士が挿入境界で結合し文字数が変化した稀なケースでも I1 を維持する
        if ((kanaBytePos > 0 && kanaBytePos < kanaText_.size() &&
             KanaUtils::isUtf8Continuation(static_cast<unsigned char>(kanaText_[kanaBytePos]))) ||
            (kanaBytePos + insKana.size() > 0 && kanaBytePos + insKana.size() < kanaText_.size() &&
             KanaUtils::isUtf8Continuation(static_cast<unsigned char>(kanaText_[kanaBytePos + insKana.size()])))) {
            resyncMetaCountIfNeeded();
        }
    }

    // 単一 ASCII 文字を明示的 ASCII として指定文字位置へ挿入（Shift+大文字 / tempAsciiMode_ 用）
    void insertExplicitAsciiAt(int charIndex, char c) {
        std::vector<RomajiConverter::EmittedUnit> units;
        units.push_back({std::string(1, c), std::string(1, c), false});
        insertUnitsAt(charIndex, units, FLAG_EXPLICIT_ASCII);
    }

    // 指定 UTF-8 文字位置の 1 文字を削除し、アライメント整合を保つ
    bool eraseCharAt(int charIndex) {
        if (charIndex < 0 || static_cast<size_t>(charIndex) >= meta_.size()) {
            return false;
        }
        const size_t idx = static_cast<size_t>(charIndex);
        const size_t erasedBytePos = KanaUtils::charIndexToByteOffset(kanaText_, charIndex);
        if (!KanaUtils::eraseUtf8CharAt(kanaText_, charIndex)) {
            return false;
        }

        const KanaCharMeta target = meta_[idx];
        const bool hasPrevInUnit = (target.flags & FLAG_MULTI_CHAR_CONT) != 0u && idx > 0;
        const bool hasNextInUnit = (idx + 1 < meta_.size()) &&
                                   ((meta_[idx + 1].flags & FLAG_MULTI_CHAR_CONT) != 0u);

        if (hasPrevInUnit || hasNextInUnit) {
            // 同一複数文字単位の他文字がまだ残るため rawAscii_ の該当区間は維持する
            if (!hasPrevInUnit && hasNextInUnit) {
                // 先頭文字が消えたため次の文字を新リーダーへ昇格
                meta_[idx + 1].flags &= static_cast<uint8_t>(~FLAG_MULTI_CHAR_CONT);
            }
            meta_.erase(meta_.begin() + static_cast<std::ptrdiff_t>(idx));
        } else {
            // この文字が [raw_start, raw_end) の唯一の所有者なので rawAscii_ からも削除
            const size_t rs = target.raw_start;
            const size_t re = target.raw_end;
            const size_t removedRaw = (re > rs && re <= rawAscii_.size()) ? (re - rs) : 0;
            if (removedRaw > 0) {
                rawAscii_.erase(rs, removedRaw);
            }
            meta_.erase(meta_.begin() + static_cast<std::ptrdiff_t>(idx));
            if (removedRaw > 0) {
                for (size_t i = idx; i < meta_.size(); ++i) {
                    meta_[i].raw_start = toU16(static_cast<size_t>(meta_[i].raw_start) - removedRaw);
                    meta_[i].raw_end   = toU16(static_cast<size_t>(meta_[i].raw_end) - removedRaw);
                }
            }
        }
        // M-3: 不正バイト間の文字削除で前後が有効 UTF-8 へ結合された稀なケースでも I1 を維持する
        if (erasedBytePos > 0 && erasedBytePos < kanaText_.size() &&
            KanaUtils::isUtf8Continuation(static_cast<unsigned char>(kanaText_[erasedBytePos]))) {
            resyncMetaCountIfNeeded();
        }
        return true;
    }

    // 半開区間 [startChar, endChar) の文字を削除
    void eraseCharRange(int startChar, int endChar) {
        const int clampedStart = std::max(0, startChar);
        const int clampedEnd   = std::min(static_cast<int>(meta_.size()), endChar);
        for (int i = clampedEnd - 1; i >= clampedStart; --i) {
            eraseCharAt(i);
        }
    }

    // 半開区間 [startChar, endChar) を新規ユニット列で置換（日英自動分割用）
    void replaceCharRange(int startChar,
                          int endChar,
                          const std::vector<RomajiConverter::EmittedUnit>& units,
                          uint8_t extraFlags = FLAG_NONE) {
        const int clampedStart = std::clamp(startChar, 0, static_cast<int>(meta_.size()));
        const int clampedEnd   = std::clamp(endChar, clampedStart, static_cast<int>(meta_.size()));
        eraseCharRange(clampedStart, clampedEnd);
        insertUnitsAt(clampedStart, units, extraFlags);
    }

    // 任意の確定済み文字列でバッファを初期化（restoreInputtingText / 変換中 Shift+大文字遷移用）
    void assignPlainText(std::string_view text) {
        clear();
        if (text.empty()) return;

        kanaText_.assign(text.data(), text.size());
        size_t pos = 0;
        while (pos < text.size()) {
            const size_t start = pos;
            (void)KanaUtils::decodeUtf8(text, pos);
            const size_t charBytes = pos - start;

            KanaCharMeta m;
            if (charBytes == 1 && static_cast<unsigned char>(text[start]) < 0x80u) {
                const size_t rs = rawAscii_.size();
                if (rs < 0xFFFFu) {
                    rawAscii_.push_back(text[start]);
                }
                m.raw_start = toU16(rs);
                m.raw_end   = toU16(rawAscii_.size());
                m.flags     = FLAG_EXPLICIT_ASCII;
            } else {
                const size_t rs = rawAscii_.size();
                m.raw_start = toU16(rs);
                m.raw_end   = toU16(rs);
                m.flags     = FLAG_NONE;
            }
            meta_.push_back(m);
        }
    }

    // ローマ字文字列を単体 RomajiConverter で変換してユニット列を得るユーティリティ
    static std::vector<RomajiConverter::EmittedUnit> convertAsciiToUnits(std::string_view ascii) {
        RomajiConverter conv;
        std::vector<RomajiConverter::EmittedUnit> out;
        for (char c : ascii) {
            auto res = conv.feedWithUnits(c);
            for (auto& u : res.units) {
                out.push_back(std::move(u));
            }
        }
        auto flushed = conv.flushWithUnits();
        for (auto& u : flushed) {
            out.push_back(std::move(u));
        }
        return out;
    }

private:
    static constexpr uint16_t toU16(size_t v) noexcept {
        return static_cast<uint16_t>(v > 0xFFFFu ? 0xFFFFu : v);
    }

    // 不正バイト同士の境界結合が起きた場合のみ meta_ 件数を countUtf8Chars(kanaText_) に再同期する
    void resyncMetaCountIfNeeded() {
        const size_t actualChars = KanaUtils::countUtf8Chars(kanaText_);
        if (meta_.size() == actualChars) return;
        std::string savedText = std::move(kanaText_);
        assignPlainText(savedText);
    }

    std::string               kanaText_;
    std::string               rawAscii_;
    std::vector<KanaCharMeta> meta_;
};

} // namespace mokz
