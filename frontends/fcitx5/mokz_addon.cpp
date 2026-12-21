#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/inputcontextproperty.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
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
    case FcitxKey_Home:
    case FcitxKey_KP_Home:
        ev.code = mokz::KeyCode::Home;
        return ev;
    case FcitxKey_End:
    case FcitxKey_KP_End:
        ev.code = mokz::KeyCode::End;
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

// I-7: InputContext ごとに独立した MokzSession と Tab 押下状態を保持し、
// 入力欄切替時の LeftContextBuffer / 候補状態漏洩を防ぐ。
// 重い EngineRuntime（mmap 辞書・推論モデル）は std::shared_ptr で全 IC 共有しつつ寿命も安全に保証する。
class MokzIcState : public fcitx::InputContextProperty {
public:
    explicit MokzIcState(std::shared_ptr<mokz::EngineRuntime> runtime)
        : runtime_(std::move(runtime)),
          session_(*runtime_, mokz::FrontendCapabilities::singleColumnList()) {}

    mokz::MokzSession& session() noexcept { return session_; }
    bool               tabHeld = false;

private:
    std::shared_ptr<mokz::EngineRuntime> runtime_;
    mokz::MokzSession                    session_;
};

} // namespace

class MokzAddon : public fcitx::InputMethodEngineV2 {
public:
    explicit MokzAddon(fcitx::AddonManager* manager)
        : instance_(manager ? manager->instance() : nullptr),
          runtime_(std::make_shared<mokz::EngineRuntime>()),
          factory_([runtime = runtime_](fcitx::InputContext&) {
              return new MokzIcState(runtime);
          }),
          aliveRef_(std::make_shared<AddonLifetimeRef>(AddonLifetimeRef{this})) {
        try {
            // init() より先に config.ini を明示読込する（未配置時は既定値のまま自動作成しない）
            const auto configWarnings = runtime_->loadAndApplyConfigFile();
            const auto userDataDir    = mokz::platform::defaultUserDataDir();
            if (!runtime_->init(resolveFcitxSystemDataDir(), userDataDir)) {
                FCITX_ERROR() << "[MokzAddon] Failed to initialize hp-ime Stage1/Reranker engines";
            }
            std::vector<std::string> userDictWarnings;
            if (runtime_->userDictEnabled() && !userDataDir.empty()) {
                userDictWarnings = runtime_->loadUserDictFile(userDataDir / "user_dict.tsv");
            }
            FCITX_INFO() << "[MokzAddon] config loaded: " << runtime_->formatConfigSummary()
                         << " warnings=" << (configWarnings.size() + userDictWarnings.size());
            for (const auto& w : configWarnings) {
                FCITX_WARN() << "[MokzAddon] " << w;
            }
            for (const auto& w : userDictWarnings) {
                FCITX_WARN() << "[MokzAddon] " << w;
            }
        } catch (const std::exception& e) {
            FCITX_ERROR() << "[MokzAddon] Exception during EngineRuntime init: " << e.what();
        } catch (...) {
            FCITX_ERROR() << "[MokzAddon] Unknown exception during EngineRuntime init.";
        }

        if (instance_) {
            propertyRegistered_ =
                instance_->inputContextManager().registerProperty("mokzState", &factory_);
            if (!propertyRegistered_) {
                FCITX_ERROR() << "[MokzAddon] Failed to register InputContextProperty 'mokzState'";
            }
        } else {
            FCITX_ERROR() << "[MokzAddon] AddonManager::instance() returned nullptr";
        }
    }

    ~MokzAddon() override {
        // I-7: SuggestWord 側が保持する weak_ptr 経由のコールバックを即座に無効化する
        if (aliveRef_) {
            aliveRef_->addon = nullptr;
            aliveRef_.reset();
        }
        try {
            if (runtime_) {
                runtime_->saveHistory();
            }
        } catch (const std::exception& e) {
            FCITX_ERROR() << "[MokzAddon] Exception caught in ~MokzAddon saveHistory: " << e.what();
        } catch (...) {
            FCITX_ERROR() << "[MokzAddon] Unknown exception caught in ~MokzAddon saveHistory.";
        }
    }

    std::vector<fcitx::InputMethodEntry> listInputMethods() override {
        std::vector<fcitx::InputMethodEntry> entries;
        entries.emplace_back("mokz", "Mokz", "ja", "mokz")
               .setLabel("あ")
               .setIcon("input-keyboard");
        return entries;
    }

