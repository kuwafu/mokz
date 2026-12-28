#pragma once

// Mokz TSF Text Input Processor (CTextService):
// - ITfTextInputProcessorEx (ActivateEx 遅延初期化 — DllMain Loader Lock 完全回避)
// - ITfThreadMgrEventSink   (フォーカス移動時の候補非表示＆未確定文字確定)
// - ITfKeyEventSink         (ローカルミラーキャッシュによる OnTestKeyDown IPC 最適化)
// - ITfCompositionSink      (外部 Composition 終了時のサーバー状態同期)
// - ITfDisplayAttributeProvider (入力下線・フォーカス文節太線・非フォーカス文節細線)
// - ITfCompartmentEventSink (GUID_COMPARTMENT_KEYBOARD_OPENCLOSE 連動)

#include "candidate_window.hpp"
#include "com_ptr.hpp"
#include "lang_bar_item.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_client.hpp"
#include "mokz/tsf/edit_session_queue.hpp"
#include "mokz/tsf/key_translator.hpp"
#include "mokz/tsf/warmup_state.hpp"
#include "tsf_compat.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace mokz::tsf {

class CTextService final
    : public ITfTextInputProcessorEx,
      public ITfThreadMgrEventSink,
      public ITfKeyEventSink,
      public ITfCompositionSink,
      public ITfDisplayAttributeProvider,
      public ITfCompartmentEventSink {
public:
    CTextService();
    ~CTextService() noexcept;

    CTextService(const CTextService&) = delete;
    CTextService& operator=(const CTextService&) = delete;

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObj) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // ITfTextInputProcessor
    STDMETHODIMP Activate(ITfThreadMgr* ptim, TfClientId tid) override;
    STDMETHODIMP Deactivate() override;

    // ITfTextInputProcessorEx
    STDMETHODIMP ActivateEx(ITfThreadMgr* ptim, TfClientId tid, DWORD dwFlags) override;

    // ITfThreadMgrEventSink
    STDMETHODIMP OnInitDocumentMgr(ITfDocumentMgr* pdim) override;
    STDMETHODIMP OnUninitDocumentMgr(ITfDocumentMgr* pdim) override;
    STDMETHODIMP OnSetFocus(ITfDocumentMgr* pdimFocus, ITfDocumentMgr* pdimPrevFocus) override;
    STDMETHODIMP OnPushContext(ITfContext* pic) override;
    STDMETHODIMP OnPopContext(ITfContext* pic) override;

    // ITfKeyEventSink
    STDMETHODIMP OnSetFocus(BOOL fForeground) override;
    STDMETHODIMP OnTestKeyDown(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) override;
    STDMETHODIMP OnTestKeyUp(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) override;
    STDMETHODIMP OnKeyDown(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) override;
    STDMETHODIMP OnKeyUp(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) override;
    STDMETHODIMP OnPreservedKey(ITfContext* pic, REFGUID rguid, BOOL* pfEaten) override;

    // ITfCompositionSink
    STDMETHODIMP OnCompositionTerminated(TfEditCookie ecWrite, ITfComposition* pComposition) override;

    // ITfDisplayAttributeProvider
    STDMETHODIMP EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo** ppEnum) override;
    STDMETHODIMP GetDisplayAttributeInfo(REFGUID guid, ITfDisplayAttributeInfo** ppInfo) override;

    // ITfCompartmentEventSink
    STDMETHODIMP OnChange(REFGUID rguid) override;

