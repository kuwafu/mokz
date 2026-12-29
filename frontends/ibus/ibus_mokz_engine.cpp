#include "ibus_mokz_engine.hpp"

#include "key_translator.hpp"
#include "mokz/input/kana_utils.hpp"
#include "mokz/session/mokz_session.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <mutex>
#include <string>

// key_translator.hpp の定数が IBus ヘッダと厳密一致することをコンパイル時検証
static_assert(mokz::ibus_fe::kShiftMask   == static_cast<std::uint32_t>(IBUS_SHIFT_MASK));
static_assert(mokz::ibus_fe::kLockMask    == static_cast<std::uint32_t>(IBUS_LOCK_MASK));
static_assert(mokz::ibus_fe::kControlMask == static_cast<std::uint32_t>(IBUS_CONTROL_MASK));
static_assert(mokz::ibus_fe::kMod1Mask    == static_cast<std::uint32_t>(IBUS_MOD1_MASK));
static_assert(mokz::ibus_fe::kMod3Mask    == static_cast<std::uint32_t>(IBUS_MOD3_MASK));
static_assert(mokz::ibus_fe::kMod4Mask    == static_cast<std::uint32_t>(IBUS_MOD4_MASK));
static_assert(mokz::ibus_fe::kSuperMask   == static_cast<std::uint32_t>(IBUS_SUPER_MASK));
static_assert(mokz::ibus_fe::kHyperMask   == static_cast<std::uint32_t>(IBUS_HYPER_MASK));
static_assert(mokz::ibus_fe::kMetaMask    == static_cast<std::uint32_t>(IBUS_META_MASK));
static_assert(mokz::ibus_fe::kReleaseMask == static_cast<std::uint32_t>(IBUS_RELEASE_MASK));

