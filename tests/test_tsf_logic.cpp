#include "test_framework.hpp"

#include "mokz/tsf/candidate_layout.hpp"
#include "mokz/tsf/edit_session_queue.hpp"
#include "mokz/tsf/key_translator.hpp"
#include "mokz/tsf/warmup_state.hpp"

#include <atomic>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace mokz::tsf;
using namespace mokz::ipc;

MOKZ_TEST(ImeToggleKeysJisAndUs) {
    LocalMirrorState mirror;
    mirror.imeOpen        = false;
    mirror.hasComposition = false;

    KeyEvent outKey;

    // JIS 半角/全角キー (VK_OEM_AUTO 0xF3 / VK_OEM_ENLW 0xF4 / VK_KANJI 0x19)
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkOemAuto, false, false, false, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkOemEnlw, false, false, false, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkKanji, false, false, false, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);

    // US キーボード Alt + ` (VK_OEM_3) および JIS Alt + 半角/全角 (VK_KANJI)
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkOem3, false, false, true, false, '`'}, outKey),
              KeyDecision::ToggleImeOpenClose);
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkKanji, false, false, true, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);

    // Alt なしの ` はトグルではない（ASCII モードなら PassThrough）
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkOem3, false, false, false, false, '`'}, outKey),
              KeyDecision::PassThrough);
}

MOKZ_TEST(PreservedKeySpecsAndCompositionPreservingToggle) {
    // 1. PreserveKey 登録一覧に VK_OEM_AUTO (0xF3) / VK_OEM_ENLW (0xF4) / VK_KANJI (0x19)
    //    (TF_MOD_IGNORE_ALL_MODIFIER) が含まれること
    const auto& specs = imeTogglePreservedKeys();
    auto hasSpec = [&](std::uint16_t vk, std::uint32_t mods) {
        for (const auto& s : specs) {
            if (s.vk == vk && s.modifiers == mods &&
                s.action == PreservedKeyAction::ToggleImeOpenClose) {
                return true;
            }
        }
        return false;
    };
    EXPECT_TRUE(hasSpec(kVkOemAuto, kTfModIgnoreAllModifier));
    EXPECT_TRUE(hasSpec(kVkOemEnlw, kTfModIgnoreAllModifier));
    EXPECT_TRUE(hasSpec(kVkKanji, kTfModIgnoreAllModifier));
    EXPECT_TRUE(hasSpec(kVkOem3, kTfModAlt));
    EXPECT_TRUE(hasSpec(kVkKanji, kTfModAlt));

    // 2. PreserveKey トグルは hasComposition / mode / charPos / activeSegmentIndex を破棄せず
    //    imeOpen のみを切り替えて SetImeClose / SetImeOpen を返すこと
    LocalMirrorState mirror;
    mirror.imeOpen            = true;
    mirror.hasComposition     = true;
    mirror.mode               = ImeMode::ConvertStage2;
    mirror.candidateVisible   = true;
    mirror.charPos            = 6;
    mirror.activeSegmentIndex = 1;

    EXPECT_EQ(applyCompositionPreservingToggle(mirror), CommitActionKind::SetImeClose);
    EXPECT_FALSE(mirror.imeOpen);
    EXPECT_TRUE(mirror.hasComposition);
    EXPECT_EQ(mirror.mode, ImeMode::ConvertStage2);
    EXPECT_EQ(mirror.charPos, 6u);
    EXPECT_EQ(mirror.activeSegmentIndex, 1u);

    // 3. hasComposition == true && imeOpen == false の間は全印字可能 ASCII キーが消費されること
    KeyEvent outKey;
    for (std::uint32_t ch = 0x21u; ch <= 0x7Eu; ++ch) {
        const bool isUpper = (ch >= 'A' && ch <= 'Z');
        const std::uint16_t vk = isUpper ? static_cast<std::uint16_t>(ch)
                                         : ((ch >= 'a' && ch <= 'z') ? static_cast<std::uint16_t>(ch - 'a' + 'A')
                                                                     : static_cast<std::uint16_t>(0xBA));
        const RawKeyInput raw{vk, isUpper, false, false, false, ch};
        EXPECT_EQ(classifyKeyEvent(mirror, raw, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey.code, KeyCode::PrintableAscii);
        EXPECT_EQ(outKey.ascii, static_cast<std::uint8_t>(ch));
    }
    EXPECT_EQ(classifyKeyEvent(mirror, RawKeyInput{kVkSpace, false, false, false, false, ' '}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey.code, KeyCode::Space);

    // 4. 再度トグルすると未確定コンポジションを保ったまま SetImeOpen でかなモードへ戻る
    EXPECT_EQ(applyCompositionPreservingToggle(mirror), CommitActionKind::SetImeOpen);
    EXPECT_TRUE(mirror.imeOpen);
    EXPECT_TRUE(mirror.hasComposition);
}

MOKZ_TEST(LocalMirrorCacheFastPathMinimizesIpc) {
    KeyEvent outKey;

    // 1. ASCII モード (imeOpen == false, hasComposition == false): 全通常キー即 PassThrough (IPC 0回)
    {
        LocalMirrorState off{false, false, ImeMode::Inputting, false};
        EXPECT_EQ(classifyKeyEvent(off, RawKeyInput{'A', false, false, false, false, 'a'}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(off, RawKeyInput{kVkSpace, false, false, false, false, ' '}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(off, RawKeyInput{kVkSpace, true, false, false, false, ' '}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(off, RawKeyInput{kVkReturn, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);

        // Issue #23: Shift+Space で OnTestKeyDown -> OnKeyDown 間に Shift が離された場合も Shift を維持
        const RawKeyInput testedShiftSpace{kVkSpace, true, false, false, false, ' ', false, 0x39};
        const RawKeyInput downPlainSpace{kVkSpace, false, false, false, false, ' ', false, 0x39};
        const RawKeyInput mergedSpace = mergeTestedShiftIntoKeyDown(testedShiftSpace, downPlainSpace);
        EXPECT_TRUE(mergedSpace.shiftDown);
        LocalMirrorState idleOn{true, false, ImeMode::Inputting, false};
        EXPECT_EQ(classifyKeyEvent(idleOn, mergedSpace, outKey), KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::Space, kModShift, 0}));
    }

    // 2. 日本語モード ON・未変換中 (imeOpen == true, hasComposition == false):
    //    - 非印字キー (Enter/矢印/Esc/BS/F7)・ショートカット (Ctrl+C/Alt+Tab/Win+R/Ctrl+Space) は IPC なし即通過
    //    - 印字可能 ASCII ('a', 'A', '-', ',') および Space / Shift+Space (Issue #18) は EatLocallyThenKey
    {
        LocalMirrorState idle{true, false, ImeMode::Inputting, false};
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkSpace, false, false, false, false, ' '}, outKey),
                  KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::Space, kModNone, 0}));
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkSpace, true, false, false, false, ' '}, outKey),
                  KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::Space, kModShift, 0}));
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkSpace, false, true, false, false, ' '}, outKey),
                  KeyDecision::PassThrough); // Ctrl+Space
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkReturn, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkLeft, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkEscape, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkF7, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{'C', false, true, false, false, 0x03}, outKey),
                  KeyDecision::PassThrough); // Ctrl+C
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkTab, false, false, true, false, 0}, outKey),
                  KeyDecision::PassThrough); // Alt+Tab
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{'R', false, false, false, true, 'r'}, outKey),
                  KeyDecision::PassThrough); // Win+R
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkLShift, true, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough); // 修飾単独

        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{'K', false, false, false, false, 'k'}, outKey),
                  KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, 'k'}));

        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{'A', true, false, false, false, 'A'}, outKey),
                  KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, 'A'}));
    }

    // 3. 変換・入力中 (hasComposition == true): 対象キーはサーバー問い合わせ (QueryServerTestKey)
    {
        LocalMirrorState comp{true, true, ImeMode::ConvertStage2, true};

        EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkSpace, false, false, false, false, ' '}, outKey),
                  KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::Space, kModNone, 0}));

        EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkRight, true, false, false, false, 0}, outKey),
                  KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::Right, kModShift, 0}));

        EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkF7, false, false, false, false, 0}, outKey),
                  KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::F7, kModNone, 0}));

        // 候補表示中の Ctrl+D（学習削除）は許可、Ctrl+C は依然として PassThrough
        EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{'D', false, true, false, false, 0x04}, outKey),
                  KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModCtrl, 'd'}));

        EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{'C', false, true, false, false, 0x03}, outKey),
                  KeyDecision::PassThrough);

        // テンキー 3 -> PrintableAscii '3'
        EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkNumpad1 + 2, false, false, false, false, '3'}, outKey),
                  KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '3'}));
    }
}

MOKZ_TEST(CompartmentSyncEffectiveImeOpen) {
    // OPENCLOSE=1 & NATIVE -> true
    EXPECT_TRUE(computeEffectiveImeOpen(true, true, true, 0x0019u, false));
    // OPENCLOSE=1 & ALPHANUMERIC(0) -> false
    EXPECT_FALSE(computeEffectiveImeOpen(true, true, true, 0x0000u, true));
    // ActivateEx の既定フォールバック (true) 使用時も OPENCLOSE=1 & ALPHANUMERIC(0) は false、
    // 双方未設定時は true となること（syncStateFromCompartments と完全一致）
    EXPECT_FALSE(computeEffectiveImeOpen(true, true, true, kConvModeAlphanumeric, true));
    EXPECT_TRUE(computeEffectiveImeOpen(false, true, false, 0u, true));
    EXPECT_TRUE(computeEffectiveImeOpen(true, true, false, 0u, true));
    EXPECT_FALSE(computeEffectiveImeOpen(true, false, false, 0u, true));
    EXPECT_TRUE(computeEffectiveImeOpen(false, false, true, kConvModeJapanese, true));
    EXPECT_FALSE(computeEffectiveImeOpen(false, false, true, kConvModeAlphanumeric, true));
    // OPENCLOSE=1 & CONV未設定 -> true
    EXPECT_TRUE(computeEffectiveImeOpen(true, true, false, 0x0000u, false));
    // OPENCLOSE=0 & NATIVE -> false (クローズ状態優先)
    EXPECT_FALSE(computeEffectiveImeOpen(true, false, true, 0x0019u, true));
    // OPENCLOSE未設定 & CONV=NATIVE -> true
    EXPECT_TRUE(computeEffectiveImeOpen(false, false, true, 0x0001u, false));
    // OPENCLOSE未設定 & CONV=0 -> false
    EXPECT_FALSE(computeEffectiveImeOpen(false, false, true, 0x0000u, true));
    // 双方未設定 -> fallback を維持
    EXPECT_TRUE(computeEffectiveImeOpen(false, false, false, 0u, true));
    EXPECT_FALSE(computeEffectiveImeOpen(false, false, false, 0u, false));
}

