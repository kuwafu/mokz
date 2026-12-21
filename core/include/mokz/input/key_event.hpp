#pragma once

#include <cstdint>

namespace mokz {

enum class KeyCode : uint16_t {
    Unknown = 0,
    PrintableAscii, // ascii holds 0x20..0x7E
    Space,
    Enter,
    Tab,
    Escape,
    BackSpace,
    Delete,
    Left,
    Right,
    Up,
    Down,
    PageUp,
    PageDown,
    F6,
    F7,
    F8,
    F9,
    F10,
    Home,
    End
};

enum KeyModifier : uint8_t {
    KeyMod_None  = 0,
    KeyMod_Shift = 1 << 0,
    KeyMod_Ctrl  = 1 << 1,
    KeyMod_Alt   = 1 << 2,
    KeyMod_Tab   = 1 << 3 // Tab キー押下中の同時押し（Issue #14: Tab+1..9 候補番号選択用）
};

enum class FnKey : uint8_t {
    None = 0,
    F6,  // ひらがな
    F7,  // 全角カタカナ
    F8,  // 半角カタカナ
    F9,  // 全角英数
    F10  // 半角英数
};

struct KeyEvent {
    KeyCode code      = KeyCode::Unknown;
    uint8_t modifiers = KeyMod_None;
    char    ascii     = 0; // code == KeyCode::PrintableAscii の場合に有効

    constexpr bool hasShift() const noexcept { return (modifiers & KeyMod_Shift) != 0; }
    constexpr bool hasCtrl()  const noexcept { return (modifiers & KeyMod_Ctrl)  != 0; }
    constexpr bool hasAlt()   const noexcept { return (modifiers & KeyMod_Alt)   != 0; }
    constexpr bool hasTab()   const noexcept { return (modifiers & KeyMod_Tab)   != 0; }

    constexpr FnKey toFnKey() const noexcept {
        switch (code) {
        case KeyCode::F6:  return FnKey::F6;
        case KeyCode::F7:  return FnKey::F7;
        case KeyCode::F8:  return FnKey::F8;
        case KeyCode::F9:  return FnKey::F9;
        case KeyCode::F10: return FnKey::F10;
        default:           return FnKey::None;
        }
    }
};

} // namespace mokz