static_assert(mokz::ibus_fe::kKeySpace          == static_cast<std::uint32_t>(IBUS_KEY_space));
static_assert(mokz::ibus_fe::kKeyBackSpace      == static_cast<std::uint32_t>(IBUS_KEY_BackSpace));
static_assert(mokz::ibus_fe::kKeyTab            == static_cast<std::uint32_t>(IBUS_KEY_Tab));
static_assert(mokz::ibus_fe::kKeyReturn         == static_cast<std::uint32_t>(IBUS_KEY_Return));
static_assert(mokz::ibus_fe::kKeyEscape         == static_cast<std::uint32_t>(IBUS_KEY_Escape));
static_assert(mokz::ibus_fe::kKeyDelete         == static_cast<std::uint32_t>(IBUS_KEY_Delete));
static_assert(mokz::ibus_fe::kKeyHome           == static_cast<std::uint32_t>(IBUS_KEY_Home));
static_assert(mokz::ibus_fe::kKeyLeft           == static_cast<std::uint32_t>(IBUS_KEY_Left));
static_assert(mokz::ibus_fe::kKeyUp             == static_cast<std::uint32_t>(IBUS_KEY_Up));
static_assert(mokz::ibus_fe::kKeyRight          == static_cast<std::uint32_t>(IBUS_KEY_Right));
static_assert(mokz::ibus_fe::kKeyDown           == static_cast<std::uint32_t>(IBUS_KEY_Down));
static_assert(mokz::ibus_fe::kKeyPageUp         == static_cast<std::uint32_t>(IBUS_KEY_Page_Up));
static_assert(mokz::ibus_fe::kKeyPageDown       == static_cast<std::uint32_t>(IBUS_KEY_Page_Down));
static_assert(mokz::ibus_fe::kKeyEnd            == static_cast<std::uint32_t>(IBUS_KEY_End));
static_assert(mokz::ibus_fe::kKeyKPEnter        == static_cast<std::uint32_t>(IBUS_KEY_KP_Enter));
static_assert(mokz::ibus_fe::kKeyKPDelete       == static_cast<std::uint32_t>(IBUS_KEY_KP_Delete));
static_assert(mokz::ibus_fe::kKeyKPPageUp       == static_cast<std::uint32_t>(IBUS_KEY_KP_Page_Up));
static_assert(mokz::ibus_fe::kKeyKPPageDown     == static_cast<std::uint32_t>(IBUS_KEY_KP_Page_Down));
static_assert(mokz::ibus_fe::kKeyKP0            == static_cast<std::uint32_t>(IBUS_KEY_KP_0));
static_assert(mokz::ibus_fe::kKeyKP1            == static_cast<std::uint32_t>(IBUS_KEY_KP_1));
static_assert(mokz::ibus_fe::kKeyKP9            == static_cast<std::uint32_t>(IBUS_KEY_KP_9));
static_assert(mokz::ibus_fe::kKeyF6             == static_cast<std::uint32_t>(IBUS_KEY_F6));
static_assert(mokz::ibus_fe::kKeyF7             == static_cast<std::uint32_t>(IBUS_KEY_F7));
static_assert(mokz::ibus_fe::kKeyF8             == static_cast<std::uint32_t>(IBUS_KEY_F8));
static_assert(mokz::ibus_fe::kKeyF9             == static_cast<std::uint32_t>(IBUS_KEY_F9));
static_assert(mokz::ibus_fe::kKeyF10            == static_cast<std::uint32_t>(IBUS_KEY_F10));
static_assert(mokz::ibus_fe::kKeyISOLeftTab     == static_cast<std::uint32_t>(IBUS_KEY_ISO_Left_Tab));
static_assert(mokz::ibus_fe::kKeyISOLevel3Shift == static_cast<std::uint32_t>(IBUS_KEY_ISO_Level3_Shift));
static_assert(mokz::ibus_fe::kKeyScrollLock     == static_cast<std::uint32_t>(IBUS_KEY_Scroll_Lock));
static_assert(mokz::ibus_fe::kKeyNumLock        == static_cast<std::uint32_t>(IBUS_KEY_Num_Lock));
static_assert(mokz::ibus_fe::kKeyShiftL         == static_cast<std::uint32_t>(IBUS_KEY_Shift_L));
static_assert(mokz::ibus_fe::kKeyHyperR         == static_cast<std::uint32_t>(IBUS_KEY_Hyper_R));
static_assert(mokz::ibus_fe::kKeyZenkakuHankaku == static_cast<std::uint32_t>(IBUS_KEY_Zenkaku_Hankaku));

namespace mokz::ibus_fe {

namespace {

struct SharedRuntimeState {
    std::once_flag      initFlag;
    mokz::EngineRuntime runtime;
    bool                initialized = false;
    bool                enginesOk   = false;
};

SharedRuntimeState& runtimeState() {
    static SharedRuntimeState state;
    return state;
}

} // namespace

bool initSharedEngineRuntime() {
    auto& state = runtimeState();
    std::call_once(state.initFlag, [&state]() {
        try {
            // init() より先に config.ini を明示読込する（未配置時は既定値のまま自動作成しない）
            const auto configWarnings = state.runtime.loadAndApplyConfigFile();
            const auto dataDir        = resolveSystemDataDir();
            const auto userDir        = resolveUserDataDir();
            state.enginesOk   = state.runtime.init(dataDir, userDir);
            state.initialized = true;
            if (!state.enginesOk) {
                g_warning("[ibus-engine-mokz] Failed to load engine assets from '%s' (continuing in fallback mode)",
                          dataDir.c_str());
            }
            std::vector<std::string> userDictWarnings;
            if (state.runtime.userDictEnabled() && !userDir.empty()) {
                userDictWarnings = state.runtime.loadUserDictFile(userDir / "user_dict.tsv");
            }
            const auto historyWarnings = state.runtime.history().lastLoadWarnings();
            const std::string summary = state.runtime.formatConfigSummary();
            g_message("[ibus-engine-mokz] config loaded: %s warnings=%zu",
                      summary.c_str(),
                      configWarnings.size() + userDictWarnings.size() + historyWarnings.size());
            for (const auto& w : configWarnings) {
                g_warning("[ibus-engine-mokz] %s", w.c_str());
            }
            for (const auto& w : userDictWarnings) {
                g_warning("[ibus-engine-mokz] %s", w.c_str());
            }
            for (const auto& w : historyWarnings) {
                g_warning("[ibus-engine-mokz] [history] %s", w.c_str());
            }
        } catch (const std::exception& e) {
            state.enginesOk = false;
            g_warning("[ibus-engine-mokz] Exception during shared runtime init: %s", e.what());
        } catch (...) {
            state.enginesOk = false;
            g_warning("[ibus-engine-mokz] Unknown exception during shared runtime init");
        }
    });
    return state.enginesOk;
}

mokz::EngineRuntime& sharedEngineRuntime() {
    (void)initSharedEngineRuntime();
    return runtimeState().runtime;
}

void shutdownSharedEngineRuntime() {
    try {
        auto& state = runtimeState();
        if (state.initialized) {
            state.runtime.saveHistory();
        }
    } catch (const std::exception& e) {
        g_warning("[ibus-engine-mokz] Exception during shared runtime shutdown: %s", e.what());
    } catch (...) {
        g_warning("[ibus-engine-mokz] Unknown exception during shared runtime shutdown");
    }
}

} // namespace mokz::ibus_fe