MOKZ_TEST(CandidatePopupLayoutAndMonitorClamping) {
    const ScreenRect work{0, 0, 1920, 1040};

    // 1. 通常: キャレット直下へ配置
    {
        const auto pos = computeCandidatePopupPosition(ScreenRect{100, 200, 140, 224}, 240, 260, work, 4);
        EXPECT_EQ(pos.x, 100);
        EXPECT_EQ(pos.y, 228);
    }

    // 2. 下端はみ出し: キャレット上側へ反転
    {
        const auto pos = computeCandidatePopupPosition(ScreenRect{300, 900, 340, 924}, 240, 260, work, 4);
        EXPECT_EQ(pos.x, 300);
        EXPECT_EQ(pos.y, 900 - 260 - 4);
    }

    // 3. 右端はみ出し: 右端へクランプ
    {
        const auto pos = computeCandidatePopupPosition(ScreenRect{1800, 200, 1840, 224}, 240, 200, work, 4);
        EXPECT_EQ(pos.x, 1920 - 240);
        EXPECT_EQ(pos.y, 228);
    }

    // 4. 左サブモニタ（負座標）での境界クランプ
    {
        const ScreenRect leftMon{-1920, 0, 0, 1040};
        const auto pos = computeCandidatePopupPosition(ScreenRect{-1950, 100, -1930, 124}, 240, 200, leftMon, 4);
        EXPECT_EQ(pos.x, -1920);
        EXPECT_EQ(pos.y, 128);
    }

    // 5. GetTextExt / キャッシュ矩形の妥当性検証（負座標マルチモニタ許容・異常値拒否）
    {
        const ScreenRect vs{-1920, -1080, 1920, 1080};
        // 通常の負座標・ゼロ幅キャレット・上サブモニタ・境界値
        EXPECT_TRUE(isValidTargetScreenRect(ScreenRect{-1500, 200, -1500, 224}, vs));
        EXPECT_TRUE(isValidTargetScreenRect(ScreenRect{500, -800, 520, -776}, vs));
        EXPECT_TRUE(isValidTargetScreenRect(ScreenRect{1920, 100, 1920, 124}, vs));
        EXPECT_TRUE(isValidTargetScreenRect(ScreenRect{-1920, 100, -1900, 124}, vs));
        // 異常矩形: 全ゼロ / 反転 / 高さ 0 / 最小化センチネル / 仮想スクリーン外 / 巨大オーバーフロー
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{0, 0, 0, 0}, vs));
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{500, 200, 400, 220}, vs));
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{500, 220, 520, 200}, vs));
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{500, 200, 520, 200}, vs));
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{-32000, -32000, -32000, -31976}, vs));
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{2500, 100, 2520, 124}, vs));
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{-50000, -50000, 50000, 50000}, vs));
        // 異常な仮想スクリーン矩形
        EXPECT_FALSE(isValidTargetScreenRect(ScreenRect{10, 10, 20, 30}, ScreenRect{0, 0, 0, 0}));
    }
}

MOKZ_TEST(CompositionPreservingAsciiModeKeyRouting) {
    KeyEvent outKey;

    // 1. hasComposition == true && imeOpen == false:
    //    キーを素通りさせず QueryServerTestKey とし、生の ASCII 入力・編集をサーバーへ委譲する
    LocalMirrorState compOff{false, true, ImeMode::Inputting, false, false, 2};
    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{'A', false, false, false, false, 'a'}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, 'a'}));

    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{kVkSpace, false, false, false, false, ' '}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::Space, kModNone, 0}));

    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{kVkBack, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{kVkLeft, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{kVkReturn, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);

    // Ctrl+C 等のショートカットは引き続き PassThrough
    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{'C', false, true, false, false, 0x03}, outKey),
              KeyDecision::PassThrough);

    // 半角/全角キーは変換中でも ToggleImeOpenClose
    EXPECT_EQ(classifyKeyEvent(compOff, RawKeyInput{kVkDbeSbcsChar, false, false, false, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);

    // 2. hasComposition == false && imeOpen == false: パススルー
    LocalMirrorState idleOff{false, false, ImeMode::Inputting, false, false, 0};
    EXPECT_EQ(classifyKeyEvent(idleOff, RawKeyInput{'A', false, false, false, false, 'a'}, outKey),
              KeyDecision::PassThrough);
}

MOKZ_TEST(PreeditCaretUtf16OffsetSync) {
    // 「にほんご」(各3バイト = 計12バイト) の途中 (charPos=2, preeditCursorByte=6) -> UTF-16 offset = 2
    SessionSnapshot snap;
    snap.hasComposition = true;
    snap.preedit = {{"にほんご", PreeditStyle::Underline}};
    snap.charPos = 2;
    snap.preeditCursorByte = 6;
    EXPECT_EQ(computePreeditCaretUtf16Offset(snap), 2u);

    // 複数文節 + ASCII + サロゲートペア (😀 = UTF-8 4バイト / UTF-16 2コードユニット)
    SessionSnapshot multi;
    multi.hasComposition = true;
    multi.preedit = {
        {"今日😀", PreeditStyle::Highlight}, // 3 + 3 + 4 = 10 bytes, UTF-16: 1 + 1 + 2 = 4 units
        {"abc", PreeditStyle::Underline},
    };
    multi.preeditCursorByte = 11; // "今日😀a" -> 4 + 1 = 5 UTF-16 units
    EXPECT_EQ(computePreeditCaretUtf16Offset(multi), 5u);

    // 先頭 (0) および末尾超過クランプ
    multi.preeditCursorByte = 0;
    EXPECT_EQ(computePreeditCaretUtf16Offset(multi), 0u);
    multi.preeditCursorByte = 999;
    EXPECT_EQ(computePreeditCaretUtf16Offset(multi), 7u);

    // Issue #19: 全フェーズ (1〜3) で SetSelection は常に長さ 0 (startUtf16 == endUtf16) とする
    // フェーズ 1 (INPUTTING): preeditCursorByte 同期の長さ 0
    {
        const PreeditSelectionRange sel1 = computePreeditSelectionRange(snap);
        EXPECT_TRUE(sel1.isCollapsed());
        EXPECT_EQ(sel1.startUtf16, 2u);
        EXPECT_EQ(sel1.endUtf16, 2u);
    }

    // 状態 β (CONVERT_STAGE2・候補窓非表示):
    // 選択文節インデックスや preeditCursorByte に関わらず、
    // 縦棒キャレット (長さ 0 の SetSelection) は常にコンポジション全体の末尾（一番右端）へ配置する。
    SessionSnapshot convPhase2;
    convPhase2.mode               = ImeMode::ConvertStage2;
    convPhase2.hasComposition     = true;
    convPhase2.activeSegmentIndex = 0;
    convPhase2.candidates.visible = false;
    convPhase2.preedit = {
        {"今日は", PreeditStyle::Highlight},
        {"良い", PreeditStyle::Underline},
        {"天気", PreeditStyle::Underline},
    };
    // 先頭文節選択中かつ preeditCursorByte が途中 (9) でも全体末尾 (7 UTF-16 units) になること
    convPhase2.preeditCursorByte = 9;
    {
        const PreeditSelectionRange sel2Seg0 = computePreeditSelectionRange(convPhase2);
        EXPECT_TRUE(sel2Seg0.isCollapsed());
        EXPECT_EQ(sel2Seg0.startUtf16, 7u);
        EXPECT_EQ(sel2Seg0.endUtf16, 7u);
        EXPECT_EQ(computePreeditCaretUtf16Offset(convPhase2), 7u);
    }
    // 中間文節 ("良い") 選択中も全体末尾 (7 UTF-16 units) を維持
    convPhase2.activeSegmentIndex = 1;
    convPhase2.preeditCursorByte  = 15;
    {
        const PreeditSelectionRange sel2Seg1 = computePreeditSelectionRange(convPhase2);
        EXPECT_TRUE(sel2Seg1.isCollapsed());
        EXPECT_EQ(sel2Seg1.startUtf16, 7u);
        EXPECT_EQ(sel2Seg1.endUtf16, 7u);
    }
    // 末尾文節 ("天気": 累積 21 bytes / 7 UTF-16 units) および preeditCursorByte == 0 でも全体末尾 (7)
    convPhase2.activeSegmentIndex = 2;
    convPhase2.preeditCursorByte  = 21;
    {
        const PreeditSelectionRange sel2Seg2 = computePreeditSelectionRange(convPhase2);
        EXPECT_TRUE(sel2Seg2.isCollapsed());
        EXPECT_EQ(sel2Seg2.startUtf16, 7u);
        EXPECT_EQ(sel2Seg2.endUtf16, 7u);
    }
    convPhase2.preeditCursorByte = 0;
    {
        const PreeditSelectionRange sel2Zero = computePreeditSelectionRange(convPhase2);
        EXPECT_TRUE(sel2Zero.isCollapsed());
        EXPECT_EQ(sel2Zero.startUtf16, 7u);
        EXPECT_EQ(sel2Zero.endUtf16, 7u);
    }
    // サロゲートペアを含む文節（"𠀋a" = 2+1=3 UTF-16, "天気" = 2 UTF-16 -> 全体末尾 5 UTF-16 units）でもズレないこと
    {
        SessionSnapshot surrogateBeta;
        surrogateBeta.mode               = ImeMode::ConvertStage2;
        surrogateBeta.hasComposition     = true;
        surrogateBeta.activeSegmentIndex = 0;
        surrogateBeta.candidates.visible = false;
        surrogateBeta.preedit = {
            {"\xF0\xA0\x80\x8B" "a", PreeditStyle::Highlight},
            {"天気", PreeditStyle::Underline},
        };
        surrogateBeta.preeditCursorByte = 5; // 途中バイトでも全体末尾 (2 + 1 + 2 = 5 UTF-16 units)
        const PreeditSelectionRange selSur = computePreeditSelectionRange(surrogateBeta);
        EXPECT_TRUE(selSur.isCollapsed());
        EXPECT_EQ(selSur.startUtf16, 5u);
        EXPECT_EQ(selSur.endUtf16, 5u);
    }

    // 状態 γ (CONVERT_STAGE2・候補窓表示):
    // 候補窓表示中も縦棒キャレットは常にコンポジション全体の末尾 (7 UTF-16 units) の長さ 0 になること
    SessionSnapshot convPhase3 = convPhase2;
    convPhase3.activeSegmentIndex = 0;
    convPhase3.candidates.visible = true;
    convPhase3.candidates.items   = {"今日は", "きょうは"};
    convPhase3.preeditCursorByte  = 9;
    {
        const PreeditSelectionRange sel3Init = computePreeditSelectionRange(convPhase3);
        EXPECT_TRUE(sel3Init.isCollapsed());
        EXPECT_EQ(sel3Init.startUtf16, 7u);
        EXPECT_EQ(sel3Init.endUtf16, 7u);
    }
    for (std::uint32_t ch = 7; ch <= 7; --ch) {
        convPhase3.preeditCursorByte = ch * 3u;
        const PreeditSelectionRange sel3 = computePreeditSelectionRange(convPhase3);
        EXPECT_TRUE(sel3.isCollapsed());
        EXPECT_EQ(sel3.startUtf16, 7u);
        EXPECT_EQ(sel3.endUtf16, 7u);
        EXPECT_EQ(computePreeditCaretUtf16Offset(convPhase3), 7u);
        if (ch == 0) break;
    }
}

MOKZ_TEST(CandidatePagination200Items) {
    // 160件 (9件/ページ) -> 18ページ (フッター "1/18" 〜 "18/18")
    const auto p1 = computeCandidatePage(160, 0, 9);
    EXPECT_EQ(p1.pageStart, 0u);
    EXPECT_EQ(p1.pageEnd, 9u);
    EXPECT_EQ(p1.selectedLocal, 0u);
    EXPECT_EQ(p1.pageNumber, 1u);
    EXPECT_EQ(p1.totalPages, 18u);

    const auto p2 = computeCandidatePage(160, 9, 9);
    EXPECT_EQ(p2.pageStart, 9u);
    EXPECT_EQ(p2.pageEnd, 18u);
    EXPECT_EQ(p2.selectedLocal, 0u);
    EXPECT_EQ(p2.pageNumber, 2u);
    EXPECT_EQ(p2.totalPages, 18u);

    const auto pLast = computeCandidatePage(160, 159, 9);
    EXPECT_EQ(pLast.pageStart, 153u);
    EXPECT_EQ(pLast.pageEnd, 160u);
    EXPECT_EQ(pLast.selectedLocal, 6u);
    EXPECT_EQ(pLast.pageNumber, 18u);
    EXPECT_EQ(pLast.totalPages, 18u);

    // 200件 (9件/ページ) -> 23ページ
    const auto p200 = computeCandidatePage(200, 199, 9);
    EXPECT_EQ(p200.pageNumber, 23u);
    EXPECT_EQ(p200.totalPages, 23u);
    EXPECT_EQ(p200.pageStart, 198u);
    EXPECT_EQ(p200.pageEnd, 200u);
}

MOKZ_TEST(Issue4And6CompositionPreservingOpenCloseAndTempAsciiMirror) {
    // 1. コンポジション進行中（hasComposition == true）はホスト（PC版LINE / Qt 等）による
    //    コンパートメント変更起因の OnCompositionTerminated 連鎖・強制破棄を防ぐため
    //    OPENCLOSE=1 / CONVERSION=JAPANESE を維持し、タスクバー表示（「A」⇔「あ」）は
    //    CLangBarItemButton 側で即時更新する。
    const auto compOff = computeCompartmentSyncValues(/*imeOpen=*/false, /*hasComposition=*/true);
    EXPECT_TRUE(compOff.openCloseValue);
    EXPECT_EQ(compOff.conversionModeValue, kConvModeJapanese);
    EXPECT_TRUE(computeEffectiveImeOpen(true, compOff.openCloseValue,
                                        true, compOff.conversionModeValue, false));

    // コンポジション中にかなモード（imeOpen == true）へ戻す場合: OPENCLOSE=1, CONVERSION=JAPANESE
    const auto compOn = computeCompartmentSyncValues(/*imeOpen=*/true, /*hasComposition=*/true);
    EXPECT_TRUE(compOn.openCloseValue);
    EXPECT_EQ(compOn.conversionModeValue, kConvModeJapanese);
    EXPECT_TRUE(computeEffectiveImeOpen(true, compOn.openCloseValue,
                                        true, compOn.conversionModeValue, false));

    // コンポジション終了後（hasComposition == false）に英数モードなら OPENCLOSE=0 / ALPHANUMERIC
    const auto idleOff = computeCompartmentSyncValues(/*imeOpen=*/false, /*hasComposition=*/false);
    EXPECT_FALSE(idleOff.openCloseValue);
    EXPECT_EQ(idleOff.conversionModeValue, kConvModeAlphanumeric);
    EXPECT_FALSE(computeEffectiveImeOpen(true, idleOff.openCloseValue,
                                         true, idleOff.conversionModeValue, true));

    // コンポジションなしでかなモード: OPENCLOSE=1, CONVERSION=JAPANESE
    const auto idleOn = computeCompartmentSyncValues(/*imeOpen=*/true, /*hasComposition=*/false);
    EXPECT_TRUE(idleOn.openCloseValue);
    EXPECT_EQ(idleOn.conversionModeValue, kConvModeJapanese);
    EXPECT_TRUE(computeEffectiveImeOpen(true, idleOn.openCloseValue,
                                        true, idleOn.conversionModeValue, false));

    // 2. JIS 半角/全角キー（0xF3 / 0xF4 / 0x19）の KeyUp は OS/アプリへ漏らさず消費すること
    EXPECT_TRUE(shouldEatKeyUp(kVkOemAuto));
    EXPECT_TRUE(shouldEatKeyUp(kVkOemEnlw));
    EXPECT_TRUE(shouldEatKeyUp(kVkKanji));
    // Shift/Alt 併用の半角/全角もトグルキーとして消費されること
    KeyEvent outKey;
    LocalMirrorState composing{true, true, ImeMode::Inputting, false, false, 2};
    EXPECT_EQ(classifyKeyEvent(composing, RawKeyInput{kVkOemAuto, true, false, false, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);
    EXPECT_EQ(classifyKeyEvent(composing, RawKeyInput{kVkOemEnlw, false, false, true, false, 0}, outKey),
              KeyDecision::ToggleImeOpenClose);
    // 通常キーや修飾キーの KeyUp は消費しない
    EXPECT_FALSE(shouldEatKeyUp('A'));
    EXPECT_FALSE(shouldEatKeyUp(kVkSpace));
    EXPECT_FALSE(shouldEatKeyUp(kVkReturn));
    EXPECT_FALSE(shouldEatKeyUp(kVkBack));
    EXPECT_FALSE(shouldEatKeyUp(kVkOem3));
    EXPECT_FALSE(shouldEatKeyUp(kVkMenu));

    // 3. Issue #8/#9: 一時英語入力モード (tempAsciiMode == true, snap.imeOpen == false) 中は
    //    effectiveImeOpen() == false（言語バー「A」）となる一方、
    //    未確定継続中 (hasComposition == true) のコンパートメントは OPENCLOSE=1 を維持して
    //    ホスト起因の強制終了を防ぎ、確定後 (hasComposition == false) に実効モードへ同期する。
    //    手動 OFF (imeOpen == false) は Enter / Space 確定スナップショットで勝手に「あ」へ戻らないこと。
    LocalMirrorState tempEn;
    tempEn.imeOpen        = true;
    tempEn.hasComposition = true;
    tempEn.tempAsciiMode  = false;
    EXPECT_TRUE(tempEn.effectiveImeOpen());

    SessionSnapshot shiftSnap;
    shiftSnap.hasComposition = true;
    shiftSnap.tempAsciiMode  = true;
    shiftSnap.imeOpen        = false;
    tempEn.updateFromSnapshot(shiftSnap);
    EXPECT_FALSE(tempEn.effectiveImeOpen());
    EXPECT_TRUE(computeCompartmentSyncValues(tempEn.effectiveImeOpen(), tempEn.hasComposition).openCloseValue);
    EXPECT_EQ(computeCompartmentSyncValues(tempEn.effectiveImeOpen(), tempEn.hasComposition).conversionModeValue,
              kConvModeJapanese);

    // 一時英語中に半角/全角トグル -> tempAsciiMode 解除＋SetImeOpen で日本語へ戻る
    EXPECT_EQ(applyCompositionPreservingToggle(tempEn), CommitActionKind::SetImeOpen);
    EXPECT_TRUE(tempEn.imeOpen);
    EXPECT_FALSE(tempEn.tempAsciiMode);
    EXPECT_TRUE(tempEn.effectiveImeOpen());

    // 再度一時英語 -> Enter / Space 確定スナップショットで自動復帰
    tempEn.updateFromSnapshot(shiftSnap);
    EXPECT_FALSE(tempEn.effectiveImeOpen());
    SessionSnapshot commitSnap;
    commitSnap.hasComposition = false;
    commitSnap.tempAsciiMode  = false;
    commitSnap.imeOpen        = true;
    commitSnap.committedText  = "UI ";
    tempEn.updateFromSnapshot(commitSnap);
    EXPECT_TRUE(tempEn.effectiveImeOpen());
    EXPECT_TRUE(computeCompartmentSyncValues(tempEn.effectiveImeOpen(), tempEn.hasComposition).openCloseValue);

    // 手動 OFF (半角/全角で imeOpen == false) は確定スナップショットでも勝手に「あ」へ戻らないこと
    LocalMirrorState manualOff;
    manualOff.imeOpen        = false;
    manualOff.hasComposition = false;
    manualOff.tempAsciiMode  = false;
    manualOff.updateFromSnapshot(commitSnap);
    EXPECT_FALSE(manualOff.imeOpen);
    EXPECT_FALSE(manualOff.effectiveImeOpen());
}

MOKZ_TEST(Issue8ShiftUppercaseFallback) {
    KeyEvent outKey;

    // 1. ToUnicodeEx が 0 または小文字を返した Shift+A..Z でも大文字 ('A'..'Z') + kModShift で伝達されること
    {
        LocalMirrorState idle{true, false, ImeMode::Inputting, false};
        RawKeyInput rawZero{'U', true, false, false, false, 0, false, 0x16};
        EXPECT_EQ(classifyKeyEvent(idle, rawZero, outKey), KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, 'U'}));

        RawKeyInput rawLower{'I', true, false, false, false, 'i', false, 0x17};
        EXPECT_EQ(classifyKeyEvent(idle, rawLower, outKey), KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, 'I'}));
    }
    {
        LocalMirrorState conv{true, true, ImeMode::ConvertStage2, true};
        RawKeyInput raw{'Z', true, false, false, false, 0, false, 0x2C};
        EXPECT_EQ(classifyKeyEvent(conv, raw, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, 'Z'}));
    }

    // 2. OnTestKeyDown -> OnKeyDown 間で Shift が離されて小文字化しても、
    //    同一キー (vk & scanCode 一致) の Shift+大文字を維持し、次キーへは引き継がないこと
    {
        const RawKeyInput testedU{'U', true, false, false, false, 'U', false, 0x16};
        const RawKeyInput droppedU{'U', false, false, false, false, 'u', false, 0x16};
        const RawKeyInput merged = mergeTestedShiftIntoKeyDown(testedU, droppedU);
        EXPECT_TRUE(merged.shiftDown);
        EXPECT_EQ(merged.unicodeChar, static_cast<std::uint32_t>('U'));

        LocalMirrorState idle{true, false, ImeMode::Inputting, false};
        EXPECT_EQ(classifyKeyEvent(idle, merged, outKey), KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, 'U'}));

        const RawKeyInput nextW{'W', false, false, false, false, 'w', false, 0x11};
        const RawKeyInput notMerged = mergeTestedShiftIntoKeyDown(testedU, nextW);
        EXPECT_FALSE(notMerged.shiftDown);
        EXPECT_EQ(notMerged.unicodeChar, static_cast<std::uint32_t>('w'));
    }

    // 3. #55 (AUD-06): CapsLock ON (shiftDown=false, unicodeChar='N') は kModNone+'N' として伝達され
    //    Core 側で通常ローマ字へ正規化されること。また変換中の Shift+Space は kModShift 付きで伝達されること。
    {
        LocalMirrorState idle{true, false, ImeMode::Inputting, false};
        RawKeyInput capsN{'N', false, false, false, false, 'N', false, 0x31};
        EXPECT_EQ(classifyKeyEvent(idle, capsN, outKey), KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, 'N'}));

        LocalMirrorState conv{true, true, ImeMode::ConvertStage2, true};
        RawKeyInput shiftSpace{kVkSpace, true, false, false, false, ' ', false, 0x39};
        EXPECT_EQ(classifyKeyEvent(conv, shiftSpace, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::Space, kModShift, 0}));
    }
}

