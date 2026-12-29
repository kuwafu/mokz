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
#include <fcitx/surroundingtext.h>
#include <fcitx-config/configuration.h>
#include <fcitx-config/enum.h>
#include <fcitx-config/option.h>
#include <fcitx-config/rawconfig.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "mokz/config/mokz_config.hpp"

#include "mokz/engine_runtime.hpp"
#include "mokz/input/kana_utils.hpp"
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

    // Super (Mod4) / Hyper / Meta 修飾付きショートカットは常にデスクトップ・アプリへ透過（Windows / IBus パリティ）
    constexpr unsigned long long kSuperHyperMask =
        static_cast<unsigned long long>(fcitx::KeyState::Super) |
        static_cast<unsigned long long>(fcitx::KeyState::Super2) |
        static_cast<unsigned long long>(fcitx::KeyState::Hyper) |
        static_cast<unsigned long long>(fcitx::KeyState::Hyper2) |
        static_cast<unsigned long long>(fcitx::KeyState::Meta);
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
    case FcitxKey_Henkan:
        ev.code = mokz::KeyCode::Convert;
        return ev;
    case FcitxKey_Muhenkan:
        ev.code = mokz::KeyCode::NonConvert;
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

namespace fcitx {

enum class MokzKeymapProfile { Mozc, MsIme };
FCITX_CONFIG_ENUM_NAME(MokzKeymapProfile, "mozc", "msime")

struct MokzKeymapProfileAnnotation {
    bool skipDescription() const { return false; }
    bool skipSave() const { return false; }
    void dumpDescription(RawConfig& config) const {
        config.setValueByPath("IsEnum", "True");
        config.setValueByPath("EnumI18n/0", "Mozc (default)");
        config.setValueByPath("EnumI18n/1", "MS-IME");
    }
};

// fcitx5-configtool 連携用スキーマ（正本は config.ini 1 枚のみ。conf/mokz.conf へは保存しない）。
// Windows 初期設定 / mokz_settings と対称の 5 項目を公開し、commit_on_segment_move 等の
// 非表示・未知キーは setConfig() 時に updateConfigFileAtomically() で温存する。
// 親トグル (user_dict / learning) OFF 時も子トグル値は非破壊のまま保持され、実行時は親 OFF が優先される。
FCITX_CONFIGURATION(
    MokzAddonConfig,
    OptionWithAnnotation<MokzKeymapProfile, MokzKeymapProfileAnnotation> profile{
        this, "profile", "Keymap Profile", MokzKeymapProfile::Mozc};
    Option<bool> userDict{
        this, "user_dict", "User Dictionary (user_dict.tsv)", true};
    Option<bool> userDictRescore{
        this, "user_dict_rescore", "Apply User Dictionary to Rescoring (user_dict_rescore)", true};
    Option<bool> learning{
        this, "learning", "Learning History", true};
    Option<bool> learningRescore{
        this, "learning_rescore", "Apply Learning History to Rescoring (learning_rescore)", true};);

} // namespace fcitx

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
            const auto historyWarnings = runtime_->history().lastLoadWarnings();
            syncUiConfigFromMokz(runtime_->config());
            FCITX_INFO() << "[MokzAddon] config loaded: " << runtime_->formatConfigSummary()
                         << " warnings="
                         << (configWarnings.size() + userDictWarnings.size() + historyWarnings.size());
            for (const auto& w : configWarnings) {
                FCITX_WARN() << "[MokzAddon] " << w;
            }
            for (const auto& w : userDictWarnings) {
                FCITX_WARN() << "[MokzAddon] " << w;
            }
            for (const auto& w : historyWarnings) {
                FCITX_WARN() << "[MokzAddon] [history] " << w;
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

    const fcitx::Configuration* getConfig() const override try {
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
            syncUiConfigFromMokz(runtime_->config());
        }
        return &uiConfig_;
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in getConfig firewall: " << e.what();
        return &uiConfig_;
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in getConfig firewall.";
        return &uiConfig_;
    }

    void setConfig(const fcitx::RawConfig& raw) override try {
        if (!runtime_) {
            return;
        }
        mokz::ConfigPatch patch;
        bool hasInvalid = false;

        if (const auto node = raw.get("profile")) {
            if (const auto parsed = mokz::parseProfileValue(node->value())) {
                patch.profile = *parsed;
            } else {
                hasInvalid = true;
                FCITX_WARN() << "[MokzAddon] Ignoring invalid profile value in setConfig: '"
                             << node->value() << "'";
            }
        }
        if (const auto node = raw.get("user_dict")) {
            if (const auto parsed = mokz::parseIniBoolValue(node->value())) {
                patch.userDict = *parsed;
            } else {
                hasInvalid = true;
                FCITX_WARN() << "[MokzAddon] Ignoring invalid user_dict value in setConfig: '"
                             << node->value() << "'";
            }
        }
        if (const auto node = raw.get("user_dict_rescore")) {
            if (const auto parsed = mokz::parseIniBoolValue(node->value())) {
                patch.userDictRescore = *parsed;
            } else {
                hasInvalid = true;
                FCITX_WARN() << "[MokzAddon] Ignoring invalid user_dict_rescore value in setConfig: '"
                             << node->value() << "'";
            }
        }
        if (const auto node = raw.get("learning")) {
            if (const auto parsed = mokz::parseIniBoolValue(node->value())) {
                patch.learning = *parsed;
            } else {
                hasInvalid = true;
                FCITX_WARN() << "[MokzAddon] Ignoring invalid learning value in setConfig: '"
                             << node->value() << "'";
            }
        }
        if (const auto node = raw.get("learning_rescore")) {
            if (const auto parsed = mokz::parseIniBoolValue(node->value())) {
                patch.learningRescore = *parsed;
            } else {
                hasInvalid = true;
                FCITX_WARN() << "[MokzAddon] Ignoring invalid learning_rescore value in setConfig: '"
                             << node->value() << "'";
            }
        }

        if (patch.empty()) {
            if (hasInvalid) {
                FCITX_WARN() << "[MokzAddon] setConfig contained no valid settings; config.ini unchanged";
            }
            syncUiConfigFromMokz(runtime_->config());
            return;
        }

        const auto configPath = mokz::resolveDefaultConfigPath();
        std::string writeError;
        if (!mokz::updateConfigFileAtomically(configPath, patch, &writeError)) {
            FCITX_ERROR() << "[MokzAddon] Failed to save config.ini (" << configPath.string()
                          << "): " << writeError;
            syncUiConfigFromMokz(runtime_->config());
            return;
        }

        reloadFromDiskAndSync(false);
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in setConfig firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in setConfig firewall.";
    }

    void reloadConfig() override try {
        reloadFromDiskAndSync(true);
    } catch (const std::exception& e) {
        FCITX_ERROR() << "[MokzAddon] Exception caught in reloadConfig firewall: " << e.what();
    } catch (...) {
        FCITX_ERROR() << "[MokzAddon] Unknown exception caught in reloadConfig firewall.";
    }

    const fcitx::Configuration* getConfigForInputMethod(
        const fcitx::InputMethodEntry&) const override {
        return getConfig();
    }

    void setConfigForInputMethod(
        const fcitx::InputMethodEntry&, const fcitx::RawConfig& raw) override {
        setConfig(raw);
    }

    std::vector<fcitx::InputMethodEntry> listInputMethods() override {
        std::vector<fcitx::InputMethodEntry> entries;
        entries.emplace_back("mokz", "Mokz", "ja", "mokz")
               .setLabel("あ")
               .setIcon("mokz");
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
                state->session().setCommitOnSegmentMove(runtime_->config().commitOnSegmentMove);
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
            state->session().setCommitOnSegmentMove(runtime_->config().commitOnSegmentMove);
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
            state->session().setCommitOnSegmentMove(runtime_->config().commitOnSegmentMove);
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

        const auto rawKey = event.rawKey();
        const auto rawSym = rawKey.sym();
        const auto rawStates = static_cast<unsigned long long>(rawKey.states());
        constexpr unsigned long long kTabBlockingMask =
            static_cast<unsigned long long>(fcitx::KeyState::SimpleMask) |
            static_cast<unsigned long long>(fcitx::KeyState::Hyper2);
        const bool isTabSym = (rawSym == FcitxKey_Tab || rawSym == FcitxKey_KP_Tab ||
                               rawSym == FcitxKey_ISO_Left_Tab);
        const bool isDigit1To9 = (rawSym >= '1' && rawSym <= '9') ||
                                 (rawSym >= FcitxKey_KP_1 && rawSym <= FcitxKey_KP_9);
        state->tabHeld = mokz::nextTabHeldState(state->tabHeld, {
            event.isRelease(),
            isTabSym,
            rawSym == FcitxKey_ISO_Left_Tab,
            rawKey.isModifier(),
            isDigit1To9,
            (rawStates & kTabBlockingMask) != 0,
        });
        if (event.isRelease()) {
            return;
        }

        // rawKey を参照し、Shift+英字を正規化前に確実に捕捉する
        const mokz::KeyEvent coreEv = translateFcitxKey(rawKey, state->tabHeld);
        if (coreEv.code == mokz::KeyCode::Unknown) {
            // #47: Super+* / F1..F5 等の非修飾未対応キーでも IDLE の単発 Undo をクリア（Windows TSF と統一）
            if (!state->session().hasComposition() && !event.rawKey().isModifier()) {
                state->session().clearLastCommit();
            }
            return;
        }

        const bool expectedConsume = state->session().wouldConsume(coreEv);
        const auto out = state->session().handleKeyEvent(coreEv);
        if (expectedConsume != out.consumed) {
            FCITX_WARN() << "[MokzAddon] wouldConsume mismatch: expected="
                         << expectedConsume << " actual=" << out.consumed;
        }
        if (out.consumed) {
            if (out.undoCommit.active) {
                // #46: 周囲削除成功時のみ recordUndo を確定してキーを消費し、
                //      失敗時は負フィードバック記録もキー握りつぶしも行わずホストへ素通しする。
                if (tryDeleteSurroundingForUndo(ic, out.undoCommit)) {
                    state->session().confirmUndoCommit();
                    renderOutput(ic, out);
                    event.filterAndAccept();
                } else {
                    state->session().abortUndoCommit();
                }
            } else {
                renderOutput(ic, out);
                event.filterAndAccept();
            }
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

    void syncUiConfigFromMokz(const mokz::MokzConfig& cfg) const {
        uiConfig_.profile.setValue(
            cfg.profile == mokz::KeymapProfile::MsIme
                ? fcitx::MokzKeymapProfile::MsIme
                : fcitx::MokzKeymapProfile::Mozc);
        uiConfig_.userDict.setValue(cfg.userDict);
        uiConfig_.userDictRescore.setValue(cfg.userDictRescore);
        uiConfig_.learning.setValue(cfg.learning);
        uiConfig_.learningRescore.setValue(cfg.learningRescore);
    }

    void syncIdleSessionsProfile() {
        if (!instance_ || !runtime_ || !propertyRegistered_) {
            return;
        }
        const auto profile      = runtime_->activeProfile();
        const bool commitOnMove = runtime_->config().commitOnSegmentMove;
        instance_->inputContextManager().foreach([this, profile, commitOnMove](fcitx::InputContext* ic) {
            if (auto* state = stateFor(ic)) {
                if (!state->session().hasComposition()) {
                    state->session().setProfile(profile);
                    state->session().setCommitOnSegmentMove(commitOnMove);
                }
            }
            return true;
        });
    }

    static bool tryDeleteSurroundingForUndo(fcitx::InputContext* ic,
                                            const mokz::UndoCommitRequest& req) {
        if (!ic || !req.active || req.utf8Chars == 0u || req.expectedText.empty()) {
            return false;
        }
        if (!ic->capabilityFlags().test(fcitx::CapabilityFlag::SurroundingText)) {
            return false;
        }
        const auto& st = ic->surroundingText();
        if (!st.isValid() || st.cursor() != st.anchor() || st.cursor() < req.utf8Chars) {
            return false;
        }
        const std::string& text = st.text();
        const std::size_t totalChars = mokz::KanaUtils::countUtf8Chars(text);
        if (st.cursor() > totalChars) {
            return false;
        }
        const int startChar = static_cast<int>(st.cursor() - req.utf8Chars);
        const std::string actual = mokz::KanaUtils::substrByUtf8Char(
            text, startChar, static_cast<int>(req.utf8Chars));
        if (actual != req.expectedText) {
            return false;
        }
        ic->deleteSurroundingText(
            -static_cast<int>(req.utf8Chars), static_cast<unsigned int>(req.utf8Chars));
        return true;
    }

    void reloadFromDiskAndSync(bool reloadUserDictAlways) {
        if (!runtime_) {
            return;
        }
        const bool prevUserDict = runtime_->userDictEnabled();
        const bool prevLearning = runtime_->learningEnabled();
        const auto configPath   = mokz::resolveDefaultConfigPath();
        auto warnings           = runtime_->loadAndApplyConfigFile(configPath);
        if (!prevLearning && runtime_->learningEnabled()) {
            auto histWarnings = runtime_->history().lastLoadWarnings();
            warnings.insert(warnings.end(),
                            std::make_move_iterator(histWarnings.begin()),
                            std::make_move_iterator(histWarnings.end()));
        }
        if (runtime_->userDictEnabled() && (reloadUserDictAlways || !prevUserDict)) {
            auto udWarnings = runtime_->loadUserDictFile();
            warnings.insert(warnings.end(),
                            std::make_move_iterator(udWarnings.begin()),
                            std::make_move_iterator(udWarnings.end()));
        }
        syncUiConfigFromMokz(runtime_->config());
        syncIdleSessionsProfile();
        FCITX_INFO() << "[MokzAddon] config reloaded: " << runtime_->formatConfigSummary()
                     << " warnings=" << warnings.size();
        for (const auto& w : warnings) {
            FCITX_WARN() << "[MokzAddon] " << w;
        }
    }

    void renderOutput(fcitx::InputContext* ic, const mokz::SessionOutput& out) {
        mokz::fcitx5_ui::PreeditRenderer::renderSessionOutput(ic, out, makeSelectCallback());
    }

    fcitx::Instance*                     instance_ = nullptr;
    std::shared_ptr<mokz::EngineRuntime> runtime_;
    fcitx::FactoryFor<MokzIcState>       factory_;
    bool                                 propertyRegistered_ = false;
    std::shared_ptr<AddonLifetimeRef>    aliveRef_;
    mutable fcitx::MokzAddonConfig       uiConfig_;
};

class MokzAddonFactory : public fcitx::AddonFactory {
    fcitx::AddonInstance* create(fcitx::AddonManager* manager) override {
        return new MokzAddon(manager);
    }
};

FCITX_ADDON_FACTORY(MokzAddonFactory);
