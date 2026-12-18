#include "edit_session.hpp"
#include "globals.hpp"

#include <new>
#include <utility>

namespace mokz::tsf {

CEditSession::CEditSession(Callback cb, OnAbortCallback onAbort) noexcept
    : callback_(std::move(cb)),
      onAbort_(std::move(onAbort)) {
    dllAddRef();
}

CEditSession::~CEditSession() noexcept {
    // I-5: TF_S_ASYNC 遅延後に ITfContext 破棄等で DoEditSession が一度も呼ばれず
    // 解放された場合でも、未実行破棄フックにより EditSessionQueue::inFlight_ を解放する。
    if (!executed_.load(std::memory_order_acquire) &&
        !abortDisarmed_.load(std::memory_order_acquire) &&
        onAbort_) {
        auto abortCb = std::move(onAbort_);
        try {
            abortCb();
        } catch (...) {}
    }
    onAbort_  = nullptr;
    callback_ = nullptr;
    dllRelease();
}

STDMETHODIMP CEditSession::QueryInterface(REFIID riid, void** ppvObj) {
    if (ppvObj == nullptr) return E_POINTER;
    *ppvObj = nullptr;

    if (::IsEqualIID(riid, IID_IUnknown) || ::IsEqualIID(riid, IID_ITfEditSession)) {
        *ppvObj = static_cast<ITfEditSession*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) CEditSession::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
}

STDMETHODIMP_(ULONG) CEditSession::Release() {
    const LONG count = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        delete this;
    }
    return static_cast<ULONG>(count);
}

STDMETHODIMP CEditSession::DoEditSession(TfEditCookie ec) {
    executed_.store(true, std::memory_order_release);
    try {
        if (!callback_) return S_OK;
        return callback_(ec);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

} // namespace mokz::tsf