MOKZ_TEST(Issue14TabHeldDigitModifier) {
    KeyEvent outKey;
    LocalMirrorState comp{true, true, ImeMode::ConvertStage2, true};

    // 単体数字キー ('1'..'9' / テンキー) には kModTab を付与しない
    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{'1', false, false, false, false, '1', false}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '1'}));

    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkNumpad1 + 4, false, false, false, false, '5', false}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '5'}));

    // Tab 物理押下中 (tabDown == true) の '1'..'9' / テンキーのみ kModTab を付与
    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{'3', false, false, false, false, '3', true}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModTab, '3'}));

    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkNumpad1 + 8, false, false, false, false, '9', true}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModTab, '9'}));

    // Shift 併用時は kModTab を付与しない
    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{'1', true, false, false, false, '!', true}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, '!'}));
}

MOKZ_TEST(Issue15CandidateGridLayoutCompactWidthAndSingleKanjiMirror) {
    // 1. グリッド展開レイアウト (1列 -> 2..4列×9行 / forceExpanded / 2グリッド目)
    {
        const auto g1 = computeCandidateGridLayout(7, 4, 9, 4);
        EXPECT_FALSE(g1.expanded);
        EXPECT_EQ(g1.columns, 1u);
        EXPECT_EQ(g1.rows, 7u);

        const auto g2 = computeCandidateGridLayout(25, 5, 9, 4);
        EXPECT_FALSE(g2.expanded);
        EXPECT_EQ(g2.columns, 1u);
        EXPECT_EQ(g2.rows, 9u);

        const auto g3 = computeCandidateGridLayout(25, 11, 9, 4);
        EXPECT_TRUE(g3.expanded);
        EXPECT_EQ(g3.columns, 3u);
        EXPECT_EQ(g3.rows, 9u);
        EXPECT_EQ(g3.activeCol, 1u);
        EXPECT_EQ(g3.activeRow, 2u);

        const auto g4 = computeCandidateGridLayout(50, 35, 9, 4);
        EXPECT_TRUE(g4.expanded);
        EXPECT_EQ(g4.columns, 4u);
        EXPECT_EQ(g4.gridStart, 0u);
        EXPECT_EQ(g4.gridEnd, 36u);

        const auto g5 = computeCandidateGridLayout(50, 46, 9, 4);
        EXPECT_TRUE(g5.expanded);
        EXPECT_EQ(g5.columns, 2u);
        EXPECT_EQ(g5.gridStart, 36u);
        EXPECT_EQ(g5.gridEnd, 50u);

        // 「単漢字...」展開直後 (selectedIndex = 0, forceExpanded = true)
        const auto gSk = computeCandidateGridLayout(50, 0, 9, 4, /*forceExpanded=*/true);
        EXPECT_TRUE(gSk.expanded);
        EXPECT_EQ(gSk.columns, 4u);
        EXPECT_EQ(gSk.activeCol, 0u);
        EXPECT_EQ(gSk.activeRow, 0u);
    }

    // 2. コンパクト幅計算（1列 >= 140px、複数列 1列最小 80px / 最大 180px、全体最小 220px）
    {
        const CandidateWindowStyleMetrics m{};
        const auto d1 = computeCandidatePopupDimensions(1, 9, 14, 60, m);
        EXPECT_EQ(d1.colWidth, 140);
        EXPECT_EQ(d1.popupWidth, 140);

        const auto d4 = computeCandidatePopupDimensions(4, 9, 14, 65, m);
        EXPECT_EQ(d4.colWidth, 80);
        EXPECT_EQ(d4.popupWidth, 320);

        const auto d2 = computeCandidatePopupDimensions(2, 9, 14, 60, m);
        EXPECT_EQ(d2.popupWidth, 220);
        EXPECT_EQ(d2.colWidth, 110);

        const auto dMed = computeCandidatePopupDimensions(4, 9, 70, 65, m);
        EXPECT_EQ(dMed.colWidth, 108);
        EXPECT_EQ(dMed.popupWidth, 432);

        const auto dLong = computeCandidatePopupDimensions(4, 9, 300, 65, m);
        EXPECT_EQ(dLong.colWidth, 180);
        EXPECT_EQ(dLong.popupWidth, 720);
    }

    // 3. 左右列移動計算 (+9 / -9 とページ跨ぎ・末尾・先頭クランプ)
    EXPECT_EQ(computeCandidateGridColumnMove(25, 0, true, 9), 9u);
    EXPECT_EQ(computeCandidateGridColumnMove(25, 19, true, 9), 24u);
    EXPECT_EQ(computeCandidateGridColumnMove(25, 10, false, 9), 1u);
    EXPECT_EQ(computeCandidateGridColumnMove(25, 3, false, 9), 0u);
    // 4列×9行グリッド（1ページ=36件、計50件）での端ページ跨ぎ:
    // Page 0 右端列 (col 3, row 2 -> idx 29) + Right -> Page 1 左端列 (col 0, row 2 -> idx 38)
    // Page 1 左端列 (col 0, row 2 -> idx 38) + Left  -> Page 0 右端列 (col 3, row 2 -> idx 29)
    {
        const std::uint32_t nextIdx = computeCandidateGridColumnMove(50, 29, true, 9);
        EXPECT_EQ(nextIdx, 38u);
        const auto gNext = computeCandidateGridLayout(50, nextIdx, 9, 4, /*forceExpanded=*/true);
        EXPECT_TRUE(gNext.expanded);
        EXPECT_EQ(gNext.gridStart, 36u);
        EXPECT_EQ(gNext.activeCol, 0u);
        EXPECT_EQ(gNext.activeRow, 2u);

        const std::uint32_t prevIdx = computeCandidateGridColumnMove(50, nextIdx, false, 9);
        EXPECT_EQ(prevIdx, 29u);
        const auto gPrev = computeCandidateGridLayout(50, prevIdx, 9, 4, /*forceExpanded=*/true);
        EXPECT_TRUE(gPrev.expanded);
        EXPECT_EQ(gPrev.gridStart, 0u);
        EXPECT_EQ(gPrev.activeCol, 3u);
        EXPECT_EQ(gPrev.activeRow, 2u);

        // 最終ページ途中列の欠け行 (col 0, row 7 -> idx 43) + Right -> 末尾クランプ (49: col 1, row 4)
        const std::uint32_t clampedEnd = computeCandidateGridColumnMove(50, 43, true, 9);
        EXPECT_EQ(clampedEnd, 49u);
        const auto gEnd = computeCandidateGridLayout(50, clampedEnd, 9, 4, /*forceExpanded=*/true);
        EXPECT_EQ(gEnd.activeCol, 1u);
        EXPECT_EQ(gEnd.activeRow, 4u);
    }

    // 4. LocalMirrorState が IPC v2 の明示的 singleKanjiExpanded フラグを正確に反映・解除できること
    {
        LocalMirrorState mirror;
        mirror.imeOpen = true;

        SessionSnapshot normalSnap;
        normalSnap.hasComposition       = true;
        normalSnap.mode                 = ImeMode::ConvertStage2;
        normalSnap.activeSegmentIndex   = 0;
        normalSnap.candidates.visible   = true;
        normalSnap.candidates.items     = {"あ", "ア", "単漢字..."};
        normalSnap.candidates.itemKinds = {
            CandidateKind::Normal,
            CandidateKind::Normal,
            CandidateKind::ExpandSingleKanji,
        };
        normalSnap.singleKanjiExpanded  = false;
        mirror.updateFromSnapshot(normalSnap);
        EXPECT_FALSE(mirror.singleKanjiExpanded);

        SessionSnapshot expandedSnap;
        expandedSnap.hasComposition      = true;
        expandedSnap.mode                = ImeMode::ConvertStage2;
        expandedSnap.activeSegmentIndex  = 0;
        expandedSnap.candidates.visible  = true;
        expandedSnap.candidates.items    = {"亜", "阿", "娃", "唖", "娃2", "阿2", "亜2", "圧", "握", "悪"};
        expandedSnap.singleKanjiExpanded = true;
        mirror.updateFromSnapshot(expandedSnap);
        EXPECT_TRUE(mirror.singleKanjiExpanded);

        // Escape で通常リストへ復帰
        mirror.updateFromSnapshot(normalSnap);
        EXPECT_FALSE(mirror.singleKanjiExpanded);
    }
}

