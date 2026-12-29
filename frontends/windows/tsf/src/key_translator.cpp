#include "mokz/tsf/key_translator.hpp"

namespace mokz::tsf {

bool isPureModifierKey(std::uint16_t vk) noexcept {
    switch (vk) {
    case kVkShift:
    case kVkControl:
    case kVkMenu:
    case kVkLShift:
    case kVkRShift:
    case kVkLControl:
    case kVkRControl:
    case kVkLMenu:
    case kVkRMenu:
    case kVkLWin:
    case kVkRWin:
    case kVkCapital:
    case kVkNumLock:
    case kVkScroll:
        return true;
    default:
        return false;
    }
}

const std::array<PreservedKeySpec, kImeTogglePreservedKeyCount>& imeTogglePreservedKeys() noexcept {
    static constexpr std::array<PreservedKeySpec, kImeTogglePreservedKeyCount> kSpecs = {{
        {kVkOemAuto, kTfModIgnoreAllModifier, PreservedKeyAction::ToggleImeOpenClose, L"Mokz Toggle IME (Hankaku/Zenkaku Auto)"},
        {kVkOemEnlw, kTfModIgnoreAllModifier, PreservedKeyAction::ToggleImeOpenClose, L"Mokz Toggle IME (Hankaku/Zenkaku Enlw)"},
        {kVkKanji,   kTfModIgnoreAllModifier, PreservedKeyAction::ToggleImeOpenClose, L"Mokz Toggle IME (Kanji)"},
        {kVkOem3,    kTfModAlt,               PreservedKeyAction::ToggleImeOpenClose, L"Mokz Toggle IME (Alt+`)"},
        {kVkKanji,   kTfModAlt,               PreservedKeyAction::ToggleImeOpenClose, L"Mokz Toggle IME (Alt+Kanji)"},
    }};
    return kSpecs;
}

ipc::CommitActionKind applyCompositionPreservingToggle(LocalMirrorState& mirror) noexcept {
    if (mirror.imeOpen && mirror.tempAsciiMode) {
        // 一時英語入力（Shift+大文字）中に半角/全角が押された場合は、
        // コンポジションを保持したまま日本語入力（「あ」）へ戻す。
        mirror.tempAsciiMode = false;
        return ipc::CommitActionKind::SetImeOpen;
    }
    mirror.imeOpen = !mirror.imeOpen;
    return mirror.imeOpen ? ipc::CommitActionKind::SetImeOpen
                          : ipc::CommitActionKind::SetImeClose;
}

bool isImeToggleKey(const RawKeyInput& raw) noexcept {
    if (raw.winDown || raw.ctrlDown) return false;

    // JIS 106/109 キーボードの半角/全角キー（VK_OEM_AUTO 0xF3 / VK_OEM_ENLW 0xF4 / VK_KANJI 0x19）
    // Shift/Alt 併用時も含め確実にローカル消費して OS 側の強制コンポジション終了を防ぐ
    if (raw.vk == kVkOemAuto || raw.vk == kVkOemEnlw || raw.vk == kVkKanji) {
        return true;
    }

    // US キーボードの Alt + ` (VK_OEM_3)
    if (raw.altDown && raw.vk == kVkOem3) {
        return true;
    }

    return false;
}

RawKeyInput mergeTestedShiftIntoKeyDown(const RawKeyInput& tested,
                                        const RawKeyInput& keyDown) noexcept {
    RawKeyInput out = keyDown;
    if (tested.vk == keyDown.vk &&
        tested.scanCode == keyDown.scanCode &&
        tested.shiftDown &&
        !tested.ctrlDown && !tested.altDown && !tested.winDown &&
        !keyDown.ctrlDown && !keyDown.altDown && !keyDown.winDown) {
        if (keyDown.vk >= 'A' && keyDown.vk <= 'Z') {
            out.shiftDown   = true;
            out.unicodeChar = static_cast<std::uint32_t>(keyDown.vk);
        } else if (keyDown.vk == kVkSpace) {
            out.shiftDown = true;
        }
    }
    return out;
}

bool translateRawKeyToIpc(const LocalMirrorState& mirror,
                          const RawKeyInput& raw,
                          ipc::KeyEvent& outKey) noexcept {
    outKey = ipc::KeyEvent{};

    if (isPureModifierKey(raw.vk) || raw.winDown || raw.altDown) {
        return false;
    }

    std::uint8_t mods = ipc::kModNone;
    if (raw.shiftDown) mods |= ipc::kModShift;
    if (raw.ctrlDown)  mods |= ipc::kModCtrl;
    if (raw.altDown)   mods |= ipc::kModAlt;

    // Ctrl 併用は Ctrl+Shift/Alt/Win を伴わないホワイトリストキーのみ転送する。
    // - hasComposition == false (IDLE): lastCommit 有効時の Ctrl+BackSpace (Undo) のみ。
    // - hasComposition == true: テーブル記載 17 キー。Ctrl+C/V/S/A 等は即通過させる。
    if (raw.ctrlDown) {
        if (raw.shiftDown || raw.altDown || raw.winDown) {
            return false;
        }
        if (!mirror.hasComposition) {
            if (mirror.canUndoLastCommit && raw.vk == kVkBack) {
                outKey = ipc::KeyEvent{ipc::KeyCode::BackSpace, ipc::kModCtrl, 0};
                return true;
            }
            return false;
        }
        if (raw.vk == 'D' || raw.unicodeChar == 'd' || raw.unicodeChar == 'D') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'd'};
            return true;
        }
        if (raw.vk == 'Z' || raw.unicodeChar == 'z' || raw.unicodeChar == 'Z') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'z'};
            return true;
        }
        if (raw.vk == 'N' || raw.unicodeChar == 'n' || raw.unicodeChar == 'N') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'n'};
            return true;
        }
        // #62: 変換中限定で Ctrl+H/M/G (BS/Enter/Cancel) および Ctrl+U/I/O/P/T (F6..F10) を転送
        if (raw.vk == 'H' || raw.unicodeChar == 'h' || raw.unicodeChar == 'H') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'h'};
            return true;
        }
        if (raw.vk == 'M' || raw.unicodeChar == 'm' || raw.unicodeChar == 'M') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'm'};
            return true;
        }
        if (raw.vk == 'G' || raw.unicodeChar == 'g' || raw.unicodeChar == 'G') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'g'};
            return true;
        }
        if (raw.vk == 'U' || raw.unicodeChar == 'u' || raw.unicodeChar == 'U') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'u'};
            return true;
        }
        if (raw.vk == 'I' || raw.unicodeChar == 'i' || raw.unicodeChar == 'I') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'i'};
            return true;
        }
        if (raw.vk == 'O' || raw.unicodeChar == 'o' || raw.unicodeChar == 'O') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'o'};
            return true;
        }
        if (raw.vk == 'P' || raw.unicodeChar == 'p' || raw.unicodeChar == 'P') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 'p'};
            return true;
        }
        if (raw.vk == 'T' || raw.unicodeChar == 't' || raw.unicodeChar == 'T') {
            outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, ipc::kModCtrl, 't'};
            return true;
        }
        switch (raw.vk) {
        case kVkReturn:
            outKey = ipc::KeyEvent{ipc::KeyCode::Enter, ipc::kModCtrl, 0};
            return true;
        case kVkBack:
            outKey = ipc::KeyEvent{ipc::KeyCode::BackSpace, ipc::kModCtrl, 0};
            return true;
        case kVkDelete:
            outKey = ipc::KeyEvent{ipc::KeyCode::Delete, ipc::kModCtrl, 0};
            return true;
        case kVkLeft:
            outKey = ipc::KeyEvent{ipc::KeyCode::Left, ipc::kModCtrl, 0};
            return true;
        case kVkRight:
            outKey = ipc::KeyEvent{ipc::KeyCode::Right, ipc::kModCtrl, 0};
            return true;
        case kVkDown:
            outKey = ipc::KeyEvent{ipc::KeyCode::Down, ipc::kModCtrl, 0};
            return true;
        default:
            return false;
        }
    }

    switch (raw.vk) {
    case kVkSpace:
        outKey = ipc::KeyEvent{ipc::KeyCode::Space, mods, 0};
        return true;
    case kVkReturn:
        outKey = ipc::KeyEvent{ipc::KeyCode::Enter, mods, 0};
        return true;
    case kVkTab:
        outKey = ipc::KeyEvent{ipc::KeyCode::Tab, mods, 0};
        return true;
    case kVkEscape:
        outKey = ipc::KeyEvent{ipc::KeyCode::Escape, mods, 0};
        return true;
    case kVkBack:
        outKey = ipc::KeyEvent{ipc::KeyCode::BackSpace, mods, 0};
        return true;
    case kVkDelete:
        outKey = ipc::KeyEvent{ipc::KeyCode::Delete, mods, 0};
        return true;
    case kVkLeft:
        outKey = ipc::KeyEvent{ipc::KeyCode::Left, mods, 0};
        return true;
    case kVkRight:
        outKey = ipc::KeyEvent{ipc::KeyCode::Right, mods, 0};
        return true;
    case kVkUp:
        outKey = ipc::KeyEvent{ipc::KeyCode::Up, mods, 0};
        return true;
    case kVkDown:
        outKey = ipc::KeyEvent{ipc::KeyCode::Down, mods, 0};
        return true;
    case kVkPrior:
        outKey = ipc::KeyEvent{ipc::KeyCode::PageUp, mods, 0};
        return true;
    case kVkNext:
        outKey = ipc::KeyEvent{ipc::KeyCode::PageDown, mods, 0};
        return true;
    case kVkHome:
        outKey = ipc::KeyEvent{ipc::KeyCode::Home, mods, 0};
        return true;
    case kVkEnd:
        outKey = ipc::KeyEvent{ipc::KeyCode::End, mods, 0};
        return true;
    case kVkF6:
        outKey = ipc::KeyEvent{ipc::KeyCode::F6, mods, 0};
        return true;
    case kVkF7:
        outKey = ipc::KeyEvent{ipc::KeyCode::F7, mods, 0};
        return true;
    case kVkF8:
        outKey = ipc::KeyEvent{ipc::KeyCode::F8, mods, 0};
        return true;
    case kVkF9:
        outKey = ipc::KeyEvent{ipc::KeyCode::F9, mods, 0};
        return true;
    case kVkF10:
        outKey = ipc::KeyEvent{ipc::KeyCode::F10, mods, 0};
        return true;
    case kVkConvert:
        outKey = ipc::KeyEvent{ipc::KeyCode::Convert, mods, 0};
        return true;
    case kVkNonConvert:
        outKey = ipc::KeyEvent{ipc::KeyCode::NonConvert, mods, 0};
        return true;
    default:
        break;
    }

    // テンキー 0..9 は変換中の候補選択・数値入力にも利用可能にする
    if (raw.vk >= kVkNumpad0 && raw.vk <= kVkNumpad9) {
        const auto digit = static_cast<std::uint8_t>('0' + (raw.vk - kVkNumpad0));
        // Issue #14: Tab 物理押下中かつ Shift なしの 1..9 のみ kModTab を付与する
        if (raw.tabDown && !raw.shiftDown && digit >= '1' && digit <= '9') {
            mods |= ipc::kModTab;
        }
        outKey = ipc::KeyEvent{ipc::KeyCode::PrintableAscii, mods, digit};
        return true;
    }

    // Issue #8: Shift + 英字キー (A..Z) は unicodeChar が 0 または小文字であっても
    // 確実に大文字 ('A'..'Z') + kModShift として IPC へ伝達する
    if (raw.shiftDown && raw.vk >= 'A' && raw.vk <= 'Z') {
        outKey = ipc::KeyEvent{
            ipc::KeyCode::PrintableAscii,
            mods,
            static_cast<std::uint8_t>(raw.vk),
        };
        return true;
    }

    // 非 Shift のハイフンキー (VK_OEM_MINUS / VK_SUBTRACT) は ToUnicodeEx の失敗や
    // キーボードレイアウト差異に関わらず確実に ASCII '-' として IPC へ伝達する。
    // （日本語入力モードでは RomajiConverter が 'ー' へ変換し、一時英字モードでは '-' を維持する）
    if (!raw.shiftDown && (raw.vk == kVkOemMinus || raw.vk == kVkSubtract)) {
        outKey = ipc::KeyEvent{
            ipc::KeyCode::PrintableAscii,
            mods,
            static_cast<std::uint8_t>('-'),
        };
        return true;
    }

    // 印字可能 ASCII (0x21..0x7E; 0x20 は kVkSpace で処理済み)
    if (raw.unicodeChar >= 0x21u && raw.unicodeChar <= 0x7Eu) {
        std::uint8_t ch = static_cast<std::uint8_t>(raw.unicodeChar);
        // Issue #14: Tab 物理押下中かつ Shift なしの '1'..'9' のみ kModTab を付与する
        if (raw.tabDown && !raw.shiftDown && ch >= '1' && ch <= '9') {
            mods |= ipc::kModTab;
        }
        outKey = ipc::KeyEvent{
            ipc::KeyCode::PrintableAscii,
            mods,
            ch,
        };
        return true;
    }

    // 長音符・全角ハイフン系 (U+30FC / U+FF0D / U+2010 / U+2212) が直接届いた場合も '-' へ正規化する
    if (raw.unicodeChar == 0x30FCu || raw.unicodeChar == 0xFF0Du ||
        raw.unicodeChar == 0x2010u || raw.unicodeChar == 0x2212u) {
        outKey = ipc::KeyEvent{
            ipc::KeyCode::PrintableAscii,
            mods,
            static_cast<std::uint8_t>('-'),
        };
        return true;
    }

    // 非 Shift 英字キーで ToUnicodeEx が 0 を返した場合の小文字フォールバック
    if (!raw.shiftDown && raw.vk >= 'A' && raw.vk <= 'Z') {
        outKey = ipc::KeyEvent{
            ipc::KeyCode::PrintableAscii,
            mods,
            static_cast<std::uint8_t>(raw.vk + ('a' - 'A')),
        };
        return true;
    }

    return false;
}

