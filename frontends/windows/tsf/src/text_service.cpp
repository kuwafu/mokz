#include "text_service.hpp"
#include "display_attribute.hpp"
#include "edit_session.hpp"
#include "globals.hpp"
#include "guids.hpp"
#include "mokz/ipc/messages.hpp"
#include "mokz/ipc/pipe_security.hpp"

#include <array>
#include <cwchar>
#include <limits>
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

// Opt-in diagnostic trace (disabled by default; enable via MOKZ_TSF_TRACE=1 + DebugView).
bool isTsfTraceEnabled() noexcept {
    static const bool enabled = []() noexcept {
        wchar_t buf[8]{};
        const DWORD len = ::GetEnvironmentVariableW(L"MOKZ_TSF_TRACE", buf, 8u);
        return len == 1u && buf[0] == L'1';
    }();
    return enabled;
}

std::size_t sumPreeditBytes(const ipc::SessionSnapshot& snap) noexcept {
    std::size_t total = 0u;
    for (const auto& seg : snap.preedit) {
        total += seg.text.size();
    }
    return total;
}

const wchar_t* keyDecisionName(KeyDecision d) noexcept {
    switch (d) {
    case KeyDecision::PassThrough:        return L"pass";
    case KeyDecision::ToggleImeOpenClose: return L"toggle";
    case KeyDecision::EatLocallyThenKey:  return L"eat_local";
    case KeyDecision::QueryServerTestKey: return L"query";
    }
    return L"unknown";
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
            (void)caret->ShiftEnd(ec, static_cast<LONG>(utf16Offset), &shifted, nullptr);
            (void)caret->Collapse(ec, TF_ANCHOR_END);
        }
    }

    TF_SELECTION sel{};
    sel.range              = caret.get();
    sel.style.ase          = TF_AE_NONE;
    sel.style.fInterimChar = FALSE;
    return pic->SetSelection(ec, 1, &sel);
}

} // namespace

void CTextService::traceLog(ITfContext* ctx, const wchar_t* tag, const wchar_t* detail) const noexcept {
    if (!isTsfTraceEnabled()) return;
    wchar_t line[512]{};
    std::swprintf(
        line,
        512u,
        L"[mokz-tsf] t=%llu tid=%lu ctx=%p comp=%p mirror=(open=%d,has=%d,m=%u,cand=%d,tmpAsc=%d) q=(fly=%d,n=%llu,tok=%llu) %ls %ls\n",
        static_cast<unsigned long long>(::GetTickCount64()),
        static_cast<unsigned long>(::GetCurrentThreadId()),
        static_cast<const void*>(ctx),
        static_cast<const void*>(composition_.get()),
        mirror_.imeOpen ? 1 : 0,
        mirror_.hasComposition ? 1 : 0,
        static_cast<unsigned int>(mirror_.mode),
        mirror_.candidateVisible ? 1 : 0,
        mirror_.tempAsciiMode ? 1 : 0,
        editQueue_.inFlight() ? 1 : 0,
        static_cast<unsigned long long>(editQueue_.pendingCount()),
        static_cast<unsigned long long>(editQueue_.inFlightToken()),
        tag != nullptr ? tag : L"",
        detail != nullptr ? detail : L"");
    line[511] = L'\0';
    ::OutputDebugStringW(line);
}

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

        bool open = true;
        if (!hasOpen && !hasConv) {
            open = true;
            writeKeyboardOpenClose(open);
        } else if (hasOpen) {
            open = openVal;
            syncConversionModeCompartment(open);
        } else {
            open = (convVal & kConvModeNative) != 0u;
            writeKeyboardOpenClose(open);
        }
        mirror_.imeOpen = open;
        mirror_.clearComposition();

        (void)initLangBarItem();

        // 現在のフォーカスコンテキストを把握
        ComPtr<ITfDocumentMgr> focusDoc;
        if (SUCCEEDED(threadMgr_->GetFocus(focusDoc.put())) && focusDoc) {
            (void)focusDoc->GetTop(focusedContext_.put());
        }

        // IPC クライアントを遅延初期化（実パイプ接続は最初のキー入力まで行わない）
        ipc::PipeClientConfig cfg;
        cfg.connectTimeoutMs       = 150;
        cfg.rpcTimeoutMs           = 400;
        cfg.cbFailureThreshold     = 3;
        cfg.cbBaseBackoffMs        = 500;
        cfg.cbMaxBackoffMs         = 5000;
        cfg.enableAutoStart        = true;
        cfg.allowElevatedAutoStart = false; // 本番 TSF DLL は Medium IL 限定自動起動
        cfg.autoStartReadyWaitMs   = 500;   // 初回自動起動の辞書ロード待ち
        pipeClient_ = std::make_unique<ipc::PipeClient>(std::move(cfg));

        candidateWindow_.setSelectCallback([this](std::uint32_t globalIdx) {
            this->onCandidateClicked(globalIdx);
        });

        active_ = true;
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

        if (pipeClient_) {
            if (sessionId_ != 0 && pipeClient_->isConnected()) {
                (void)pipeClient_->destroySession(sessionId_);
            }
            pipeClient_->disconnect();
            pipeClient_.reset();
        }
        sessionId_ = 0;
        mirror_.clearComposition();
        editQueue_.clear();
        hasLastTestedKey_ = false;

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
        sessionId_ = 0;
    }
}