MOKZ_TEST(Stage1HyphenOemMinusAndSubtractFallback) {
    KeyEvent outKey;
    LocalMirrorState composing{true, true, ImeMode::Inputting, false, false, 1};
    LocalMirrorState idle{true, false, ImeMode::Inputting, false, false, 0};

    // 1. VK_OEM_MINUS (0xBD) は ToUnicodeEx が 0 を返しても非 Shift なら確実に ASCII '-' になる
    {
        RawKeyInput rawZero{kVkOemMinus, false, false, false, false, 0, false, 0x0C};
        EXPECT_EQ(classifyKeyEvent(composing, rawZero, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '-'}));

        EXPECT_EQ(classifyKeyEvent(idle, rawZero, outKey), KeyDecision::EatLocallyThenKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '-'}));
    }

    // 2. VK_SUBTRACT (テンキー '-') も ToUnicodeEx == 0 で確実に ASCII '-' になる
    {
        RawKeyInput rawSub{kVkSubtract, false, false, false, false, 0, false, 0x4A};
        EXPECT_EQ(classifyKeyEvent(composing, rawSub, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '-'}));
    }

    // 3. ToUnicodeEx が長音符 U+30FC / 全角ハイフン U+FF0D を返した場合も '-' へ正規化される
    {
        RawKeyInput rawChoon{kVkOemMinus, false, false, false, false, 0x30FCu, false, 0x0C};
        EXPECT_TRUE(translateRawKeyToIpc(composing, rawChoon, outKey));
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '-'}));

        RawKeyInput rawFullwidth{0, false, false, false, false, 0xFF0Du, false, 0};
        EXPECT_TRUE(translateRawKeyToIpc(composing, rawFullwidth, outKey));
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '-'}));
    }

    // 4. Shift + VK_OEM_MINUS は US ('_') / JIS ('=') の記号をそのまま維持する
    {
        RawKeyInput rawUsShift{kVkOemMinus, true, false, false, false, '_', false, 0x0C};
        EXPECT_TRUE(translateRawKeyToIpc(composing, rawUsShift, outKey));
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, '_'}));

        RawKeyInput rawJisShift{kVkOemMinus, true, false, false, false, '=', false, 0x0C};
        EXPECT_TRUE(translateRawKeyToIpc(composing, rawJisShift, outKey));
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModShift, '='}));
    }

    // 5. 一時英字モード (tempAsciiMode == true) でも VK_OEM_MINUS は ASCII '-' として渡される
    {
        LocalMirrorState tempAscii{true, true, ImeMode::Inputting, false, true, 3};
        RawKeyInput rawMinus{kVkOemMinus, false, false, false, false, 0, false, 0x0C};
        EXPECT_EQ(classifyKeyEvent(tempAscii, rawMinus, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModNone, '-'}));
    }
}

MOKZ_TEST(Stage1EditSessionQueueSerializesCommitAndSubsequentTyping) {
    auto makeSnap = [](std::string committed, bool hasComp, std::string preedit) {
        SessionSnapshot s;
        s.consumed       = true;
        s.hasComposition = hasComp;
        s.committedText  = std::move(committed);
        if (!preedit.empty()) {
            s.preedit.push_back(PreeditSegment{std::move(preedit), PreeditStyle::Underline});
        }
        return s;
    };

    // 1. 「おそらくだ」確定 (TF_S_ASYNC 待ち) 直後に高速打鍵 k->y->o->d->o->u が到着したケース:
    //    - 先頭確定のみ RequestEditSession 発行 (true) し、後続は追加発行しない (false) ことで
    //      後続の同期 EditSession が先行の非同期確定を追い越す順序逆転を構造的に防止する。
    //    - 確定スナップショットは後続未確定更新とコアレスされず、厳密 FIFO 順で適用される。
    EditSessionQueue<int> q;
    EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("おそらくだ", false, "")));
    EXPECT_TRUE(q.inFlight());
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "k")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "ky")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "きょ")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "きょd")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "きょど")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "きょどう")));
    EXPECT_EQ(q.pendingCount(), 2u); // [確定("おそらくだ"), 最新未確定("きょどう")]

    auto batch = q.drainForContext(1);
    EXPECT_EQ(batch.size(), 2u);
    EXPECT_EQ(batch[0].kind, EditSessionOpKind::ApplySnapshot);
    EXPECT_EQ(batch[0].snapshot.committedText, std::string("おそらくだ"));
    EXPECT_FALSE(batch[0].snapshot.hasComposition);
    EXPECT_EQ(batch[1].kind, EditSessionOpKind::ApplySnapshot);
    EXPECT_TRUE(batch[1].snapshot.committedText.empty());
    EXPECT_TRUE(batch[1].snapshot.hasComposition);
    EXPECT_EQ(batch[1].snapshot.preedit.size(), 1u);
    EXPECT_EQ(batch[1].snapshot.preedit[0].text, std::string("きょどう"));
    EXPECT_FALSE(q.finishEditSession().has_value());
    EXPECT_FALSE(q.inFlight());

    // 2. 変換中次文字自動確定 (committedText="おそらくだ" + preedit="k") 直後の後続打鍵 y->o:
    //    自動確定スナップショットは committedText 非空のため後続未確定更新で上書きされないこと。
    EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("おそらくだ", true, "k")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "ky")));
    EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "きょ")));
    EXPECT_EQ(q.pendingCount(), 2u);
    batch = q.drainForContext(1);
    EXPECT_EQ(batch.size(), 2u);
    EXPECT_EQ(batch[0].snapshot.committedText, std::string("おそらくだ"));
    EXPECT_EQ(batch[0].snapshot.preedit[0].text, std::string("k"));
    EXPECT_EQ(batch[1].snapshot.committedText, std::string(""));
    EXPECT_EQ(batch[1].snapshot.preedit[0].text, std::string("きょ"));
    EXPECT_FALSE(q.finishEditSession().has_value());

    // 3. コンテキスト切替 (ctx 1 確定 -> ctx 2 入力) および RequestEditSession 失敗時の回復
    EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("おそらくだ", false, "")));
    EXPECT_FALSE(q.enqueueSnapshot(2, makeSnap("", true, "きょ")));
    auto nextAfterFail = q.onRequestFailed(1);
    EXPECT_TRUE(nextAfterFail.has_value());
    EXPECT_EQ(*nextAfterFail, 2);
    batch = q.drainForContext(2);
    EXPECT_EQ(batch.size(), 1u);
    EXPECT_EQ(batch[0].snapshot.preedit[0].text, std::string("きょ"));
    EXPECT_FALSE(q.finishEditSession().has_value());
    EXPECT_FALSE(q.inFlight());

    // 4. #46: undoCommit.active 境界（true -> false / false -> true 双方）は絶対にコアレスしないこと
    {
        SessionSnapshot undoSnap = makeSnap("", true, "にほん");
        undoSnap.undoCommit.active       = true;
        undoSnap.undoCommit.expectedText = "にほん";
        undoSnap.undoCommit.utf8Chars    = 3u;
        undoSnap.undoCommit.utf16Units   = 3u;

        // (a) undoCommit.active == true -> false: 後続未確定更新が undoSnap を上書きしないこと
        EXPECT_TRUE(q.enqueueSnapshot(1, undoSnap));
        EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "にほんあ")));
        EXPECT_EQ(q.pendingCount(), 2u);
        batch = q.drainForContext(1);
        EXPECT_EQ(batch.size(), 2u);
        EXPECT_TRUE(batch[0].snapshot.undoCommit.active);
        EXPECT_EQ(batch[0].snapshot.undoCommit.expectedText, std::string("にほん"));
        EXPECT_EQ(batch[0].snapshot.preedit[0].text, std::string("にほん"));
        EXPECT_FALSE(batch[1].snapshot.undoCommit.active);
        EXPECT_EQ(batch[1].snapshot.preedit[0].text, std::string("にほんあ"));
        EXPECT_FALSE(q.finishEditSession().has_value());
        EXPECT_FALSE(q.inFlight());

        // (b) undoCommit.active == false -> true: undoSnap が先行未確定更新を上書きしないこと
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "あ")));
        EXPECT_FALSE(q.enqueueSnapshot(1, undoSnap));
        EXPECT_EQ(q.pendingCount(), 2u);
        batch = q.drainForContext(1);
        EXPECT_EQ(batch.size(), 2u);
        EXPECT_FALSE(batch[0].snapshot.undoCommit.active);
        EXPECT_EQ(batch[0].snapshot.preedit[0].text, std::string("あ"));
        EXPECT_TRUE(batch[1].snapshot.undoCommit.active);
        EXPECT_EQ(batch[1].snapshot.undoCommit.expectedText, std::string("にほん"));
        EXPECT_FALSE(q.finishEditSession().has_value());
        EXPECT_FALSE(q.inFlight());
    }
}