struct _IBusMokzEngine {
    IBusEngine         parent;
    mokz::MokzSession* session;
    IBusLookupTable*   table;
    guint              lookup_page_size;
    guint              lookup_cursor_pos;
    gboolean           preedit_visible;
    gboolean           lookup_visible;
    gboolean           aux_visible;
    gboolean           tab_held;
};

struct _IBusMokzEngineClass {
    IBusEngineClass parent;
};

G_DEFINE_TYPE(IBusMokzEngine, ibus_mokz_engine, IBUS_TYPE_ENGINE)

namespace {

constexpr std::array<const char*, 9> kCandidateLabels = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9"
};

// GNOME Adwaita に調和する変換フォーカス文節の強調色
constexpr guint kHighlightBgRgb = 0x3584E4u;
constexpr guint kHighlightFgRgb = 0xFFFFFFu;

void ensureLookupTableLabels(IBusLookupTable* table) {
    if (!table) return;
    if (table->labels && table->labels->len >= kCandidateLabels.size()) {
        return;
    }
    for (guint i = 0; i < static_cast<guint>(kCandidateLabels.size()); ++i) {
        IBusText* label = ibus_text_new_from_static_string(kCandidateLabels[i]);
        ibus_lookup_table_set_label(table, i, label);
    }
}

void hideUiElements(IBusMokzEngine* self) {
    if (!self) return;
    IBusEngine* engine = IBUS_ENGINE(self);
    ibus_engine_hide_preedit_text(engine);
    ibus_engine_hide_lookup_table(engine);
    ibus_engine_hide_auxiliary_text(engine);
    self->preedit_visible = FALSE;
    self->lookup_visible  = FALSE;
    self->aux_visible     = FALSE;
}