KeyDecision classifyKeyEvent(const LocalMirrorState& mirror,
                             const RawKeyInput& raw,
                             ipc::KeyEvent& outKey) noexcept {
    outKey = ipc::KeyEvent{};

    // 1. IME ON/OFF トグルは状態に関わらず最優先でローカル処理
    if (isImeToggleKey(raw)) {
        return KeyDecision::ToggleImeOpenClose;
    }

    // 2. IME OFF かつ未変換中は IPC なしで全キー即通過
    if (!mirror.imeOpen && !mirror.hasComposition) {
        return KeyDecision::PassThrough;
    }

    // 2b. pausedPreedit 中 (!imeOpen && hasComposition): サーバー側 wouldConsumePausedKey が
    //     全 Ctrl+* を非消費で返すため、17 種の Ctrl+* も IPC 0 回で即透過する。
    if (!mirror.imeOpen && raw.ctrlDown) {
        return KeyDecision::PassThrough;
    }

    // 3. キー変換（非対象キー・修飾単独・ショートカットは IPC なしで即通過）
    if (!translateRawKeyToIpc(mirror, raw, outKey)) {
        return KeyDecision::PassThrough;
    }

    // 4. 未変換中 (hasComposition == false):
    //    MokzSession は未変換中に印字可能 ASCII および Space（全角）/ Shift+Space（半角）(Issue #23) を消費するため、
    //    Enter/矢印/BS/Esc/F6..F10 等は IPC なしで即通過させ、
    //    印字可能 ASCII と Space / Shift+Space のみ OnTestKeyDown でローカル Eat -> OnKeyDown で 1 往復 KEY_EVENT を送る。
    if (!mirror.hasComposition) {
        if ((outKey.code == ipc::KeyCode::PrintableAscii ||
             outKey.code == ipc::KeyCode::Space) &&
            (outKey.modifiers & (ipc::kModCtrl | ipc::kModAlt)) == 0) {
            return KeyDecision::EatLocallyThenKey;
        }
        if (mirror.canUndoLastCommit &&
            outKey.code == ipc::KeyCode::BackSpace &&
            (outKey.modifiers & (ipc::kModCtrl | ipc::kModShift | ipc::kModAlt)) == ipc::kModCtrl) {
            return KeyDecision::QueryServerTestKey;
        }
        return KeyDecision::PassThrough;
    }

    // 5. 変換・入力中 (hasComposition == true):
    //    サーバーへ TEST_KEY_EVENT / KEY_EVENT を送信して正確な状態機械判定を行う。
    return KeyDecision::QueryServerTestKey;
}

