#pragma once

#include "mokz/input/key_event.hpp"
#include "mokz/session/session_types.hpp"

#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace mokz::ibus_fe {

// IBusModifierType 互換ビットマスク定数（libibus 実行時依存なしで単体テスト可能にする）
inline constexpr std::uint32_t kShiftMask   = 1u << 0;  // IBUS_SHIFT_MASK
inline constexpr std::uint32_t kLockMask    = 1u << 1;  // IBUS_LOCK_MASK
inline constexpr std::uint32_t kControlMask = 1u << 2;  // IBUS_CONTROL_MASK
inline constexpr std::uint32_t kMod1Mask    = 1u << 3;  // IBUS_MOD1_MASK (Alt)
inline constexpr std::uint32_t kMod3Mask    = 1u << 5;  // IBUS_MOD3_MASK (Hyper)
inline constexpr std::uint32_t kMod4Mask    = 1u << 6;  // IBUS_MOD4_MASK (Super)
inline constexpr std::uint32_t kSuperMask   = 1u << 26; // IBUS_SUPER_MASK
inline constexpr std::uint32_t kHyperMask   = 1u << 27; // IBUS_HYPER_MASK
inline constexpr std::uint32_t kMetaMask    = 1u << 28; // IBUS_META_MASK
inline constexpr std::uint32_t kReleaseMask = 1u << 30; // IBUS_RELEASE_MASK

// IBus KeySym (X11 KeySym) 互換定数
inline constexpr std::uint32_t kKeySpace           = 0x0020u;
inline constexpr std::uint32_t kKeyBackSpace       = 0xff08u;
inline constexpr std::uint32_t kKeyTab             = 0xff09u;
inline constexpr std::uint32_t kKeyReturn          = 0xff0du;
inline constexpr std::uint32_t kKeyEscape          = 0xff1bu;
inline constexpr std::uint32_t kKeyDelete          = 0xffffu;
inline constexpr std::uint32_t kKeyKanji           = 0xff21u;
inline constexpr std::uint32_t kKeyMuhenkan        = 0xff22u;
inline constexpr std::uint32_t kKeyHenkan          = 0xff23u;
inline constexpr std::uint32_t kKeyHiragana        = 0xff25u;
inline constexpr std::uint32_t kKeyKatakana        = 0xff26u;
inline constexpr std::uint32_t kKeyHiraganaKatakana = 0xff27u;
inline constexpr std::uint32_t kKeyZenkakuHankaku  = 0xff2au;
inline constexpr std::uint32_t kKeyEisuShift       = 0xff2fu;
inline constexpr std::uint32_t kKeyEisuToggle      = 0xff30u;
inline constexpr std::uint32_t kKeyHome            = 0xff50u;
inline constexpr std::uint32_t kKeyLeft            = 0xff51u;
inline constexpr std::uint32_t kKeyUp              = 0xff52u;
inline constexpr std::uint32_t kKeyRight           = 0xff53u;
inline constexpr std::uint32_t kKeyDown            = 0xff54u;
inline constexpr std::uint32_t kKeyPageUp          = 0xff55u;
inline constexpr std::uint32_t kKeyPageDown        = 0xff56u;
inline constexpr std::uint32_t kKeyEnd             = 0xff57u;
inline constexpr std::uint32_t kKeyKPSpace         = 0xff80u;
inline constexpr std::uint32_t kKeyKPTab           = 0xff89u;
inline constexpr std::uint32_t kKeyKPEnter         = 0xff8du;
inline constexpr std::uint32_t kKeyKPHome          = 0xff95u;
inline constexpr std::uint32_t kKeyKPLeft          = 0xff96u;
inline constexpr std::uint32_t kKeyKPUp            = 0xff97u;
inline constexpr std::uint32_t kKeyKPRight         = 0xff98u;
inline constexpr std::uint32_t kKeyKPDown          = 0xff99u;
inline constexpr std::uint32_t kKeyKPPageUp        = 0xff9au;
inline constexpr std::uint32_t kKeyKPPageDown      = 0xff9bu;
inline constexpr std::uint32_t kKeyKPEnd           = 0xff9cu;
inline constexpr std::uint32_t kKeyKPDelete        = 0xff9fu;
inline constexpr std::uint32_t kKeyKPMultiply      = 0xffaau;
inline constexpr std::uint32_t kKeyKPAdd           = 0xffabu;
inline constexpr std::uint32_t kKeyKPSubtract      = 0xffadu;
inline constexpr std::uint32_t kKeyKPDecimal       = 0xffaeu;
inline constexpr std::uint32_t kKeyKPDivide        = 0xffafu;
inline constexpr std::uint32_t kKeyKP0             = 0xffb0u;
inline constexpr std::uint32_t kKeyKP1             = 0xffb1u;
inline constexpr std::uint32_t kKeyKP9             = 0xffb9u;
inline constexpr std::uint32_t kKeyF6              = 0xffc3u;
inline constexpr std::uint32_t kKeyF7              = 0xffc4u;
inline constexpr std::uint32_t kKeyF8              = 0xffc5u;
inline constexpr std::uint32_t kKeyF9              = 0xffc6u;
inline constexpr std::uint32_t kKeyF10             = 0xffc7u;
inline constexpr std::uint32_t kKeyISOLeftTab      = 0xfe20u;
inline constexpr std::uint32_t kKeyISOLevel3Shift  = 0xfe03u;
inline constexpr std::uint32_t kKeyScrollLock      = 0xff14u;
inline constexpr std::uint32_t kKeyNumLock         = 0xff7fu;
inline constexpr std::uint32_t kKeyShiftL          = 0xffe1u;
inline constexpr std::uint32_t kKeyHyperR          = 0xffeeu;

