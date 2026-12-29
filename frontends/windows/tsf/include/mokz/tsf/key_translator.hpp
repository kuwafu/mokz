#pragma once

// Win32 仮想キー / ToUnicodeEx 出力 → mokz::ipc::KeyEvent 変換および
// TSF OnTestKeyDown 用のローカルミラーキャッシュによる高速フィルタ（OS 非依存純粋 C++20）。
//
// 設計方針 (docs/WINDOWS_PORT.md §1.4 / §4 Phase 2):
// - ASCII モード（!imeOpen）および未変換中の非対象キー（矢印・Enter・Space・Ctrl ショートカット等）は
//   IPC 往復なしで即座に PassThrough (pfEaten = FALSE) とする。
// - 未変換中の印字可能 ASCII はローカル判定のみで即 Eat (IPC 0 回) し、OnKeyDown で 1 往復 KEY_EVENT を送る。
// - 変換・入力中（hasComposition == true）のみサーバーへ TEST_KEY_EVENT / KEY_EVENT を問い合わせる。

#include "mokz/ipc/messages.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mokz::tsf {

// Win32 仮想キー定数（Linux 単体テストと Windows ビルド双方で同一値を使用）
inline constexpr std::uint16_t kVkBack             = 0x08;
inline constexpr std::uint16_t kVkTab              = 0x09;
inline constexpr std::uint16_t kVkReturn           = 0x0D;
inline constexpr std::uint16_t kVkShift            = 0x10;
inline constexpr std::uint16_t kVkControl          = 0x11;
inline constexpr std::uint16_t kVkMenu             = 0x12; // Alt
inline constexpr std::uint16_t kVkCapital          = 0x14;
inline constexpr std::uint16_t kVkKanji            = 0x19;
inline constexpr std::uint16_t kVkEscape           = 0x1B;
inline constexpr std::uint16_t kVkConvert          = 0x1C;
inline constexpr std::uint16_t kVkNonConvert       = 0x1D;
inline constexpr std::uint16_t kVkSpace            = 0x20;
inline constexpr std::uint16_t kVkPrior            = 0x21; // PageUp
inline constexpr std::uint16_t kVkNext             = 0x22; // PageDown
inline constexpr std::uint16_t kVkEnd              = 0x23;
inline constexpr std::uint16_t kVkHome             = 0x24;
inline constexpr std::uint16_t kVkLeft             = 0x25;
inline constexpr std::uint16_t kVkUp               = 0x26;
inline constexpr std::uint16_t kVkRight            = 0x27;
inline constexpr std::uint16_t kVkDown             = 0x28;
inline constexpr std::uint16_t kVkDelete           = 0x2E;
inline constexpr std::uint16_t kVkLWin             = 0x5B;
inline constexpr std::uint16_t kVkRWin             = 0x5C;
inline constexpr std::uint16_t kVkNumpad0          = 0x60;
inline constexpr std::uint16_t kVkNumpad1          = 0x61;
inline constexpr std::uint16_t kVkNumpad9          = 0x69;
inline constexpr std::uint16_t kVkSubtract         = 0x6D; // Numpad '-'
inline constexpr std::uint16_t kVkF6               = 0x75;
inline constexpr std::uint16_t kVkF7               = 0x76;
inline constexpr std::uint16_t kVkF8               = 0x77;
inline constexpr std::uint16_t kVkF9               = 0x78;
inline constexpr std::uint16_t kVkF10              = 0x79;
inline constexpr std::uint16_t kVkNumLock          = 0x90;
inline constexpr std::uint16_t kVkScroll           = 0x91;
inline constexpr std::uint16_t kVkLShift           = 0xA0;
inline constexpr std::uint16_t kVkRShift           = 0xA1;
inline constexpr std::uint16_t kVkLControl         = 0xA2;
inline constexpr std::uint16_t kVkRControl         = 0xA3;
inline constexpr std::uint16_t kVkLMenu            = 0xA4;
inline constexpr std::uint16_t kVkRMenu            = 0xA5;
inline constexpr std::uint16_t kVkOemMinus         = 0xBD; // '-' / '_' (US) or '-' / '=' (JIS)
inline constexpr std::uint16_t kVkOem3             = 0xC0; // ` / ~ (US) or 半角/全角スキャン代替
inline constexpr std::uint16_t kVkDbeAlphanumeric  = 0xF0;
inline constexpr std::uint16_t kVkDbeKatakana      = 0xF1;
inline constexpr std::uint16_t kVkDbeHiragana      = 0xF2;
inline constexpr std::uint16_t kVkOemAuto          = 0xF3; // 半角/全角 (VK_OEM_AUTO / VK_DBE_SBCSCHAR)
inline constexpr std::uint16_t kVkOemEnlw          = 0xF4; // 半角/全角 (VK_OEM_ENLW / VK_DBE_DBCSCHAR)
inline constexpr std::uint16_t kVkDbeSbcsChar      = kVkOemAuto;
inline constexpr std::uint16_t kVkDbeDbcsChar      = kVkOemEnlw;
inline constexpr std::uint16_t kVkProcessKey       = 0xE5; // VK_PROCESSKEY

