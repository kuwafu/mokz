#include "class_factory.hpp"
#include "globals.hpp"
#include "guids.hpp"

#include <new>

namespace mokz::tsf {

HINSTANCE         g_hInst = nullptr;
std::atomic<LONG> g_dllRefCount{0};

} // namespace mokz::tsf

// Loader Lock 厳守:
// DllMain 内では g_hInst の保存と DisableThreadLibraryCalls のみを行う。
// IPC 接続・COM 初期化・スレッド生成・ファイル I/O・UI 初期化等は一切実行しない。
BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD dwReason, LPVOID) {
    if (dwReason == DLL_PROCESS_ATTACH) {
        mokz::tsf::g_hInst = hInstance;
        ::DisableThreadLibraryCalls(hInstance);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow(void) {
    return mokz::tsf::g_dllRefCount.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (ppv == nullptr) return E_POINTER;
    *ppv = nullptr;

    if (!::IsEqualCLSID(rclsid, mokz::tsf::guids::kClsidTextService)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    try {
        auto* factory = new (std::nothrow) mokz::tsf::CClassFactory();
        if (factory == nullptr) return E_OUTOFMEMORY;

        const HRESULT hr = factory->QueryInterface(riid, ppv);
        factory->Release();
        return hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_UNEXPECTED;
    }
}
