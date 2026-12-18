#pragma once

// 汎用コールバック型 ITfEditSession 実装。
// TF_ES_ASYNCDONTCARE | TF_ES_READWRITE で非同期実行される場合でも、
// コールバックが CTextService / ITfContext の ComPtr を保持することで安全な寿命を保証する。

#include "tsf_compat.hpp"

#include <atomic>
#include <functional>

namespace mokz::tsf {

class CEditSession final : public ITfEditSession {
public:
    using Callback        = std::function<HRESULT(TfEditCookie)>;
    using OnAbortCallback = std::function<void()>;

    explicit CEditSession(Callback cb, OnAbortCallback onAbort = {}) noexcept;
    ~CEditSession() noexcept;

    bool wasExecuted() const noexcept { return executed_.load(std::memory_order_acquire); }
    void disarmAbort() noexcept { abortDisarmed_.store(true, std::memory_order_release); }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObj) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // ITfEditSession
    STDMETHODIMP DoEditSession(TfEditCookie ec) override;

private:
    std::atomic<LONG> refCount_{1};
    std::atomic<bool> executed_{false};
    std::atomic<bool> abortDisarmed_{false};
    Callback          callback_;
    OnAbortCallback   onAbort_;
};

} // namespace mokz::tsf
