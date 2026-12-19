#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/inputpanel.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string_view>
#include <vector>

#include "mokz/engine_runtime.hpp"
#include "mokz/platform/storage_paths.hpp"
#include "mokz/session/mokz_session.hpp"
#include "preedit_renderer.hpp"

namespace {

bool hasCoreEngineAssets(const std::filesystem::path& dir) noexcept {
    if (dir.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / "dict.bin", ec) &&
           std::filesystem::is_regular_file(dir / "kenlm.binary", ec) &&
           std::filesystem::is_regular_file(dir / "reranker.bin", ec);
}

std::filesystem::path resolveFcitxSystemDataDir() {
    std::vector<std::filesystem::path> candidates;
    if (const char* envDir = std::getenv("MOKZ_DATA_DIR"); envDir && *envDir) {
        candidates.emplace_back(envDir);
    }
    const auto fcitxDefault = mokz::platform::defaultSystemDataDir();
    if (!fcitxDefault.empty()) {
        candidates.push_back(fcitxDefault);
    }
    if (const char* xdgHome = std::getenv("XDG_DATA_HOME"); xdgHome && *xdgHome) {
        const std::filesystem::path base(xdgHome);
        candidates.push_back(base / "fcitx5" / "mokz");
        candidates.push_back(base / "mokz");
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path base = std::filesystem::path(home) / ".local" / "share";
        candidates.push_back(base / "fcitx5" / "mokz");
        candidates.push_back(base / "mokz");
    }
    candidates.emplace_back("/usr/local/share/fcitx5/mokz");
    candidates.emplace_back("/usr/local/share/mokz");
    candidates.emplace_back("/usr/share/mokz");

    for (const auto& dir : candidates) {
        if (hasCoreEngineAssets(dir)) {
            return dir;
        }
    }
    if (const char* envDir = std::getenv("MOKZ_DATA_DIR"); envDir && *envDir) {
        return std::filesystem::path(envDir);
    }
    return fcitxDefault;
}

mokz::KeyEvent translateFcitxKey(const fcitx::Key& rawKey, bool tabHeld) noexcept {
    mokz::KeyEvent ev;
    const auto sym    = rawKey.sym();
    const auto states = static_cast<unsigned long long>(rawKey.states());

    // Super (Mod4) / Hyper 修飾付きショートカットは常にデスクトップ・アプリへ透過（Windows / IBus パリティ）
    constexpr unsigned long long kSuperHyperMask =
        static_cast<unsigned long long>(fcitx::KeyState::Super) |
        static_cast<unsigned long long>(fcitx::KeyState::Super2) |
        static_cast<unsigned long long>(fcitx::KeyState::Hyper) |
        static_cast<unsigned long long>(fcitx::KeyState::Hyper2);
    if ((states & kSuperHyperMask) != 0) {
        return ev;
    }

    if ((states & static_cast<unsigned long long>(fcitx::KeyState::Shift)) != 0) {
        ev.modifiers |= mokz::KeyMod_Shift;
    }
    if ((states & static_cast<unsigned long long>(fcitx::KeyState::Ctrl)) != 0) {
        ev.modifiers |= mokz::KeyMod_Ctrl;
    }
    if ((states & static_cast<unsigned long long>(fcitx::KeyState::Alt)) != 0) {
        ev.modifiers |= mokz::KeyMod_Alt;
    }

    switch (sym) {
    case FcitxKey_space:
    case FcitxKey_KP_Space:
        ev.code = mokz::KeyCode::Space;
        return ev;
    case FcitxKey_Return:
    case FcitxKey_KP_Enter:
        ev.code = mokz::KeyCode::Enter;
        return ev;
    case FcitxKey_Tab:
    case FcitxKey_KP_Tab:
        ev.code = mokz::KeyCode::Tab;
        return ev;
    case FcitxKey_ISO_Left_Tab:
        ev.code = mokz::KeyCode::Tab;
        ev.modifiers |= mokz::KeyMod_Shift;
        return ev;
    case FcitxKey_Escape:
        ev.code = mokz::KeyCode::Escape;
        return ev;
    case FcitxKey_BackSpace:
        ev.code = mokz::KeyCode::BackSpace;
        return ev;
    case FcitxKey_Delete:
    case FcitxKey_KP_Delete:
        ev.code = mokz::KeyCode::Delete;
        return ev;
    case FcitxKey_Left:
    case FcitxKey_KP_Left:
        ev.code = mokz::KeyCode::Left;
        return ev;
    case FcitxKey_Right:
    case FcitxKey_KP_Right:
        ev.code = mokz::KeyCode::Right;
        return ev;
    case FcitxKey_Up:
    case FcitxKey_KP_Up:
        ev.code = mokz::KeyCode::Up;
        return ev;
    case FcitxKey_Down:
    case FcitxKey_KP_Down:
        ev.code = mokz::KeyCode::Down;
        return ev;
    case FcitxKey_Page_Up:
    case FcitxKey_KP_Page_Up:
        ev.code = mokz::KeyCode::PageUp;
        return ev;
    case FcitxKey_Page_Down:
    case FcitxKey_KP_Page_Down:
        ev.code = mokz::KeyCode::PageDown;
        return ev;
    case FcitxKey_F6:
        ev.code = mokz::KeyCode::F6;
        return ev;
    case FcitxKey_F7:
        ev.code = mokz::KeyCode::F7;
        return ev;
    case FcitxKey_F8:
        ev.code = mokz::KeyCode::F8;
        return ev;
    case FcitxKey_F9:
        ev.code = mokz::KeyCode::F9;
        return ev;
    case FcitxKey_F10:
        ev.code = mokz::KeyCode::F10;
        return ev;
    case FcitxKey_KP_Subtract:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '-';
        return ev;
    case FcitxKey_KP_Decimal:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '.';
        return ev;
    case FcitxKey_KP_Divide:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '/';
        return ev;
    case FcitxKey_KP_Multiply:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '*';
        return ev;
    case FcitxKey_KP_Add:
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = '+';
        return ev;
    default:
        break;
    }

    if (sym >= FcitxKey_KP_0 && sym <= FcitxKey_KP_9) {
        const char digit = static_cast<char>('0' + (sym - FcitxKey_KP_0));
        // Issue #14 パリティ: Tab 同時押し中の 1..9 のみ KeyMod_Tab を付与して候補番号選択
        if (tabHeld && !ev.hasShift() && !ev.hasCtrl() && !ev.hasAlt() &&
            digit >= '1' && digit <= '9') {
            ev.modifiers |= mokz::KeyMod_Tab;
        }
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = digit;
        return ev;
    }

    if (sym >= 0x20 && sym <= 0x7E) {
        const char ch = static_cast<char>(sym);
        if (tabHeld && !ev.hasShift() && !ev.hasCtrl() && !ev.hasAlt() &&
            ch >= '1' && ch <= '9') {
            ev.modifiers |= mokz::KeyMod_Tab;
        }
        ev.code  = mokz::KeyCode::PrintableAscii;
        ev.ascii = ch;
        return ev;
    }

    return ev;
}

} // namespace

