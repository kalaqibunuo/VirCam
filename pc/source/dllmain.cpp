#include <string>

#include "common/source_clsid.h"
#include "source/activator.h"
#include "source/source_common.h"

namespace {

HMODULE g_module = nullptr;

class VirCamFactory : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                           IClassFactory> {
public:
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** result) override {
        if (result == nullptr) {
            return E_POINTER;
        }
        *result = nullptr;
        if (outer != nullptr) {
            return CLASS_E_NOAGGREGATION;
        }
        Microsoft::WRL::ComPtr<vircam::Activator> activator;
        HRESULT hr = Microsoft::WRL::MakeAndInitialize<vircam::Activator>(&activator);
        if (FAILED(hr)) {
            return hr;
        }
        return activator->QueryInterface(riid, result);
    }

    STDMETHODIMP LockServer(BOOL) override {
        return S_OK;
    }
};

std::wstring ModulePath() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(g_module, path, MAX_PATH);
    return path;
}

std::wstring ClsidKeyPath(const wchar_t* suffix) {
    wchar_t clsid[64] = {};
    StringFromGUID2(kVirCamSourceClsid, clsid, 64);
    return std::wstring(L"Software\\Classes\\CLSID\\") + clsid + suffix;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

// The Frame Server service loads this DLL, so the registration has to be machine-wide (HKLM).
STDAPI DllRegisterServer() {
    HKEY key = nullptr;
    LONG status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, ClsidKeyPath(L"\\InprocServer32").c_str(), 0, nullptr, 0, KEY_WRITE,
                                  nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32(status);
    }
    const std::wstring module = ModulePath();
    status = RegSetValueExW(key, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(module.c_str()),
                            static_cast<DWORD>((module.size() + 1) * sizeof(wchar_t)));
    if (status == ERROR_SUCCESS) {
        const wchar_t threadingModel[] = L"Both";
        status = RegSetValueExW(key, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(threadingModel),
                                sizeof(threadingModel));
    }
    RegCloseKey(key);
    return HRESULT_FROM_WIN32(status);
}

STDAPI DllUnregisterServer() {
    LONG status = RegDeleteTreeW(HKEY_LOCAL_MACHINE, ClsidKeyPath(L"").c_str());
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(status);
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* result) {
    if (result == nullptr) {
        return E_POINTER;
    }
    *result = nullptr;
    if (clsid != kVirCamSourceClsid) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    Microsoft::WRL::ComPtr<VirCamFactory> factory = Microsoft::WRL::Make<VirCamFactory>();
    if (!factory) {
        return E_OUTOFMEMORY;
    }
    return factory->QueryInterface(riid, result);
}

STDAPI DllCanUnloadNow() {
    return S_FALSE; // stays loaded in its host processes; it is tiny
}
