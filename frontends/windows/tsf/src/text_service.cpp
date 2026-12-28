#include "text_service.hpp"
#include "display_attribute.hpp"
#include "edit_session.hpp"
#include "globals.hpp"
#include "guids.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_security.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mokz::tsf {

namespace {

constexpr std::array<GUID, kImeTogglePreservedKeyCount> kPreservedKeyGuids = {
    guids::kPreservedKeyOemAuto,
    guids::kPreservedKeyOemEnlw,
    guids::kPreservedKeyKanji,
    guids::kPreservedKeyAltOem3,
    guids::kPreservedKeyAltKanji,
};

std::string currentProcessFileNameUtf8() {
    std::wstring buf(1024, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return "tsf_host";
    buf.resize(len);
    const std::size_t slash = buf.find_last_of(L"\\/");
    const std::wstring_view name = (slash != std::wstring::npos)
                                       ? std::wstring_view(buf).substr(slash + 1)
                                       : std::wstring_view(buf);
    std::string utf8 = ipc::wideToUtf8(name);
    if (utf8.empty()) return "tsf_host";
    // I-6: マルチバイト UTF-8 文字の途中で切断しないよう安全に切り詰める
    utf8 = ipc::truncateUtf8(utf8, ipc::kMaxClientNameBytes);
    if (utf8.empty()) return "tsf_host";
    return utf8;
}

bool getCompartmentDword(ITfCompartmentMgr* mgr, REFGUID guid, LONG& outValue) noexcept {
    outValue = 0;
    if (mgr == nullptr) return false;
    ComPtr<ITfCompartment> comp;
    if (FAILED(mgr->GetCompartment(guid, comp.put())) || !comp) return false;

    VARIANT var{};
    ::VariantInit(&var);
    const HRESULT hr = comp->GetValue(&var);
    if (FAILED(hr)) return false;

    bool ok = false;
    if (var.vt == VT_I4) {
        outValue = var.lVal;
        ok       = true;
    }
    ::VariantClear(&var);
    return ok;
}

void setCompartmentDword(ITfCompartmentMgr* mgr, TfClientId tid, REFGUID guid, LONG value) noexcept {
    if (mgr == nullptr || tid == TF_CLIENTID_NULL) return;
    ComPtr<ITfCompartment> comp;
    if (FAILED(mgr->GetCompartment(guid, comp.put())) || !comp) return;

    LONG current = 0;
    if (getCompartmentDword(mgr, guid, current) && current == value) {
        return;
    }

    VARIANT var{};
    ::VariantInit(&var);
    var.vt   = VT_I4;
    var.lVal = value;
    (void)comp->SetValue(tid, &var);
    ::VariantClear(&var);
}

std::uint16_t resolveVirtualKeyFromLParam(WPARAM wParam, LPARAM lParam, HKL hkl) noexcept {
    std::uint16_t vk = static_cast<std::uint16_t>(wParam & 0xFFFFu);
    if (vk != kVkProcessKey) {
        return vk;
    }

    const UINT scanCode   = static_cast<UINT>((lParam >> 16) & 0xFFu);
    const bool isExtended = (lParam & 0x01000000L) != 0;
    if (scanCode == 0) {
        return vk;
    }

    UINT mapped = ::MapVirtualKeyExW(isExtended ? (0xE000u | scanCode) : scanCode, MAPVK_VSC_TO_VK_EX, hkl);
    if (mapped == 0 && isExtended) {
        mapped = ::MapVirtualKeyExW(scanCode, MAPVK_VSC_TO_VK_EX, hkl);
    }
    if (mapped == 0) {
        mapped = ::MapVirtualKeyExW(scanCode, MAPVK_VSC_TO_VK, hkl);
    }
    if (mapped != 0 && mapped != kVkProcessKey) {
        vk = static_cast<std::uint16_t>(mapped);
    }
    return vk;
}

bool isRecoverableDisconnect(ipc::RpcError err) noexcept {
    return err == ipc::RpcError::Disconnected ||
           err == ipc::RpcError::NotConnected ||
           err == ipc::RpcError::PipeNotFound;
}

InitialKeyRpcFailureKind classifyInitialKeyRpcFailure(
    const ipc::RpcResult<ipc::SessionStateResponse>& res) noexcept {
    if (res.ok() && res.value.status == ipc::Status::UnknownSession) {
        return InitialKeyRpcFailureKind::UnknownSession;
    }
    if (res.error == ipc::RpcError::Timeout) {
        return InitialKeyRpcFailureKind::Timeout;
    }
    if (isRecoverableDisconnect(res.error)) {
        return InitialKeyRpcFailureKind::RecoverableDisconnect;
    }
    return InitialKeyRpcFailureKind::Other;
}

// M-2: applySegmentDisplayAttributes (noexcept) 内で std::wstring を確保せず、
// ipc::utf8ToWide() と厳密一致する UTF-16 コードユニット長をゼロアロケーション計測する。
LONG measureUtf8AsUtf16Length(std::string_view utf8) noexcept {
    if (utf8.empty() || utf8.data() == nullptr) return 0;
    if (utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return 0;
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    return needed > 0 ? static_cast<LONG>(needed) : 0;
}

void setCaretToEndOfRange(ITfContext* pic, TfEditCookie ec, ITfRange* range) noexcept {
    if (pic == nullptr || range == nullptr) return;
    ComPtr<ITfRange> caret;
    if (FAILED(range->Clone(caret.put())) || !caret) return;
    if (FAILED(caret->Collapse(ec, TF_ANCHOR_END))) return;

    TF_SELECTION sel{};
    sel.range              = caret.get();
    sel.style.ase          = TF_AE_NONE;
    sel.style.fInterimChar = FALSE;
    (void)pic->SetSelection(ec, 1, &sel);
}

HRESULT setCaretAtUtf16Offset(ITfContext* pic,
                              TfEditCookie ec,
                              ITfRange* range,
                              std::uint32_t utf16Offset,
                              std::uint32_t totalUtf16Len) noexcept {
    if (pic == nullptr || range == nullptr) return E_INVALIDARG;
    ComPtr<ITfRange> caret;
    HRESULT hr = range->Clone(caret.put());
    if (FAILED(hr) || !caret) return FAILED(hr) ? hr : E_FAIL;

    if (utf16Offset >= totalUtf16Len) {
        hr = caret->Collapse(ec, TF_ANCHOR_END);
        if (FAILED(hr)) return hr;
    } else {
        hr = caret->Collapse(ec, TF_ANCHOR_START);
        if (FAILED(hr)) return hr;
        if (utf16Offset > 0) {
            LONG shifted = 0;
            hr = caret->ShiftEnd(ec, static_cast<LONG>(utf16Offset), &shifted, nullptr);
            if (FAILED(hr)) return hr;
            hr = caret->Collapse(ec, TF_ANCHOR_END);
            if (FAILED(hr)) return hr;
        }
    }

    TF_SELECTION sel{};
    sel.range              = caret.get();
    sel.style.ase          = TF_AE_NONE;
    sel.style.fInterimChar = FALSE;
    return pic->SetSelection(ec, 1, &sel);
}

} // namespace

CTextService::CTextService() {
    dllAddRef();
}

CTextService::~CTextService() noexcept {
    try {
        Deactivate();
    } catch (...) {}
    dllRelease();
}

// ---------------------------------------------------------------------------
// IUnknown
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::QueryInterface(REFIID riid, void** ppvObj) {
    if (ppvObj == nullptr) return E_POINTER;
    *ppvObj = nullptr;

    if (::IsEqualIID(riid, IID_IUnknown) ||
        ::IsEqualIID(riid, IID_ITfTextInputProcessor) ||
        ::IsEqualIID(riid, IID_ITfTextInputProcessorEx)) {
        *ppvObj = static_cast<ITfTextInputProcessorEx*>(this);
    } else if (::IsEqualIID(riid, IID_ITfThreadMgrEventSink)) {
        *ppvObj = static_cast<ITfThreadMgrEventSink*>(this);
    } else if (::IsEqualIID(riid, IID_ITfKeyEventSink)) {
        *ppvObj = static_cast<ITfKeyEventSink*>(this);
    } else if (::IsEqualIID(riid, IID_ITfCompositionSink)) {
        *ppvObj = static_cast<ITfCompositionSink*>(this);
    } else if (::IsEqualIID(riid, IID_ITfDisplayAttributeProvider)) {
        *ppvObj = static_cast<ITfDisplayAttributeProvider*>(this);
    } else if (::IsEqualIID(riid, IID_ITfCompartmentEventSink)) {
        *ppvObj = static_cast<ITfCompartmentEventSink*>(this);
    } else {
        return E_NOINTERFACE;
    }

    AddRef();
    return S_OK;
}

STDMETHODIMP_(ULONG) CTextService::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
}

STDMETHODIMP_(ULONG) CTextService::Release() {
    const LONG count = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        delete this;
    }
    return static_cast<ULONG>(count);
}

// ---------------------------------------------------------------------------
// ITfTextInputProcessor / ITfTextInputProcessorEx
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::Activate(ITfThreadMgr* ptim, TfClientId tid) {
    return ActivateEx(ptim, tid, 0);
}