private:
    bool initDisplayAttributeAtoms() noexcept;
    bool initThreadMgrEventSink() noexcept;
    void uninitThreadMgrEventSink() noexcept;
    bool initKeyEventSink() noexcept;
    void uninitKeyEventSink() noexcept;
    void initPreservedKeys() noexcept;
    void uninitPreservedKeys() noexcept;
    bool initCompartmentSink() noexcept;
    void uninitCompartmentSink() noexcept;
    bool initLangBarItem();
    void uninitLangBarItem() noexcept;
    void updateLangBar() noexcept;
    ComPtr<ITfContext> resolveActiveContext(ITfContext* preferred) const noexcept;
    void syncServerImeOpenState(bool open, ITfContext* pic);
    void applyExternalImeOpenChange(bool open, bool fromOpenClose);

    bool readKeyboardOpenClose(bool& outOpen) const noexcept;
    bool readConversionMode(LONG& outConvMode) const noexcept;
    void readCompartmentState(bool& outHasOpen,
                              bool& outOpen,
                              bool& outHasConv,
                              std::uint32_t& outConv) const noexcept;
    void writeKeyboardOpenClose(bool open) noexcept;
    void syncConversionModeCompartment(bool open) noexcept;
    void syncStateFromCompartments(bool allowCommit);
    bool isContextKeyboardDisabled(ITfContext* pic) const noexcept;
    bool isContextHardDisabled(ITfContext* pic) const noexcept;

    RawKeyInput buildRawKeyInput(WPARAM wParam, LPARAM lParam) const noexcept;

    // IPC セッション管理・フェイルセーフ
    struct WarmupContext {
        struct UniqueEvent {
            HANDLE handle = nullptr;

            UniqueEvent() noexcept = default;
            explicit UniqueEvent(HANDLE h) noexcept : handle(h) {}
            ~UniqueEvent() noexcept {
                if (handle != nullptr) {
                    ::CloseHandle(handle);
                    handle = nullptr;
                }
            }

            UniqueEvent(const UniqueEvent&) = delete;
            UniqueEvent& operator=(const UniqueEvent&) = delete;

            HANDLE get() const noexcept { return handle; }
            void signal() const noexcept {
                if (handle != nullptr) {
                    (void)::SetEvent(handle);
                }
            }
        };

        std::shared_ptr<ipc::PipeClient> client;
        // 手動リセット Event: Deactivate() から待機・自動起動ポーリング・Overlapped I/O を即時中断する
        UniqueEvent                      stopEvent{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        WarmupLifecycle                  lifecycle;

        bool cancel() noexcept {
            stopEvent.signal();
            return lifecycle.requestCancel();
        }
    };
    static VOID CALLBACK warmupThreadpoolCallback(PTP_CALLBACK_INSTANCE instance, PVOID context) noexcept;
    void scheduleWarmup() noexcept;
    bool ensureRemoteSession(bool allowTimeoutRetry = false,
                             bool* outUsedTimeoutRetry = nullptr,
                             bool* outBusy = nullptr) noexcept;
    bool flushPendingServerImeOpenSync(bool allowTimeoutRetry = false,
                                       bool* outUsedTimeoutRetry = nullptr) noexcept;
    ipc::RpcResult<ipc::SessionStateResponse> sendTestKeyWithRecovery(const ipc::KeyEvent& ipcKey);
    ipc::RpcResult<ipc::SessionStateResponse> sendKeyWithRecovery(const ipc::KeyEvent& ipcKey);
    void setImeOpen(bool nextOpen, ITfContext* pic);
    void toggleImeOpenClose(ITfContext* pic);
    void commitOnFocusLoss(ITfContext* prevContext);
    void handleServerFailure(ITfContext* pic) noexcept;
    void onCandidateClicked(std::uint32_t globalIndex);

    // ITfEditSession スケジューリング＆実行（FIFO 直列化 + TF_ES_ASYNCDONTCARE | TF_ES_READWRITE）
    void scheduleApplySnapshot(ITfContext* pic, const ipc::SessionSnapshot& snap);
    bool tryApplyUndoSnapshotSync(ITfContext* pic, const ipc::SessionSnapshot& snap) noexcept;
    void scheduleFailSafeEndComposition(ITfContext* pic) noexcept;
    void dispatchEditSession(ComPtr<ITfContext> ctx) noexcept;
    void onEditSessionAborted(ComPtr<ITfContext> ctx, std::uint64_t expectedToken) noexcept;

    HRESULT drainEditSessionQueueInEditSession(ITfContext* pic, TfEditCookie ec);
    HRESULT applySnapshotInEditSession(ITfContext* pic,
                                       TfEditCookie ec,
                                       const ipc::SessionSnapshot& snap,
                                       bool updateCandidateUi = true);
    HRESULT failSafeEndCompositionInEditSession(ITfContext* pic, TfEditCookie ec) noexcept;

    void clearDisplayAttribute(ITfContext* pic, TfEditCookie ec, ITfRange* range) const noexcept;
    void applySegmentDisplayAttributes(ITfContext* pic,
                                       TfEditCookie ec,
                                       ITfRange* compRange,
                                       ipc::ImeMode mode,
                                       std::uint32_t activeSegmentIndex,
                                       const std::vector<ipc::PreeditSegment>& segments,
                                       ComPtr<ITfRange>& outAnchorRange) const noexcept;
    bool queryTargetScreenRect(ITfContext* pic,
                               TfEditCookie ec,
                               ITfRange* anchorRange,
                               RECT& outRect) noexcept;
    void resetCompositionStateOnAbort(bool clearLocalComposition) noexcept;
    void invalidateSessionId() noexcept;
    void sendServerCancelIfConnected(std::uint64_t targetSessionId) noexcept;
    void requestOrDeferServerCancel() noexcept;
    void flushPendingServerCancel() noexcept;
    void clearLastValidTargetRect() noexcept;

    struct TestedKeyCache {
        bool               valid          = false;
        RawKeyInput        raw{};
        KeyDecision        decision       = KeyDecision::PassThrough;
        ipc::KeyEvent      ipcKey{};
        bool               imeOpen        = false;
        bool               hasComposition = false;
        bool               canUndo        = false;
        ComPtr<ITfContext> context;

        void clear() noexcept {
            valid          = false;
            raw            = RawKeyInput{};
            decision       = KeyDecision::PassThrough;
            ipcKey         = ipc::KeyEvent{};
            imeOpen        = false;
            hasComposition = false;
            canUndo        = false;
            context.reset();
        }
    };

    std::atomic<LONG> refCount_{1};

    ComPtr<ITfThreadMgr>   threadMgr_;
    TfClientId             clientId_      = TF_CLIENTID_NULL;
    DWORD                  activateFlags_ = 0;
    bool                   active_        = false;

    DWORD                  threadMgrSinkCookie_      = TF_INVALID_COOKIE;
    DWORD                  openCloseSinkCookie_      = TF_INVALID_COOKIE;
    DWORD                  conversionModeSinkCookie_ = TF_INVALID_COOKIE;
    bool                   keyEventSinkAdvised_      = false;
    std::array<bool, kImeTogglePreservedKeyCount>          preservedKeysRegistered_{};
    std::array<std::uint32_t, kImeTogglePreservedKeyCount> preservedKeysModifiers_{};
    bool                   syncingCompartments_      = false;
    bool                   pendingCompartmentSync_   = false;
    bool                   pendingServerImeOpenSync_ = false;
    bool                   endingComposition_        = false;
    bool                   mutatingComposition_      = false;
    bool                   terminatedDuringMutation_ = false;
    ComPtr<ITfCompartment> openCloseCompartment_;
    ComPtr<ITfCompartment> conversionModeCompartment_;

    TfGuidAtom atomInput_           = TF_INVALID_GUIDATOM;
    TfGuidAtom atomTargetConverted_ = TF_INVALID_GUIDATOM;
    TfGuidAtom atomConverted_       = TF_INVALID_GUIDATOM;

    ComPtr<ITfContext>          focusedContext_;
    ComPtr<ITfComposition>      composition_;
    ComPtr<ITfLangBarItemMgr>   langBarMgr_;
    ComPtr<CLangBarItemButton>  langBarItem_;

    // 遅延初期化される IPC クライアント・ローカルキャッシュ・候補ウィンドウ
    std::shared_ptr<ipc::PipeClient>          pipeClient_;
    std::shared_ptr<WarmupContext>            warmupCtx_;
    std::uint64_t                             sessionId_ = 0;
    PendingServerCancel                       pendingCancel_;
    LocalMirrorState                          mirror_;
    EditSessionQueue<ComPtr<ITfContext>>      editQueue_;
    TestedKeyCache                            lastTested_;
    bool                                      hasLastValidTargetRect_ = false;
    RECT                                      lastValidTargetRect_{};
    ComPtr<ITfContext>                        lastValidTargetCtx_;
    CandidateWindow                           candidateWindow_;
};

} // namespace mokz::tsf