void renderSessionOutput(IBusMokzEngine* self, const mokz::SessionOutput& out) {
    if (!self) return;
    IBusEngine* engine = IBUS_ENGINE(self);

    // 1. 確定テキストを最優先で送出してから後続のプレエディットを更新／非表示にする
    if (!out.committedText.empty()) {
        IBusText* commitText = ibus_text_new_from_string(out.committedText.c_str());
        ibus_engine_commit_text(engine, commitText);
    }

    // 2. コンポジションが空ならプレエディット・候補窓・補助テキストをすべて非表示化
    if (!out.hasComposition && out.preeditSegments.empty()) {
        hideUiElements(self);
        return;
    }

    // 3. プレエディット描画（Wayland / GNOME のフォーカス外れ保護のため PREEDIT_COMMIT を使用）
    const mokz::ibus_fe::PreeditLayout layout = mokz::ibus_fe::buildPreeditLayout(out);
    if (layout.text.empty()) {
        ibus_engine_hide_preedit_text(engine);
        self->preedit_visible = FALSE;
    } else {
        IBusText* preeditText = ibus_text_new_from_string(layout.text.c_str());
        IBusAttrList* attrs = ibus_attr_list_new();
        for (const auto& span : layout.spans) {
            if (span.endChar <= span.startChar) continue;
            if (span.style == mokz::PreeditStyle::Highlight) {
                ibus_attr_list_append(
                    attrs,
                    ibus_attribute_new(IBUS_ATTR_TYPE_UNDERLINE,
                                       IBUS_ATTR_UNDERLINE_DOUBLE,
                                       span.startChar,
                                       span.endChar));
                ibus_attr_list_append(
                    attrs,
                    ibus_attribute_new(IBUS_ATTR_TYPE_BACKGROUND,
                                       kHighlightBgRgb,
                                       span.startChar,
                                       span.endChar));
                ibus_attr_list_append(
                    attrs,
                    ibus_attribute_new(IBUS_ATTR_TYPE_FOREGROUND,
                                       kHighlightFgRgb,
                                       span.startChar,
                                       span.endChar));
            } else {
                ibus_attr_list_append(
                    attrs,
                    ibus_attribute_new(IBUS_ATTR_TYPE_UNDERLINE,
                                       IBUS_ATTR_UNDERLINE_SINGLE,
                                       span.startChar,
                                       span.endChar));
            }
        }
        ibus_text_set_attributes(preeditText, attrs);
        // フォーカス喪失・無効化時は engine 側が commitOnDeactivate() で末尾 'n' 等のフラッシュ済み文字列を
        // 明示的に ibus_engine_commit_text() するため、PREEDIT_CLEAR で二重確定と未フラッシュ確定を防ぐ。
        ibus_engine_update_preedit_text_with_mode(
            engine,
            preeditText,
            layout.showCaret ? layout.cursorChar : layout.totalChars,
            TRUE,
            IBUS_ENGINE_PREEDIT_CLEAR);
        self->preedit_visible = TRUE;
    }

    // 4. 候補ウィンドウ（IBusLookupTable）描画
    if (!out.candidates.visible || out.candidates.items.empty() || !self->table) {
        ibus_engine_hide_lookup_table(engine);
        ibus_engine_hide_auxiliary_text(engine);
        self->lookup_visible = FALSE;
        self->aux_visible    = FALSE;
        return;
    }

    const guint pageSize = static_cast<guint>(std::clamp(out.candidates.pageSize, 1, 9));
    const guint totalItems = static_cast<guint>(out.candidates.items.size());
    const guint safeIndex = static_cast<guint>(
        std::clamp(out.candidates.selectedIndex, 0, static_cast<int>(totalItems) - 1));

    ibus_lookup_table_clear(self->table);
    ibus_lookup_table_set_page_size(self->table, pageSize);
    ibus_lookup_table_set_orientation(self->table, IBUS_ORIENTATION_VERTICAL);
    ibus_lookup_table_set_cursor_visible(self->table, TRUE);
    ibus_lookup_table_set_round(self->table, TRUE);
    ensureLookupTableLabels(self->table);

    for (const auto& item : out.candidates.items) {
        IBusText* candText = ibus_text_new_from_string(item.c_str());
        ibus_lookup_table_append_candidate(self->table, candText);
    }
    ibus_lookup_table_set_cursor_pos(self->table, safeIndex);

    self->lookup_page_size  = pageSize;
    self->lookup_cursor_pos = safeIndex;

    ibus_engine_update_lookup_table_fast(engine, self->table, TRUE);
    self->lookup_visible = TRUE;

    const guint totalPages = (totalItems + pageSize - 1u) / pageSize;
    if (totalPages > 1u) {
        const guint currentPage = (safeIndex / pageSize) + 1u;
        const std::string pageInfo =
            std::to_string(currentPage) + "/" + std::to_string(totalPages);
        IBusText* auxText = ibus_text_new_from_string(pageInfo.c_str());
        ibus_engine_update_auxiliary_text(engine, auxText, TRUE);
        self->aux_visible = TRUE;
    } else {
        ibus_engine_hide_auxiliary_text(engine);
        self->aux_visible = FALSE;
    }
}