    void activate(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) override try {
        if (runtime_) {
            const auto reloadRes = runtime_->reloadConfigAndUserDictIfChanged();
            if (reloadRes.configChanged || reloadRes.userDictChanged) {
                FCITX_INFO() << "[MokzAddon] config reloaded: " << runtime_->formatConfigSummary()
                             << " config_changed=" << (reloadRes.configChanged ? "true" : "false")
                             << " user_dict_changed=" << (reloadRes.userDictChanged ? "true" : "false")
                             << " warnings=" << reloadRes.warnings.size();
                for (const auto& w : reloadRes.warnings) {
                    FCITX_WARN() << "[MokzAddon] " << w;
                }
            }
        }
        if (auto* state = stateFor(event.inputContext())) {
            state->tabHeld = false;
            if (runtime_ && !state->session().hasComposition()) {
                state->session().setProfile(runtime_->activeProfile());
            }
        }
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in activate firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in activate firewall.";
    }

    void deactivate(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) override try {
        auto* ic = event.inputContext();
        auto* state = stateFor(ic);
        if (!state) return;
        state->tabHeld = false;
        const auto out = state->session().commitOnDeactivate();
        renderOutput(ic, out);
        if (runtime_ && !state->session().hasComposition()) {
            state->session().setProfile(runtime_->activeProfile());
        }
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in deactivate firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in deactivate firewall.";
    }

    void reset(const fcitx::InputMethodEntry&, fcitx::InputContextEvent& event) override try {
        auto* ic = event.inputContext();
        auto* state = stateFor(ic);
        if (!state) return;
        state->tabHeld = false;
        const auto out = state->session().reset();
        renderOutput(ic, out);
        if (runtime_ && !state->session().hasComposition()) {
            state->session().setProfile(runtime_->activeProfile());
        }
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in reset firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in reset firewall.";
    }

    void keyEvent(const fcitx::InputMethodEntry&, fcitx::KeyEvent& event) override try {
        auto* ic = event.inputContext();
        auto* state = stateFor(ic);
        if (!state) return;

        const auto rawSym = event.rawKey().sym();
        if (event.isRelease()) {
            if (rawSym == FcitxKey_Tab || rawSym == FcitxKey_KP_Tab ||
                rawSym == FcitxKey_ISO_Left_Tab) {
                state->tabHeld = false;
            }
            return;
        }

        if (rawSym == FcitxKey_Tab || rawSym == FcitxKey_KP_Tab) {
            state->tabHeld = true;
        }

        // rawKey を参照し、Shift+英字を正規化前に確実に捕捉する
        const mokz::KeyEvent coreEv = translateFcitxKey(event.rawKey(), state->tabHeld);
        if (coreEv.code == mokz::KeyCode::Unknown) return;

        const bool expectedConsume = state->session().wouldConsume(coreEv);
        const auto out = state->session().handleKeyEvent(coreEv);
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
    struct AddonLifetimeRef {
        MokzAddon* addon = nullptr;
    };

    MokzIcState* stateFor(fcitx::InputContext* ic) {
        if (!ic || !propertyRegistered_) {
            return nullptr;
        }
        return ic->propertyFor(&factory_);
    }

    void handleCandidateSelect(fcitx::InputContext* ic, int index) try {
        auto* state = stateFor(ic);
        if (!state) return;
        const auto out = state->session().selectCandidate(index);
        if (out.consumed) {
            renderOutput(ic, out);
        }
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in select firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in select firewall.";
    }

    mokz::fcitx5_ui::SuggestWord::SelectCallback makeSelectCallback() {
        // I-7: 生 this ではなく weak_ptr 経由で Addon 生存を検証してから選択処理を実行する
        std::weak_ptr<AddonLifetimeRef> weakRef = aliveRef_;
        return [weakRef = std::move(weakRef)](fcitx::InputContext* ic, int index) {
            const auto ref = weakRef.lock();
            if (!ref || !ref->addon || !ic) {
                return;
            }
            ref->addon->handleCandidateSelect(ic, index);
        };
    }

    void renderOutput(fcitx::InputContext* ic, const mokz::SessionOutput& out) {
        mokz::fcitx5_ui::PreeditRenderer::renderSessionOutput(ic, out, makeSelectCallback());
    }

    fcitx::Instance*                     instance_ = nullptr;
    std::shared_ptr<mokz::EngineRuntime> runtime_;
    fcitx::FactoryFor<MokzIcState>       factory_;
    bool                                 propertyRegistered_ = false;
    std::shared_ptr<AddonLifetimeRef>    aliveRef_;
};

class MokzAddonFactory : public fcitx::AddonFactory {
    fcitx::AddonInstance* create(fcitx::AddonManager* manager) override {
        return new MokzAddon(manager);
    }
};

FCITX_ADDON_FACTORY(MokzAddonFactory);