STDMETHODIMP CTextService::ActivateEx(ITfThreadMgr* ptim, TfClientId tid, DWORD dwFlags) {
    if (ptim == nullptr) return E_INVALIDARG;

    try {
        if (active_) {
            Deactivate();
        }

        threadMgr_     = ComPtr<ITfThreadMgr>(ptim, true);
        clientId_      = tid;
        activateFlags_ = dwFlags;

        (void)initDisplayAttributeAtoms();

        if (!initThreadMgrEventSink() || !initKeyEventSink()) {
            Deactivate();
            return E_FAIL;
        }
        initPreservedKeys();
        (void)initCompartmentSink();

        // 初期 ON/OFF 状態をコンパートメントと同期する（未設定時は日本語入力 ON で開始）
        bool hasOpen = false;
        bool openVal = true;
        bool hasConv = false;
        std::uint32_t convVal = 0;
        readCompartmentState(hasOpen, openVal, hasConv, convVal);

        const bool open = computeEffectiveImeOpen(hasOpen, openVal, hasConv, convVal, true);
        if (!hasOpen || !open) {
            writeKeyboardOpenClose(open);
        } else {
            syncConversionModeCompartment(open);
        }
        mirror_.imeOpen = open;
        mirror_.clearComposition();
        pendingCompartmentSync_   = false;
        pendingServerImeOpenSync_ = false;
        mutatingComposition_      = false;
        terminatedDuringMutation_ = false;
        pendingCancel_.resetAll();
        lastTested_.clear();
        clearLastValidTargetRect();

        (void)initLangBarItem();

        // 現在のフォーカスコンテキストを把握
        ComPtr<ITfDocumentMgr> focusDoc;
        if (SUCCEEDED(threadMgr_->GetFocus(focusDoc.put())) && focusDoc) {
            (void)focusDoc->GetTop(focusedContext_.put());
        }

        // IPC クライアントを初期化し、フォーカス取得済みなら非同期で先行ウォームアップする
        ipc::PipeClientConfig cfg;
        cfg.connectTimeoutMs       = 500;
        cfg.rpcTimeoutMs           = 500;
        cfg.cbFailureThreshold     = 3;
        cfg.cbBaseBackoffMs        = 500;
        cfg.cbMaxBackoffMs         = 5000;
        cfg.enableAutoStart        = true;
        cfg.allowElevatedAutoStart = false; // 本番 TSF DLL は Medium IL 限定自動起動
        cfg.autoStartReadyWaitMs   = 3000;  // コールドスタート時の辞書・モデル全ロード待ち
        pipeClient_ = std::make_shared<ipc::PipeClient>(std::move(cfg));
        warmupCtx_  = std::make_shared<WarmupContext>();
        warmupCtx_->client = pipeClient_;

        candidateWindow_.setSelectCallback([this](std::uint32_t globalIdx) {
            this->onCandidateClicked(globalIdx);
        });

        active_ = true;
        if (focusedContext_) {
            scheduleWarmup();
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        Deactivate();
        return E_OUTOFMEMORY;
    } catch (...) {
        Deactivate();
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CTextService::Deactivate() {
    try {
        active_ = false;
        candidateWindow_.setSelectCallback(nullptr);
        candidateWindow_.destroy();

        bool warmupRunning = false;
        if (warmupCtx_) {
            warmupRunning = warmupCtx_->cancel();
        }
        // ウォームアップスレッドが inFlight 中のとき pipeClient_ へ同時アクセスしないよう
        // ここでの destroySession() / disconnect() をスキップする。
        // WarmupContext は shared_ptr 共有により安全に寿命管理され、pipeClient_ の最終破棄で
        // パイプが閉じられるため、孤立セッションは切断検知または TTL でサーバー側が回収する。
        if (pipeClient_ && !warmupRunning) {
            flushPendingServerCancel();
            if (sessionId_ != 0 && pipeClient_->isConnected()) {
                (void)pipeClient_->destroySession(sessionId_);
            }
            pipeClient_->disconnect();
        }
        pipeClient_.reset();
        warmupCtx_.reset();
        invalidateSessionId();
        mirror_.clearComposition();
        editQueue_.clear();
        pendingCompartmentSync_   = false;
        pendingServerImeOpenSync_ = false;
        mutatingComposition_      = false;
        terminatedDuringMutation_ = false;
        lastTested_.clear();
        clearLastValidTargetRect();

        composition_.reset();
        focusedContext_.reset();

        uninitLangBarItem();
        uninitCompartmentSink();
        uninitPreservedKeys();
        uninitKeyEventSink();
        uninitThreadMgrEventSink();

        threadMgr_.reset();
        clientId_      = TF_CLIENTID_NULL;
        activateFlags_ = 0;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

// ---------------------------------------------------------------------------
// 内部 Sink / Atom / Compartment 管理
// ---------------------------------------------------------------------------

bool CTextService::initDisplayAttributeAtoms() noexcept {
    ComPtr<ITfCategoryMgr> catMgr;
    if (FAILED(::CoCreateInstance(
            CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER,
            IID_ITfCategoryMgr, catMgr.putVoid())) || !catMgr) {
        return false;
    }
    (void)catMgr->RegisterGUID(guids::kDisplayAttrInput, &atomInput_);
    (void)catMgr->RegisterGUID(guids::kDisplayAttrTargetConverted, &atomTargetConverted_);
    (void)catMgr->RegisterGUID(guids::kDisplayAttrConverted, &atomConverted_);
    return true;
}

bool CTextService::initThreadMgrEventSink() noexcept {
    ComPtr<ITfSource> source;
    if (FAILED(threadMgr_.queryInterface(IID_ITfSource, source)) || !source) {
        return false;
    }
    return SUCCEEDED(source->AdviseSink(
        IID_ITfThreadMgrEventSink,
        static_cast<ITfThreadMgrEventSink*>(this),
        &threadMgrSinkCookie_));
}

void CTextService::uninitThreadMgrEventSink() noexcept {
    if (threadMgrSinkCookie_ == TF_INVALID_COOKIE || !threadMgr_) return;
    ComPtr<ITfSource> source;
    if (SUCCEEDED(threadMgr_.queryInterface(IID_ITfSource, source)) && source) {
        (void)source->UnadviseSink(threadMgrSinkCookie_);
    }
    threadMgrSinkCookie_ = TF_INVALID_COOKIE;
}

bool CTextService::initKeyEventSink() noexcept {
    ComPtr<ITfKeystrokeMgr> ksMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfKeystrokeMgr, ksMgr)) || !ksMgr) {
        return false;
    }
    if (FAILED(ksMgr->AdviseKeyEventSink(clientId_, static_cast<ITfKeyEventSink*>(this), TRUE))) {
        return false;
    }
    keyEventSinkAdvised_ = true;
    return true;
}

void CTextService::uninitKeyEventSink() noexcept {
    if (!keyEventSinkAdvised_ || !threadMgr_) return;
    ComPtr<ITfKeystrokeMgr> ksMgr;
    if (SUCCEEDED(threadMgr_.queryInterface(IID_ITfKeystrokeMgr, ksMgr)) && ksMgr) {
        (void)ksMgr->UnadviseKeyEventSink(clientId_);
    }
    keyEventSinkAdvised_ = false;
}

void CTextService::initPreservedKeys() noexcept {
    preservedKeysRegistered_.fill(false);
    preservedKeysModifiers_.fill(kTfModNone);
    if (!threadMgr_ || clientId_ == TF_CLIENTID_NULL) return;

    ComPtr<ITfKeystrokeMgr> ksMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfKeystrokeMgr, ksMgr)) || !ksMgr) {
        return;
    }

    const auto& specs = imeTogglePreservedKeys();
    for (std::size_t i = 0; i < specs.size(); ++i) {
        TF_PRESERVEDKEY prekey{};
        prekey.uVKey      = specs[i].vk;
        prekey.uModifiers = specs[i].modifiers;
        const wchar_t* desc = specs[i].description != nullptr ? specs[i].description : L"";
        const ULONG descLen = static_cast<ULONG>(::wcslen(desc));
        if (SUCCEEDED(ksMgr->PreserveKey(clientId_, kPreservedKeyGuids[i], &prekey, desc, descLen))) {
            preservedKeysRegistered_[i] = true;
            preservedKeysModifiers_[i]  = prekey.uModifiers;
        } else if (prekey.uModifiers == kTfModIgnoreAllModifier) {
            prekey.uModifiers = kTfModNone;
            if (SUCCEEDED(ksMgr->PreserveKey(clientId_, kPreservedKeyGuids[i], &prekey, desc, descLen))) {
                preservedKeysRegistered_[i] = true;
                preservedKeysModifiers_[i]  = prekey.uModifiers;
            }
        }
    }
}

void CTextService::uninitPreservedKeys() noexcept {
    if (!threadMgr_) {
        preservedKeysRegistered_.fill(false);
        preservedKeysModifiers_.fill(kTfModNone);
        return;
    }

    ComPtr<ITfKeystrokeMgr> ksMgr;
    if (SUCCEEDED(threadMgr_.queryInterface(IID_ITfKeystrokeMgr, ksMgr)) && ksMgr) {
        const auto& specs = imeTogglePreservedKeys();
        for (std::size_t i = 0; i < specs.size(); ++i) {
            if (!preservedKeysRegistered_[i]) continue;
            TF_PRESERVEDKEY prekey{};
            prekey.uVKey      = specs[i].vk;
            prekey.uModifiers = preservedKeysModifiers_[i];
            (void)ksMgr->UnpreserveKey(kPreservedKeyGuids[i], &prekey);
            preservedKeysRegistered_[i] = false;
            preservedKeysModifiers_[i]  = kTfModNone;
        }
    } else {
        preservedKeysRegistered_.fill(false);
        preservedKeysModifiers_.fill(kTfModNone);
    }
}

bool CTextService::initCompartmentSink() noexcept {
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfCompartmentMgr, compMgr)) || !compMgr) {
        return false;
    }

    bool anyOk = false;
    if (SUCCEEDED(compMgr->GetCompartment(GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, openCloseCompartment_.put())) &&
        openCloseCompartment_) {
        ComPtr<ITfSource> source;
        if (SUCCEEDED(openCloseCompartment_.queryInterface(IID_ITfSource, source)) && source) {
            if (SUCCEEDED(source->AdviseSink(
                    IID_ITfCompartmentEventSink,
                    static_cast<ITfCompartmentEventSink*>(this),
                    &openCloseSinkCookie_))) {
                anyOk = true;
            }
        }
    }

    if (SUCCEEDED(compMgr->GetCompartment(guids::kCompartmentInputModeConversion, conversionModeCompartment_.put())) &&
        conversionModeCompartment_) {
        ComPtr<ITfSource> source;
        if (SUCCEEDED(conversionModeCompartment_.queryInterface(IID_ITfSource, source)) && source) {
            if (SUCCEEDED(source->AdviseSink(
                    IID_ITfCompartmentEventSink,
                    static_cast<ITfCompartmentEventSink*>(this),
                    &conversionModeSinkCookie_))) {
                anyOk = true;
            }
        }
    }

    return anyOk;
}

void CTextService::uninitCompartmentSink() noexcept {
    if (openCloseSinkCookie_ != TF_INVALID_COOKIE && openCloseCompartment_) {
        ComPtr<ITfSource> source;
        if (SUCCEEDED(openCloseCompartment_.queryInterface(IID_ITfSource, source)) && source) {
            (void)source->UnadviseSink(openCloseSinkCookie_);
        }
    }
    openCloseSinkCookie_ = TF_INVALID_COOKIE;
    openCloseCompartment_.reset();

    if (conversionModeSinkCookie_ != TF_INVALID_COOKIE && conversionModeCompartment_) {
        ComPtr<ITfSource> source;
        if (SUCCEEDED(conversionModeCompartment_.queryInterface(IID_ITfSource, source)) && source) {
            (void)source->UnadviseSink(conversionModeSinkCookie_);
        }
    }
    conversionModeSinkCookie_ = TF_INVALID_COOKIE;
    conversionModeCompartment_.reset();
}

bool CTextService::initLangBarItem() {
    if (!threadMgr_) return false;
    if (FAILED(threadMgr_.queryInterface(IID_ITfLangBarItemMgr, langBarMgr_)) || !langBarMgr_) {
        if (FAILED(::CoCreateInstance(
                CLSID_TF_LangBarItemMgr, nullptr, CLSCTX_INPROC_SERVER,
                IID_ITfLangBarItemMgr, langBarMgr_.putVoid())) || !langBarMgr_) {
            return false;
        }
    }

    // M-1: コールバックは生 [this] のみ捕捉して循環参照（COM リーク）を避け、
    // 実行時にスタックローカルで ComPtr<CTextService> を自己ピン留めする。
    auto* item = new (std::nothrow) CLangBarItemButton(
        mirror_.imeOpen,
        [this](bool nextOpen) {
            ComPtr<CTextService> selfRef(this, true);
            if (!this->active_) return;
            ComPtr<ITfContext> ctx = this->focusedContext_;
            this->setImeOpen(nextOpen, ctx.get());
        });
    if (item == nullptr) {
        langBarMgr_.reset();
        return false;
    }

    langBarItem_ = ComPtr<CLangBarItemButton>(item, false);
    if (FAILED(langBarMgr_->AddItem(static_cast<ITfLangBarItem*>(langBarItem_.get())))) {
        langBarItem_->clearCallback();
        langBarItem_.reset();
        langBarMgr_.reset();
        return false;
    }
    return true;
}

void CTextService::uninitLangBarItem() noexcept {
    if (langBarItem_) {
        langBarItem_->clearCallback();
        if (langBarMgr_) {
            (void)langBarMgr_->RemoveItem(static_cast<ITfLangBarItem*>(langBarItem_.get()));
        }
        langBarItem_.reset();
    }
    langBarMgr_.reset();
}

void CTextService::updateLangBar() noexcept {
    if (langBarItem_) {
        langBarItem_->setImeOpen(mirror_.effectiveImeOpen());
    }
}

ComPtr<ITfContext> CTextService::resolveActiveContext(ITfContext* preferred) const noexcept {
    if (preferred != nullptr) {
        return ComPtr<ITfContext>(preferred, true);
    }
    if (focusedContext_) {
        return focusedContext_;
    }
    if (threadMgr_) {
        ComPtr<ITfDocumentMgr> focusDoc;
        if (SUCCEEDED(threadMgr_->GetFocus(focusDoc.put())) && focusDoc) {
            ComPtr<ITfContext> topCtx;
            if (SUCCEEDED(focusDoc->GetTop(topCtx.put())) && topCtx) {
                return topCtx;
            }
        }
    }
    return {};
}

void CTextService::syncServerImeOpenState(bool open, ITfContext* pic) {
    flushPendingServerCancel();
    pendingServerImeOpenSync_ = false;
    if (!pipeClient_ || sessionId_ == 0 || !pipeClient_->isConnected()) {
        return;
    }

    const auto action = open ? ipc::CommitActionKind::SetImeOpen
                             : ipc::CommitActionKind::SetImeClose;
    const auto res = pipeClient_->commitAction(sessionId_, action);
    if (res.ok() && res.value.status == ipc::Status::Ok) {
        mirror_.updateFromSnapshot(res.value.snapshot);
        ComPtr<ITfContext> ctx = resolveActiveContext(pic);
        if (res.value.snapshot.hasComposition && ctx) {
            scheduleApplySnapshot(ctx.get(), res.value.snapshot);
        } else if (!res.value.snapshot.candidates.visible) {
            candidateWindow_.hide();
        }
    } else if (res.ok() && res.value.status == ipc::Status::UnknownSession) {
        invalidateSessionId();
    }
}