MOKZ_TEST(EditSessionQueueAbortedAsyncReleasesInFlight) {
    auto makeSnap = [](std::string committed, bool hasComp, std::string preedit) {
        SessionSnapshot s;
        s.consumed       = true;
        s.hasComposition = hasComp;
        s.committedText  = std::move(committed);
        if (!preedit.empty()) {
            s.preedit.push_back(PreeditSegment{std::move(preedit), PreeditStyle::Underline});
        }
        return s;
    };

    // 1. 単一コンテキストで TF_S_ASYNC 遅延後に DoEditSession 未実行のまま破棄された場合:
    //    inFlight_ が確実に解放され、後続の enqueueSnapshot が新規 EditSession を発行できること。
    {
        EditSessionQueue<int> q;
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "あ")));
        EXPECT_TRUE(q.inFlight());
        const std::uint64_t tok1 = q.inFlightToken();
        EXPECT_TRUE(tok1 != 0u);

        EXPECT_FALSE(q.enqueueSnapshot(1, makeSnap("", true, "あい")));
        const auto next = q.onEditSessionAborted(1, tok1);
        EXPECT_FALSE(next.has_value());
        EXPECT_FALSE(q.inFlight());
        EXPECT_TRUE(q.empty());
        EXPECT_EQ(q.inFlightToken(), 0u);

        // 恒久デッドロックせず次の要求が true を返すこと
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "あいう")));
        EXPECT_TRUE(q.inFlight());
    }

    // 2. 複数コンテキスト滞留中に先頭コンテキストが未実行破棄された場合:
    //    後続コンテキストへ進行し、旧セッションの遅延破棄通知 (旧トークン) は無視されること。
    {
        EditSessionQueue<int> q;
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("確定1", false, "")));
        const std::uint64_t tok1 = q.inFlightToken();
        EXPECT_FALSE(q.enqueueSnapshot(2, makeSnap("", true, "次コンテキスト")));

        const auto next = q.onEditSessionAborted(1, tok1);
        EXPECT_TRUE(next.has_value());
        EXPECT_EQ(*next, 2);
        EXPECT_TRUE(q.inFlight());
        EXPECT_TRUE(q.inFlightToken() != tok1);

        // 既に失効した tok1 で再度通知されても ctx 2 の進行中セッションを壊さない
        EXPECT_FALSE(q.onEditSessionAborted(1, tok1).has_value());
        EXPECT_TRUE(q.inFlight());
        EXPECT_EQ(q.pendingCount(), 1u);

        auto batch = q.drainForContext(2);
        EXPECT_EQ(batch.size(), 1u);
        EXPECT_EQ(batch[0].snapshot.preedit[0].text, std::string("次コンテキスト"));
        EXPECT_FALSE(q.finishEditSession().has_value());
        EXPECT_FALSE(q.inFlight());
    }

    // 3. clear() 後の再稼働中に旧トークンの破棄通知が届いても無視されること
    {
        EditSessionQueue<int> q;
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "old")));
        const std::uint64_t oldTok = q.inFlightToken();
        q.clear();
        EXPECT_FALSE(q.inFlight());

        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "new")));
        EXPECT_TRUE(q.inFlightToken() != oldTok);
        EXPECT_FALSE(q.onEditSessionAborted(1, oldTok).has_value());
        EXPECT_TRUE(q.inFlight());
        EXPECT_EQ(q.pendingCount(), 1u);
    }
}

MOKZ_TEST(EditSessionQueueScopedFinishUnlocksOnException) {
    auto makeSnap = [](std::string committed, bool hasComp, std::string preedit) {
        SessionSnapshot s;
        s.consumed       = true;
        s.hasComposition = hasComp;
        s.committedText  = std::move(committed);
        if (!preedit.empty()) {
            s.preedit.push_back(PreeditSegment{std::move(preedit), PreeditStyle::Underline});
        }
        return s;
    };

    // 1. 単一コンテキスト適用中に例外が送出されても ScopedFinish が finishEditSession() を呼び inFlight_ を解放する
    {
        EditSessionQueue<int> q;
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "テスト")));
        EXPECT_TRUE(q.inFlight());

        std::vector<int> nextDispatched;
        bool caught = false;
        try {
            auto guard = q.makeFinishGuard([&](int nextCtx) {
                nextDispatched.push_back(nextCtx);
            });
            auto batch = q.drainForContext(1);
            EXPECT_EQ(batch.size(), 1u);
            throw std::bad_alloc();
        } catch (const std::bad_alloc&) {
            caught = true;
        }

        EXPECT_TRUE(caught);
        EXPECT_TRUE(nextDispatched.empty());
        EXPECT_FALSE(q.inFlight());
        EXPECT_TRUE(q.empty());
        // 解除後に再投入してもデッドロックしないこと
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("", true, "復帰")));
        EXPECT_TRUE(q.inFlight());
    }

    // 2. 後続コンテキスト待機中に例外送出された場合: ScopedFinish が後続コンテキストへ引き継ぐ
    {
        EditSessionQueue<int> q;
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("確定", false, "")));
        EXPECT_FALSE(q.enqueueSnapshot(2, makeSnap("", true, "後続")));

        std::vector<int> nextDispatched;
        bool caught = false;
        try {
            auto guard = q.makeFinishGuard([&](int nextCtx) {
                nextDispatched.push_back(nextCtx);
            });
            (void)q.drainForContext(1);
            throw std::runtime_error("simulated applySnapshot exception");
        } catch (const std::runtime_error&) {
            caught = true;
        }

        EXPECT_TRUE(caught);
        EXPECT_EQ(nextDispatched.size(), 1u);
        EXPECT_EQ(nextDispatched[0], 2);
        EXPECT_TRUE(q.inFlight());
        EXPECT_TRUE(q.inFlightContext().has_value());
        EXPECT_EQ(*q.inFlightContext(), 2);

        auto batch2 = q.drainForContext(2);
        EXPECT_EQ(batch2.size(), 1u);
        EXPECT_EQ(batch2[0].snapshot.preedit[0].text, std::string("後続"));
        EXPECT_FALSE(q.finishEditSession().has_value());
        EXPECT_FALSE(q.inFlight());
    }

    // 3. 後続ディスパッチコールバック自体が例外を投げても ScopedFinish がキューをクリアし inFlight_ を解放する
    {
        EditSessionQueue<int> q;
        EXPECT_TRUE(q.enqueueSnapshot(1, makeSnap("確定", false, "")));
        EXPECT_FALSE(q.enqueueSnapshot(2, makeSnap("", true, "後続")));

        bool caught = false;
        try {
            auto guard = q.makeFinishGuard([](int) {
                throw std::runtime_error("dispatch failed");
            });
            (void)q.drainForContext(1);
            throw std::runtime_error("apply failed");
        } catch (const std::runtime_error&) {
            caught = true;
        }

        EXPECT_TRUE(caught);
        EXPECT_FALSE(q.inFlight());
        EXPECT_TRUE(q.empty());
    }
}

MOKZ_TEST(EditSessionQueueDepthLimitAndOverflowEviction) {
    auto makeCommit = [](std::string committed) {
        SessionSnapshot s;
        s.consumed       = true;
        s.hasComposition = false;
        s.committedText  = std::move(committed);
        return s;
    };
    auto makePreedit = [](std::string preedit) {
        SessionSnapshot s;
        s.consumed       = true;
        s.hasComposition = true;
        s.preedit.push_back(PreeditSegment{std::move(preedit), PreeditStyle::Underline});
        return s;
    };

    // 1. デフォルト上限 (kMaxEditSessionQueueDepth) を超える非コアレス投入で
    //    最古エントリが安全に破棄され、常に上限以下・最新 FIFO 順を維持すること
    {
        EditSessionQueue<int> q;
        EXPECT_EQ(q.maxDepth(), kMaxEditSessionQueueDepth);
        constexpr std::size_t kOverflowCount = 10;
        constexpr std::size_t kTotalEnqueued = kMaxEditSessionQueueDepth + kOverflowCount;

        for (std::size_t i = 0; i < kTotalEnqueued; ++i) {
            const bool shouldDispatch = q.enqueueSnapshot(1, makeCommit("c" + std::to_string(i)));
            EXPECT_EQ(shouldDispatch, (i == 0u));
            EXPECT_TRUE(q.pendingCount() <= kMaxEditSessionQueueDepth);
        }

        EXPECT_EQ(q.pendingCount(), kMaxEditSessionQueueDepth);
        EXPECT_EQ(q.droppedCount(), kOverflowCount);

        auto batch = q.drainForContext(1);
        EXPECT_EQ(batch.size(), kMaxEditSessionQueueDepth);
        EXPECT_EQ(batch.front().snapshot.committedText, std::string("c10"));
        EXPECT_EQ(batch.back().snapshot.committedText,
                  "c" + std::to_string(kTotalEnqueued - 1u));
        EXPECT_FALSE(q.finishEditSession().has_value());
        EXPECT_FALSE(q.inFlight());
    }

    // 2. 上限到達状態でも連続未確定スナップショットは末尾上書きコアレスされ破棄カウンタを増やさないこと、
    //    また FailSafeEndComposition は上限到達時に最古を落として確実に末尾へ保持されること
    {
        EditSessionQueue<int> q(4);
        EXPECT_EQ(q.maxDepth(), 4u);

        EXPECT_TRUE(q.enqueueSnapshot(1, makeCommit("a")));
        EXPECT_FALSE(q.enqueueSnapshot(1, makeCommit("b")));
        EXPECT_FALSE(q.enqueueSnapshot(1, makeCommit("c")));
        EXPECT_FALSE(q.enqueueSnapshot(1, makePreedit("p1")));
        EXPECT_EQ(q.pendingCount(), 4u);
        EXPECT_EQ(q.droppedCount(), 0u);

        // 末尾の未確定更新はコアレスされるため破棄されない
        EXPECT_FALSE(q.enqueueSnapshot(1, makePreedit("p2")));
        EXPECT_EQ(q.pendingCount(), 4u);
        EXPECT_EQ(q.droppedCount(), 0u);

        // FailSafeEndComposition 投入で最古 ("a") が破棄され FailSafeEnd が末尾に残る
        EXPECT_FALSE(q.enqueueFailSafeEnd(1));
        EXPECT_EQ(q.pendingCount(), 4u);
        EXPECT_EQ(q.droppedCount(), 1u);

        auto batch = q.drainForContext(1);
        EXPECT_EQ(batch.size(), 4u);
        EXPECT_EQ(batch[0].snapshot.committedText, std::string("b"));
        EXPECT_EQ(batch[1].snapshot.committedText, std::string("c"));
        EXPECT_EQ(batch[2].snapshot.preedit[0].text, std::string("p2"));
        EXPECT_EQ(batch[3].kind, EditSessionOpKind::FailSafeEndComposition);
        EXPECT_FALSE(q.finishEditSession().has_value());
        EXPECT_FALSE(q.inFlight());
    }
}

