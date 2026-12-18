#include "display_attribute.hpp"
#include "globals.hpp"
#include "guids.hpp"

#include <new>

namespace mokz::tsf {

TF_DISPLAYATTRIBUTE CDisplayAttributeInfo::defaultAttribute(DisplayAttrKind kind) noexcept {
    TF_DISPLAYATTRIBUTE da{};
    da.crText.type = TF_CT_NONE;
    da.crBk.type   = TF_CT_NONE;
    da.crLine.type = TF_CT_NONE;

    switch (kind) {
    case DisplayAttrKind::Input:
        da.lsStyle   = TF_LS_DOT;
        da.fBoldLine = FALSE;
        da.bAttr     = TF_ATTR_INPUT;
        break;
    case DisplayAttrKind::TargetConverted:
        da.lsStyle   = TF_LS_SOLID;
        da.fBoldLine = TRUE;
        da.bAttr     = TF_ATTR_TARGET_CONVERTED;
        break;
    case DisplayAttrKind::Converted:
        da.lsStyle   = TF_LS_SOLID;
        da.fBoldLine = FALSE;
        da.bAttr     = TF_ATTR_CONVERTED;
        break;
    }
    return da;
}

const GUID& CDisplayAttributeInfo::guidForKind(DisplayAttrKind kind) noexcept {
    switch (kind) {
    case DisplayAttrKind::Input:           return guids::kDisplayAttrInput;
    case DisplayAttrKind::TargetConverted: return guids::kDisplayAttrTargetConverted;
    case DisplayAttrKind::Converted:       return guids::kDisplayAttrConverted;
    }
    return guids::kDisplayAttrInput;
}

const wchar_t* CDisplayAttributeInfo::descriptionForKind(DisplayAttrKind kind) noexcept {
    switch (kind) {
    case DisplayAttrKind::Input:           return L"Mokz Input Text";
    case DisplayAttrKind::TargetConverted: return L"Mokz Focused Converted Segment";
    case DisplayAttrKind::Converted:       return L"Mokz Converted Segment";
    }
    return L"Mokz Display Attribute";
}

CDisplayAttributeInfo::CDisplayAttributeInfo(DisplayAttrKind kind) noexcept
    : kind_(kind), attr_(defaultAttribute(kind)) {
    dllAddRef();
}

CDisplayAttributeInfo::~CDisplayAttributeInfo() noexcept {
    dllRelease();
}

STDMETHODIMP CDisplayAttributeInfo::QueryInterface(REFIID riid, void** ppvObj) {
    if (ppvObj == nullptr) return E_POINTER;
    *ppvObj = nullptr;

    if (::IsEqualIID(riid, IID_IUnknown) || ::IsEqualIID(riid, IID_ITfDisplayAttributeInfo)) {
        *ppvObj = static_cast<ITfDisplayAttributeInfo*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) CDisplayAttributeInfo::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
}

STDMETHODIMP_(ULONG) CDisplayAttributeInfo::Release() {
    const LONG count = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        delete this;
    }
    return static_cast<ULONG>(count);
}

STDMETHODIMP CDisplayAttributeInfo::GetGUID(GUID* pguid) {
    if (pguid == nullptr) return E_INVALIDARG;
    *pguid = guidForKind(kind_);
    return S_OK;
}

STDMETHODIMP CDisplayAttributeInfo::GetDescription(BSTR* pbstrDesc) {
    if (pbstrDesc == nullptr) return E_INVALIDARG;
    *pbstrDesc = ::SysAllocString(descriptionForKind(kind_));
    return *pbstrDesc != nullptr ? S_OK : E_OUTOFMEMORY;
}

STDMETHODIMP CDisplayAttributeInfo::GetAttributeInfo(TF_DISPLAYATTRIBUTE* pda) {
    if (pda == nullptr) return E_INVALIDARG;
    *pda = attr_;
    return S_OK;
}

