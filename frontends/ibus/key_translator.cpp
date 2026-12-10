#include "key_translator.hpp"

#include "mokz/input/kana_utils.hpp"
#include "mokz/platform/storage_paths.hpp"

#include <algorithm>
#include <cstdlib>
#include <string_view>

namespace mokz::ibus_fe {

namespace {

bool hasCoreEngineAssets(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / "dict.bin", ec) &&
           std::filesystem::is_regular_file(dir / "kenlm.binary", ec) &&
           std::filesystem::is_regular_file(dir / "reranker.bin", ec);
}

void appendSplitPaths(std::string_view colonList,
                      std::vector<std::filesystem::path>& out) {
    std::size_t start = 0;
    while (start <= colonList.size()) {
        const std::size_t sep = colonList.find(':', start);
        const std::string_view token = (sep == std::string_view::npos)
                                           ? colonList.substr(start)
                                           : colonList.substr(start, sep - start);
        if (!token.empty()) {
            const std::filesystem::path base(token);
            out.push_back(base / "fcitx5" / "mokz");
            out.push_back(base / "mokz");
        }
        if (sep == std::string_view::npos) break;
        start = sep + 1;
    }
}

} // namespace

mokz::KeyEvent translateIBusKey(std::uint32_t keyval,
                                std::uint32_t keycode,
                                std::uint32_t state,
                                bool          tabHeld) noexcept {
    (void)keycode;

    mokz::KeyEvent ev;

    // キーリリースイベントは即座に非消費対象
    if ((state & kReleaseMask) != 0u) {
        return ev;
    }

    // Super (Mod4) / Hyper 修飾付きショートカット（GNOME の Super+Space 等）は常に透過
    if ((state & (kMod4Mask | kSuperMask | kHyperMask)) != 0u) {
        return ev;
    }

    if ((state & kShiftMask) != 0u) {
        ev.modifiers |= mokz::KeyMod_Shift;
    }
    if ((state & kControlMask) != 0u) {
        ev.modifiers |= mokz::KeyMod_Ctrl;
    }
    if ((state & kMod1Mask) != 0u) {
        ev.modifiers |= mokz::KeyMod_Alt;
    }

    switch (keyval) {
    case kKeySpace:
    case kKeyKPSpace:
        ev.code = mokz::KeyCode::Space;
        return ev;
    case kKeyReturn:
    case kKeyKPEnter:
        ev.code = mokz::KeyCode::Enter;
        return ev;
    case kKeyTab:
    case kKeyKPTab:
        ev.code = mokz::KeyCode::Tab;
        return ev;
    case kKeyISOLeftTab:
        ev.code = mokz::KeyCode::Tab;
        ev.modifiers |= mokz::KeyMod_Shift;
        return ev;
    case kKeyEscape:
        ev.code = mokz::KeyCode::Escape;
        return ev;
    case kKeyBackSpace:
        ev.code = mokz::KeyCode::BackSpace;
        return ev;
    case kKeyDelete:
    case kKeyKPDelete:
        ev.code = mokz::KeyCode::Delete;
        return ev;
    case kKeyLeft:
    case kKeyKPLeft:
        ev.code = mokz::KeyCode::Left;
        return ev;
    case kKeyRight:
    case kKeyKPRight:
        ev.code = mokz::KeyCode::Right;
        return ev;
    case kKeyUp:
    case kKeyKPUp:
        ev.code = mokz::KeyCode::Up;
        return ev;
    case kKeyDown:
    case kKeyKPDown:
        ev.code = mokz::KeyCode::Down;
        return ev;
    case kKeyPageUp:
    case kKeyKPPageUp:
        ev.code = mokz::KeyCode::PageUp;
        return ev;
    case kKeyPageDown:
    case kKeyKPPageDown:
        ev.code = mokz::KeyCode::PageDown;
        return ev;
    case kKeyF6:
        ev.code = mokz::KeyCode::F6;
        return ev;
    case kKeyF7:
        ev.code = mokz::KeyCode::F7;
        return ev;
    case kKeyF8:
        ev.code = mokz::KeyCode::F8;
        return ev;
    case kKeyF9:
        ev.code = mokz::KeyCode::F9;
        return ev;
    case kKeyF10:
        ev.code = mokz::KeyCode::F10;
        return ev;
    case kKeyKPSubtract:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '-';
        return ev;
    case kKeyKPDecimal:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '.';
        return ev;
    case kKeyKPDivide:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '/';
        return ev;
    case kKeyKPMultiply:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '*';
        return ev;
    case kKeyKPAdd:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '+';
        return ev;
    // mokz::KeyCode に存在しない Home/End および IME 切替トグルキーは非消費としてアプリ・IBus へ透過
    case kKeyHome:
    case kKeyKPHome:
    case kKeyEnd:
    case kKeyKPEnd:
    case kKeyZenkakuHankaku:
    case kKeyKanji:
    case kKeyMuhenkan:
    case kKeyHenkan:
    case kKeyHiragana:
    case kKeyKatakana:
    case kKeyHiraganaKatakana:
    case kKeyEisuShift:
    case kKeyEisuToggle:
        return mokz::KeyEvent{};
    default:
        break;
    }

    if (keyval >= kKeyKP0 && keyval <= kKeyKP9) {
        const char digit = static_cast<char>('0' + (keyval - kKeyKP0));
        if (tabHeld && !ev.hasShift() && !ev.hasCtrl() && !ev.hasAlt() &&
            digit >= '1' && digit <= '9') {
            ev.modifiers |= mokz::KeyMod_Tab;
        }
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = digit;
        return ev;
    }

    // 印字可能 ASCII (0x21..0x7E; 0x20 は kKeySpace で処理済み)
    if (keyval >= 0x21u && keyval <= 0x7Eu) {
        const char ch = static_cast<char>(keyval);
        if (tabHeld && !ev.hasShift() && !ev.hasCtrl() && !ev.hasAlt() &&
            ch >= '1' && ch <= '9') {
            ev.modifiers |= mokz::KeyMod_Tab;
        }
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = ch;
        return ev;
    }

    return mokz::KeyEvent{};
}