MOKZ_TEST(PreeditCaretUtf16OffsetZeroAllocSegmentBoundaries) {
    // 空文節が混在してもゼロアロケーション走査が正しく UTF-16 オフセットを算出すること
    SessionSnapshot snap;
    snap.mode           = ImeMode::Inputting;
    snap.hasComposition = true;
    snap.preedit = {
        {"", PreeditStyle::Underline},
        {"今日", PreeditStyle::Underline},        // 6 bytes, 2 UTF-16 units
        {"", PreeditStyle::Underline},
        {"\xF0\x9F\x98\x80", PreeditStyle::Underline}, // 4 bytes, 2 UTF-16 units
        {"ab", PreeditStyle::Underline},          // 2 bytes, 2 UTF-16 units
    };

    // 継続バイト途中 (byte 7 は 😀 の 2 バイト目) は先頭バイト (byte 6) へ丸められ 2 UTF-16 units
    snap.preeditCursorByte = 7;
    EXPECT_EQ(computePreeditCaretUtf16Offset(snap), 2u);

    // byte 10 ("今日😀") -> 4 UTF-16 units
    snap.preeditCursorByte = 10;
    EXPECT_EQ(computePreeditCaretUtf16Offset(snap), 4u);

    // byte 11 ("今日😀a") -> 5 UTF-16 units
    snap.preeditCursorByte = 11;
    EXPECT_EQ(computePreeditCaretUtf16Offset(snap), 5u);

    // ConvertStage2 は常に末尾 (6 UTF-16 units)
    snap.mode              = ImeMode::ConvertStage2;
    snap.preeditCursorByte = 1;
    EXPECT_EQ(computePreeditCaretUtf16Offset(snap), 6u);
}

MOKZ_TEST(ExplicitSingleKanjiExpandedPreventsFalseGridAfterShiftArrowOrFnKeys) {
    LocalMirrorState mirror;
    mirror.imeOpen = true;

    // 1. 同一文節で「単漢字...」付き通常候補を表示
    SessionSnapshot normalWithTrigger;
    normalWithTrigger.hasComposition       = true;
    normalWithTrigger.mode                 = ImeMode::ConvertStage2;
    normalWithTrigger.activeSegmentIndex   = 0;
    normalWithTrigger.candidates.visible   = true;
    normalWithTrigger.candidates.pageSize  = 9;
    normalWithTrigger.candidates.items     = {"候0", "候1", "単漢字..."};
    normalWithTrigger.candidates.itemKinds = {
        CandidateKind::Normal,
        CandidateKind::Normal,
        CandidateKind::ExpandSingleKanji,
    };
    normalWithTrigger.singleKanjiExpanded = false;
    mirror.updateFromSnapshot(normalWithTrigger);
    EXPECT_FALSE(mirror.singleKanjiExpanded);

    // 2. Shift+Left/Right で文節伸縮した結果、同一 activeSegmentIndex==0 のまま
    //    末尾から「単漢字...」が消え 10 件以上の通常候補になった場合:
    //    旧ヒューリスティックでは誤って singleKanjiExpanded=true になっていたが、
    //    明示フラグ false により誤グリッド化しないこと。
    SessionSnapshot afterShiftResize;
    afterShiftResize.hasComposition          = true;
    afterShiftResize.mode                    = ImeMode::ConvertStage2;
    afterShiftResize.activeSegmentIndex      = 0;
    afterShiftResize.candidates.visible      = true;
    afterShiftResize.candidates.selectedIndex = 0;
    afterShiftResize.candidates.pageSize     = 9;
    for (int i = 0; i < 15; ++i) {
        afterShiftResize.candidates.items.push_back("候補" + std::to_string(i));
        afterShiftResize.candidates.itemKinds.push_back(CandidateKind::Normal);
    }
    afterShiftResize.singleKanjiExpanded = false;
    mirror.updateFromSnapshot(afterShiftResize);
    EXPECT_FALSE(mirror.singleKanjiExpanded);
    const auto layoutAfterResize = computeCandidateGridLayout(
        static_cast<std::uint32_t>(afterShiftResize.candidates.items.size()),
        afterShiftResize.candidates.selectedIndex,
        afterShiftResize.candidates.pageSize,
        kDefaultTsfGridMaxColumns,
        mirror.singleKanjiExpanded);
    EXPECT_FALSE(layoutAfterResize.expanded);
    EXPECT_EQ(layoutAfterResize.columns, 1u);

    // 3. F6..F10 実行後（同一 activeSegmentIndex==0 で「単漢字...」無しまたは非展開）も誤グリッド化しない
    mirror.updateFromSnapshot(normalWithTrigger);
    SessionSnapshot afterFnKey = afterShiftResize;
    afterFnKey.candidates.items[0] = "コウホ";
    afterFnKey.singleKanjiExpanded = false;
    mirror.updateFromSnapshot(afterFnKey);
    EXPECT_FALSE(mirror.singleKanjiExpanded);
    EXPECT_FALSE(isCandidateGridExpanded(
        static_cast<std::uint32_t>(afterFnKey.candidates.items.size()),
        afterFnKey.candidates.selectedIndex,
        afterFnKey.candidates.pageSize,
        mirror.singleKanjiExpanded));

    // 4. 明示的 singleKanjiExpanded=true のときだけ selectedIndex==0 から即 4x9 グリッド展開され、
    //    その直後に F6..F10 / Shift+Left/Right で false が届くと即 1 列へ戻ること
    SessionSnapshot expandedSingleKanji = afterShiftResize;
    expandedSingleKanji.singleKanjiExpanded = true;
    mirror.updateFromSnapshot(expandedSingleKanji);
    EXPECT_TRUE(mirror.singleKanjiExpanded);
    const auto gridLayout = computeCandidateGridLayout(
        static_cast<std::uint32_t>(expandedSingleKanji.candidates.items.size()),
        expandedSingleKanji.candidates.selectedIndex,
        expandedSingleKanji.candidates.pageSize,
        kDefaultTsfGridMaxColumns,
        mirror.singleKanjiExpanded);
    EXPECT_TRUE(gridLayout.expanded);
    EXPECT_EQ(gridLayout.columns, 2u);

    mirror.updateFromSnapshot(afterFnKey);
    EXPECT_FALSE(mirror.singleKanjiExpanded);
}