// 純粋修飾キー・ロックキーの KeySym か（#47: IDLE Undo クリア判定の Windows TSF パリティ用）
constexpr bool isPureModifierKeyval(std::uint32_t keyval) noexcept {
    return (keyval >= kKeyShiftL && keyval <= kKeyHyperR) ||
           keyval == kKeyISOLevel3Shift ||
           keyval == kKeyScrollLock ||
           keyval == kKeyNumLock;
}

// IBus の (keyval, keycode, state) を mokz::KeyEvent へ変換する純粋関数。
// キーリリース・Super/Hyper/Meta 修飾・IME トグルキー・未対応キーは KeyCode::Unknown（非消費）を返す。
// tabHeld == true かつ無修飾の '1'..'9'（テンキー含む）には KeyMod_Tab を付与する（Issue #14 パリティ）。
mokz::KeyEvent translateIBusKey(std::uint32_t keyval,
                                std::uint32_t keycode,
                                std::uint32_t state,
                                bool          tabHeld = false) noexcept;

// IBus プレエディット描画用の UTF-8 文字位置ベース表現
struct PreeditSpan {
    std::uint32_t      startChar = 0;
    std::uint32_t      endChar   = 0;
    mokz::PreeditStyle style     = mokz::PreeditStyle::Underline;
};

struct PreeditLayout {
    std::string              text;
    std::uint32_t            totalChars = 0;
    std::uint32_t            cursorChar = 0;
    bool                     showCaret  = true;
    std::vector<PreeditSpan> spans;
};

// IBus 候補ページサイズの既定値（ラベル '1'..'9' に対応）
inline constexpr std::uint32_t kDefaultLookupPageSize = 9u;

// I-8: IBus CandidateClicked の (lookupPageSize, lookupCursorPos, index) から
// 符号なしラップアラウンドおよび signed int オーバーフローを防いでグローバル候補インデックスを算出する。
// index >= pageSize または pageStart + index > INT_MAX の場合は std::nullopt を返す。
[[nodiscard]] inline std::optional<int> resolveCandidateClickIndex(
    std::uint32_t lookupPageSize,
    std::uint32_t lookupCursorPos,
    std::uint32_t index) noexcept
{
    const std::uint32_t pageSize = (lookupPageSize > 0u) ? lookupPageSize : kDefaultLookupPageSize;
    if (index >= pageSize) {
        return std::nullopt;
    }
    const std::uint64_t pageStart =
        (static_cast<std::uint64_t>(lookupCursorPos) / static_cast<std::uint64_t>(pageSize)) *
        static_cast<std::uint64_t>(pageSize);
    const std::uint64_t globalIndex = pageStart + static_cast<std::uint64_t>(index);
    if (globalIndex > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    return static_cast<int>(globalIndex);
}

// SessionOutput から IBus 向けの UTF-8 文字インデックス基準のプレエディット情報を構築する純粋関数
PreeditLayout buildPreeditLayout(const mokz::SessionOutput& out);

// アセット探索パス解決（MOKZ_DATA_DIR / fcitx5 既定パス / XDG データディレクトリ / /usr/share/mokz）
std::filesystem::path resolveSystemDataDir();

// ユーザー学習履歴保存先ディレクトリ解決（mokz::platform::defaultUserDataDir() へ委譲）
std::filesystem::path resolveUserDataDir();

} // namespace mokz::ibus_fe