class MokzAddon : public fcitx::InputMethodEngineV2 {
public:
    explicit MokzAddon(fcitx::AddonManager*)
        : session_(runtime_, mokz::FrontendCapabilities::singleColumnList()) {
        if (!runtime_.init(resolveFcitxSystemDataDir(),
                           mokz::platform::defaultUserDataDir())) {
            FCITX_ERROR() << "[MokzAddon] Failed to initialize hp-ime Stage1/Reranker engines";
        }
    }

    ~MokzAddon() override {
        runtime_.saveHistory();
    }

    std::vector<fcitx::InputMethodEntry> listInputMethods() override {
        std::vector<fcitx::InputMethodEntry> entries;
        entries.emplace_back("mokz", "Mokz", "ja", "mokz")
               .setLabel("あ")
               .setIcon("input-keyboard");
        return entries;
    }

    void activate(const fcitx::InputMethodEntry&, fcitx::InputContextEvent&) override {
        tabHeld_ = false;
    }

    void deactivate(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) override {
        tabHeld_ = false;
        auto* ic = event.inputContext();
        const auto out = session_.commitOnDeactivate();
        renderOutput(ic, out);
    }

    void reset(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) override {
        tabHeld_ = false;
        auto* ic = event.inputContext();
        const auto out = session_.reset();
        renderOutput(ic, out);
    }

    void keyEvent(const fcitx::InputMethodEntry&, fcitx::KeyEvent& event) override try {
        const auto rawSym = event.rawKey().sym();
        if (event.isRelease()) {
            if (rawSym == FcitxKey_Tab || rawSym == FcitxKey_KP_Tab ||
                rawSym == FcitxKey_ISO_Left_Tab) {
                tabHeld_ = false;
            }
            return;
        }
        auto* ic = event.inputContext();
        if (!ic) return;

        if (rawSym == FcitxKey_Tab || rawSym == FcitxKey_KP_Tab) {
            tabHeld_ = true;
        }

        // rawKey を参照し、Shift+英字を正規化前に確実に捕捉する
        const mokz::KeyEvent coreEv = translateFcitxKey(event.rawKey(), tabHeld_);
        if (coreEv.code == mokz::KeyCode::Unknown) return;

        const bool expectedConsume = session_.wouldConsume(coreEv);
        const auto out = session_.handleKeyEvent(coreEv);
        if (expectedConsume != out.consumed) {
            FCITX_WARN() << "[MokzAddon] wouldConsume mismatch: expected="
                         << expectedConsume << " actual=" << out.consumed;
        }
        if (out.consumed) {
            renderOutput(ic, out);
            event.filterAndAccept();
        }
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in keyEvent firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in keyEvent firewall.";
    }

private:
    mokz::fcitx5_ui::SuggestWord::SelectCallback makeSelectCallback() {
        return [this](fcitx::InputContext* ic, int index) {
            const auto out = session_.selectCandidate(index);
            if (out.consumed) {
                renderOutput(ic, out);
            }
        };
    }

    void renderOutput(fcitx::InputContext* ic, const mokz::SessionOutput& out) {
        mokz::fcitx5_ui::PreeditRenderer::renderSessionOutput(ic, out, makeSelectCallback());
    }

    mokz::EngineRuntime  runtime_;
    mokz::MokzSession    session_;
    bool                 tabHeld_ = false;
};

class MokzAddonFactory : public fcitx::AddonFactory {
    fcitx::AddonInstance* create(fcitx::AddonManager* manager) override {
        return new MokzAddon(manager);
    }
};

FCITX_ADDON_FACTORY(MokzAddonFactory);