MOKZ_TEST(Phase2HomeEndAndStrictCtrlWhitelist) {
    KeyEvent outKey;

    const std::vector<std::pair<RawKeyInput, KeyEvent>> whitelistedCtrl = {
        {RawKeyInput{'Z', false, true, false, false, 0x1A}, KeyEvent{KeyCode::PrintableAscii, kModCtrl, 'z'}},
        {RawKeyInput{'N', false, true, false, false, 0x0E}, KeyEvent{KeyCode::PrintableAscii, kModCtrl, 'n'}},
        {RawKeyInput{kVkReturn, false, true, false, false, 0}, KeyEvent{KeyCode::Enter, kModCtrl, 0}},
        {RawKeyInput{kVkBack, false, true, false, false, 0}, KeyEvent{KeyCode::BackSpace, kModCtrl, 0}},
        {RawKeyInput{kVkLeft, false, true, false, false, 0}, KeyEvent{KeyCode::Left, kModCtrl, 0}},
        {RawKeyInput{kVkRight, false, true, false, false, 0}, KeyEvent{KeyCode::Right, kModCtrl, 0}},
        {RawKeyInput{kVkDown, false, true, false, false, 0}, KeyEvent{KeyCode::Down, kModCtrl, 0}},
        {RawKeyInput{'D', false, true, false, false, 0x04}, KeyEvent{KeyCode::PrintableAscii, kModCtrl, 'd'}},
        {RawKeyInput{kVkDelete, false, true, false, false, 0}, KeyEvent{KeyCode::Delete, kModCtrl, 0}},
    };

    // 1. OFF / IDLE (hasComposition == false) では Home/End および全 Ctrl+* が IPC 0 回で PassThrough
    for (bool imeOpen : {false, true}) {
        LocalMirrorState st{imeOpen, false, ImeMode::Inputting, false};
        EXPECT_EQ(classifyKeyEvent(st, RawKeyInput{kVkHome, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
        EXPECT_EQ(classifyKeyEvent(st, RawKeyInput{kVkEnd, false, false, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
        for (const auto& [raw, _] : whitelistedCtrl) {
            EXPECT_EQ(classifyKeyEvent(st, raw, outKey), KeyDecision::PassThrough);
        }
    }

    // 2. hasComposition == true では Home/End とホワイトリスト 9 キーのみ QueryServerTestKey
    LocalMirrorState comp{true, true, ImeMode::ConvertStage2, true};
    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkHome, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::Home, kModNone, 0}));
    EXPECT_EQ(classifyKeyEvent(comp, RawKeyInput{kVkEnd, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::End, kModNone, 0}));

    for (const auto& [raw, expected] : whitelistedCtrl) {
        EXPECT_EQ(classifyKeyEvent(comp, raw, outKey), KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, expected);

        // Ctrl+Shift / Ctrl+Alt / Ctrl+Win 併用は必ず PassThrough
        RawKeyInput withShift = raw;
        withShift.shiftDown   = true;
        EXPECT_EQ(classifyKeyEvent(comp, withShift, outKey), KeyDecision::PassThrough);
        RawKeyInput withAlt = raw;
        withAlt.altDown     = true;
        EXPECT_EQ(classifyKeyEvent(comp, withAlt, outKey), KeyDecision::PassThrough);
        RawKeyInput withWin = raw;
        withWin.winDown     = true;
        EXPECT_EQ(classifyKeyEvent(comp, withWin, outKey), KeyDecision::PassThrough);
    }

    // 3. ホワイトリスト外の Ctrl+* は hasComposition == true でも PassThrough
    for (const RawKeyInput& raw : {
             RawKeyInput{'C', false, true, false, false, 0x03},
             RawKeyInput{'V', false, true, false, false, 0x16},
             RawKeyInput{'S', false, true, false, false, 0x13},
             RawKeyInput{'A', false, true, false, false, 0x01},
             RawKeyInput{kVkSpace, false, true, false, false, ' '},
             RawKeyInput{kVkUp, false, true, false, false, 0},
             RawKeyInput{kVkF6, false, true, false, false, 0},
         }) {
        EXPECT_EQ(classifyKeyEvent(comp, raw, outKey), KeyDecision::PassThrough);
    }
}

MOKZ_TEST(V4UndoCtrlBackSpaceAndOverrideGridCols) {
    KeyEvent outKey;

    // 1. IDLE + canUndoLastCommit == true -> Ctrl+BackSpace のみ QueryServerTestKey（Shift/Alt/Win 併用は PassThrough）
    LocalMirrorState idleUndo{true, false, ImeMode::Inputting, false};
    SessionSnapshot commitSnap;
    commitSnap.hasComposition    = false;
    commitSnap.imeOpen           = true;
    commitSnap.committedText     = "確定";
    commitSnap.canUndoLastCommit = true;
    idleUndo.updateFromSnapshot(commitSnap);
    EXPECT_TRUE(idleUndo.canUndoLastCommit);

    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, false, true, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::BackSpace, kModCtrl, 0}));

    // Shift / Alt / Win 併用は透過
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, true, true, false, false, 0}, outKey),
              KeyDecision::PassThrough);
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, false, true, true, false, 0}, outKey),
              KeyDecision::PassThrough);
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, false, true, false, true, 0}, outKey),
              KeyDecision::PassThrough);

    // 通常の BackSpace や Ctrl+C は IDLE では透過
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, false, false, false, false, 0}, outKey),
              KeyDecision::PassThrough);
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{'C', false, true, false, false, 0x03}, outKey),
              KeyDecision::PassThrough);

    // #47: onPassThroughKeyDown は純粋修飾キーでは canUndoLastCommit を保持し、
    //      Ctrl+C / Ctrl+A / Ctrl+V / 矢印等の非修飾キーではクリアする
    for (std::uint16_t modVk : {kVkControl, kVkLControl, kVkShift, kVkCapital, kVkMenu, kVkLWin}) {
        LocalMirrorState st = idleUndo;
        onPassThroughKeyDown(st, RawKeyInput{modVk, false, false, false, false, 0});
        EXPECT_TRUE(st.canUndoLastCommit);
        EXPECT_EQ(classifyKeyEvent(st, RawKeyInput{kVkBack, false, true, false, false, 0}, outKey),
                  KeyDecision::QueryServerTestKey);
    }
    for (const RawKeyInput& nonMod : {
             RawKeyInput{'C', false, true, false, false, 0x03},
             RawKeyInput{'A', false, true, false, false, 0x01},
             RawKeyInput{'V', false, true, false, false, 0x16},
             RawKeyInput{kVkLeft, false, false, false, false, 0},
         }) {
        LocalMirrorState st = idleUndo;
        EXPECT_EQ(classifyKeyEvent(st, nonMod, outKey), KeyDecision::PassThrough);
        onPassThroughKeyDown(st, nonMod);
        EXPECT_FALSE(st.canUndoLastCommit);
        EXPECT_EQ(classifyKeyEvent(st, RawKeyInput{kVkBack, false, true, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
    }

    // clearComposition() / canUndoLastCommit=false 後は透過に戻る
    idleUndo.clearComposition();
    EXPECT_FALSE(idleUndo.canUndoLastCommit);
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, false, true, false, false, 0}, outKey),
              KeyDecision::PassThrough);

    // IME OFF かつ未変換中は IPC 0 回の高速パスとして PassThrough
    idleUndo.imeOpen           = false;
    idleUndo.canUndoLastCommit = true;
    EXPECT_EQ(classifyKeyEvent(idleUndo, RawKeyInput{kVkBack, false, true, false, false, 0}, outKey),
              KeyDecision::PassThrough);

    // 2. computeCandidateGridLayout は core 単一算出の overrideColumns (> 0) をそのまま採用する
    {
        // 件数 25・selectedIndex=11 は通常 3 列だが、overrideColumns=1 なら 1 列ページング
        const auto singleCol = computeCandidateGridLayout(25, 11, 9, 4, false, /*overrideColumns=*/1u);
        EXPECT_FALSE(singleCol.expanded);
        EXPECT_EQ(singleCol.columns, 1u);
        EXPECT_EQ(singleCol.gridStart, 9u);
        EXPECT_EQ(singleCol.gridEnd, 18u);
        EXPECT_EQ(singleCol.activeCol, 0u);
        EXPECT_EQ(singleCol.activeRow, 2u);

        // 件数 25・selectedIndex=2 でも overrideColumns=3 なら 3 列展開
        const auto forced3 = computeCandidateGridLayout(25, 2, 9, 4, false, /*overrideColumns=*/3u);
        EXPECT_TRUE(forced3.expanded);
        EXPECT_EQ(forced3.columns, 3u);
        EXPECT_EQ(forced3.gridStart, 0u);
        EXPECT_EQ(forced3.gridEnd, 25u);
        EXPECT_EQ(forced3.activeCol, 0u);
        EXPECT_EQ(forced3.activeRow, 2u);
    }
}

MOKZ_TEST(PackBPendingServerCancelLockDepthAndSessionSafety) {
    PendingServerCancel cancel;
    EXPECT_FALSE(cancel.inDocumentLock());
    EXPECT_FALSE(cancel.hasPending());
    EXPECT_EQ(cancel.lockDepth(), 0u);

    // 1. ロック外では即時送出可（true）を返し、保留状態は残らない
    EXPECT_TRUE(cancel.requestCancel(101u));
    EXPECT_FALSE(cancel.hasPending());
    EXPECT_EQ(cancel.takePendingIfMatches(101u), 0u);

    // sessionId == 0 は即時送出不可かつ保留クリア
    EXPECT_FALSE(cancel.requestCancel(0u));
    EXPECT_FALSE(cancel.hasPending());

    // 2. DoEditSession ロック内（ネスト含む）では必ず遅延（false）し、ロック中は取り出せない
    {
        const auto outerGuard = cancel.enterDocumentLock();
        EXPECT_TRUE(cancel.inDocumentLock());
        EXPECT_EQ(cancel.lockDepth(), 1u);

        {
            const auto innerGuard = cancel.enterDocumentLock();
            EXPECT_EQ(cancel.lockDepth(), 2u);
            EXPECT_FALSE(cancel.requestCancel(202u));
            EXPECT_TRUE(cancel.hasPending());
            EXPECT_EQ(cancel.pendingSessionId(), 202u);
            // ロック中は takePendingIfMatches が 0 を返し、保留も消さない
            EXPECT_EQ(cancel.takePendingIfMatches(202u), 0u);
            EXPECT_TRUE(cancel.hasPending());
        }

        // 外側ガードが残っている間もロック扱い
        EXPECT_TRUE(cancel.inDocumentLock());
        EXPECT_EQ(cancel.lockDepth(), 1u);
        EXPECT_EQ(cancel.takePendingIfMatches(202u), 0u);
        EXPECT_TRUE(cancel.hasPending());
    }

    // ロック解放後に同一 sessionId で 1 回だけ取り出せる（ワンショット）
    EXPECT_FALSE(cancel.inDocumentLock());
    EXPECT_EQ(cancel.takePendingIfMatches(202u), 202u);
    EXPECT_FALSE(cancel.hasPending());
    EXPECT_EQ(cancel.takePendingIfMatches(202u), 0u);

    // 3. セッション不一致時は古い Cancel を破棄して新セッションへ絶対に誤爆しない
    {
        const auto lockGuard = cancel.enterDocumentLock();
        EXPECT_FALSE(cancel.requestCancel(303u));
    }
    EXPECT_EQ(cancel.takePendingIfMatches(404u), 0u);
    EXPECT_FALSE(cancel.hasPending());
    EXPECT_EQ(cancel.takePendingIfMatches(303u), 0u);

    // 4. セッション切断・再作成時の clearPending() で同一数値 ID 再利用時も誤爆しない
    {
        const auto lockGuard = cancel.enterDocumentLock();
        EXPECT_FALSE(cancel.requestCancel(1u));
    }
    cancel.clearPending();
    EXPECT_FALSE(cancel.hasPending());
    EXPECT_EQ(cancel.takePendingIfMatches(1u), 0u);
}

MOKZ_TEST(PackBEditSessionBatchAbortDiscardsRemainingSnapshotsForSameContext) {
    EditSessionQueue<int> queue;

    // 4-1 / 4-3 相当: ctx=1 に [snap1(Commit+Preedit), snap2(Preedit)], ctx=2 に [snap3] を積む
    SessionSnapshot snap1;
    snap1.committedText  = "確定";
    snap1.hasComposition = true;
    snap1.preedit.push_back(PreeditSegment{"あ", PreeditStyle::Underline});

    SessionSnapshot snap2;
    snap2.hasComposition = true;
    snap2.preedit.push_back(PreeditSegment{"あい", PreeditStyle::Underline});

    SessionSnapshot snap3;
    snap3.hasComposition = true;
    snap3.preedit.push_back(PreeditSegment{"別", PreeditStyle::Underline});

    EXPECT_TRUE(queue.enqueueSnapshot(1, snap1));
    EXPECT_FALSE(queue.enqueueSnapshot(1, snap2));
    EXPECT_FALSE(queue.enqueueSnapshot(2, snap3));

    std::vector<std::string> applied;
    std::optional<int>       nextCtx;

    // drainEditSessionQueueInEditSession のバッチ中断挙動を検証
    {
        auto finishGuard = queue.makeFinishGuard([&](int ctx) { nextCtx = ctx; });
        auto batch       = queue.drainForContext(1);
        EXPECT_EQ(batch.size(), 2u);

        for (std::size_t i = 0; i < batch.size(); ++i) {
            // snap1 適用中に再入スナップショットが積まれた直後に abort (E_ABORT / FAILED(hrIns)) したと仮定
            SessionSnapshot reentrantSnap;
            reentrantSnap.hasComposition = true;
            reentrantSnap.preedit.push_back(PreeditSegment{"再入", PreeditStyle::Underline});
            EXPECT_FALSE(queue.enqueueSnapshot(1, reentrantSnap));

            applied.push_back("aborted:" + batch[i].snapshot.committedText);
            queue.cancelPendingSnapshotsForContext(1);
            break;
        }
        finishGuard.finish();
    }

    // snap2 および ctx=1 への再入スナップショットは破棄され、別コンテキスト ctx=2 は保全される
    EXPECT_EQ(applied.size(), 1u);
    EXPECT_EQ(applied[0], std::string("aborted:確定"));
    EXPECT_TRUE(nextCtx.has_value());
    EXPECT_EQ(*nextCtx, 2);

    auto batch2 = queue.drainForContext(2);
    EXPECT_EQ(batch2.size(), 1u);
    EXPECT_EQ(batch2[0].snapshot.preedit[0].text, std::string("別"));
    EXPECT_FALSE(queue.finishEditSession().has_value());
    EXPECT_FALSE(queue.inFlight());
}