void dispatchSyntheticKey(IBusMokzEngine* self, mokz::KeyCode code) {
    if (!self || !self->session) return;
    try {
        mokz::KeyEvent ev;
        ev.code = code;
        const auto out = self->session->handleKeyEvent(ev);
        if (out.consumed) {
            renderSessionOutput(self, out);
        }
    } catch (const std::exception& e) {
        g_warning("[ibus-engine-mokz] Exception in synthetic key handler: %s", e.what());
    } catch (...) {
        g_warning("[ibus-engine-mokz] Unknown exception in synthetic key handler");
    }
}

bool tryDeleteSurroundingForUndo(IBusMokzEngine* self, const mokz::UndoCommitRequest& req) {
    if (!self || !req.active || req.utf8Chars == 0u || req.expectedText.empty()) {
        return false;
    }
    IBusEngine* engine = IBUS_ENGINE(self);
    if ((engine->client_capabilities & IBUS_CAP_SURROUNDING_TEXT) == 0u) {
        return false;
    }
    IBusText* stText    = nullptr;
    guint     cursorPos = 0u;
    guint     anchorPos = 0u;
    ibus_engine_get_surrounding_text(engine, &stText, &cursorPos, &anchorPos);
    if (!stText || cursorPos != anchorPos || cursorPos < req.utf8Chars) {
        return false;
    }
    const gchar* raw = ibus_text_get_text(stText);
    if (!raw) {
        return false;
    }
    const std::string_view text(raw);
    const std::size_t totalChars = mokz::KanaUtils::countUtf8Chars(text);
    if (cursorPos > totalChars) {
        return false;
    }
    const int startChar = static_cast<int>(cursorPos - req.utf8Chars);
    const std::string actual = mokz::KanaUtils::substrByUtf8Char(
        text, startChar, static_cast<int>(req.utf8Chars));
    if (actual != req.expectedText) {
        return false;
    }
    // stText は transfer none のため g_object_unref しない
    ibus_engine_delete_surrounding_text(
        engine, -static_cast<gint>(req.utf8Chars), static_cast<guint>(req.utf8Chars));
    return true;
}