STDMETHODIMP CDisplayAttributeInfo::SetAttributeInfo(const TF_DISPLAYATTRIBUTE* pda) {
    if (pda == nullptr) return E_INVALIDARG;
    attr_ = *pda;
    return S_OK;
}

STDMETHODIMP CDisplayAttributeInfo::Reset() {
    attr_ = defaultAttribute(kind_);
    return S_OK;
}

// ---------------------------------------------------------------------------
// CEnumDisplayAttributeInfo
// ---------------------------------------------------------------------------

CEnumDisplayAttributeInfo::CEnumDisplayAttributeInfo(ULONG index) noexcept
    : index_(index) {
    dllAddRef();
}

CEnumDisplayAttributeInfo::~CEnumDisplayAttributeInfo() noexcept {
    dllRelease();
}

STDMETHODIMP CEnumDisplayAttributeInfo::QueryInterface(REFIID riid, void** ppvObj) {
    if (ppvObj == nullptr) return E_POINTER;
    *ppvObj = nullptr;

    if (::IsEqualIID(riid, IID_IUnknown) || ::IsEqualIID(riid, IID_IEnumTfDisplayAttributeInfo)) {
        *ppvObj = static_cast<IEnumTfDisplayAttributeInfo*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) CEnumDisplayAttributeInfo::AddRef() {
    return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
}

STDMETHODIMP_(ULONG) CEnumDisplayAttributeInfo::Release() {
    const LONG count = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (count == 0) {
        delete this;
    }
    return static_cast<ULONG>(count);
}

STDMETHODIMP CEnumDisplayAttributeInfo::Clone(IEnumTfDisplayAttributeInfo** ppEnum) {
    if (ppEnum == nullptr) return E_INVALIDARG;
    *ppEnum = nullptr;
    try {
        auto* clone = new (std::nothrow) CEnumDisplayAttributeInfo(index_);
        if (clone == nullptr) return E_OUTOFMEMORY;
        *ppEnum = clone;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDMETHODIMP CEnumDisplayAttributeInfo::Next(ULONG ulCount,
                                             ITfDisplayAttributeInfo** rgInfo,
                                             ULONG* pcFetched) {
    if (rgInfo == nullptr) return E_INVALIDARG;
    if (ulCount > 1 && pcFetched == nullptr) return E_INVALIDARG;

    ULONG fetched = 0;
    try {
        while (fetched < ulCount && index_ < kTotalKinds) {
            auto* info = new (std::nothrow) CDisplayAttributeInfo(static_cast<DisplayAttrKind>(index_));
            if (info == nullptr) {
                for (ULONG i = 0; i < fetched; ++i) {
                    rgInfo[i]->Release();
                    rgInfo[i] = nullptr;
                }
                if (pcFetched) *pcFetched = 0;
                return E_OUTOFMEMORY;
            }
            rgInfo[fetched++] = info;
            ++index_;
        }
    } catch (const std::bad_alloc&) {
        for (ULONG i = 0; i < fetched; ++i) {
            rgInfo[i]->Release();
            rgInfo[i] = nullptr;
        }
        if (pcFetched) *pcFetched = 0;
        return E_OUTOFMEMORY;
    } catch (...) {
        for (ULONG i = 0; i < fetched; ++i) {
            rgInfo[i]->Release();
            rgInfo[i] = nullptr;
        }
        if (pcFetched) *pcFetched = 0;
        return E_UNEXPECTED;
    }

    if (pcFetched) *pcFetched = fetched;
    return fetched == ulCount ? S_OK : S_FALSE;
}

STDMETHODIMP CEnumDisplayAttributeInfo::Reset() {
    index_ = 0;
    return S_OK;
}

STDMETHODIMP CEnumDisplayAttributeInfo::Skip(ULONG ulCount) {
    if (ulCount > kTotalKinds - index_) {
        index_ = kTotalKinds;
        return S_FALSE;
    }
    index_ += ulCount;
    return S_OK;
}

} // namespace mokz::tsf