void onPassThroughKeyDown(LocalMirrorState& mirror, const RawKeyInput& raw) noexcept {
    if (!mirror.hasComposition && mirror.canUndoLastCommit && !isPureModifierKey(raw.vk)) {
        mirror.canUndoLastCommit      = false;
        mirror.undoInvalidatedLocally = true;
    }
}

bool shouldEatKeyUp(std::uint16_t vk) noexcept {
    // JIS 106/109 キーボードの半角/全角キーは KeyDown (0xF3) と KeyUp (0xF4) で
    // 異なる仮想キーコードが送出されるため、KeyUp も明示的に消費して漏洩を防ぐ。
    return vk == kVkOemAuto || vk == kVkOemEnlw || vk == kVkKanji;
}

bool computeEffectiveImeOpen(bool hasOpen,
                             bool openVal,
                             bool hasConv,
                             std::uint32_t convVal,
                             bool fallbackOpen) noexcept {
    if (hasOpen) {
        if (!openVal) {
            return false;
        }
        if (hasConv && (convVal & kConvModeNative) == 0u) {
            return false;
        }
        return true;
    }
    if (hasConv) {
        return (convVal & kConvModeNative) != 0u;
    }
    return fallbackOpen;
}

bool shouldRetryInitialKeyRpc(InitialKeyRpcFailureKind kind,
                              bool hasComposition,
                              bool circuitOpen,
                              bool timeoutRetryAvailable) noexcept {
    if (hasComposition || circuitOpen) {
        return false;
    }
    switch (kind) {
    case InitialKeyRpcFailureKind::RecoverableDisconnect:
    case InitialKeyRpcFailureKind::UnknownSession:
        return true;
    case InitialKeyRpcFailureKind::Timeout:
        return timeoutRetryAvailable;
    case InitialKeyRpcFailureKind::Other:
    default:
        return false;
    }
}