gboolean ibus_mokz_engine_process_key_event(IBusEngine* engine,
                                            guint       keyval,
                                            guint       keycode,
                                            guint       state) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (!self || !self->session) return FALSE;
    const bool isRelease = (state & IBUS_RELEASE_MASK) != 0u;
    constexpr std::uint32_t kTabBlockingMask =
        mokz::ibus_fe::kShiftMask |
        mokz::ibus_fe::kControlMask |
        mokz::ibus_fe::kMod1Mask |
        mokz::ibus_fe::kMod3Mask |
        mokz::ibus_fe::kMod4Mask |
        mokz::ibus_fe::kSuperMask |
        mokz::ibus_fe::kHyperMask |
        mokz::ibus_fe::kMetaMask;
    const bool isTabSym = (keyval == IBUS_KEY_Tab || keyval == IBUS_KEY_KP_Tab ||
                           keyval == IBUS_KEY_ISO_Left_Tab);
    const bool isDigit1To9 = (keyval >= '1' && keyval <= '9') ||
                             (keyval >= IBUS_KEY_KP_1 && keyval <= IBUS_KEY_KP_9);
    self->tab_held = mokz::nextTabHeldState(self->tab_held != FALSE, {
        isRelease,
        isTabSym,
        keyval == IBUS_KEY_ISO_Left_Tab,
        mokz::ibus_fe::isPureModifierKeyval(keyval),
        isDigit1To9,
        (state & kTabBlockingMask) != 0u,
    }) ? TRUE : FALSE;
    if (isRelease) {
        return FALSE;
    }

    try {
        const mokz::KeyEvent ev = mokz::ibus_fe::translateIBusKey(
            keyval, keycode, state, self->tab_held != FALSE);
        if (ev.code == mokz::KeyCode::Unknown) {
            // #47: Super+* / F1..F5 等の非修飾未対応キーでも IDLE の単発 Undo をクリア（Windows TSF と統一）
            if (!self->session->hasComposition() && !mokz::ibus_fe::isPureModifierKeyval(keyval)) {
                self->session->clearLastCommit();
            }
            return FALSE;
        }

        const bool expectedConsume = self->session->wouldConsume(ev);
        const mokz::SessionOutput out = self->session->handleKeyEvent(ev);
        if (expectedConsume != out.consumed) {
            g_warning("[ibus-engine-mokz] wouldConsume(%d) != consumed(%d) for keyval=0x%x state=0x%x",
                      expectedConsume ? 1 : 0, out.consumed ? 1 : 0, keyval, state);
        }
        if (out.consumed) {
            if (out.undoCommit.active) {
                // #46: 周囲削除成功時のみ recordUndo を確定してキーを消費し、
                //      失敗時は負フィードバック記録もキー握りつぶしも行わずホストへ素通しする。
                if (tryDeleteSurroundingForUndo(self, out.undoCommit)) {
                    self->session->confirmUndoCommit();
                    renderSessionOutput(self, out);
                    return TRUE;
                }
                self->session->abortUndoCommit();
                return FALSE;
            }
            renderSessionOutput(self, out);
            return TRUE;
        }
        return FALSE;
    } catch (const std::exception& e) {
        g_warning("[ibus-engine-mokz] Exception caught in process_key_event: %s", e.what());
        return FALSE;
    } catch (...) {
        g_warning("[ibus-engine-mokz] Unknown exception caught in process_key_event");
        return FALSE;
    }
}

void refreshSharedConfigAndProfile(IBusMokzEngine* self) {
    auto& runtime = mokz::ibus_fe::sharedEngineRuntime();
    const auto reloadRes = runtime.reloadConfigAndUserDictIfChanged();
    if (reloadRes.configChanged || reloadRes.userDictChanged) {
        const std::string summary = runtime.formatConfigSummary();
        g_message("[ibus-engine-mokz] config reloaded: %s config_changed=%s user_dict_changed=%s warnings=%zu",
                  summary.c_str(),
                  reloadRes.configChanged ? "true" : "false",
                  reloadRes.userDictChanged ? "true" : "false",
                  reloadRes.warnings.size());
        for (const auto& w : reloadRes.warnings) {
            g_warning("[ibus-engine-mokz] %s", w.c_str());
        }
    }
    if (self && self->session && !self->session->hasComposition()) {
        self->session->setProfile(runtime.activeProfile());
        self->session->setCommitOnSegmentMove(runtime.config().commitOnSegmentMove);
    }
}

void ibus_mokz_engine_focus_in(IBusEngine* engine) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (self && self->session) {
        self->tab_held = FALSE;
        try {
            refreshSharedConfigAndProfile(self);
            renderSessionOutput(self, self->session->snapshot(false));
        } catch (const std::exception& e) {
            g_warning("[ibus-engine-mokz] Exception in focus_in: %s", e.what());
        } catch (...) {
            g_warning("[ibus-engine-mokz] Unknown exception in focus_in");
        }
    }
    if (IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->focus_in) {
        IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->focus_in(engine);
    }
}