inline constexpr std::uint32_t kConvModeAlphanumeric = 0x0000u; // TF_CONVERSIONMODE_ALPHANUMERIC
inline constexpr std::uint32_t kConvModeNative       = 0x0001u; // TF_CONVERSIONMODE_NATIVE
inline constexpr std::uint32_t kConvModeFullShape    = 0x0008u; // TF_CONVERSIONMODE_FULLSHAPE
inline constexpr std::uint32_t kConvModeRoman        = 0x0010u; // TF_CONVERSIONMODE_ROMAN
inline constexpr std::uint32_t kConvModeJapanese       = kConvModeNative | kConvModeFullShape | kConvModeRoman;
inline constexpr std::uint32_t kTfModNone              = 0x0000u;
inline constexpr std::uint32_t kTfModAlt               = 0x0001u; // TF_MOD_ALT
inline constexpr std::uint32_t kTfModIgnoreAllModifier = 0x0400u; // TF_MOD_IGNORE_ALL_MODIFIER

// DLL 側にキャッシュする最小ミラー状態（OnTestKeyDown の IPC 省略用）
struct LocalMirrorState {
    bool          imeOpen             = false;
    bool          hasComposition      = false;
    ipc::ImeMode  mode                = ipc::ImeMode::Inputting;
    bool          candidateVisible    = false;
    bool          tempAsciiMode       = false;
    std::uint32_t charPos             = 0;
    std::uint32_t activeSegmentIndex  = 0;
    bool          singleKanjiExpanded    = false;
    bool          canUndoLastCommit      = false;
    bool          undoInvalidatedLocally = false;

    // タスクバー表示・モード判定用の実効日本語入力状態（一時英語入力中は false =「A」）
    bool effectiveImeOpen() const noexcept {
        return imeOpen && !tempAsciiMode;
    }

    void updateFromSnapshot(const ipc::SessionSnapshot& snap) noexcept {
        hasComposition      = snap.hasComposition;
        mode                = snap.mode;
        candidateVisible    = snap.candidates.visible;
        tempAsciiMode       = snap.tempAsciiMode;
        charPos             = snap.charPos;
        activeSegmentIndex  = snap.activeSegmentIndex;
        // #44/#47: IDLE で PassThrough キーによりローカル無効化済みの場合は、
        // SetImeOpen 等が返す非変換・非確定スナップショットで canUndoLastCommit が復活しないよう抑止する。
        if (snap.hasComposition || !snap.committedText.empty() || !snap.canUndoLastCommit) {
            undoInvalidatedLocally = false;
        }
        canUndoLastCommit = undoInvalidatedLocally ? false : snap.canUndoLastCommit;
        // A-2: IPC v2 の明示的 singleKanjiExpanded フラグをそのまま反映し、
        // 文字列消失ヒューリスティックによる Shift+Left/Right・F6..F10 後の誤グリッド化を根絶する。
        singleKanjiExpanded = snap.hasComposition &&
                              snap.mode == ipc::ImeMode::ConvertStage2 &&
                              snap.candidates.visible &&
                              !snap.candidates.items.empty() &&
                              snap.singleKanjiExpanded;
    }