void CTextService::applyExternalImeOpenChange(bool open, bool fromOpenClose) {
    (void)fromOpenClose;
    // M-1: 外部コンパートメント通知経路での同期 RequestEditSession 再入による破棄 UAF を防ぐ
    ComPtr<CTextService> selfRef(this, true);
    if (!active_) {
        return;
    }
    flushPendingServerCancel();
    // 外部からの Open/Close 変更（言語バークリック等）でも EndComposition は絶対に呼ばず、
    // コンポジションを維持したままサーバー・コンパートメント・タスクバーアイコンを同期する。
    mirror_.imeOpen = open;
    if (open && mirror_.tempAsciiMode) {
        mirror_.tempAsciiMode = false;
    }
    syncServerImeOpenState(open, nullptr);
    if (!active_) {
        return;
    }
    if (mirror_.hasComposition || composition_) {
        // 未確定中はホスト起因の OnCompositionTerminated 誘発を防ぐためコンパートメント書換えを保留し、
        // コンポジション終了時（通常確定 / OnCompositionTerminated / failSafeEndComposition）に反映する。
        pendingCompartmentSync_ = true;
    } else {
        pendingCompartmentSync_ = false;
        writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    }
    updateLangBar();
}

bool CTextService::readKeyboardOpenClose(bool& outOpen) const noexcept {
    outOpen = false;
    if (!threadMgr_) return false;
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfCompartmentMgr, compMgr)) || !compMgr) {
        return false;
    }
    LONG val = 0;
    if (!getCompartmentDword(compMgr.get(), GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, val)) {
        return false;
    }
    outOpen = (val != 0);
    return true;
}

bool CTextService::readConversionMode(LONG& outConvMode) const noexcept {
    outConvMode = 0;
    if (!threadMgr_) return false;
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfCompartmentMgr, compMgr)) || !compMgr) {
        return false;
    }
    return getCompartmentDword(compMgr.get(), guids::kCompartmentInputModeConversion, outConvMode);
}

void CTextService::readCompartmentState(bool& outHasOpen,
                                        bool& outOpen,
                                        bool& outHasConv,
                                        std::uint32_t& outConv) const noexcept {
    outHasOpen = readKeyboardOpenClose(outOpen);
    LONG convVal = 0;
    outHasConv = readConversionMode(convVal);
    outConv    = static_cast<std::uint32_t>(convVal);
}

void CTextService::writeKeyboardOpenClose(bool open) noexcept {
    if (!threadMgr_) return;
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfCompartmentMgr, compMgr)) || !compMgr) {
        return;
    }
    const bool hasActiveComp = mirror_.hasComposition || static_cast<bool>(composition_);
    pendingCompartmentSync_  = hasActiveComp;
    const CompartmentSyncValues vals = computeCompartmentSyncValues(open, hasActiveComp);

    const bool prevSyncing = syncingCompartments_;
    syncingCompartments_   = true;
    setCompartmentDword(
        compMgr.get(), clientId_, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, vals.openCloseValue ? 1 : 0);
    setCompartmentDword(
        compMgr.get(), clientId_, guids::kCompartmentInputModeConversion,
        static_cast<LONG>(vals.conversionModeValue));
    syncingCompartments_ = prevSyncing;
}

void CTextService::syncConversionModeCompartment(bool open) noexcept {
    if (!threadMgr_) return;
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(threadMgr_.queryInterface(IID_ITfCompartmentMgr, compMgr)) || !compMgr) {
        return;
    }
    const LONG convMode = open
                              ? (TF_CONVERSIONMODE_NATIVE | TF_CONVERSIONMODE_FULLSHAPE | TF_CONVERSIONMODE_ROMAN)
                              : TF_CONVERSIONMODE_ALPHANUMERIC;
    const bool prevSyncing = syncingCompartments_;
    syncingCompartments_   = true;
    setCompartmentDword(compMgr.get(), clientId_, guids::kCompartmentInputModeConversion, convMode);
    syncingCompartments_ = prevSyncing;
}

void CTextService::syncStateFromCompartments(bool allowCommit) {
    if (syncingCompartments_ || !threadMgr_) return;
    if (mirror_.hasComposition || composition_) {
        // コンポジション中は強制終了防止のためコンパートメントを日本語 ON に保持しているため上書きしない
        return;
    }

    bool          hasOpen = false;
    bool          openVal = false;
    bool          hasConv = false;
    std::uint32_t convVal = 0;
    readCompartmentState(hasOpen, openVal, hasConv, convVal);

    const bool effectiveOpen = computeEffectiveImeOpen(
        hasOpen, openVal, hasConv, convVal, mirror_.imeOpen);

    if (effectiveOpen != mirror_.imeOpen) {
        const bool becameOpen = effectiveOpen && !mirror_.imeOpen;
        mirror_.imeOpen = effectiveOpen;
        updateLangBar();
        if (allowCommit) {
            pendingServerImeOpenSync_ = false;
            syncServerImeOpenState(effectiveOpen, nullptr);
        } else if (becameOpen && sessionId_ != 0) {
            // OnTestKeyDown / OnKeyDown (allowCommit=false) でコンパートメントが OFF -> ON へ
            // 戻った場合、既存サーバーセッションが imeOpen=false のまま残らないよう次回 RPC 直前に同期する。
            pendingServerImeOpenSync_ = true;
        } else if (!effectiveOpen) {
            pendingServerImeOpenSync_ = false;
        }
    }
}

bool CTextService::isContextHardDisabled(ITfContext* pic) const noexcept {
    if (pic == nullptr) return false;
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(pic->QueryInterface(IID_ITfCompartmentMgr, compMgr.putVoid())) || !compMgr) {
        return false;
    }
    LONG val = 0;
    return getCompartmentDword(compMgr.get(), GUID_COMPARTMENT_KEYBOARD_DISABLED, val) && val != 0;
}