bool shouldResyncServerImeOpen(const LocalMirrorState& mirror,
                               const ipc::SessionSnapshot& snap) noexcept {
    return mirror.imeOpen &&
           !mirror.hasComposition &&
           !snap.consumed &&
           !snap.hasComposition &&
           !snap.tempAsciiMode &&
           !snap.imeOpen;
}

CompartmentSyncValues computeCompartmentSyncValues(bool imeOpen, bool hasComposition) noexcept {
    CompartmentSyncValues out;
    // 未確定進行中（hasComposition == true）はホスト（PC版LINE / Qt 等）による
    // コンパートメント変更起因の OnCompositionTerminated 連鎖・強制破棄を防ぐため
    // OPENCLOSE=1 / INPUTMODE_CONVERSION=JAPANESE を維持し、タスクバー表示は
    // CLangBarItemButton (GUID_LBI_INPUTMODE) 側で即時更新する。
    // コンポジション終了後（hasComposition == false）に初めて実効モードへ同期する。
    const bool syncOpen     = hasComposition ? true : imeOpen;
    out.openCloseValue      = syncOpen;
    out.conversionModeValue = syncOpen ? kConvModeJapanese : kConvModeAlphanumeric;
    return out;
}

std::uint32_t computePreeditCaretUtf16Offset(const ipc::SessionSnapshot& snap) noexcept {
    // M-2: noexcept 関数内でのヒープ確保 (std::string 連結) を完全に排し、
    // snap.preedit の各文節をゼロアロケーションで走査して UTF-16 オフセットを算出する。
    std::size_t totalBytes = 0;
    for (const auto& seg : snap.preedit) {
        totalBytes += seg.text.size();
    }
    if (totalBytes == 0) {
        return 0u;
    }

    // 全フロントエンド統一:
    // - 状態 β・γ (CONVERT_STAGE2: 候補窓非表示・表示とも):
    //   縦棒キャレットは常にコンポジション全体の末尾（一番右端）へ配置し、選択文節は Display Attribute で強調する。
    // - 状態 α (INPUTTING) 等: サーバーが返す preeditCursorByte（文字編集位置）を UTF-16 コードユニット単位へ変換する。
    std::size_t targetByte = totalBytes;
    if (snap.mode != ipc::ImeMode::ConvertStage2) {
        targetByte = (snap.preeditCursorByte < totalBytes)
                         ? static_cast<std::size_t>(snap.preeditCursorByte)
                         : totalBytes;
        // UTF-8 継続バイトの途中で切らないよう先頭バイトまで戻す
        if (targetByte > 0 && targetByte < totalBytes) {
            std::size_t segIdx = 0;
            std::size_t offset = 0;
            while (segIdx < snap.preedit.size() &&
                   offset + snap.preedit[segIdx].text.size() <= targetByte) {
                offset += snap.preedit[segIdx].text.size();
                ++segIdx;
            }
            std::size_t inSeg = targetByte - offset;
            while (targetByte > 0 && segIdx < snap.preedit.size() &&
                   (static_cast<unsigned char>(snap.preedit[segIdx].text[inSeg]) & 0xC0u) == 0x80u) {
                --targetByte;
                if (inSeg > 0) {
                    --inSeg;
                } else {
                    while (segIdx > 0) {
                        --segIdx;
                        if (!snap.preedit[segIdx].text.empty()) {
                            inSeg = snap.preedit[segIdx].text.size() - 1;
                            break;
                        }
                    }
                }
            }
        }
    }

    std::uint32_t utf16Units = 0;
    std::size_t   consumed   = 0;
    std::size_t   segIdx     = 0;
    std::size_t   inSeg      = 0;

    auto advance = [&](std::size_t n) noexcept {
        consumed += n;
        while (n > 0 && segIdx < snap.preedit.size()) {
            const std::size_t rem = snap.preedit[segIdx].text.size() - inSeg;
            if (n < rem) {
                inSeg += n;
                return;
            }
            n -= rem;
            ++segIdx;
            inSeg = 0;
        }
    };

    while (segIdx < snap.preedit.size() && snap.preedit[segIdx].text.empty()) {
        ++segIdx;
    }

    while (consumed < targetByte && segIdx < snap.preedit.size()) {
        const unsigned char b = static_cast<unsigned char>(snap.preedit[segIdx].text[inSeg]);
        std::size_t step = 1;
        if ((b & 0x80u) == 0u) {
            step = 1;
            utf16Units += 1;
        } else if ((b & 0xE0u) == 0xC0u) {
            step = 2;
            utf16Units += 1;
        } else if ((b & 0xF0u) == 0xE0u) {
            step = 3;
            utf16Units += 1;
        } else if ((b & 0xF8u) == 0xF0u) {
            step = 4;
            utf16Units += 2; // サロゲートペア
        } else {
            step = 1;
            utf16Units += 1;
        }
        const std::size_t delta = (consumed + step <= targetByte) ? step : (targetByte - consumed);
        advance(delta);
        while (segIdx < snap.preedit.size() && inSeg >= snap.preedit[segIdx].text.size()) {
            ++segIdx;
            inSeg = 0;
        }
    }
    return utf16Units;
}

PreeditSelectionRange computePreeditSelectionRange(const ipc::SessionSnapshot& snap) noexcept {
    const std::uint32_t offset = computePreeditCaretUtf16Offset(snap);
    return PreeditSelectionRange{offset, offset};
}

} // namespace mokz::tsf