    void clearComposition() noexcept {
        hasComposition         = false;
        mode                   = ipc::ImeMode::Inputting;
        candidateVisible       = false;
        tempAsciiMode          = false;
        singleKanjiExpanded    = false;
        canUndoLastCommit      = false;
        undoInvalidatedLocally = false;
        charPos                = 0;
        activeSegmentIndex     = 0;
    }
};

enum class PreservedKeyAction : std::uint8_t {
    None = 0,
    ToggleImeOpenClose,
};

struct PreservedKeySpec {
    std::uint16_t      vk          = 0;
    std::uint32_t      modifiers   = kTfModNone;
    PreservedKeyAction action      = PreservedKeyAction::None;
    const wchar_t*     description = L"";
};

inline constexpr std::size_t kImeTogglePreservedKeyCount = 5;

// ActivateEx で ITfKeystrokeMgr::PreserveKey に登録する IME トグル用プリザーブキー一覧
const std::array<PreservedKeySpec, kImeTogglePreservedKeyCount>& imeTogglePreservedKeys() noexcept;

// PreservedKey（またはフォールバック）発火時にコンポジションを破棄せず
// imeOpen のみをトグルしてサーバーへ送るべき CommitActionKind を返す純粋ヘルパー
ipc::CommitActionKind applyCompositionPreservingToggle(LocalMirrorState& mirror) noexcept;

struct RawKeyInput {
    std::uint16_t vk          = 0;
    bool          shiftDown   = false;
    bool          ctrlDown    = false;
    bool          altDown     = false;
    bool          winDown     = false;
    std::uint32_t unicodeChar = 0;     // ToUnicodeEx で解決された文字（非印字時は 0）
    bool          tabDown     = false; // Issue #14: GetKeyState(VK_TAB) < 0（Tab 物理押下中）
    std::uint8_t  scanCode    = 0;     // lParam bits 16..23 のハードウェアスキャンコード
};

// Issue #8: OnTestKeyDown -> OnKeyDown 間で Shift が離された場合でも、
// 同一キー (vk & scanCode 一致) の Shift+英字大文字判定を失わないように補完する純粋ヘルパー。
RawKeyInput mergeTestedShiftIntoKeyDown(const RawKeyInput& tested,
                                        const RawKeyInput& keyDown) noexcept;

enum class KeyDecision : std::uint8_t {
    PassThrough = 0,     // pfEaten = FALSE（IPC なし即通過）
    ToggleImeOpenClose,  // 半角/全角・Alt+` による ON/OFF トグル（DLL ローカル処理）
    EatLocallyThenKey,   // 未変換中の印字文字: OnTestKeyDown は IPC なしで TRUE、OnKeyDown で KEY_EVENT
    QueryServerTestKey,  // 変換中: OnTestKeyDown で TEST_KEY_EVENT、OnKeyDown で KEY_EVENT
};

// 純粋修飾キー・ロックキーか
bool isPureModifierKey(std::uint16_t vk) noexcept;

// 半角/全角・Kanji・Alt+` 等の IME ON/OFF トグルキーか
bool isImeToggleKey(const RawKeyInput& raw) noexcept;

// RawKeyInput を mokz::ipc::KeyEvent へ変換する。非対象キーは false を返す。
bool translateRawKeyToIpc(const LocalMirrorState& mirror,
                          const RawKeyInput& raw,
                          ipc::KeyEvent& outKey) noexcept;

// OnTestKeyDown / OnKeyDown 共通の一次振り分け判定
KeyDecision classifyKeyEvent(const LocalMirrorState& mirror,
                             const RawKeyInput& raw,
                             ipc::KeyEvent& outKey) noexcept;

// #47: IDLE で PassThrough となる非修飾キー（Ctrl+C / Ctrl+A / Ctrl+V 等）押下時に
// ローカルミラーの単発 Undo 可否をクリアする（純粋修飾キー単体は保持）。
void onPassThroughKeyDown(LocalMirrorState& mirror, const RawKeyInput& raw) noexcept;

// 半角/全角キーの KeyUp (VK_OEM_AUTO / VK_OEM_ENLW / VK_KANJI) が
// OS / ホストアプリへ漏洩しないよう消費すべきかを判定する
bool shouldEatKeyUp(std::uint16_t vk) noexcept;