void ibus_mokz_engine_focus_out(IBusEngine* engine) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (self && self->session) {
        self->tab_held = FALSE;
        try {
            // IBUS_ENGINE_PREEDIT_CLEAR と対で使い、末尾 'n' 等のフラッシュ済み文字列を
            // 二重確定なしで明示コミットしてから UI を閉じる（Fcitx5 / Windows TSF と統一）。
            const auto out = self->session->commitOnDeactivate();
            renderSessionOutput(self, out);
            if (!self->session->hasComposition()) {
                auto& rt = mokz::ibus_fe::sharedEngineRuntime();
                self->session->setProfile(rt.activeProfile());
                self->session->setCommitOnSegmentMove(rt.config().commitOnSegmentMove);
            }
        } catch (const std::exception& e) {
            g_warning("[ibus-engine-mokz] Exception in focus_out: %s", e.what());
        } catch (...) {
            g_warning("[ibus-engine-mokz] Unknown exception in focus_out");
        }
    }
    if (IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->focus_out) {
        IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->focus_out(engine);
    }
}

void ibus_mokz_engine_reset(IBusEngine* engine) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (self && self->session) {
        self->tab_held = FALSE;
        try {
            const auto out = self->session->reset();
            renderSessionOutput(self, out);
            if (!self->session->hasComposition()) {
                auto& rt = mokz::ibus_fe::sharedEngineRuntime();
                self->session->setProfile(rt.activeProfile());
                self->session->setCommitOnSegmentMove(rt.config().commitOnSegmentMove);
            }
        } catch (const std::exception& e) {
            g_warning("[ibus-engine-mokz] Exception in reset: %s", e.what());
        } catch (...) {
            g_warning("[ibus-engine-mokz] Unknown exception in reset");
        }
    }
    if (IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->reset) {
        IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->reset(engine);
    }
}

void ibus_mokz_engine_enable(IBusEngine* engine) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (self && self->session) {
        self->tab_held = FALSE;
        try {
            refreshSharedConfigAndProfile(self);
        } catch (const std::exception& e) {
            g_warning("[ibus-engine-mokz] Exception in enable: %s", e.what());
        } catch (...) {
            g_warning("[ibus-engine-mokz] Unknown exception in enable");
        }
    }
    if (IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->enable) {
        IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->enable(engine);
    }
}

void ibus_mokz_engine_disable(IBusEngine* engine) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (self && self->session) {
        self->tab_held = FALSE;
        try {
            const auto out = self->session->commitOnDeactivate();
            renderSessionOutput(self, out);
            if (!self->session->hasComposition()) {
                auto& rt = mokz::ibus_fe::sharedEngineRuntime();
                self->session->setProfile(rt.activeProfile());
                self->session->setCommitOnSegmentMove(rt.config().commitOnSegmentMove);
            }
        } catch (const std::exception& e) {
            g_warning("[ibus-engine-mokz] Exception in disable: %s", e.what());
        } catch (...) {
            g_warning("[ibus-engine-mokz] Unknown exception in disable");
        }
    }
    if (IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->disable) {
        IBUS_ENGINE_CLASS(ibus_mokz_engine_parent_class)->disable(engine);
    }
}

void ibus_mokz_engine_page_up(IBusEngine* engine) {
    dispatchSyntheticKey(IBUS_MOKZ_ENGINE(engine), mokz::KeyCode::PageUp);
}

void ibus_mokz_engine_page_down(IBusEngine* engine) {
    dispatchSyntheticKey(IBUS_MOKZ_ENGINE(engine), mokz::KeyCode::PageDown);
}

void ibus_mokz_engine_cursor_up(IBusEngine* engine) {
    dispatchSyntheticKey(IBUS_MOKZ_ENGINE(engine), mokz::KeyCode::Up);
}

void ibus_mokz_engine_cursor_down(IBusEngine* engine) {
    dispatchSyntheticKey(IBUS_MOKZ_ENGINE(engine), mokz::KeyCode::Down);
}

