#include "com_ptr.hpp"
#include "globals.hpp"
#include "guids.hpp"
#include "tsf_compat.hpp"

#include <array>
#include <new>
#include <string>

namespace {

using namespace mokz::tsf;

class ScopedComInit {
public:
    ScopedComInit() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        initialized_     = SUCCEEDED(hr);
        usable_          = initialized_ || (hr == RPC_E_CHANGED_MODE);
    }
    ~ScopedComInit() noexcept {
        if (initialized_) {
            ::CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    bool ok() const noexcept { return usable_; }

private:
    bool initialized_ = false;
    bool usable_      = false;
};

constexpr std::array<const GUID*, 6> kRegisteredCategories = {
    &GUID_TFCAT_TIP_KEYBOARD,
    &GUID_TFCAT_DISPLAYATTRIBUTEPROVIDER,
    &guids::kTfCatTipCapImmersiveEnabled,
    &guids::kTfCatTipCapSystraySupport,
    &guids::kTfCatTipCapUIElementEnabled,
    &guids::kTfCatTipCapInputModeCompartment,
};

std::wstring currentDllPath() {
    std::wstring buf(32768, L'\0');
    const DWORD len = ::GetModuleFileNameW(g_hInst, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return buf;
}

LONG setRegSz(HKEY hKey, const wchar_t* valueName, const std::wstring& value) noexcept {
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    return ::RegSetValueExW(
        hKey,
        valueName,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()),
        bytes);
}

HRESULT registerComServer(const std::wstring& dllPath) {
    const std::wstring clsidKeyPath =
        std::wstring(L"CLSID\\") + guids::kClsidRegistryGuidStr;
    const std::wstring inprocKeyPath = clsidKeyPath + L"\\InprocServer32";

    HKEY hClsid = nullptr;
    LONG err = ::RegCreateKeyExW(
        HKEY_CLASSES_ROOT, clsidKeyPath.c_str(), 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hClsid, nullptr);
    if (err != ERROR_SUCCESS) return HRESULT_FROM_WIN32(err);

    err = setRegSz(hClsid, nullptr, guids::kTextServiceDescription);
    ::RegCloseKey(hClsid);
    if (err != ERROR_SUCCESS) return HRESULT_FROM_WIN32(err);

    HKEY hInproc = nullptr;
    err = ::RegCreateKeyExW(
        HKEY_CLASSES_ROOT, inprocKeyPath.c_str(), 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hInproc, nullptr);
    if (err != ERROR_SUCCESS) return HRESULT_FROM_WIN32(err);

    err = setRegSz(hInproc, nullptr, dllPath);
    if (err == ERROR_SUCCESS) {
        err = setRegSz(hInproc, L"ThreadingModel", L"Apartment");
    }
    ::RegCloseKey(hInproc);
    return err == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(err);
}

void unregisterComServer() {
    const std::wstring clsidKeyPath =
        std::wstring(L"CLSID\\") + guids::kClsidRegistryGuidStr;
    const std::wstring inprocKeyPath = clsidKeyPath + L"\\InprocServer32";

    (void)::RegDeleteKeyW(HKEY_CLASSES_ROOT, inprocKeyPath.c_str());
    (void)::RegDeleteKeyW(HKEY_CLASSES_ROOT, clsidKeyPath.c_str());
}

HRESULT registerProfileAndCategories(const std::wstring& dllPath) {
    ComPtr<ITfInputProcessorProfileMgr> profileMgr;
    HRESULT hr = ::CoCreateInstance(
        CLSID_TF_InputProcessorProfiles,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_ITfInputProcessorProfileMgr,
        profileMgr.putVoid());
    if (FAILED(hr)) return hr;

    const std::wstring desc(guids::kTextServiceDescription);
    hr = profileMgr->RegisterProfile(
        guids::kClsidTextService,
        guids::kLangIdJapanese,
        guids::kProfileJapanese,
        desc.c_str(),
        static_cast<ULONG>(desc.size()),
        dllPath.c_str(),
        static_cast<ULONG>(dllPath.size()),
        0,
        nullptr,
        0,
        TRUE, // bEnabledByDefault
        0);
    if (FAILED(hr)) return hr;

    ComPtr<ITfCategoryMgr> categoryMgr;
    hr = ::CoCreateInstance(
        CLSID_TF_CategoryMgr,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_ITfCategoryMgr,
        categoryMgr.putVoid());
    if (FAILED(hr)) return hr;

    for (const GUID* cat : kRegisteredCategories) {
        hr = categoryMgr->RegisterCategory(guids::kClsidTextService, *cat, guids::kClsidTextService);
        if (FAILED(hr)) return hr;
    }

    return S_OK;
}

void unregisterProfileAndCategories() noexcept {
    ComPtr<ITfCategoryMgr> categoryMgr;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_TF_CategoryMgr, nullptr, CLSCTX_INPROC_SERVER,
            IID_ITfCategoryMgr, categoryMgr.putVoid()))) {
        for (const GUID* cat : kRegisteredCategories) {
            (void)categoryMgr->UnregisterCategory(
                guids::kClsidTextService, *cat, guids::kClsidTextService);
        }
    }

    ComPtr<ITfInputProcessorProfileMgr> profileMgr;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_TF_InputProcessorProfiles, nullptr, CLSCTX_INPROC_SERVER,
            IID_ITfInputProcessorProfileMgr, profileMgr.putVoid()))) {
        (void)profileMgr->UnregisterProfile(
            guids::kClsidTextService,
            guids::kLangIdJapanese,
            guids::kProfileJapanese,
            0);
    }
}

} // namespace

STDAPI DllRegisterServer(void) {
    try {
        ScopedComInit com;
        if (!com.ok()) return E_FAIL;

        const std::wstring dllPath = currentDllPath();
        if (dllPath.empty()) return E_FAIL;

        HRESULT hr = registerComServer(dllPath);
        if (FAILED(hr)) {
            unregisterComServer();
            return hr;
        }

        hr = registerProfileAndCategories(dllPath);
        if (FAILED(hr)) {
            unregisterProfileAndCategories();
            unregisterComServer();
            return hr;
        }

        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}

STDAPI DllUnregisterServer(void) {
    try {
        ScopedComInit com;
        if (com.ok()) {
            unregisterProfileAndCategories();
        }
        unregisterComServer();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}
