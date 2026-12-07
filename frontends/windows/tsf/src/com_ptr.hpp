#pragma once

// ATL/WRL 非依存の軽量 COM スマートポインタ。
// 例外を一切投げず、AddRef / Release の非対称を構造的に防止する。

#include "tsf_compat.hpp"

#include <cstddef>
#include <utility>

namespace mokz::tsf {

template <class T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    ComPtr(std::nullptr_t) noexcept {}

    explicit ComPtr(T* ptr, bool addRef = false) noexcept : ptr_(ptr) {
        if (ptr_ && addRef) ptr_->AddRef();
    }

    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }

    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}

    ~ComPtr() noexcept { reset(); }

    ComPtr& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            if (other.ptr_) other.ptr_->AddRef();
            T* old = std::exchange(ptr_, other.ptr_);
            if (old) old->Release();
        }
        return *this;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void reset(T* ptr = nullptr) noexcept {
        T* old = std::exchange(ptr_, ptr);
        if (old) old->Release();
    }

    // 既存ポインタを解放して COM out 引数として渡す
    T** put() noexcept {
        reset();
        return &ptr_;
    }

    void** putVoid() noexcept {
        reset();
        return reinterpret_cast<void**>(&ptr_);
    }

    T* detach() noexcept { return std::exchange(ptr_, nullptr); }
    T* get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    bool operator==(const ComPtr& other) const noexcept { return ptr_ == other.ptr_; }
    bool operator!=(const ComPtr& other) const noexcept { return ptr_ != other.ptr_; }

    template <class U>
    HRESULT queryInterface(REFIID riid, ComPtr<U>& out) const noexcept {
        out.reset();
        if (!ptr_) return E_POINTER;
        return ptr_->QueryInterface(riid, out.putVoid());
    }

private:
    T* ptr_ = nullptr;
};

} // namespace mokz::tsf