void ibus_mokz_engine_candidate_clicked(IBusEngine* engine,
                                        guint       index,
                                        guint       button,
                                        guint       state) {
    (void)state;
    if (button != 1u && button != 0u) return;

    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(engine);
    if (!self || !self->session) return;

    try {
        const auto globalIndex = mokz::ibus_fe::resolveCandidateClickIndex(
            self->lookup_page_size, self->lookup_cursor_pos, index);
        if (!globalIndex.has_value()) {
            return;
        }
        const auto out = self->session->selectCandidate(*globalIndex);
        if (out.consumed) {
            renderSessionOutput(self, out);
        }
    } catch (const std::exception& e) {
        g_warning("[ibus-engine-mokz] Exception in candidate_clicked: %s", e.what());
    } catch (...) {
        g_warning("[ibus-engine-mokz] Unknown exception in candidate_clicked");
    }
}

void ibus_mokz_engine_destroy(IBusObject* object) {
    IBusMokzEngine* self = IBUS_MOKZ_ENGINE(object);
    if (self) {
        delete self->session;
        self->session = nullptr;
        g_clear_object(&self->table);
    }
    if (IBUS_OBJECT_CLASS(ibus_mokz_engine_parent_class)->destroy) {
        IBUS_OBJECT_CLASS(ibus_mokz_engine_parent_class)->destroy(object);
    }
}

} // namespace

static void ibus_mokz_engine_class_init(IBusMokzEngineClass* klass) {
    IBusObjectClass* ibus_object_class = IBUS_OBJECT_CLASS(klass);
    ibus_object_class->destroy         = ibus_mokz_engine_destroy;

    IBusEngineClass* engine_class   = IBUS_ENGINE_CLASS(klass);
    engine_class->process_key_event = ibus_mokz_engine_process_key_event;
    engine_class->focus_in          = ibus_mokz_engine_focus_in;
    engine_class->focus_out         = ibus_mokz_engine_focus_out;
    engine_class->reset             = ibus_mokz_engine_reset;
    engine_class->enable            = ibus_mokz_engine_enable;
    engine_class->disable           = ibus_mokz_engine_disable;
    engine_class->page_up           = ibus_mokz_engine_page_up;
    engine_class->page_down         = ibus_mokz_engine_page_down;
    engine_class->cursor_up         = ibus_mokz_engine_cursor_up;
    engine_class->cursor_down       = ibus_mokz_engine_cursor_down;
    engine_class->candidate_clicked = ibus_mokz_engine_candidate_clicked;
}

static void ibus_mokz_engine_init(IBusMokzEngine* self) {
    if (!self) return;

    // M-5: C/GObject ABI 境界を越える C++ 例外送出によるデーモンクラッシュを防ぐため、
    // 事前に全メンバを安全値で初期化したうえで本体を try/catch で完全に保護する。
    self->session           = nullptr;
    self->table             = nullptr;
    self->lookup_page_size  = mokz::ibus_fe::kDefaultLookupPageSize;
    self->lookup_cursor_pos = 0u;
    self->preedit_visible   = FALSE;
    self->lookup_visible    = FALSE;
    self->aux_visible       = FALSE;
    self->tab_held          = FALSE;

    try {
        auto& runtime = mokz::ibus_fe::sharedEngineRuntime();
        self->session = new mokz::MokzSession(
            runtime,
            mokz::FrontendCapabilities::singleColumnList());
        refreshSharedConfigAndProfile(self);
        const int pageSize = std::max(1, self->session->capabilities().pageSize);
        self->table            = ibus_lookup_table_new(static_cast<guint>(pageSize), 0, TRUE, TRUE);
        self->lookup_page_size = static_cast<guint>(pageSize);

        if (self->table) {
            g_object_ref_sink(self->table);
            ibus_lookup_table_set_orientation(self->table, IBUS_ORIENTATION_VERTICAL);
            ensureLookupTableLabels(self->table);
        }
    } catch (const std::exception& e) {
        delete self->session;
        self->session = nullptr;
        g_clear_object(&self->table);
        g_warning("[ibus-engine-mokz] Exception in ibus_mokz_engine_init: %s", e.what());
    } catch (...) {
        delete self->session;
        self->session = nullptr;
        g_clear_object(&self->table);
        g_warning("[ibus-engine-mokz] Unknown exception in ibus_mokz_engine_init");
    }
}