// TSF コンパートメント (OPENCLOSE / INPUTMODE_CONVERSION) から有効な日本語入力 ON/OFF 状態を算出する
bool computeEffectiveImeOpen(bool hasOpen,
                             bool openVal,
                             bool hasConv,
                             std::uint32_t convVal,
                             bool fallbackOpen) noexcept;

// !hasComposition の初回キー RPC 失敗種別（OS 非依存ロジック分離用）
enum class InitialKeyRpcFailureKind : std::uint8_t {
    RecoverableDisconnect = 0, // Disconnected / NotConnected / PipeNotFound
    UnknownSession,
    Timeout,
    Other,
};

// !hasComposition の初回キーにおける再接続・リトライ可否を判定する純粋ヘルパー。
// - RecoverableDisconnect / UnknownSession は !hasComposition && !circuitOpen で回復対象。
// - Timeout は !hasComposition && !circuitOpen && timeoutRetryAvailable のとき 1 回のみ回復対象。
//   CircuitOpen 到達後はリトライせず即座に抜けて UI 凍結を防ぐ。
bool shouldRetryInitialKeyRpc(InitialKeyRpcFailureKind kind,
                              bool hasComposition,
                              bool circuitOpen,
                              bool timeoutRetryAvailable) noexcept;

// TSF 側が手動 ON (mirror.imeOpen == true) かつ未変換中にもかかわらず、
// サーバー応答が「未消費・非一時英数・imeOpen == false」を返した状態ズレ (desync) か判定する。
// ユーザーが意図的に A モード (mirror.imeOpen == false) のときは絶対に true を返さない。
bool shouldResyncServerImeOpen(const LocalMirrorState& mirror,
                               const ipc::SessionSnapshot& snap) noexcept;

// コンパートメントへ書き込む安全な (OPENCLOSE, INPUTMODE_CONVERSION) 値のペア。
// コンポジション進行中（hasComposition == true）は Windows 10/11 (TextInputFramework /
// RichEdit / Chromium / CUAS) によるコンポジション強制終了とキー遮断を完全に防ぐため、
// OPENCLOSE=1 および INPUTMODE_CONVERSION=JAPANESE を維持し、タスクバーの「あ」⇔「A」表示は
// CLangBarItemButton (GUID_LBI_INPUTMODE) 側で即時更新する。
// コンポジション終了後に初めて実際の (OPENCLOSE, INPUTMODE_CONVERSION) へ同期する。
struct CompartmentSyncValues {
    bool          openCloseValue      = true;
    std::uint32_t conversionModeValue = kConvModeJapanese;

    friend bool operator==(const CompartmentSyncValues&, const CompartmentSyncValues&) = default;
};

CompartmentSyncValues computeCompartmentSyncValues(bool imeOpen, bool hasComposition) noexcept;

// TSF SetSelection の長さ 0 (startUtf16 == endUtf16) 位置。
// Windows の入力欄および Chromium 系ブラウザは非空選択範囲の終端に縦棒キャレットを強制描画するため、
// 文節の強調（太下線など）は Display Attribute (GUID_PROP_ATTRIBUTE) のみで表現し、
// SetSelection には全状態（α・β・γ）で長さ 0 の位置のみを設定する。
// - 状態 α (INPUTTING): preeditCursorByte に対応する UTF-16 オフセット
// - 状態 β・γ (CONVERT_STAGE2・候補窓非表示/表示とも): コンポジション文字列全体の末尾（一番右端）の UTF-16 オフセット
struct PreeditSelectionRange {
    std::uint32_t startUtf16 = 0;
    std::uint32_t endUtf16   = 0;

    bool isCollapsed() const noexcept { return startUtf16 == endUtf16; }

    friend bool operator==(const PreeditSelectionRange&, const PreeditSelectionRange&) = default;
};

// SessionSnapshot から全フェーズ共通の UTF-16 キャレット位置（コードユニット単位）を算出する
std::uint32_t computePreeditCaretUtf16Offset(const ipc::SessionSnapshot& snap) noexcept;

// SessionSnapshot から TSF SetSelection へ渡す長さ 0 の選択範囲 (startUtf16 == endUtf16) を算出する
PreeditSelectionRange computePreeditSelectionRange(const ipc::SessionSnapshot& snap) noexcept;

} // namespace mokz::tsf