PreeditLayout buildPreeditLayout(const mokz::SessionOutput& out) {
    PreeditLayout layout;
    std::size_t totalBytes = 0;
    for (const auto& seg : out.preeditSegments) {
        totalBytes += seg.text.size();
    }
    layout.text.reserve(totalBytes);
    layout.spans.reserve(out.preeditSegments.size());

    std::uint32_t charOffset = 0;
    for (const auto& seg : out.preeditSegments) {
        if (seg.text.empty()) continue;
        layout.text.append(seg.text);
        const std::uint32_t segChars =
            static_cast<std::uint32_t>(mokz::KanaUtils::countUtf8Chars(seg.text));
        if (segChars > 0) {
            layout.spans.push_back({charOffset, charOffset + segChars, seg.style});
            charOffset += segChars;
        }
    }
    layout.totalChars = charOffset;

    if (layout.text.empty()) {
        layout.cursorChar = 0;
        layout.showCaret  = false;
        return layout;
    }

    // Issue #19 精緻化 (MS-IME 準拠 3 段階遷移):
    // - フェーズ 2 (CONVERT_STAGE2 かつ候補窓非表示): 縦棒キャレット非表示 (showCaret = false) とし、
    //   先頭位置 (0) へキャレットが出ないよう末尾位置へ寄せる。
    // - フェーズ 1 (INPUTTING) / フェーズ 3 (CONVERT_STAGE2 かつ候補窓表示):
    //   MokzSession が返す preeditCursorByte (cursor_char_pos_ 同期済み) を縦棒キャレット文字位置として渡す。
    if (out.mode == mokz::ImeMode::CONVERT_STAGE2 && !out.candidates.visible) {
        layout.showCaret  = false;
        layout.cursorChar = layout.totalChars;
        return layout;
    }

    layout.showCaret = true;
    std::size_t targetByte = static_cast<std::size_t>(
        std::clamp(out.preeditCursorByte, 0, static_cast<int>(layout.text.size())));
    while (targetByte > 0 &&
           (static_cast<unsigned char>(layout.text[targetByte]) & 0xC0u) == 0x80u) {
        --targetByte;
    }
    layout.cursorChar = static_cast<std::uint32_t>(
        mokz::KanaUtils::countUtf8Chars(std::string_view(layout.text).substr(0, targetByte)));
    return layout;
}

std::filesystem::path resolveSystemDataDir() {
    std::vector<std::filesystem::path> candidates;

    const char* envDataDir = std::getenv("MOKZ_DATA_DIR");
    if (envDataDir && *envDataDir) {
        candidates.emplace_back(envDataDir);
    }

    // frontends/fcitx5 と統一した最優先既定パス (/usr/share/fcitx5/mokz)
    const auto fcitxDefault = mokz::platform::defaultSystemDataDir();
    if (!fcitxDefault.empty()) {
        candidates.push_back(fcitxDefault);
    }

    // XDG_DATA_HOME / $HOME/.local/share 配下
    const char* xdgDataHome = std::getenv("XDG_DATA_HOME");
    if (xdgDataHome && *xdgDataHome) {
        const std::filesystem::path homeData(xdgDataHome);
        candidates.push_back(homeData / "fcitx5" / "mokz");
        candidates.push_back(homeData / "mokz");
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path homeData = std::filesystem::path(home) / ".local" / "share";
        candidates.push_back(homeData / "fcitx5" / "mokz");
        candidates.push_back(homeData / "mokz");
    }

    // XDG_DATA_DIRS 配下
    const char* xdgDataDirs = std::getenv("XDG_DATA_DIRS");
    if (xdgDataDirs && *xdgDataDirs) {
        appendSplitPaths(xdgDataDirs, candidates);
    } else {
        appendSplitPaths("/usr/local/share:/usr/share", candidates);
    }

    // 最終フォールバック
    candidates.emplace_back("/usr/local/share/fcitx5/mokz");
    candidates.emplace_back("/usr/local/share/mokz");
    candidates.emplace_back("/usr/share/mokz");

    for (const auto& dir : candidates) {
        if (hasCoreEngineAssets(dir)) {
            return dir;
        }
    }

    if (envDataDir && *envDataDir) {
        return std::filesystem::path(envDataDir);
    }
    return fcitxDefault;
}

std::filesystem::path resolveUserDataDir() {
    const char* envUserDir = std::getenv("MOKZ_USER_DATA_DIR");
    if (envUserDir && *envUserDir) {
        return std::filesystem::path(envUserDir);
    }

    const auto fcitxDefault = mokz::platform::defaultUserDataDir();
    if (!fcitxDefault.empty()) {
        return fcitxDefault;
    }

    const char* xdgDataHome = std::getenv("XDG_DATA_HOME");
    if (xdgDataHome && *xdgDataHome) {
        return std::filesystem::path(xdgDataHome) / "fcitx5" / "mokz";
    }

    return {};
}

} // namespace mokz::ibus_fe