bool CTextService::isContextKeyboardDisabled(ITfContext* pic) const noexcept {
    if (pic == nullptr) return true;
    ComPtr<ITfCompartmentMgr> compMgr;
    if (FAILED(pic->QueryInterface(IID_ITfCompartmentMgr, compMgr.putVoid())) || !compMgr) {
        return false;
    }
    LONG val = 0;
    if (getCompartmentDword(compMgr.get(), GUID_COMPARTMENT_KEYBOARD_DISABLED, val) && val != 0) {
        return true;
    }
    if (getCompartmentDword(compMgr.get(), GUID_COMPARTMENT_EMPTYCONTEXT, val) && val != 0) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// ITfThreadMgrEventSink
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::OnInitDocumentMgr(ITfDocumentMgr*) {
    return S_OK;
}

STDMETHODIMP CTextService::OnUninitDocumentMgr(ITfDocumentMgr*) {
    return S_OK;
}

STDMETHODIMP CTextService::OnSetFocus(ITfDocumentMgr* pdimFocus, ITfDocumentMgr* pdimPrevFocus) {
    try {
        flushPendingServerCancel();
        if (pdimPrevFocus != nullptr && pdimPrevFocus != pdimFocus) {
            lastTested_.clear();
            clearLastValidTargetRect();
            ComPtr<ITfContext> prevCtx;
            if (SUCCEEDED(pdimPrevFocus->GetTop(prevCtx.put())) && prevCtx) {
                commitOnFocusLoss(prevCtx.get());
            } else {
                candidateWindow_.hide();
            }
        }

        focusedContext_.reset();
        if (pdimFocus != nullptr) {
            (void)pdimFocus->GetTop(focusedContext_.put());
            syncStateFromCompartments(true);
            scheduleWarmup();
        } else {
            candidateWindow_.hide();
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CTextService::OnPushContext(ITfContext* pic) {
    try {
        if (pic != nullptr) {
            focusedContext_ = ComPtr<ITfContext>(pic, true);
            syncStateFromCompartments(true);
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CTextService::OnPopContext(ITfContext* pic) {
    try {
        flushPendingServerCancel();
        if (pic != nullptr && focusedContext_.get() == pic) {
            lastTested_.clear();
            clearLastValidTargetRect();
            commitOnFocusLoss(pic);
            focusedContext_.reset();
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

// ---------------------------------------------------------------------------
// ITfCompartmentEventSink
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::OnChange(REFGUID rguid) {
    try {
        if (syncingCompartments_) {
            return S_OK;
        }

        if (::IsEqualGUID(rguid, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) {
            bool open = false;
            if (readKeyboardOpenClose(open)) {
                // 一時英数モード遷移に伴う自身の OPENCLOSE=0 書込の非同期エコーで
                // ユーザーの手動 imeOpen 状態を OFF 上書きしないよう保護する。
                if (!open && mirror_.tempAsciiMode && mirror_.hasComposition) {
                    return S_OK;
                }
                applyExternalImeOpenChange(open, true);
            }
        } else if (::IsEqualGUID(rguid, guids::kCompartmentInputModeConversion)) {
            LONG conv = 0;
            if (readConversionMode(conv)) {
                const bool open = (static_cast<std::uint32_t>(conv) & kConvModeNative) != 0u;
                if (!open && mirror_.tempAsciiMode && mirror_.hasComposition) {
                    return S_OK;
                }
                applyExternalImeOpenChange(open, false);
            }
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

// ---------------------------------------------------------------------------
// ITfCompositionSink
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::OnCompositionTerminated(TfEditCookie, ITfComposition* pComposition) {
    try {
        if (endingComposition_) {
            return S_OK;
        }
        if (mutatingComposition_) {
            // applySnapshotInEditSession の SetText / StartComposition 等から再入した場合:
            // 無効化されたポインタだけ先に手放し、編集ブロック完了後に同期リセットする。
            if (composition_ && (pComposition == nullptr || composition_.get() == pComposition)) {
                composition_.reset();
            }
            terminatedDuringMutation_ = true;
            return S_OK;
        }
        if (syncingCompartments_) {
            // コンパートメント書換え中（一時英数モード遷移等）にホストが既存 Composition を閉じた場合は
            // セッション・ミラーを破棄せず、直後の EditSession (scheduleApplySnapshot) で未確定を再描画する。
            if (composition_ && (pComposition == nullptr || composition_.get() == pComposition)) {
                composition_.reset();
            }
            return S_OK;
        }
        if (pComposition != nullptr && (!composition_ || pComposition != composition_.get())) {
            // 既に閉じた旧 Composition の遅延通知で新規未確定を誤破棄しない
            return S_OK;
        }

        // OnCompositionTerminated は TSF のドキュメント書込ロック (ecWrite) 保持下で呼ばれるため、
        // 同期 IPC Cancel は直接送出せずロック外へ遅延する。
        const auto docLockGuard = pendingCancel_.enterDocumentLock();
        if (composition_ && (pComposition == nullptr || composition_.get() == pComposition)) {
            composition_.reset();
        }
        if (focusedContext_) {
            editQueue_.cancelPendingSnapshotsForContext(focusedContext_);
        }
        candidateWindow_.hide();
        mirror_.clearComposition();
        lastTested_.clear();
        clearLastValidTargetRect();
        writeKeyboardOpenClose(mirror_.effectiveImeOpen());
        updateLangBar();

        // ホストアプリが外部から Composition を打ち切ったため、サーバー側状態も同期リセット予約する
        requestOrDeferServerCancel();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

// ---------------------------------------------------------------------------
// ITfDisplayAttributeProvider
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::EnumDisplayAttributeInfo(IEnumTfDisplayAttributeInfo** ppEnum) {
    if (ppEnum == nullptr) return E_INVALIDARG;
    *ppEnum = nullptr;
    try {
        auto* enumerator = new (std::nothrow) CEnumDisplayAttributeInfo(0);
        if (enumerator == nullptr) return E_OUTOFMEMORY;
        *ppEnum = enumerator;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CTextService::GetDisplayAttributeInfo(REFGUID guid, ITfDisplayAttributeInfo** ppInfo) {
    if (ppInfo == nullptr) return E_INVALIDARG;
    *ppInfo = nullptr;
    try {
        DisplayAttrKind kind = DisplayAttrKind::Input;
        if (::IsEqualGUID(guid, guids::kDisplayAttrInput)) {
            kind = DisplayAttrKind::Input;
        } else if (::IsEqualGUID(guid, guids::kDisplayAttrTargetConverted)) {
            kind = DisplayAttrKind::TargetConverted;
        } else if (::IsEqualGUID(guid, guids::kDisplayAttrConverted)) {
            kind = DisplayAttrKind::Converted;
        } else {
            return E_INVALIDARG;
        }

        auto* info = new (std::nothrow) CDisplayAttributeInfo(kind);
        if (info == nullptr) return E_OUTOFMEMORY;
        *ppInfo = info;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

// ---------------------------------------------------------------------------
// ITfKeyEventSink & IPC 変換連携
// ---------------------------------------------------------------------------

STDMETHODIMP CTextService::OnSetFocus(BOOL fForeground) {
    try {
        flushPendingServerCancel();
        lastTested_.clear();
        if (!fForeground) {
            clearLastValidTargetRect();
            candidateWindow_.hide();
        } else {
            syncStateFromCompartments(true);
            scheduleWarmup();
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

RawKeyInput CTextService::buildRawKeyInput(WPARAM wParam, LPARAM lParam) const noexcept {
    const HKL hkl = ::GetKeyboardLayout(0);
    RawKeyInput raw;
    raw.vk       = resolveVirtualKeyFromLParam(wParam, lParam, hkl);
    raw.scanCode = static_cast<std::uint8_t>((lParam >> 16) & 0xFFu);

    BYTE keyState[256] = {};
    const bool hasKbState = (::GetKeyboardState(keyState) != FALSE);

    auto isKeyDown = [&](int vk) noexcept -> bool {
        if (hasKbState && (keyState[vk] & 0x80) != 0) return true;
        if ((::GetKeyState(vk) & 0x8000) != 0) return true;
        return false;
    };

    // Issue #8: WinUI / XAML / Chromium 等の TSF スレッドで GetKeyboardState / GetKeyState の
    // Shift 状態が遅延・欠落する場合があるため、左右 Shift および物理キー状態 (GetAsyncKeyState) も併せて参照する。
    const bool asyncShift =
        ((::GetAsyncKeyState(VK_SHIFT) | ::GetAsyncKeyState(VK_LSHIFT) | ::GetAsyncKeyState(VK_RSHIFT)) & 0x8000) != 0;
    raw.shiftDown = isKeyDown(VK_SHIFT) || isKeyDown(VK_LSHIFT) || isKeyDown(VK_RSHIFT) || asyncShift;
    raw.ctrlDown  = isKeyDown(VK_CONTROL) || isKeyDown(VK_LCONTROL) || isKeyDown(VK_RCONTROL);
    raw.altDown   = isKeyDown(VK_MENU) || isKeyDown(VK_LMENU) || isKeyDown(VK_RMENU);
    raw.winDown   = isKeyDown(VK_LWIN) || isKeyDown(VK_RWIN);
    // Issue #14: Tab 物理押下中か（遅延・保留せず同時押し数字キー判定のみに使用）
    raw.tabDown   = isKeyDown(VK_TAB);

    // ToUnicodeEx へ渡す keyState にも最新の Shift 状態を反映する
    if (raw.shiftDown) {
        keyState[VK_SHIFT] |= 0x80;
    }

    // ToUnicodeEx のフラグ 0x04 (Win10 1607+): キーボード内部状態（デッドキー等）を書き換えない
    const UINT scanCode = static_cast<UINT>(raw.scanCode);
    wchar_t wbuf[4]     = {};
    const int rc        = ::ToUnicodeEx(raw.vk, scanCode, keyState, wbuf, 4, 0x04u, hkl);
    if (rc == 1) {
        raw.unicodeChar = static_cast<std::uint32_t>(wbuf[0]);
    } else if (rc <= 0 && !raw.ctrlDown && !raw.altDown && !raw.winDown &&
               raw.vk >= 'A' && raw.vk <= 'Z') {
        const bool capsOn = hasKbState && ((keyState[VK_CAPITAL] & 0x01) != 0);
        const bool upper  = (raw.shiftDown != capsOn);
        raw.unicodeChar   = static_cast<std::uint32_t>(upper ? raw.vk : (raw.vk + ('a' - 'A')));
    } else if (rc <= 0 && !raw.shiftDown && !raw.ctrlDown && !raw.altDown && !raw.winDown &&
               raw.vk >= '0' && raw.vk <= '9') {
        raw.unicodeChar = static_cast<std::uint32_t>(raw.vk);
    } else if (rc <= 0 && !raw.shiftDown && !raw.ctrlDown && !raw.altDown && !raw.winDown &&
               (raw.vk == kVkOemMinus || raw.vk == kVkSubtract)) {
        raw.unicodeChar = static_cast<std::uint32_t>('-');
    }

    // Issue #8: Shift 押下中の英字キー (A..Z) は常に大文字として確実に伝達する
    if (raw.shiftDown && !raw.ctrlDown && !raw.altDown && !raw.winDown &&
        raw.vk >= 'A' && raw.vk <= 'Z') {
        raw.unicodeChar = static_cast<std::uint32_t>(raw.vk);
    }
    return raw;
}

VOID CALLBACK CTextService::warmupThreadpoolCallback(PTP_CALLBACK_INSTANCE /*instance*/,
                                                     PVOID context) noexcept {
    struct DllRefGuard {
        ~DllRefGuard() noexcept { dllRelease(); }
    } dllGuard;

    std::unique_ptr<std::shared_ptr<WarmupContext>> holder(
        static_cast<std::shared_ptr<WarmupContext>*>(context));
    std::shared_ptr<WarmupContext> ctx;
    if (holder) {
        ctx = std::move(*holder);
        holder.reset();
    }
    if (!ctx) {
        return;
    }

    struct InFlightGuard {
        std::shared_ptr<WarmupContext> c;
        ~InFlightGuard() noexcept {
            c->lifecycle.end();
        }
    } inFlightGuard{ctx};

    try {
        if (!ctx->lifecycle.isCancelled() && ctx->client) {
            // 接続のみで放置するとサーバー側 Step 1 で pipe_initial_auth_timeout (5 秒) と
            // maxPendingConnections 枠滞留を起こすため、ping(0) で即座に認証を完了させる。
            // 通常完了後にここで disconnect() すると UI スレッドの createSession() との競合や
            // OnSetFocus ごとの再接続チャーンを招くため、キャンセル時のみ切断する。
            (void)ctx->client->ping(0, ctx->stopEvent.get());
            if (ctx->lifecycle.isCancelled()) {
                ctx->client->disconnect();
            }
        }
    } catch (...) {}
}

void CTextService::scheduleWarmup() noexcept {
    if (!active_ || !pipeClient_ || !warmupCtx_) {
        return;
    }
    if (pipeClient_->state() != ipc::ClientState::Disconnected) {
        return;
    }
    if (!warmupCtx_->lifecycle.tryBegin()) {
        return;
    }

    bool refAdded = false;
    try {
        auto holder = std::make_unique<std::shared_ptr<WarmupContext>>(warmupCtx_);
        dllAddRef();
        refAdded = true;

        TP_CALLBACK_ENVIRON env{};
        ::InitializeThreadpoolEnvironment(&env);
        if (g_hInst != nullptr) {
            ::SetThreadpoolCallbackLibrary(&env, static_cast<PVOID>(g_hInst));
        }
        const BOOL submitted = ::TrySubmitThreadpoolCallback(
            &CTextService::warmupThreadpoolCallback, holder.get(), &env);
        ::DestroyThreadpoolEnvironment(&env);

        if (submitted != FALSE) {
            (void)holder.release();
        } else {
            warmupCtx_->lifecycle.end();
            dllRelease();
        }
    } catch (...) {
        warmupCtx_->lifecycle.end();
        if (refAdded) {
            dllRelease();
        }
    }
}

bool CTextService::ensureRemoteSession(bool allowTimeoutRetry,
                                       bool* outUsedTimeoutRetry,
                                       bool* outBusy) noexcept {
    if (outUsedTimeoutRetry != nullptr) {
        *outUsedTimeoutRetry = false;
    }
    if (outBusy != nullptr) {
        *outBusy = false;
    }
    if (!pipeClient_) return false;
    if (sessionId_ != 0 && pipeClient_->isConnected()) return true;

    try {
        ipc::CreateSessionRequest req;
        req.clientPid  = static_cast<std::uint32_t>(::GetCurrentProcessId());
        req.clientArch = ipc::currentClientArch();
        req.clientName = currentProcessFileNameUtf8();

        // バックグラウンド ping(0) が mutex_ を保持中であれば待機せず即座に Busy で逃がす
        auto res = pipeClient_->tryCreateSession(req);
        if (res.error == ipc::RpcError::Busy) {
            if (outBusy != nullptr) {
                *outBusy = true;
            }
            return false;
        }

        // 切断後やセッション再作成時は旧セッション向けの保留中 Cancel と imeOpen 同期予約を必ず破棄し、
        // 新セッション（サーバー再起動で同一数値 ID が再利用された場合を含む）への誤爆を防ぐ。
        pendingCancel_.clearPending();
        pendingServerImeOpenSync_ = false;

        if (res.error == ipc::RpcError::Disconnected) {
            if (pipeClient_->state() != ipc::ClientState::CircuitOpen) {
                res = pipeClient_->tryCreateSession(req);
                if (res.error == ipc::RpcError::Busy) {
                    if (outBusy != nullptr) {
                        *outBusy = true;
                    }
                    return false;
                }
            }
        } else if (allowTimeoutRetry &&
                   res.error == ipc::RpcError::Timeout &&
                   pipeClient_->state() != ipc::ClientState::CircuitOpen) {
            if (outUsedTimeoutRetry != nullptr) {
                *outUsedTimeoutRetry = true;
            }
            res = pipeClient_->tryCreateSession(req);
            if (res.error == ipc::RpcError::Busy) {
                if (outBusy != nullptr) {
                    *outBusy = true;
                }
                return false;
            }
        }
        if (!res.ok() || res.value.status != ipc::Status::Ok || res.value.sessionId == 0) {
            invalidateSessionId();
            return false;
        }
        sessionId_ = res.value.sessionId;
        pendingCancel_.clearPending();
        pendingServerImeOpenSync_ = false;
        if (!mirror_.imeOpen) {
            (void)pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::SetImeClose);
        }
        return true;
    } catch (...) {
        invalidateSessionId();
        return false;
    }
}

bool CTextService::flushPendingServerImeOpenSync(bool allowTimeoutRetry,
                                                 bool* outUsedTimeoutRetry) noexcept {
    if (outUsedTimeoutRetry != nullptr) {
        *outUsedTimeoutRetry = false;
    }
    if (!pendingServerImeOpenSync_) {
        return true;
    }
    pendingServerImeOpenSync_ = false;
    if (!mirror_.imeOpen || mirror_.hasComposition ||
        !pipeClient_ || sessionId_ == 0 || !pipeClient_->isConnected()) {
        return true;
    }
    try {
        const auto res = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::SetImeOpen);
        if (res.ok() && res.value.status == ipc::Status::Ok) {
            return true;
        }
        const bool circuitOpen =
            !pipeClient_ || pipeClient_->state() == ipc::ClientState::CircuitOpen;
        const InitialKeyRpcFailureKind failKind = classifyInitialKeyRpcFailure(res);
        if (shouldRetryInitialKeyRpc(failKind, mirror_.hasComposition, circuitOpen, allowTimeoutRetry)) {
            if (failKind == InitialKeyRpcFailureKind::Timeout && outUsedTimeoutRetry != nullptr) {
                *outUsedTimeoutRetry = true;
            }
            invalidateSessionId();
            return ensureRemoteSession(false, nullptr);
        }
        return false;
    } catch (...) {
        invalidateSessionId();
        return false;
    }
}

ipc::RpcResult<ipc::SessionStateResponse> CTextService::sendTestKeyWithRecovery(
    const ipc::KeyEvent& ipcKey) {
    flushPendingServerCancel();
    ipc::RpcResult<ipc::SessionStateResponse> res;
    bool busy = false;
    if (!ensureRemoteSession(false, nullptr, &busy)) {
        res.error = busy ? ipc::RpcError::Busy : ipc::RpcError::NotConnected;
        return res;
    }
    if (!flushPendingServerImeOpenSync(false, nullptr)) {
        res.error = ipc::RpcError::NotConnected;
        return res;
    }

    res = pipeClient_->testKeyEvent(sessionId_, ipcKey);
    const bool circuitOpen =
        !pipeClient_ || pipeClient_->state() == ipc::ClientState::CircuitOpen;
    if (shouldRetryInitialKeyRpc(classifyInitialKeyRpcFailure(res),
                                 mirror_.hasComposition,
                                 circuitOpen,
                                 /*timeoutRetryAvailable=*/false)) {
        invalidateSessionId();
        if (ensureRemoteSession(false, nullptr)) {
            res = pipeClient_->testKeyEvent(sessionId_, ipcKey);
        }
    }

    if (res.ok() &&
        res.value.status == ipc::Status::Ok &&
        shouldResyncServerImeOpen(mirror_, res.value.snapshot) &&
        pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
        const auto syncRes = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::SetImeOpen);
        if (syncRes.ok() && syncRes.value.status == ipc::Status::Ok) {
            res = pipeClient_->testKeyEvent(sessionId_, ipcKey);
        } else if ((syncRes.ok() && syncRes.value.status == ipc::Status::UnknownSession) ||
                   isRecoverableDisconnect(syncRes.error)) {
            invalidateSessionId();
            if (ensureRemoteSession(false, nullptr)) {
                res = pipeClient_->testKeyEvent(sessionId_, ipcKey);
            }
        }
    }
    return res;
}

ipc::RpcResult<ipc::SessionStateResponse> CTextService::sendKeyWithRecovery(
    const ipc::KeyEvent& ipcKey) {
    flushPendingServerCancel();
    ipc::RpcResult<ipc::SessionStateResponse> res;

    // !hasComposition の初回キーに限り、Timeout 時の再接続・リトライ予算を最大 1 回だけ付与する。
    // CircuitOpen 到達後はリトライせず即抜けるため、サーバー完全停止時の UI 凍結を悪化させない。
    bool timeoutRetryAvailable = !mirror_.hasComposition;
    bool usedTimeoutRetry      = false;
    bool busy                  = false;
    if (!ensureRemoteSession(timeoutRetryAvailable, &usedTimeoutRetry, &busy)) {
        res.error = busy ? ipc::RpcError::Busy : ipc::RpcError::NotConnected;
        return res;
    }
    if (usedTimeoutRetry) {
        timeoutRetryAvailable = false;
    }

    usedTimeoutRetry = false;
    if (!flushPendingServerImeOpenSync(timeoutRetryAvailable, &usedTimeoutRetry)) {
        res.error = ipc::RpcError::NotConnected;
        return res;
    }
    if (usedTimeoutRetry) {
        timeoutRetryAvailable = false;
    }

    res = pipeClient_->keyEvent(sessionId_, ipcKey);
    const bool circuitOpen =
        !pipeClient_ || pipeClient_->state() == ipc::ClientState::CircuitOpen;
    const InitialKeyRpcFailureKind failKind = classifyInitialKeyRpcFailure(res);
    if (shouldRetryInitialKeyRpc(failKind, mirror_.hasComposition, circuitOpen, timeoutRetryAvailable)) {
        if (failKind == InitialKeyRpcFailureKind::Timeout) {
            timeoutRetryAvailable = false;
        }
        invalidateSessionId();
        if (ensureRemoteSession(timeoutRetryAvailable, nullptr)) {
            res = pipeClient_->keyEvent(sessionId_, ipcKey);
        }
    }

    // 応答レベルの状態ズレ救済（最大 1 回）:
    // ホスト・TSF 側が手動 ON (mirror_.imeOpen == true) かつ未変換中なのに、
    // サーバー側が imeOpen == false のまま consumed == false を返した場合に SetImeOpen を再同期して再送する。
    if (res.ok() &&
        res.value.status == ipc::Status::Ok &&
        shouldResyncServerImeOpen(mirror_, res.value.snapshot) &&
        pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
        const auto syncRes = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::SetImeOpen);
        if (syncRes.ok() && syncRes.value.status == ipc::Status::Ok) {
            res = pipeClient_->keyEvent(sessionId_, ipcKey);
        } else if ((syncRes.ok() && syncRes.value.status == ipc::Status::UnknownSession) ||
                   isRecoverableDisconnect(syncRes.error)) {
            invalidateSessionId();
            if (ensureRemoteSession(false, nullptr)) {
                res = pipeClient_->keyEvent(sessionId_, ipcKey);
            }
        }
    }
    return res;
}

void CTextService::setImeOpen(bool nextOpen, ITfContext* pic) {
    // M-1: 言語バー／モード変更コールバック経路での同期 RequestEditSession 再入による破棄 UAF を防ぐ
    ComPtr<CTextService> selfRef(this, true);
    ComPtr<ITfContext>   ctxRef(pic, true);
    if (!active_) {
        return;
    }
    // コンポジションを維持したまま（EndComposition を呼ばずに）日英モードを切り替える
    mirror_.imeOpen = nextOpen;
    if (nextOpen && mirror_.tempAsciiMode) {
        mirror_.tempAsciiMode = false;
    }
    syncServerImeOpenState(nextOpen, ctxRef.get());
    if (!active_) {
        return;
    }
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    updateLangBar();
}

void CTextService::toggleImeOpenClose(ITfContext* pic) {
    ComPtr<CTextService> selfRef(this, true);
    ComPtr<ITfContext>   ctxRef(pic, true);
    if (!active_) {
        return;
    }
    const ipc::CommitActionKind action = applyCompositionPreservingToggle(mirror_);
    const bool nextOpen                = (action == ipc::CommitActionKind::SetImeOpen);
    syncServerImeOpenState(nextOpen, ctxRef.get());
    if (!active_) {
        return;
    }
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    updateLangBar();
}

void CTextService::commitOnFocusLoss(ITfContext* prevContext) {
    // 保留中 Cancel がある場合は、フォーカス喪失の Commit より先に Cancel を送出して誤確定・誤学習を防ぐ
    flushPendingServerCancel();
    candidateWindow_.hide();
    mirror_.canUndoLastCommit = false;

    if (!mirror_.hasComposition && !composition_) {
        // Stage 6: 未確定文字列が無い場合でも、別テキストボックス・ウィンドウへのフォーカス移動時に
        // サーバー側の確定済み左文脈バッファ (LeftContextBuffer) が他コンテキストへ漏洩しないようクリアする。
        if (pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
            const auto res = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::Commit);
            if (res.ok() && res.value.status == ipc::Status::UnknownSession) {
                invalidateSessionId();
            }
        }
        return;
    }

    if (pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
        const auto res = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::Commit);
        if (res.ok() && res.value.status == ipc::Status::Ok) {
            mirror_.updateFromSnapshot(res.value.snapshot);
            updateLangBar();
            if (prevContext != nullptr) {
                scheduleApplySnapshot(prevContext, res.value.snapshot);
            }
            return;
        }
    }

    // サーバー不在・切断時は既存テキストを残して安全に Composition を閉じる
    invalidateSessionId();
    mirror_.clearComposition();
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    updateLangBar();
    if (prevContext != nullptr && composition_) {
        scheduleFailSafeEndComposition(prevContext);
    }
}

void CTextService::handleServerFailure(ITfContext* pic) noexcept {
    invalidateSessionId();
    mirror_.clearComposition();
    lastTested_.clear();
    clearLastValidTargetRect();
    candidateWindow_.hide();
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    updateLangBar();

    if (composition_ && pic != nullptr) {
        scheduleFailSafeEndComposition(pic);
    }
}

STDMETHODIMP CTextService::OnTestKeyDown(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) {
    if (pfEaten == nullptr) return E_INVALIDARG;
    *pfEaten = FALSE;
    lastTested_.clear();

    try {
        if (!active_ || pic == nullptr) {
            return S_OK;
        }
        flushPendingServerCancel();
        if (isContextKeyboardDisabled(pic)) {
            // Issue #13: GUID_COMPARTMENT_EMPTYCONTEXT が立っていても「半角/全角」トグル自体は通す
            if (!isContextHardDisabled(pic) && isImeToggleKey(buildRawKeyInput(wParam, lParam))) {
                *pfEaten = TRUE;
            }
            return S_OK;
        }

        if (!mirror_.hasComposition) {
            syncStateFromCompartments(false);
        }

        const RawKeyInput raw = buildRawKeyInput(wParam, lParam);
        ipc::KeyEvent     ipcKey;
        const KeyDecision decision = classifyKeyEvent(mirror_, raw, ipcKey);

        auto saveTested = [&]() noexcept {
            lastTested_.valid          = true;
            lastTested_.raw            = raw;
            lastTested_.decision       = decision;
            lastTested_.ipcKey         = ipcKey;
            lastTested_.imeOpen        = mirror_.imeOpen;
            lastTested_.hasComposition = mirror_.hasComposition;
            lastTested_.canUndo        = mirror_.canUndoLastCommit;
            lastTested_.context        = ComPtr<ITfContext>(pic, true);
        };

        switch (decision) {
        case KeyDecision::PassThrough:
            // #47: TSF は OnTestKeyDown で *pfEaten = FALSE を返すと OnKeyDown を呼ばないため、
            //      IDLE で通過する非修飾キー（Ctrl+C/A/V 等）押下時点でローカル Undo 可否をクリアする。
            onPassThroughKeyDown(mirror_, raw);
            // ASCII モード・未変換中の非対象キーは IPC 0 回で即通過
            saveTested();
            *pfEaten = FALSE;
            return S_OK;

        case KeyDecision::ToggleImeOpenClose:
            saveTested();
            *pfEaten = TRUE;
            return S_OK;

        case KeyDecision::EatLocallyThenKey:
            if (!pipeClient_) {
                *pfEaten = FALSE;
                return S_OK;
            }
            // 未接続・サーキットブレーカー開放中の初回キーは OnTestKeyDown 側で接続確立を済ませ、
            // バックグラウンドウォームアップ中の mutex_ 競合 (Busy) や接続不可時は待機せず *pfEaten = FALSE を返す。
            // 既に Connected の通常時はロックフリー判定のみで IPC 0 回・即 *pfEaten = TRUE。
            if (pipeClient_->state() != ipc::ClientState::Connected) {
                if (pipeClient_->tryConnect() != ipc::RpcError::Ok) {
                    *pfEaten = FALSE;
                    return S_OK;
                }
            }
            saveTested();
            *pfEaten = TRUE;
            return S_OK;

        case KeyDecision::QueryServerTestKey: {
            const auto res = sendTestKeyWithRecovery(ipcKey);
            if (res.error == ipc::RpcError::Busy) {
                *pfEaten = FALSE;
                return S_OK;
            }
            if (!res.ok() || res.value.status != ipc::Status::Ok) {
                handleServerFailure(pic);
                *pfEaten = FALSE;
                return S_OK;
            }
            if (res.value.snapshot.consumed) {
                saveTested();
                *pfEaten = TRUE;
            } else {
                *pfEaten = FALSE;
            }
            return S_OK;
        }
        }
        return S_OK;
    } catch (...) {
        handleServerFailure(pic);
        *pfEaten = FALSE;
        return S_OK;
    }
}

STDMETHODIMP CTextService::OnKeyDown(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) {
    if (pfEaten == nullptr) return E_INVALIDARG;
    *pfEaten = FALSE;

    // ワンショット消費: 不一致・早期リターン・例外を含め必ず即破棄する
    TestedKeyCache tested = std::move(lastTested_);
    lastTested_.clear();

    try {
        if (!active_ || pic == nullptr) {
            return S_OK;
        }
        flushPendingServerCancel();
        if (isContextKeyboardDisabled(pic)) {
            // Issue #13: OnTestKeyDown と厳密一致させ、EMPTYCONTEXT でも「半角/全角」トグルを通す
            if (!isContextHardDisabled(pic) && isImeToggleKey(buildRawKeyInput(wParam, lParam))) {
                toggleImeOpenClose(pic);
                *pfEaten = TRUE;
            }
            return S_OK;
        }

        if (!mirror_.hasComposition) {
            syncStateFromCompartments(false);
        }

        const HKL           hkl      = ::GetKeyboardLayout(0);
        const std::uint16_t vk       = resolveVirtualKeyFromLParam(wParam, lParam, hkl);
        const std::uint8_t  scanCode = static_cast<std::uint8_t>((lParam >> 16) & 0xFFu);

        const bool canReuseTested =
            tested.valid &&
            tested.context.get() == pic &&
            tested.raw.vk == vk &&
            tested.raw.scanCode == scanCode &&
            tested.imeOpen == mirror_.imeOpen &&
            tested.hasComposition == mirror_.hasComposition &&
            tested.canUndo == mirror_.canUndoLastCommit;

        RawKeyInput   raw{};
        ipc::KeyEvent ipcKey{};
        KeyDecision   decision = KeyDecision::PassThrough;
        if (canReuseTested) {
            raw      = tested.raw;
            ipcKey   = tested.ipcKey;
            decision = tested.decision;
        } else {
            raw = buildRawKeyInput(wParam, lParam);
            if (tested.valid) {
                raw = mergeTestedShiftIntoKeyDown(tested.raw, raw);
            }
            decision = classifyKeyEvent(mirror_, raw, ipcKey);
        }

        if (decision == KeyDecision::PassThrough) {
            onPassThroughKeyDown(mirror_, raw);
            *pfEaten = FALSE;
            return S_OK;
        }

        focusedContext_ = ComPtr<ITfContext>(pic, true);

        if (decision == KeyDecision::ToggleImeOpenClose) {
            toggleImeOpenClose(pic);
            *pfEaten = TRUE;
            return S_OK;
        }

        const auto res = sendKeyWithRecovery(ipcKey);
        if (res.error == ipc::RpcError::Busy) {
            *pfEaten = FALSE;
            return S_OK;
        }
        if (!res.ok() || res.value.status != ipc::Status::Ok) {
            handleServerFailure(pic);
            *pfEaten = FALSE;
            return S_OK;
        }

        const bool prevEffectiveOpen = mirror_.effectiveImeOpen();
        mirror_.updateFromSnapshot(res.value.snapshot);
        const bool nextEffectiveOpen = mirror_.effectiveImeOpen();
        if (nextEffectiveOpen != prevEffectiveOpen) {
            writeKeyboardOpenClose(nextEffectiveOpen);
            updateLangBar();
        }
        *pfEaten = res.value.snapshot.consumed ? TRUE : FALSE;

        if (res.value.snapshot.consumed) {
            if (!res.value.snapshot.candidates.visible || res.value.snapshot.candidates.items.empty()) {
                // Space 即確定 ("GitHub ") や Enter / Esc 時に非同期 EditSession 完了を待たず即時非表示化し残像を防ぐ
                candidateWindow_.hide();
            }
            if (res.value.snapshot.undoCommit.active) {
                // #46: Undo 周囲削除は同期 EditSession 限定で即時検証し、不可・失敗時は
                // サーバー側 Cancel（recordUndo 抑止）＋ *pfEaten = FALSE でホストへ返却する。
                if (!tryApplyUndoSnapshotSync(pic, res.value.snapshot)) {
                    *pfEaten = FALSE;
                }
            } else {
                scheduleApplySnapshot(pic, res.value.snapshot);
            }
        }
        return S_OK;
    } catch (...) {
        handleServerFailure(pic);
        *pfEaten = FALSE;
        return S_OK;
    }
}

STDMETHODIMP CTextService::OnTestKeyUp(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) {
    if (pfEaten == nullptr) return E_INVALIDARG;
    *pfEaten = FALSE;
    try {
        if (!active_ || pic == nullptr || isContextHardDisabled(pic)) {
            return S_OK;
        }
        const std::uint16_t vk = resolveVirtualKeyFromLParam(wParam, lParam, ::GetKeyboardLayout(0));
        if (shouldEatKeyUp(vk)) {
            *pfEaten = TRUE;
        }
        return S_OK;
    } catch (...) {
        return S_OK;
    }
}

STDMETHODIMP CTextService::OnKeyUp(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) {
    if (pfEaten == nullptr) return E_INVALIDARG;
    *pfEaten = FALSE;
    try {
        if (!active_ || pic == nullptr || isContextHardDisabled(pic)) {
            return S_OK;
        }
        const std::uint16_t vk = resolveVirtualKeyFromLParam(wParam, lParam, ::GetKeyboardLayout(0));
        if (shouldEatKeyUp(vk)) {
            *pfEaten = TRUE;
        }
        return S_OK;
    } catch (...) {
        return S_OK;
    }
}

STDMETHODIMP CTextService::OnPreservedKey(ITfContext* pic, REFGUID rguid, BOOL* pfEaten) {
    if (pfEaten == nullptr) return E_INVALIDARG;
    *pfEaten = FALSE;

    try {
        if (!active_) {
            return S_OK;
        }

        bool matchedToggle = false;
        for (const GUID& guid : kPreservedKeyGuids) {
            if (::IsEqualGUID(rguid, guid)) {
                matchedToggle = true;
                break;
            }
        }
        if (!matchedToggle) {
            return S_OK;
        }

        if (pic != nullptr) {
            // Issue #13: GUID_COMPARTMENT_EMPTYCONTEXT のみでは「半角/全角」トグルを遮断しない
            if (isContextHardDisabled(pic)) {
                return S_OK;
            }
            focusedContext_ = ComPtr<ITfContext>(pic, true);
        }

        // OS へ処理を渡さず消費し、EndComposition を呼ばずに未確定保持のままモード切替する
        flushPendingServerCancel();
        toggleImeOpenClose(pic);
        *pfEaten = TRUE;
        return S_OK;
    } catch (...) {
        return S_OK;
    }
}

void CTextService::onCandidateClicked(std::uint32_t globalIndex) {
    // M-1: CandidateWindow からのクリックコールバック経路でスタックローカル寿命の自己 COM 参照をピン留めし、
    // 同期 RequestEditSession やフォーカス移動による Deactivate()/Release() 再入時の UAF を防止する。
    ComPtr<CTextService> selfRef(this, true);
    ComPtr<ITfContext>   ctxRef = focusedContext_;
    try {
        if (!active_ || !ctxRef || !pipeClient_ || sessionId_ == 0) {
            candidateWindow_.hide();
            return;
        }
        if (pendingCancel_.hasPending()) {
            // 直前の異常終了による保留 Cancel がある場合は古い候補確定を無視し Cancel のみ送出する
            flushPendingServerCancel();
            candidateWindow_.hide();
            return;
        }

        const auto res = pipeClient_->selectCandidate(sessionId_, globalIndex);
        if (!active_) {
            return;
        }
        if (!res.ok() || res.value.status != ipc::Status::Ok) {
            handleServerFailure(ctxRef.get());
            return;
        }

        const bool prevEffectiveOpen = mirror_.effectiveImeOpen();
        mirror_.updateFromSnapshot(res.value.snapshot);
        const bool nextEffectiveOpen = mirror_.effectiveImeOpen();
        if (nextEffectiveOpen != prevEffectiveOpen) {
            writeKeyboardOpenClose(nextEffectiveOpen);
            updateLangBar();
        }
        if (!active_) {
            return;
        }
        if (res.value.snapshot.consumed) {
            if (!res.value.snapshot.candidates.visible || res.value.snapshot.candidates.items.empty()) {
                candidateWindow_.hide();
            }
            scheduleApplySnapshot(ctxRef.get(), res.value.snapshot);
        }
    } catch (...) {
        if (active_) {
            handleServerFailure(ctxRef.get());
        }
    }
}

// ---------------------------------------------------------------------------
// ITfEditSession (TF_ES_ASYNCDONTCARE | TF_ES_READWRITE)
// ---------------------------------------------------------------------------

void CTextService::scheduleApplySnapshot(ITfContext* pic, const ipc::SessionSnapshot& snap) {
    if (pic == nullptr || clientId_ == TF_CLIENTID_NULL) return;

    ComPtr<ITfContext> ctxRef(pic, true);
    if (editQueue_.enqueueSnapshot(ctxRef, snap)) {
        dispatchEditSession(std::move(ctxRef));
    }
}

bool CTextService::tryApplyUndoSnapshotSync(ITfContext* pic,
                                            const ipc::SessionSnapshot& snap) noexcept {
    auto abortUndo = [&]() noexcept {
        // 先行する非同期 EditSession キューや既存 composition_ を巻き込んで破棄せず、
        // ローカル状態を IDLE 側へ戻してサーバー側 Undo のみ即時 Cancel（ロック内は pendingCancel_ へ退避）する。
        mirror_.clearComposition();
        lastTested_.clear();
        clearLastValidTargetRect();
        candidateWindow_.hide();
        writeKeyboardOpenClose(mirror_.effectiveImeOpen());
        updateLangBar();
        requestOrDeferServerCancel();
        flushPendingServerCancel();
    };

    if (!active_ || pic == nullptr || clientId_ == TF_CLIENTID_NULL) {
        abortUndo();
        return false;
    }

    // 先行 EditSession（直前確定など）が非同期完了待ちの間は Undo を同期差し込みせず即時中断する。
    // editQueue_.cancelPendingSnapshotsForContext は呼ばず先行スナップショットを保全する。
    if (editQueue_.inFlight() || !editQueue_.empty()) {
        abortUndo();
        return false;
    }

    try {
        ComPtr<CTextService> selfRef(this, true);
        ComPtr<ITfContext>   ctxRef(pic, true);
        auto                 cancelled = std::make_shared<std::atomic<bool>>(false);

        auto* session = new (std::nothrow) CEditSession(
            [selfRef, ctxRef, snap, cancelled](TfEditCookie ec) -> HRESULT {
                if (cancelled->load(std::memory_order_acquire)) {
                    return E_ABORT;
                }
                const auto docLockGuard = selfRef->pendingCancel_.enterDocumentLock();
                return selfRef->applySnapshotInEditSession(ctxRef.get(), ec, snap, true);
            });
        if (session == nullptr) {
            abortUndo();
            return false;
        }

        // #46: TF_ES_ASYNCDONTCARE は付けず TF_ES_SYNC | TF_ES_READWRITE 限定で実行し、
        // TF_S_ASYNC 遅延による後続キー競合・新コンポジション誤消去・recordUndo 先行確定を構造的に排除する。
        HRESULT       hrSession = S_OK;
        const HRESULT hr        = pic->RequestEditSession(
            clientId_,
            session,
            TF_ES_SYNC | TF_ES_READWRITE,
            &hrSession);
        const bool executed = session->wasExecuted();
        session->disarmAbort();
        session->Release();

        if (hr != S_OK || hrSession != S_OK || !executed) {
            // 想定外にホストが TF_S_ASYNC 等で遅延保持した場合でも後発 DoEditSession を無害化する
            cancelled->store(true, std::memory_order_release);
            if (pendingCancel_.hasPending()) {
                // applySnapshotInEditSession 内の resetCompositionStateOnAbort(false) が
                // ローカル状態クリア＋遅延 Cancel 予約済みのため、ロック外で即フラッシュする
                flushPendingServerCancel();
            } else {
                abortUndo();
            }
            return false;
        }

        flushPendingServerCancel();
        return true;
    } catch (...) {
        abortUndo();
        return false;
    }
}

void CTextService::scheduleFailSafeEndComposition(ITfContext* pic) noexcept {
    if (pic == nullptr || clientId_ == TF_CLIENTID_NULL) return;

    try {
        ComPtr<ITfContext> ctxRef(pic, true);
        if (editQueue_.enqueueFailSafeEnd(ctxRef)) {
            dispatchEditSession(std::move(ctxRef));
        }
    } catch (...) {}
}

void CTextService::invalidateSessionId() noexcept {
    sessionId_ = 0;
    pendingCancel_.clearPending();
    pendingServerImeOpenSync_ = false;
}

void CTextService::sendServerCancelIfConnected(std::uint64_t targetSessionId) noexcept {
    if (!pipeClient_ || targetSessionId == 0) {
        return;
    }
    if (!pipeClient_->isConnected()) {
        if (sessionId_ == targetSessionId) {
            invalidateSessionId();
        }
        return;
    }
    try {
        const auto res = pipeClient_->commitAction(targetSessionId, ipc::CommitActionKind::Cancel);
        if (!res.ok() || res.value.status == ipc::Status::UnknownSession) {
            if (sessionId_ == targetSessionId) {
                invalidateSessionId();
            }
        }
    } catch (...) {
        if (sessionId_ == targetSessionId) {
            invalidateSessionId();
        }
    }
}

void CTextService::requestOrDeferServerCancel() noexcept {
    if (!pipeClient_ || sessionId_ == 0) {
        pendingCancel_.clearPending();
        return;
    }
    if (!pipeClient_->isConnected()) {
        invalidateSessionId();
        return;
    }
    // 4-2: DoEditSession / OnCompositionTerminated のドキュメントロック保持中は
    // 同期 IPC Cancel を直接呼ばず sessionId のみ記録し、ロック外で flushPendingServerCancel() する。
    if (pendingCancel_.requestCancel(sessionId_)) {
        sendServerCancelIfConnected(sessionId_);
    }
}

void CTextService::flushPendingServerCancel() noexcept {
    if (pendingCancel_.inDocumentLock() || !pendingCancel_.hasPending()) {
        return;
    }
    if (!pipeClient_) {
        pendingCancel_.clearPending();
        return;
    }
    if (!pipeClient_->isConnected()) {
        invalidateSessionId();
        return;
    }
    const std::uint64_t targetSid = pendingCancel_.takePendingIfMatches(sessionId_);
    if (targetSid == 0) {
        return;
    }
    sendServerCancelIfConnected(targetSid);
}

void CTextService::resetCompositionStateOnAbort(bool clearLocalComposition) noexcept {
    if (clearLocalComposition) {
        composition_.reset();
    }
    mirror_.clearComposition();
    lastTested_.clear();
    clearLastValidTargetRect();
    candidateWindow_.hide();
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    updateLangBar();
    requestOrDeferServerCancel();
}

void CTextService::dispatchEditSession(ComPtr<ITfContext> ctx) noexcept {
    while (ctx && active_ && clientId_ != TF_CLIENTID_NULL) {
        try {
            ComPtr<CTextService> selfRef(this, true);
            ComPtr<ITfContext>   ctxRef       = ctx;
            const std::uint64_t  sessionToken = editQueue_.inFlightToken();

            auto handleDroppedOps = [&](const ComPtr<ITfContext>& droppedCtx) noexcept {
                const bool affectsActive =
                    !focusedContext_ || focusedContext_.get() == droppedCtx.get();
                if (affectsActive) {
                    resetCompositionStateOnAbort(true);
                } else if (!mirror_.candidateVisible) {
                    candidateWindow_.hide();
                }
            };

            auto* session = new (std::nothrow) CEditSession(
                [selfRef, ctxRef](TfEditCookie ec) -> HRESULT {
                    return selfRef->drainEditSessionQueueInEditSession(ctxRef.get(), ec);
                },
                [selfRef, ctxRef, sessionToken]() noexcept {
                    selfRef->onEditSessionAborted(ctxRef, sessionToken);
                });
            if (session == nullptr) {
                auto next = editQueue_.onRequestFailed(ctx);
                handleDroppedOps(ctx);
                ctx       = next ? std::move(*next) : ComPtr<ITfContext>{};
                continue;
            }

            HRESULT       hrSession = S_OK;
            const HRESULT hr        = ctx->RequestEditSession(
                clientId_,
                session,
                TF_ES_ASYNCDONTCARE | TF_ES_READWRITE,
                &hrSession);
            const bool executed = session->wasExecuted();

            // DoEditSession 未実行のまま同期失敗した場合のみ未実行破棄フックを無効化し、
            // ここで即座に onRequestFailed() へフォールバックする。
            // 既に DoEditSession が実行済みの場合は ScopedFinish が finishEditSession() を処理済み。
            if (!executed && (FAILED(hr) || FAILED(hrSession))) {
                session->disarmAbort();
                session->Release();
                auto next = editQueue_.onRequestFailed(ctx);
                handleDroppedOps(ctx);
                ctx       = next ? std::move(*next) : ComPtr<ITfContext>{};
                continue;
            }

            session->Release();
            // 同期 RequestEditSession 完了直後（ドキュメントロック解放済み）に保留中 Cancel を即フラッシュ
            flushPendingServerCancel();
            return;
        } catch (...) {
            auto next = editQueue_.onRequestFailed(ctx);
            const bool affectsActive =
                !focusedContext_ || focusedContext_.get() == ctx.get();
            if (affectsActive) {
                resetCompositionStateOnAbort(true);
            } else if (!mirror_.candidateVisible) {
                candidateWindow_.hide();
            }
            ctx = next ? std::move(*next) : ComPtr<ITfContext>{};
        }
    }
    flushPendingServerCancel();
}

void CTextService::onEditSessionAborted(ComPtr<ITfContext> ctx, std::uint64_t expectedToken) noexcept {
    if (!active_) {
        editQueue_.clear();
        return;
    }
    try {
        const bool tokenMatched =
            editQueue_.inFlight() &&
            expectedToken != 0u &&
            expectedToken == editQueue_.inFlightToken();
        if (!tokenMatched) {
            return;
        }
        auto next = editQueue_.onEditSessionAborted(ctx, expectedToken);
        const bool affectsActive =
            !focusedContext_ || focusedContext_.get() == ctx.get();
        if (affectsActive) {
            resetCompositionStateOnAbort(true);
        } else if (!mirror_.candidateVisible) {
            candidateWindow_.hide();
        }
        if (next && *next) {
            dispatchEditSession(std::move(*next));
        }
    } catch (...) {
        editQueue_.clear();
    }
}

HRESULT CTextService::drainEditSessionQueueInEditSession(ITfContext* pic, TfEditCookie ec) {
    // 4-2: finishGuard のコールバック実行や例外脱出を含む DoEditSession 全期間で
    // ドキュメントロック保持中とみなし、同期 IPC Cancel のロック内実行を構造的に禁止する。
    const auto docLockGuard = pendingCancel_.enterDocumentLock();

    // I-5: applySnapshotInEditSession() 例外送出時を含め、あらゆる脱出経路で
    // finishEditSession() を確実に実行して inFlight_ 恒久デッドロックを防ぐ。
    auto finishGuard = editQueue_.makeFinishGuard([this](ComPtr<ITfContext> nextCtx) noexcept {
        if (active_ && nextCtx) {
            dispatchEditSession(std::move(nextCtx));
        } else {
            editQueue_.clear();
        }
    });

    if (!active_ || pic == nullptr) {
        editQueue_.clear();
        return S_OK;
    }

    const ComPtr<ITfContext> ctxKey(pic, true);
    for (;;) {
        auto batch = editQueue_.drainForContext(ctxKey);
        if (batch.empty()) {
            break;
        }
        bool abortedBatch = false;
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const auto& op = batch[i];
            if (op.kind == EditSessionOpKind::ApplySnapshot) {
                // 同一バッチ内の中間スナップショットでは候補窓を一瞬描画（チラつき）させず、
                // テキスト／確定／Composition の FIFO 適用完了後の最終スナップショットのみで UI 更新する。
                const bool isLastInBatch = (i + 1 == batch.size());
                const HRESULT hrApply = applySnapshotInEditSession(pic, ec, op.snapshot, isLastInBatch);
                if (FAILED(hrApply)) {
                    // 4-1 / 4-3: StartComposition / SetText / InsertTextAtSelection 失敗・Undo 失敗・
                    // 編集中 OnCompositionTerminated 発生時は同一バッチの後続および未処理スナップショットを
                    // すべて破棄して幽霊コンポジション再生成を防ぐ。
                    editQueue_.cancelPendingSnapshotsForContext(ctxKey);
                    abortedBatch = true;
                    break;
                }
            } else {
                (void)failSafeEndCompositionInEditSession(pic, ec);
            }
        }
        if (abortedBatch) {
            break;
        }
    }

    finishGuard.finish();
    return S_OK;
}

void CTextService::clearDisplayAttribute(ITfContext* pic, TfEditCookie ec, ITfRange* range) const noexcept {
    if (pic == nullptr || range == nullptr) return;
    ComPtr<ITfProperty> prop;
    if (SUCCEEDED(pic->GetProperty(GUID_PROP_ATTRIBUTE, prop.put())) && prop) {
        (void)prop->Clear(ec, range);
    }
}

void CTextService::applySegmentDisplayAttributes(ITfContext* pic,
                                                 TfEditCookie ec,
                                                 ITfRange* compRange,
                                                 ipc::ImeMode mode,
                                                 std::uint32_t activeSegmentIndex,
                                                 const std::vector<ipc::PreeditSegment>& segments,
                                                 ComPtr<ITfRange>& outAnchorRange) const noexcept {
    outAnchorRange.reset();
    if (pic == nullptr || compRange == nullptr) return;

    ComPtr<ITfProperty> prop;
    if (FAILED(pic->GetProperty(GUID_PROP_ATTRIBUTE, prop.put())) || !prop) {
        return;
    }

    (void)prop->Clear(ec, compRange);

    std::size_t segIdx = 0;
    LONG offset = 0;
    for (const auto& seg : segments) {
        const std::size_t curIdx = segIdx++;
        const LONG len = measureUtf8AsUtf16Length(seg.text);
        if (len <= 0) continue;

        TfGuidAtom atom = atomInput_;
        bool isAnchor   = false;
        if (mode == ipc::ImeMode::SegmentEditing) {
            // Win11 MS-IME 準拠: ε では左右の非編集文節を細実線 (Converted)、
            // 編集中セグメント (activeSegmentIndex) を点線入力下線 (Input) で描画する。
            const bool isEditingSeg = (curIdx == static_cast<std::size_t>(activeSegmentIndex));
            atom     = isEditingSeg ? atomInput_ : atomConverted_;
            isAnchor = isEditingSeg;
        } else if (mode != ipc::ImeMode::Inputting) {
            atom     = (seg.style == ipc::PreeditStyle::Highlight)
                           ? atomTargetConverted_
                           : atomConverted_;
            isAnchor = (seg.style == ipc::PreeditStyle::Highlight);
        }

        ComPtr<ITfRange> segRange;
        if (SUCCEEDED(compRange->Clone(segRange.put())) && segRange) {
            LONG shifted = 0;
            if (SUCCEEDED(segRange->Collapse(ec, TF_ANCHOR_START)) &&
                SUCCEEDED(segRange->ShiftEnd(ec, offset + len, &shifted, nullptr)) &&
                SUCCEEDED(segRange->ShiftStart(ec, offset, &shifted, nullptr))) {
                if (atom != TF_INVALID_GUIDATOM) {
                    VARIANT var{};
                    ::VariantInit(&var);
                    var.vt   = VT_I4;
                    var.lVal = static_cast<LONG>(atom);
                    (void)prop->SetValue(ec, segRange.get(), &var);
                    ::VariantClear(&var);
                }
                if (isAnchor && !outAnchorRange) {
                    outAnchorRange = segRange;
                }
            }
        }
        offset += len;
    }
}

void CTextService::clearLastValidTargetRect() noexcept {
    hasLastValidTargetRect_ = false;
    lastValidTargetRect_    = RECT{};
    lastValidTargetCtx_.reset();
}

bool CTextService::queryTargetScreenRect(ITfContext* pic,
                                         TfEditCookie ec,
                                         ITfRange* anchorRange,
                                         RECT& outRect) noexcept {
    outRect = RECT{};
    if (pic == nullptr) return false;

    const int vsX = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vsY = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vsW = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vsH = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const ScreenRect virtualScreen =
        (vsW > 0 && vsH > 0)
            ? ScreenRect{vsX, vsY, vsX + vsW, vsY + vsH}
            : ScreenRect{0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};

    auto toScreenRect = [](const RECT& r) noexcept -> ScreenRect {
        return ScreenRect{r.left, r.top, r.right, r.bottom};
    };

    ComPtr<ITfContextView> view;
    if (SUCCEEDED(pic->GetActiveView(view.put())) && view) {
        if (anchorRange != nullptr) {
            BOOL clipped = FALSE;
            RECT rc{};
            if (SUCCEEDED(view->GetTextExt(ec, anchorRange, &rc, &clipped)) &&
                isValidTargetScreenRect(toScreenRect(rc), virtualScreen)) {
                hasLastValidTargetRect_ = true;
                lastValidTargetRect_    = rc;
                lastValidTargetCtx_     = ComPtr<ITfContext>(pic, true);
                outRect                 = rc;
                return true;
            }
        }
    }

    // TS_E_NOLAYOUT や異常矩形時は同一コンテキストの直前有効座標を再検証して再利用する
    if (hasLastValidTargetRect_ && lastValidTargetCtx_.get() == pic) {
        if (isValidTargetScreenRect(toScreenRect(lastValidTargetRect_), virtualScreen)) {
            outRect = lastValidTargetRect_;
            return true;
        }
        clearLastValidTargetRect();
    }

    // 仮想スクリーンに収まる有効なコンテキスト領域へフォールバック（キャッシュは上書きしない）
    if (view) {
        RECT rc{};
        if (SUCCEEDED(view->GetScreenExt(&rc)) && rc.right > rc.left && rc.bottom > rc.top) {
            rc.bottom = (std::min)(rc.bottom, rc.top + 24);
            if (isValidTargetScreenRect(toScreenRect(rc), virtualScreen)) {
                outRect = rc;
                return true;
            }
        }
    }
    return false;
}

HRESULT CTextService::applySnapshotInEditSession(ITfContext* pic,
                                                 TfEditCookie ec,
                                                 const ipc::SessionSnapshot& snap,
                                                 bool updateCandidateUi) {
    if (!active_ || pic == nullptr) return S_OK;

    // ステップ 0: Ctrl+BackSpace 確定取消 (Undo) の安全周囲削除
    // 書込可能・選択なし・直前テキストが expectedText と完全一致する場合のみ削除して未確定を復元する。
    if (snap.undoCommit.active) {
        bool undoOk = false;
        ComPtr<ITfRange> startAnchor;
        const std::wstring expectedW = ipc::utf8ToWide(snap.undoCommit.expectedText);
        if (!composition_ &&
            snap.undoCommit.utf16Units > 0u &&
            !expectedW.empty() &&
            expectedW.size() == static_cast<std::size_t>(snap.undoCommit.utf16Units)) {
            TF_STATUS status{};
            const bool writable = SUCCEEDED(pic->GetStatus(&status)) &&
                                  (status.dwDynamicFlags & TS_SD_READONLY) == 0;
            if (writable) {
                TF_SELECTION sel{};
                ULONG fetched = 0;
                if (SUCCEEDED(pic->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) &&
                    fetched == 1 && sel.range != nullptr) {
                    ComPtr<ITfRange> selRange(sel.range, false);
                    BOOL isEmpty = FALSE;
                    if (SUCCEEDED(selRange->IsEmpty(ec, &isEmpty)) && isEmpty != FALSE) {
                        ComPtr<ITfRange> delRange;
                        if (SUCCEEDED(selRange->Clone(delRange.put())) && delRange) {
                            LONG shifted = 0;
                            const LONG wantShift = -static_cast<LONG>(snap.undoCommit.utf16Units);
                            if (SUCCEEDED(delRange->ShiftStart(ec, wantShift, &shifted, nullptr)) &&
                                shifted == wantShift) {
                                std::wstring buf(expectedW.size(), L'\0');
                                ULONG gotChars = 0;
                                if (SUCCEEDED(delRange->GetText(
                                        ec, 0, buf.data(),
                                        static_cast<ULONG>(buf.size()), &gotChars)) &&
                                    gotChars == static_cast<ULONG>(expectedW.size()) &&
                                    buf == expectedW) {
                                    clearDisplayAttribute(pic, ec, delRange.get());
                                    if (SUCCEEDED(delRange->SetText(ec, 0, L"", 0))) {
                                        (void)delRange->Collapse(ec, TF_ANCHOR_START);
                                        setCaretToEndOfRange(pic, ec, delRange.get());
                                        startAnchor = std::move(delRange);
                                        undoOk      = true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!undoOk) {
            // 4-2 / #46: DoEditSession ロック内では同期 IPC Cancel を直接呼ばず、
            // 遅延リセット（サーバー側 reset() で pendingUndoPairs_ を recordUndo せず破棄）+ E_ABORT で中断する。
            resetCompositionStateOnAbort(false);
            return E_ABORT;
        }
        (void)startAnchor;
    }

    // ステップ A〜C の編集中は再入 OnCompositionTerminated を遅延フラグ化して安全に扱う
    terminatedDuringMutation_ = false;
    struct MutatingGuard {
        bool& flag;
        bool  prev;
        explicit MutatingGuard(bool& f) noexcept : flag(f), prev(f) { flag = true; }
        ~MutatingGuard() noexcept { flag = prev; }
    } mutatingGuard(mutatingComposition_);

    auto abortOnTerminatedDuringMutation = [&]() noexcept -> HRESULT {
        terminatedDuringMutation_ = false;
        if (composition_) {
            endingComposition_ = true;
            (void)composition_->EndComposition(ec);
            composition_.reset();
            endingComposition_ = false;
        }
        resetCompositionStateOnAbort(false);
        return E_ABORT;
    };

    // ステップ A: 確定文字列がある場合は先に確定して既存 Composition を閉じる
    if (!snap.committedText.empty()) {
        const std::wstring committedW = ipc::utf8ToWide(snap.committedText);
        if (composition_) {
            HRESULT hrCommitSet = S_OK;
            ComPtr<ITfRange> compRange;
            const HRESULT hrGet = composition_->GetRange(compRange.put());
            if (SUCCEEDED(hrGet) && compRange) {
                clearDisplayAttribute(pic, ec, compRange.get());
                hrCommitSet = compRange->SetText(
                    ec, 0, committedW.c_str(), static_cast<LONG>(committedW.size()));
                if (SUCCEEDED(hrCommitSet)) {
                    setCaretToEndOfRange(pic, ec, compRange.get());
                }
            } else {
                hrCommitSet = FAILED(hrGet) ? hrGet : E_FAIL;
            }
            HRESULT hrEnd = S_OK;
            if (composition_) {
                endingComposition_ = true;
                hrEnd = composition_->EndComposition(ec);
                composition_.reset();
                endingComposition_ = false;
            }
            if (FAILED(hrCommitSet) || FAILED(hrEnd)) {
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(false);
                return FAILED(hrCommitSet) ? hrCommitSet : hrEnd;
            }
            if (terminatedDuringMutation_) {
                return abortOnTerminatedDuringMutation();
            }
        } else {
            ComPtr<ITfInsertAtSelection> insertAtSel;
            const HRESULT hrQi = pic->QueryInterface(IID_ITfInsertAtSelection, insertAtSel.putVoid());
            if (FAILED(hrQi) || !insertAtSel) {
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(false);
                return FAILED(hrQi) ? hrQi : E_FAIL;
            }
            ComPtr<ITfRange> insertedRange;
            const HRESULT hrIns = insertAtSel->InsertTextAtSelection(
                ec, 0, committedW.c_str(), static_cast<LONG>(committedW.size()), insertedRange.put());
            if (FAILED(hrIns)) {
                // 4-3: snap.hasComposition の有無に関わらず InsertTextAtSelection 失敗時は
                // 確定文字列サイレント消失を防ぐため即異常終了リセットしバッチを中断する。
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(false);
                return hrIns;
            }
            if (insertedRange) {
                setCaretToEndOfRange(pic, ec, insertedRange.get());
            }
            if (terminatedDuringMutation_) {
                return abortOnTerminatedDuringMutation();
            }
        }
    }

    // ステップ B: 未確定文字列がある場合は Composition を開始／更新し、文節ごとの下線属性を適用
    ComPtr<ITfRange> candidateAnchorRange;
    if (snap.hasComposition && !snap.preedit.empty()) {
        std::wstring fullPreeditW;
        for (const auto& seg : snap.preedit) {
            fullPreeditW += ipc::utf8ToWide(seg.text);
        }

        if (!composition_) {
            ComPtr<ITfRange> insertRange;
            ComPtr<ITfInsertAtSelection> insertAtSel;
            if (SUCCEEDED(pic->QueryInterface(IID_ITfInsertAtSelection, insertAtSel.putVoid())) && insertAtSel) {
                (void)insertAtSel->InsertTextAtSelection(
                    ec, TF_IAS_QUERYONLY, nullptr, 0, insertRange.put());
            }
            if (!insertRange) {
                TF_SELECTION sel{};
                ULONG fetched = 0;
                if (SUCCEEDED(pic->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &sel, &fetched)) &&
                    fetched == 1 && sel.range != nullptr) {
                    insertRange = ComPtr<ITfRange>(sel.range, false);
                }
            }

            ComPtr<ITfContextComposition> ctxComp;
            if (!insertRange ||
                FAILED(pic->QueryInterface(IID_ITfContextComposition, ctxComp.putVoid())) || !ctxComp) {
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(true);
                return E_FAIL;
            }
            const HRESULT hrStart = ctxComp->StartComposition(
                ec,
                insertRange.get(),
                static_cast<ITfCompositionSink*>(this),
                composition_.put());
            if (FAILED(hrStart) || !composition_) {
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(true);
                return FAILED(hrStart) ? hrStart : E_FAIL;
            }
            if (terminatedDuringMutation_) {
                return abortOnTerminatedDuringMutation();
            }
        }

        if (composition_) {
            ComPtr<ITfRange> compRange;
            const HRESULT hrGet = composition_->GetRange(compRange.put());
            if (FAILED(hrGet) || !compRange) {
                if (composition_) {
                    endingComposition_ = true;
                    (void)composition_->EndComposition(ec);
                    composition_.reset();
                    endingComposition_ = false;
                }
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(false);
                return FAILED(hrGet) ? hrGet : E_FAIL;
            }
            clearDisplayAttribute(pic, ec, compRange.get());
            const HRESULT hrSet = compRange->SetText(
                ec, 0, fullPreeditW.c_str(), static_cast<LONG>(fullPreeditW.size()));
            if (FAILED(hrSet)) {
                if (composition_) {
                    endingComposition_ = true;
                    (void)composition_->EndComposition(ec);
                    composition_.reset();
                    endingComposition_ = false;
                }
                terminatedDuringMutation_ = false;
                resetCompositionStateOnAbort(false);
                return hrSet;
            }
            if (terminatedDuringMutation_) {
                return abortOnTerminatedDuringMutation();
            }
            applySegmentDisplayAttributes(
                pic, ec, compRange.get(), snap.mode, snap.activeSegmentIndex,
                snap.preedit, candidateAnchorRange);
            if (!candidateAnchorRange) {
                candidateAnchorRange = compRange;
            }
            // 全フェーズ (1〜3) で長さ 0 (Start == End) の SetSelection のみを設定し、
            // 文節の強調（太下線など）は Display Attribute (GUID_PROP_ATTRIBUTE) のみで表現する。
            const PreeditSelectionRange selRange = computePreeditSelectionRange(snap);
            (void)setCaretAtUtf16Offset(
                pic, ec, compRange.get(), selRange.startUtf16,
                static_cast<std::uint32_t>(fullPreeditW.size()));
        }
    } else if (composition_) {
        // ステップ C: 未確定文字列が空になった（Esc キャンセル・全削除等）場合は Composition を閉じる
        ComPtr<ITfRange> compRange;
        if (SUCCEEDED(composition_->GetRange(compRange.put())) && compRange) {
            clearDisplayAttribute(pic, ec, compRange.get());
            (void)compRange->SetText(ec, 0, L"", 0);
            setCaretToEndOfRange(pic, ec, compRange.get());
        }
        if (composition_) {
            endingComposition_ = true;
            (void)composition_->EndComposition(ec);
            composition_.reset();
            endingComposition_ = false;
        }
    }

    if (terminatedDuringMutation_) {
        return abortOnTerminatedDuringMutation();
    }

    if (!snap.hasComposition && !mirror_.hasComposition) {
        // コンポジション終了後に初めて実際の (OPENCLOSE, INPUTMODE_CONVERSION) へ同期する
        clearLastValidTargetRect();
        if (pendingCompartmentSync_ || !composition_) {
            writeKeyboardOpenClose(mirror_.effectiveImeOpen());
            updateLangBar();
        }
    }

    // ステップ D: 候補ウィンドウの更新・非表示
    if (updateCandidateUi) {
        if (snap.candidates.visible && !snap.candidates.items.empty()) {
            RECT targetRect{};
            if (queryTargetScreenRect(pic, ec, candidateAnchorRange.get(), targetRect)) {
                candidateWindow_.show(snap.candidates, targetRect, nullptr, snap.singleKanjiExpanded);
            } else {
                POINT pt{};
                ::GetCursorPos(&pt);
                targetRect = RECT{pt.x, pt.y, pt.x + 1, pt.y + 20};
                candidateWindow_.show(snap.candidates, targetRect, nullptr, snap.singleKanjiExpanded);
            }
        } else {
            candidateWindow_.hide();
        }
    }

    return S_OK;
}

HRESULT CTextService::failSafeEndCompositionInEditSession(ITfContext* pic, TfEditCookie ec) noexcept {
    candidateWindow_.hide();
    if (!composition_) return S_OK;

    ComPtr<ITfRange> compRange;
    if (pic != nullptr && SUCCEEDED(composition_->GetRange(compRange.put())) && compRange) {
        // サーバー異常切断時は入力中の文字列をそのまま確定テキストとして残し、下線のみ消去して安全終了する
        clearDisplayAttribute(pic, ec, compRange.get());
        setCaretToEndOfRange(pic, ec, compRange.get());
    }
    endingComposition_ = true;
    (void)composition_->EndComposition(ec);
    composition_.reset();
    endingComposition_ = false;
    clearLastValidTargetRect();
    if (!mirror_.hasComposition) {
        // 異常終了（failSafeEndComposition）時も保留中コンパートメント同期を確実に反映する
        writeKeyboardOpenClose(mirror_.effectiveImeOpen());
        updateLangBar();
    }
    return S_OK;
}

} // namespace mokz::tsf