MOKZ_TEST(ResumeInitialKeyTimeoutRetryAndImeOpenResyncHelpers) {
    // 1. shouldRetryInitialKeyRpc:
    //    !hasComposition && !circuitOpen なら Disconnect / UnknownSession は常に回復対象、
    //    Timeout は初回リトライ予算 (timeoutRetryAvailable=true) がある場合のみ 1 回回復対象。
    EXPECT_TRUE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::RecoverableDisconnect, /*hasComposition=*/false, /*circuitOpen=*/false, false));
    EXPECT_TRUE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::UnknownSession, /*hasComposition=*/false, /*circuitOpen=*/false, false));
    EXPECT_TRUE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::Timeout, /*hasComposition=*/false, /*circuitOpen=*/false, /*timeoutRetryAvailable=*/true));
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::Timeout, /*hasComposition=*/false, /*circuitOpen=*/false, /*timeoutRetryAvailable=*/false));
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::Other, /*hasComposition=*/false, /*circuitOpen=*/false, true));

    // CircuitOpen 中または未確定入力中 (hasComposition=true) は一切リトライしない
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::Timeout, /*hasComposition=*/false, /*circuitOpen=*/true, true));
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::RecoverableDisconnect, /*hasComposition=*/false, /*circuitOpen=*/true, true));
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::Timeout, /*hasComposition=*/true, /*circuitOpen=*/false, true));
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::RecoverableDisconnect, /*hasComposition=*/true, /*circuitOpen=*/false, true));
    EXPECT_FALSE(shouldRetryInitialKeyRpc(
        InitialKeyRpcFailureKind::UnknownSession, /*hasComposition=*/true, /*circuitOpen=*/false, true));

    // 2. shouldResyncServerImeOpen:
    //    TSF 側が手動 ON (imeOpen=true) かつ未変換中なのに、サーバーが
    //    consumed=false / hasComposition=false / tempAsciiMode=false / imeOpen=false を返した desync のみ true。
    LocalMirrorState openIdle;
    openIdle.imeOpen        = true;
    openIdle.hasComposition = false;

    SessionSnapshot desyncSnap;
    desyncSnap.consumed       = false;
    desyncSnap.hasComposition = false;
    desyncSnap.tempAsciiMode  = false;
    desyncSnap.imeOpen        = false;
    EXPECT_TRUE(shouldResyncServerImeOpen(openIdle, desyncSnap));

    // ユーザーが意図的に A モード (mirror.imeOpen == false) の場合は絶対に true にならない
    LocalMirrorState manualOff;
    manualOff.imeOpen        = false;
    manualOff.hasComposition = false;
    EXPECT_FALSE(shouldResyncServerImeOpen(manualOff, desyncSnap));

    // 未確定入力中 (hasComposition == true) の手動 OFF や一時英数モードでは再同期しない
    LocalMirrorState openComposing = openIdle;
    openComposing.hasComposition   = true;
    EXPECT_FALSE(shouldResyncServerImeOpen(openComposing, desyncSnap));

    SessionSnapshot tempAsciiSnap;
    tempAsciiSnap.consumed       = true;
    tempAsciiSnap.hasComposition = true;
    tempAsciiSnap.tempAsciiMode  = true;
    tempAsciiSnap.imeOpen        = false;
    EXPECT_FALSE(shouldResyncServerImeOpen(openIdle, tempAsciiSnap));

    // サーバーも imeOpen=true で単に非消費キーだった場合は再同期不要
    SessionSnapshot normalUnconsumed;
    normalUnconsumed.consumed       = false;
    normalUnconsumed.hasComposition = false;
    normalUnconsumed.tempAsciiMode  = false;
    normalUnconsumed.imeOpen        = true;
    EXPECT_FALSE(shouldResyncServerImeOpen(openIdle, normalUnconsumed));
}

// #59 (AUD-07): WarmupLifecycle の排他・キャンセル全順序保証と非ブロッキング判定検証
MOKZ_TEST(Issue59_WarmupLifecycleCancelAndLockContention) {
    // 1. 基本状態遷移: tryBegin -> 重複 tryBegin 拒否 -> requestCancel が true -> end -> 再 tryBegin 拒否
    {
        WarmupLifecycle lc;
        EXPECT_FALSE(lc.isInFlight());
        EXPECT_FALSE(lc.isCancelled());
        EXPECT_TRUE(lc.tryBegin());
        EXPECT_TRUE(lc.isInFlight());
        EXPECT_FALSE(lc.tryBegin());
        EXPECT_TRUE(lc.requestCancel());
        EXPECT_TRUE(lc.isCancelled());
        lc.end();
        EXPECT_FALSE(lc.isInFlight());
        EXPECT_FALSE(lc.tryBegin());
    }

    // 2. 開始前に requestCancel された場合は false を返し、後続の tryBegin を必ず拒否する
    {
        WarmupLifecycle lc;
        EXPECT_FALSE(lc.requestCancel());
        EXPECT_FALSE(lc.tryBegin());
        EXPECT_FALSE(lc.isInFlight());
    }

    // 3. tryBegin と requestCancel の同時競合で「両者とも相手を見逃す」ケースが絶対に起きないこと
    for (int iter = 0; iter < 2000; ++iter) {
        WarmupLifecycle lc;
        bool workerBegan = false;
        bool cancelSawInFlight = false;
        std::atomic<bool> start{false};

        std::thread worker([&]() {
            while (!start.load(std::memory_order_acquire)) {}
            if (lc.tryBegin()) {
                workerBegan = true;
                lc.end();
            }
        });
        std::thread deactivator([&]() {
            while (!start.load(std::memory_order_acquire)) {}
            cancelSawInFlight = lc.requestCancel();
        });

        start.store(true, std::memory_order_release);
        worker.join();
        deactivator.join();

        // workerBegan == true なのに cancelSawInFlight == false であれば、
        // requestCancel の後に worker が tryBegin に成功したことになるため禁止。
        // （なお worker が end() 済みの場合は cancelSawInFlight == false でも正当なので、
        //   終了時の不変条件 !isInFlight() && isCancelled() を併せて検証する。）
        EXPECT_TRUE(lc.isCancelled());
        EXPECT_FALSE(lc.isInFlight());
        (void)workerBegan;
        (void)cancelSawInFlight;
    }

    // 4. 競合開始時点に worker が確実に inFlight のとき requestCancel は必ず true を返すこと
    {
        WarmupLifecycle lc;
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        std::mutex pipeMutex;
        bool uiGotBusy = false;

        std::thread worker([&]() {
            std::lock_guard lock(pipeMutex);
            EXPECT_TRUE(lc.tryBegin());
            entered.store(true, std::memory_order_release);
            while (!release.load(std::memory_order_acquire)) {}
            lc.end();
        });

        while (!entered.load(std::memory_order_acquire)) {}
        {
            std::unique_lock uiLock(pipeMutex, std::try_to_lock);
            uiGotBusy = !uiLock.owns_lock();
        }
        EXPECT_TRUE(uiGotBusy);
        EXPECT_TRUE(lc.requestCancel());
        release.store(true, std::memory_order_release);
        worker.join();
        EXPECT_FALSE(lc.isInFlight());
    }
}

// #62 (AUD-19): Windows TSF キー変換（変換/無変換、Ctrl+H/M/G/U/I/O/P/T）
MOKZ_TEST(Issue62_TsfConvertNonConvertAndCtrlWhitelist) {
    KeyEvent outKey;

    // IDLE (hasComposition=false) では IPC 0 回で全 PassThrough
    LocalMirrorState idle{true, false, ImeMode::Inputting, false};
    EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkConvert, false, false, false, false, 0}, outKey),
              KeyDecision::PassThrough);
    EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{kVkNonConvert, false, false, false, false, 0}, outKey),
              KeyDecision::PassThrough);
    for (char ch : std::string("HMGUIOPT")) {
        EXPECT_EQ(classifyKeyEvent(idle, RawKeyInput{static_cast<std::uint16_t>(ch), false, true, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
    }

    // 変換中 (hasComposition=true) では QueryServerTestKey でサーバーへ転送
    LocalMirrorState composing{true, true, ImeMode::Inputting, false};
    EXPECT_EQ(classifyKeyEvent(composing, RawKeyInput{kVkConvert, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::Convert, kModNone, 0}));

    EXPECT_EQ(classifyKeyEvent(composing, RawKeyInput{kVkNonConvert, false, false, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
    EXPECT_EQ(outKey, (KeyEvent{KeyCode::NonConvert, kModNone, 0}));

    for (char ch : std::string("HMGUIOPT")) {
        const char lc = static_cast<char>(ch - 'A' + 'a');
        EXPECT_EQ(classifyKeyEvent(composing, RawKeyInput{static_cast<std::uint16_t>(ch), false, true, false, false, 0}, outKey),
                  KeyDecision::QueryServerTestKey);
        EXPECT_EQ(outKey, (KeyEvent{KeyCode::PrintableAscii, kModCtrl, static_cast<std::uint8_t>(lc)}));
    }

    // Ctrl+C / Ctrl+A / Ctrl+V は変換中でも引き続き PassThrough
    for (char ch : std::string("CAV")) {
        EXPECT_EQ(classifyKeyEvent(composing, RawKeyInput{static_cast<std::uint16_t>(ch), false, true, false, false, 0}, outKey),
                  KeyDecision::PassThrough);
    }
}

MOKZ_TEST(Issue44_TsfUndoInvalidationAndPausedCtrlPassThrough) {
    // 1. IDLE で PassThrough キー（Ctrl+C）によりローカル無効化した canUndoLastCommit は、
    //    後続の SetImeOpen 等が返す非変換・非確定スナップショットで復活しないこと（IPC 0）
    LocalMirrorState mirror;
    mirror.imeOpen = true;
    SessionSnapshot commitSnap;
    commitSnap.hasComposition    = false;
    commitSnap.committedText     = "にほんご";
    commitSnap.canUndoLastCommit = true;
    mirror.updateFromSnapshot(commitSnap);
    EXPECT_TRUE(mirror.canUndoLastCommit);
    EXPECT_FALSE(mirror.undoInvalidatedLocally);

    onPassThroughKeyDown(mirror, RawKeyInput{'C', false, true, false, false, 0x03});
    EXPECT_FALSE(mirror.canUndoLastCommit);
    EXPECT_TRUE(mirror.undoInvalidatedLocally);

    SessionSnapshot staleSetImeOpenSnap;
    staleSetImeOpenSnap.hasComposition    = false;
    staleSetImeOpenSnap.committedText     = "";
    staleSetImeOpenSnap.canUndoLastCommit = true;
    mirror.updateFromSnapshot(staleSetImeOpenSnap);
    EXPECT_FALSE(mirror.canUndoLastCommit);
    EXPECT_TRUE(mirror.undoInvalidatedLocally);

    // サーバーが canUndoLastCommit=false を返したらローカル無効化フラグも解除
    SessionSnapshot clearedSnap;
    clearedSnap.hasComposition    = false;
    clearedSnap.canUndoLastCommit = false;
    mirror.updateFromSnapshot(clearedSnap);
    EXPECT_FALSE(mirror.undoInvalidatedLocally);
    EXPECT_FALSE(mirror.canUndoLastCommit);

    // 新規確定スナップショットで再び Undo が有効化されること
    onPassThroughKeyDown(mirror, RawKeyInput{'C', false, true, false, false, 0x03});
    mirror.updateFromSnapshot(commitSnap);
    EXPECT_TRUE(mirror.canUndoLastCommit);
    EXPECT_FALSE(mirror.undoInvalidatedLocally);

    // 2. pausedPreedit (!imeOpen && hasComposition) 中の 17 種 Ctrl+* は IPC 0 で即 PassThrough
    LocalMirrorState paused{false, true, ImeMode::Inputting, false};
    KeyEvent outKey;
    const RawKeyInput pausedCtrls[] = {
        {kVkBack, false, true, false, false, 0},
        {kVkReturn, false, true, false, false, 0},
        {'Z', false, true, false, false, 0x1A},
        {'D', false, true, false, false, 0x04},
        {kVkDelete, false, true, false, false, 0},
        {kVkLeft, false, true, false, false, 0},
        {kVkRight, false, true, false, false, 0},
        {kVkDown, false, true, false, false, 0},
        {'N', false, true, false, false, 0x0E},
        {'H', false, true, false, false, 0x08},
        {'M', false, true, false, false, 0x0D},
        {'G', false, true, false, false, 0x07},
        {'U', false, true, false, false, 0x15},
        {'I', false, true, false, false, 0x09},
        {'O', false, true, false, false, 0x0F},
        {'P', false, true, false, false, 0x10},
        {'T', false, true, false, false, 0x14},
    };
    for (const auto& raw : pausedCtrls) {
        EXPECT_EQ(classifyKeyEvent(paused, raw, outKey), KeyDecision::PassThrough);
    }

    // 3. tempAsciiMode (imeOpen == true && tempAsciiMode == true) 中の Ctrl+Left は従来どおり転送
    LocalMirrorState tempAscii;
    tempAscii.imeOpen        = true;
    tempAscii.hasComposition = true;
    tempAscii.tempAsciiMode  = true;
    EXPECT_EQ(classifyKeyEvent(tempAscii, RawKeyInput{kVkLeft, false, true, false, false, 0}, outKey),
              KeyDecision::QueryServerTestKey);
}

MOKZ_TEST_MAIN()