void CTextService::applyExternalImeOpenChange(bool open, bool fromOpenClose) {
    (void)fromOpenClose;
    // M-1: 外部コンパートメント通知経路での同期 RequestEditSession 再入による破棄 UAF を防ぐ
    ComPtr<CTextService> selfRef(this, true);
    if (!active_) {
        return;
    }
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
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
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
        mirror_.imeOpen = effectiveOpen;
        updateLangBar();
        if (allowCommit) {
            syncServerImeOpenState(effectiveOpen, nullptr);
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
        if (isTsfTraceEnabled()) {
            wchar_t detail[160]{};
            std::swprintf(detail, 160u, L"pdimFocus=%p pdimPrev=%p focusedCtx=%p",
                          static_cast<const void*>(pdimFocus),
                          static_cast<const void*>(pdimPrevFocus),
                          static_cast<const void*>(focusedContext_.get()));
            detail[159] = L'\0';
            traceLog(focusedContext_.get(), L"OnSetFocus", detail);
        }
        if (pdimPrevFocus != nullptr && pdimPrevFocus != pdimFocus) {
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
        if (isTsfTraceEnabled()) {
            wchar_t detail[128]{};
            std::swprintf(detail, 128u, L"pic=%p focusedCtx=%p",
                          static_cast<const void*>(pic),
                          static_cast<const void*>(focusedContext_.get()));
            detail[127] = L'\0';
            traceLog(pic, L"OnPushContext", detail);
        }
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
        if (isTsfTraceEnabled()) {
            wchar_t detail[128]{};
            std::swprintf(detail, 128u, L"pic=%p focusedCtx=%p",
                          static_cast<const void*>(pic),
                          static_cast<const void*>(focusedContext_.get()));
            detail[127] = L'\0';
            traceLog(pic, L"OnPopContext", detail);
        }
        if (pic != nullptr && focusedContext_.get() == pic) {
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
            if (isTsfTraceEnabled()) {
                const wchar_t* gname = ::IsEqualGUID(rguid, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)
                                           ? L"openclose"
                                           : (::IsEqualGUID(rguid, guids::kCompartmentInputModeConversion)
                                                  ? L"conv"
                                                  : L"other");
                wchar_t detail[96]{};
                std::swprintf(detail, 96u, L"rguid=%ls syncing=1", gname);
                detail[95] = L'\0';
                traceLog(focusedContext_.get(), L"OnChange", detail);
            }
            return S_OK;
        }

        if (::IsEqualGUID(rguid, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) {
            bool open = false;
            if (readKeyboardOpenClose(open)) {
                if (isTsfTraceEnabled()) {
                    wchar_t detail[128]{};
                    std::swprintf(detail, 128u, L"rguid=openclose val=%d syncing=0", open ? 1 : 0);
                    detail[127] = L'\0';
                    traceLog(focusedContext_.get(), L"OnChange", detail);
                }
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
                if (isTsfTraceEnabled()) {
                    wchar_t detail[128]{};
                    std::swprintf(detail, 128u, L"rguid=conv val=0x%lX syncing=0",
                                  static_cast<unsigned long>(conv));
                    detail[127] = L'\0';
                    traceLog(focusedContext_.get(), L"OnChange", detail);
                }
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
        auto logTerm = [&](const wchar_t* ignored) noexcept {
            if (!isTsfTraceEnabled()) return;
            wchar_t detail[192]{};
            std::swprintf(detail, 192u, L"pComp=%p ending=%d syncing=%d ignored=%ls",
                          static_cast<const void*>(pComposition),
                          endingComposition_ ? 1 : 0,
                          syncingCompartments_ ? 1 : 0,
                          ignored);
            detail[191] = L'\0';
            traceLog(focusedContext_.get(), L"OnCompositionTerminated", detail);
        };
        if (endingComposition_) {
            logTerm(L"ending");
            return S_OK;
        }
        if (syncingCompartments_) {
            logTerm(L"syncing");
            // コンパートメント書換え中（一時英数モード遷移等）にホストが既存 Composition を閉じた場合は
            // セッション・ミラーを破棄せず、直後の EditSession (scheduleApplySnapshot) で未確定を再描画する。
            if (composition_ && (pComposition == nullptr || composition_.get() == pComposition)) {
                composition_.reset();
            }
            return S_OK;
        }
        if (pComposition != nullptr && (!composition_ || pComposition != composition_.get())) {
            logTerm(L"stale_comp");
            // 既に閉じた旧 Composition の遅延通知で新規未確定を誤破棄しない
            return S_OK;
        }
        logTerm(L"none");

        if (composition_ && (pComposition == nullptr || composition_.get() == pComposition)) {
            composition_.reset();
        }
        if (focusedContext_) {
            editQueue_.cancelPendingSnapshotsForContext(focusedContext_);
        }
        candidateWindow_.hide();
        mirror_.clearComposition();
        hasLastTestedKey_ = false;
        writeKeyboardOpenClose(mirror_.effectiveImeOpen());
        updateLangBar();

        // ホストアプリが外部から Composition を打ち切ったため、サーバー側状態も同期リセットする
        if (pipeClient_ && sessionId_ != 0) {
            if (pipeClient_->isConnected()) {
                (void)pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::Cancel);
            } else {
                sessionId_ = 0;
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
        hasLastTestedKey_ = false;
        if (!fForeground) {
            candidateWindow_.hide();
        } else {
            syncStateFromCompartments(true);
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

bool CTextService::ensureRemoteSession() noexcept {
    if (!pipeClient_) return false;
    if (sessionId_ != 0 && pipeClient_->isConnected()) return true;

    try {
        ipc::CreateSessionRequest req;
        req.clientPid  = static_cast<std::uint32_t>(::GetCurrentProcessId());
        req.clientArch = ipc::currentClientArch();
        req.clientName = currentProcessFileNameUtf8();

        const auto res = pipeClient_->createSession(req);
        if (!res.ok() || res.value.status != ipc::Status::Ok || res.value.sessionId == 0) {
            sessionId_ = 0;
            return false;
        }
        sessionId_ = res.value.sessionId;
        if (!mirror_.imeOpen) {
            (void)pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::SetImeClose);
        }
        return true;
    } catch (...) {
        sessionId_ = 0;
        return false;
    }
}

ipc::RpcResult<ipc::SessionStateResponse> CTextService::sendTestKeyWithRecovery(
    const ipc::KeyEvent& ipcKey) {
    ipc::RpcResult<ipc::SessionStateResponse> res;
    if (!ensureRemoteSession()) {
        res.error = ipc::RpcError::NotConnected;
        return res;
    }

    res = pipeClient_->testKeyEvent(sessionId_, ipcKey);
    if (!mirror_.hasComposition &&
        ((res.ok() && res.value.status == ipc::Status::UnknownSession) ||
         isRecoverableDisconnect(res.error))) {
        sessionId_ = 0;
        if (ensureRemoteSession()) {
            res = pipeClient_->testKeyEvent(sessionId_, ipcKey);
        }
    }
    return res;
}

ipc::RpcResult<ipc::SessionStateResponse> CTextService::sendKeyWithRecovery(
    const ipc::KeyEvent& ipcKey) {
    ipc::RpcResult<ipc::SessionStateResponse> res;
    if (!ensureRemoteSession()) {
        res.error = ipc::RpcError::NotConnected;
        return res;
    }

    res = pipeClient_->keyEvent(sessionId_, ipcKey);
    if (!mirror_.hasComposition &&
        ((res.ok() && res.value.status == ipc::Status::UnknownSession) ||
         isRecoverableDisconnect(res.error))) {
        sessionId_ = 0;
        if (ensureRemoteSession()) {
            res = pipeClient_->keyEvent(sessionId_, ipcKey);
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
    candidateWindow_.hide();
    mirror_.canUndoLastCommit = false;

    auto logFocusCommit = [&](const wchar_t* branch, int ipcErr, int status) noexcept {
        if (!isTsfTraceEnabled()) return;
        wchar_t detail[160]{};
        std::swprintf(detail, 160u, L"prevCtx=%p branch=%ls ipcErr=%d status=%d",
                      static_cast<const void*>(prevContext), branch, ipcErr, status);
        detail[159] = L'\0';
        traceLog(prevContext, L"commitOnFocusLoss", detail);
    };

    if (!mirror_.hasComposition && !composition_) {
        // Stage 6: 未確定文字列が無い場合でも、別テキストボックス・ウィンドウへのフォーカス移動時に
        // サーバー側の確定済み左文脈バッファ (LeftContextBuffer) が他コンテキストへ漏洩しないようクリアする。
        if (pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
            const auto res = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::Commit);
            logFocusCommit(L"no_comp", static_cast<int>(res.error),
                           res.ok() ? static_cast<int>(res.value.status) : -1);
            if (res.ok() && res.value.status == ipc::Status::UnknownSession) {
                sessionId_ = 0;
            }
        } else {
            logFocusCommit(L"no_comp_disc", -1, -1);
        }
        return;
    }

    if (pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
        const auto res = pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::Commit);
        logFocusCommit(L"ipc_commit", static_cast<int>(res.error),
                       res.ok() ? static_cast<int>(res.value.status) : -1);
        if (res.ok() && res.value.status == ipc::Status::Ok) {
            mirror_.updateFromSnapshot(res.value.snapshot);
            updateLangBar();
            if (prevContext != nullptr) {
                scheduleApplySnapshot(prevContext, res.value.snapshot);
            }
            return;
        }
    }

    logFocusCommit(L"failsafe", -1, -1);
    // サーバー不在・切断時は既存テキストを残して安全に Composition を閉じる
    sessionId_ = 0;
    mirror_.clearComposition();
    writeKeyboardOpenClose(mirror_.effectiveImeOpen());
    updateLangBar();
    if (prevContext != nullptr && composition_) {
        scheduleFailSafeEndComposition(prevContext);
    }
}

void CTextService::handleServerFailure(ITfContext* pic, const wchar_t* caller) noexcept {
    if (isTsfTraceEnabled()) {
        wchar_t detail[128]{};
        std::swprintf(detail, 128u, L"sid=%llu caller=%ls",
                      static_cast<unsigned long long>(sessionId_),
                      caller != nullptr ? caller : L"unknown");
        detail[127] = L'\0';
        traceLog(pic, L"handleServerFailure", detail);
    }
    sessionId_ = 0;
    mirror_.clearComposition();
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

    try {
        if (!active_ || pic == nullptr) {
            return S_OK;
        }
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
        lastTestedRaw_        = raw;
        hasLastTestedKey_     = true;
        ipc::KeyEvent     ipcKey;
        const KeyDecision decision = classifyKeyEvent(mirror_, raw, ipcKey);

        switch (decision) {
        case KeyDecision::PassThrough:
            // ASCII モード・未変換中の非対象キーは IPC 0 回で即通過
            *pfEaten = FALSE;
            return S_OK;

        case KeyDecision::ToggleImeOpenClose:
            *pfEaten = TRUE;
            return S_OK;

        case KeyDecision::EatLocallyThenKey:
            // サーキットブレーカー開放中は直接入力へ即パススルーしホストを止めない
            if (!pipeClient_ || pipeClient_->state() == ipc::ClientState::CircuitOpen) {
                if (pipeClient_) {
                    if (pipeClient_->connect() != ipc::RpcError::Ok) {
                        *pfEaten = FALSE;
                        return S_OK;
                    }
                } else {
                    *pfEaten = FALSE;
                    return S_OK;
                }
            }
            *pfEaten = TRUE;
            return S_OK;

        case KeyDecision::QueryServerTestKey: {
            const auto res = sendTestKeyWithRecovery(ipcKey);
            if (!res.ok() || res.value.status != ipc::Status::Ok) {
                handleServerFailure(pic, L"test_key_ipc");
                *pfEaten = FALSE;
                return S_OK;
            }
            *pfEaten = res.value.snapshot.consumed ? TRUE : FALSE;
            if (isTsfTraceEnabled()) {
                wchar_t detail[192]{};
                std::swprintf(detail, 192u,
                              L"vk=0x%X dec=%ls ipcErr=%d status=%d snap=(c=%d,has=%d,m=%u,com=%llu,pre=%llu,cand=%d)",
                              static_cast<unsigned int>(raw.vk),
                              keyDecisionName(decision),
                              static_cast<int>(res.error),
                              static_cast<int>(res.value.status),
                              res.value.snapshot.consumed ? 1 : 0,
                              res.value.snapshot.hasComposition ? 1 : 0,
                              static_cast<unsigned int>(res.value.snapshot.mode),
                              static_cast<unsigned long long>(res.value.snapshot.committedText.size()),
                              static_cast<unsigned long long>(sumPreeditBytes(res.value.snapshot)),
                              res.value.snapshot.candidates.visible ? 1 : 0);
                detail[191] = L'\0';
                traceLog(pic, L"OnTestKeyDown", detail);
            }
            return S_OK;
        }
        }
        return S_OK;
    } catch (...) {
        handleServerFailure(pic, L"test_key_exc");
        *pfEaten = FALSE;
        return S_OK;
    }
}

STDMETHODIMP CTextService::OnKeyDown(ITfContext* pic, WPARAM wParam, LPARAM lParam, BOOL* pfEaten) {
    if (pfEaten == nullptr) return E_INVALIDARG;
    *pfEaten = FALSE;

    try {
        if (!active_ || pic == nullptr) {
            return S_OK;
        }
        if (isContextKeyboardDisabled(pic)) {
            // Issue #13: OnTestKeyDown と厳密一致させ、EMPTYCONTEXT でも「半角/全角」トグルを通す
            if (!isContextHardDisabled(pic) && isImeToggleKey(buildRawKeyInput(wParam, lParam))) {
                toggleImeOpenClose(pic);
                *pfEaten = TRUE;
            }
            return S_OK;
        }

        focusedContext_ = ComPtr<ITfContext>(pic, true);

        if (!mirror_.hasComposition) {
            syncStateFromCompartments(false);
        }

        RawKeyInput raw = buildRawKeyInput(wParam, lParam);
        if (hasLastTestedKey_) {
            raw               = mergeTestedShiftIntoKeyDown(lastTestedRaw_, raw);
            hasLastTestedKey_ = false;
        }
        ipc::KeyEvent     ipcKey;
        const KeyDecision decision = classifyKeyEvent(mirror_, raw, ipcKey);

        if (decision == KeyDecision::PassThrough) {
            if (!mirror_.hasComposition && mirror_.canUndoLastCommit && !isPureModifierKey(raw.vk)) {
                mirror_.canUndoLastCommit = false;
            }
            *pfEaten = FALSE;
            return S_OK;
        }

        if (decision == KeyDecision::ToggleImeOpenClose) {
            toggleImeOpenClose(pic);
            *pfEaten = TRUE;
            return S_OK;
        }

        const auto res = sendKeyWithRecovery(ipcKey);
        if (!res.ok() || res.value.status != ipc::Status::Ok) {
            handleServerFailure(pic, L"key_ipc");
            *pfEaten = FALSE;
            return S_OK;
        }

        if (isTsfTraceEnabled()) {
            wchar_t detail[192]{};
            std::swprintf(detail, 192u,
                          L"vk=0x%X dec=%ls ipcErr=%d status=%d snap=(c=%d,has=%d,m=%u,com=%llu,pre=%llu,cand=%d)",
                          static_cast<unsigned int>(raw.vk),
                          keyDecisionName(decision),
                          static_cast<int>(res.error),
                          static_cast<int>(res.value.status),
                          res.value.snapshot.consumed ? 1 : 0,
                          res.value.snapshot.hasComposition ? 1 : 0,
                          static_cast<unsigned int>(res.value.snapshot.mode),
                          static_cast<unsigned long long>(res.value.snapshot.committedText.size()),
                          static_cast<unsigned long long>(sumPreeditBytes(res.value.snapshot)),
                          res.value.snapshot.candidates.visible ? 1 : 0);
            detail[191] = L'\0';
            traceLog(pic, L"OnKeyDown", detail);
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
            scheduleApplySnapshot(pic, res.value.snapshot);
        }
        return S_OK;
    } catch (...) {
        handleServerFailure(pic, L"key_exc");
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

        const auto res = pipeClient_->selectCandidate(sessionId_, globalIndex);
        if (!active_) {
            return;
        }
        if (!res.ok() || res.value.status != ipc::Status::Ok) {
            handleServerFailure(ctxRef.get(), L"cand_click_ipc");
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
            handleServerFailure(ctxRef.get(), L"cand_click_exc");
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

void CTextService::scheduleFailSafeEndComposition(ITfContext* pic) noexcept {
    if (pic == nullptr || clientId_ == TF_CLIENTID_NULL) return;

    try {
        ComPtr<ITfContext> ctxRef(pic, true);
        if (editQueue_.enqueueFailSafeEnd(ctxRef)) {
            dispatchEditSession(std::move(ctxRef));
        }
    } catch (...) {}
}

void CTextService::dispatchEditSession(ComPtr<ITfContext> ctx) noexcept {
    while (ctx && active_ && clientId_ != TF_CLIENTID_NULL) {
        try {
            ComPtr<CTextService> selfRef(this, true);
            ComPtr<ITfContext>   ctxRef       = ctx;
            const std::uint64_t  sessionToken = editQueue_.inFlightToken();

            auto* session = new (std::nothrow) CEditSession(
                [selfRef, ctxRef](TfEditCookie ec) -> HRESULT {
                    return selfRef->drainEditSessionQueueInEditSession(ctxRef.get(), ec);
                },
                [selfRef, ctxRef, sessionToken]() noexcept {
                    selfRef->onEditSessionAborted(ctxRef, sessionToken);
                });
            if (session == nullptr) {
                auto next = editQueue_.onRequestFailed(ctx);
                if (!mirror_.candidateVisible) candidateWindow_.hide();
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

            if (isTsfTraceEnabled()) {
                wchar_t detail[160]{};
                std::swprintf(detail, 160u,
                              L"hr=0x%08lX hrSession=0x%08lX exec=%d dropped=%llu aborted=0 reqTok=%llu",
                              static_cast<unsigned long>(hr),
                              static_cast<unsigned long>(hrSession),
                              executed ? 1 : 0,
                              static_cast<unsigned long long>(editQueue_.droppedCount()),
                              static_cast<unsigned long long>(sessionToken));
                detail[159] = L'\0';
                traceLog(ctx.get(), L"dispatchEditSession", detail);
            }

            // DoEditSession 未実行のまま同期失敗した場合のみ未実行破棄フックを無効化し、
            // ここで即座に onRequestFailed() へフォールバックする。
            // 既に DoEditSession が実行済みの場合は ScopedFinish が finishEditSession() を処理済み。
            if (!executed && (FAILED(hr) || FAILED(hrSession))) {
                session->disarmAbort();
                session->Release();
                auto next = editQueue_.onRequestFailed(ctx);
                if (!mirror_.candidateVisible) candidateWindow_.hide();
                ctx       = next ? std::move(*next) : ComPtr<ITfContext>{};
                continue;
            }

            session->Release();
            return;
        } catch (...) {
            auto next = editQueue_.onRequestFailed(ctx);
            if (!mirror_.candidateVisible) candidateWindow_.hide();
            ctx       = next ? std::move(*next) : ComPtr<ITfContext>{};
        }
    }
}

void CTextService::onEditSessionAborted(ComPtr<ITfContext> ctx, std::uint64_t expectedToken) noexcept {
    if (isTsfTraceEnabled()) {
        wchar_t detail[128]{};
        std::swprintf(detail, 128u, L"aborted=1 expTok=%llu dropped=%llu",
                      static_cast<unsigned long long>(expectedToken),
                      static_cast<unsigned long long>(editQueue_.droppedCount()));
        detail[127] = L'\0';
        traceLog(ctx.get(), L"onEditSessionAborted", detail);
    }
    if (!active_) {
        editQueue_.clear();
        return;
    }
    try {
        auto next = editQueue_.onEditSessionAborted(ctx, expectedToken);
        if (!mirror_.candidateVisible) {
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
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const auto& op = batch[i];
            if (op.kind == EditSessionOpKind::ApplySnapshot) {
                // 同一バッチ内の中間スナップショットでは候補窓を一瞬描画（チラつき）させず、
                // テキスト／確定／Composition の FIFO 適用完了後の最終スナップショットのみで UI 更新する。
                const bool isLastInBatch = (i + 1 == batch.size());
                (void)applySnapshotInEditSession(pic, ec, op.snapshot, isLastInBatch);
            } else {
                (void)failSafeEndCompositionInEditSession(pic, ec);
            }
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

bool CTextService::queryTargetScreenRect(ITfContext* pic,
                                         TfEditCookie ec,
                                         ITfRange* anchorRange,
                                         RECT& outRect) const noexcept {
    outRect = RECT{};
    if (pic == nullptr) return false;

    ComPtr<ITfContextView> view;
    if (FAILED(pic->GetActiveView(view.put())) || !view) {
        return false;
    }

    if (anchorRange != nullptr) {
        BOOL clipped = FALSE;
        if (SUCCEEDED(view->GetTextExt(ec, anchorRange, &outRect, &clipped))) {
            if (outRect.left != 0 || outRect.top != 0 || outRect.right != 0 || outRect.bottom != 0) {
                return true;
            }
        }
    }

    // レイアウト未確定 (TS_E_NOLAYOUT) 等ではコンテキスト領域へフォールバック
    if (SUCCEEDED(view->GetScreenExt(&outRect))) {
        if (outRect.right > outRect.left && outRect.bottom > outRect.top) {
            outRect.bottom = outRect.top + 24;
            return true;
        }
    }
    return false;
}

HRESULT CTextService::applySnapshotInEditSession(ITfContext* pic,
                                                 TfEditCookie ec,
                                                 const ipc::SessionSnapshot& snap,
                                                 bool updateCandidateUi) {
    if (!active_ || pic == nullptr) return S_OK;

    constexpr HRESULT kHrUnset = static_cast<HRESULT>(0x7FFFFFFFL);
    HRESULT hrQuery    = kHrUnset;
    HRESULT hrStart    = kHrUnset;
    HRESULT hrGetRange = kHrUnset;
    HRESULT hrSetText  = kHrUnset;
    HRESULT hrSel      = kHrUnset;
    HRESULT hrEnd      = kHrUnset;
    RECT    showRect{};
    bool    didShow    = false;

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
            mirror_.clearComposition();
            candidateWindow_.hide();
            writeKeyboardOpenClose(mirror_.effectiveImeOpen());
            updateLangBar();
            if (pipeClient_ && sessionId_ != 0 && pipeClient_->isConnected()) {
                (void)pipeClient_->commitAction(sessionId_, ipc::CommitActionKind::Cancel);
            }
            return S_OK;
        }
        (void)startAnchor;
    }

    // ステップ A: 確定文字列がある場合は先に確定して既存 Composition を閉じる
    if (!snap.committedText.empty()) {
        const std::wstring committedW = ipc::utf8ToWide(snap.committedText);
        if (composition_) {
            ComPtr<ITfRange> compRange;
            hrGetRange = composition_->GetRange(compRange.put());
            if (SUCCEEDED(hrGetRange) && compRange) {
                clearDisplayAttribute(pic, ec, compRange.get());
                hrSetText = compRange->SetText(ec, 0, committedW.c_str(), static_cast<LONG>(committedW.size()));
                setCaretToEndOfRange(pic, ec, compRange.get());
            }
            endingComposition_ = true;
            hrEnd = composition_->EndComposition(ec);
            composition_.reset();
            endingComposition_ = false;
        } else {
            ComPtr<ITfInsertAtSelection> insertAtSel;
            if (SUCCEEDED(pic->QueryInterface(IID_ITfInsertAtSelection, insertAtSel.putVoid())) && insertAtSel) {
                ComPtr<ITfRange> insertedRange;
                hrSetText = insertAtSel->InsertTextAtSelection(
                    ec, 0, committedW.c_str(), static_cast<LONG>(committedW.size()), insertedRange.put());
                if (SUCCEEDED(hrSetText) && insertedRange) {
                    setCaretToEndOfRange(pic, ec, insertedRange.get());
                }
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
                hrQuery = insertAtSel->InsertTextAtSelection(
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
            if (insertRange &&
                SUCCEEDED(pic->QueryInterface(IID_ITfContextComposition, ctxComp.putVoid())) && ctxComp) {
                hrStart = ctxComp->StartComposition(
                    ec,
                    insertRange.get(),
                    static_cast<ITfCompositionSink*>(this),
                    composition_.put());
            }
        }

        if (composition_) {
            ComPtr<ITfRange> compRange;
            hrGetRange = composition_->GetRange(compRange.put());
            if (SUCCEEDED(hrGetRange) && compRange) {
                clearDisplayAttribute(pic, ec, compRange.get());
                hrSetText = compRange->SetText(
                    ec, 0, fullPreeditW.c_str(), static_cast<LONG>(fullPreeditW.size()));
                applySegmentDisplayAttributes(
                    pic, ec, compRange.get(), snap.mode, snap.activeSegmentIndex,
                    snap.preedit, candidateAnchorRange);
                if (!candidateAnchorRange) {
                    candidateAnchorRange = compRange;
                }
                // 全フェーズ (1〜3) で長さ 0 (Start == End) の SetSelection のみを設定し、
                // 文節の強調（太下線など）は Display Attribute (GUID_PROP_ATTRIBUTE) のみで表現する。
                const PreeditSelectionRange selRange = computePreeditSelectionRange(snap);
                hrSel = setCaretAtUtf16Offset(
                    pic, ec, compRange.get(), selRange.startUtf16,
                    static_cast<std::uint32_t>(fullPreeditW.size()));
            }
        }
    } else if (composition_) {
        // ステップ C: 未確定文字列が空になった（Esc キャンセル・全削除等）場合は Composition を閉じる
        ComPtr<ITfRange> compRange;
        hrGetRange = composition_->GetRange(compRange.put());
        if (SUCCEEDED(hrGetRange) && compRange) {
            clearDisplayAttribute(pic, ec, compRange.get());
            hrSetText = compRange->SetText(ec, 0, L"", 0);
            setCaretToEndOfRange(pic, ec, compRange.get());
        }
        endingComposition_ = true;
        hrEnd = composition_->EndComposition(ec);
        composition_.reset();
        endingComposition_ = false;
    }

    if (!snap.hasComposition && !mirror_.hasComposition) {
        // コンポジション終了後に初めて実際の (OPENCLOSE, INPUTMODE_CONVERSION) へ同期する
        writeKeyboardOpenClose(mirror_.effectiveImeOpen());
        updateLangBar();
    }

    // ステップ D: 候補ウィンドウの更新・非表示
    if (updateCandidateUi) {
        if (snap.candidates.visible && !snap.candidates.items.empty()) {
            RECT targetRect{};
            if (queryTargetScreenRect(pic, ec, candidateAnchorRange.get(), targetRect)) {
                showRect = targetRect;
                didShow  = true;
                candidateWindow_.show(snap.candidates, targetRect, nullptr, snap.singleKanjiExpanded);
            } else {
                POINT pt{};
                ::GetCursorPos(&pt);
                targetRect = RECT{pt.x, pt.y, pt.x + 1, pt.y + 20};
                showRect   = targetRect;
                didShow    = true;
                candidateWindow_.show(snap.candidates, targetRect, nullptr, snap.singleKanjiExpanded);
            }
        } else {
            candidateWindow_.hide();
        }
    }

    if (isTsfTraceEnabled()) {
        wchar_t detail[256]{};
        std::swprintf(
            detail, 256u,
            L"hrQ=0x%08lX hrS=0x%08lX hrG=0x%08lX hrT=0x%08lX hrSel=0x%08lX hrE=0x%08lX cand=%d ui=%d show=%d rect=(%ld,%ld,%ld,%ld)",
            static_cast<unsigned long>(hrQuery),
            static_cast<unsigned long>(hrStart),
            static_cast<unsigned long>(hrGetRange),
            static_cast<unsigned long>(hrSetText),
            static_cast<unsigned long>(hrSel),
            static_cast<unsigned long>(hrEnd),
            snap.candidates.visible ? 1 : 0,
            updateCandidateUi ? 1 : 0,
            didShow ? 1 : 0,
            static_cast<long>(showRect.left),
            static_cast<long>(showRect.top),
            static_cast<long>(showRect.right),
            static_cast<long>(showRect.bottom));
        detail[255] = L'\0';
        traceLog(pic, L"applySnapshot", detail);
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
    return S_OK;
}

} // namespace mokz::tsf
