#pragma once
#include <windows.h>
#include <wbemidl.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <functional>

// The BIOS's WMI methods and events in ROOT\WMI. Failures throw winrt::hresult_error.
namespace mech::wmi {
using Microsoft::WRL::ComPtr;
struct Com {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Com() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};
struct Bstr {
    BSTR value;
    Bstr(const wchar_t* s) : value(SysAllocString(s)) {}
    ~Bstr() { SysFreeString(value); }
    operator BSTR() const { return value; }
};
inline ComPtr<IWbemServices> connect() {
    ComPtr<IWbemLocator> locator;
    winrt::check_hresult(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&locator)));
    ComPtr<IWbemServices> service;
    winrt::check_hresult(
        locator->ConnectServer(Bstr(L"ROOT\\WMI"), nullptr, nullptr, nullptr, 0, nullptr, nullptr, &service));
    winrt::check_hresult(CoSetProxyBlanket(service.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                                           RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE));
    return service;
}
inline uint32_t uint32_property(IWbemClassObject* object, const wchar_t* name) {
    VARIANT v{}, n{};
    winrt::check_hresult(object->Get(name, 0, &v, nullptr, nullptr));
    auto hr = VariantChangeType(&n, &v, 0, VT_UI4);
    VariantClear(&v);
    winrt::check_hresult(hr);
    return n.ulVal;
}
// Runs a method of the class on the instance at path; fill puts the inputs. Returns the output named result.
inline uint32_t call(IWbemServices* service, const wchar_t* cls, const wchar_t* method, const wchar_t* path,
                     const std::function<void(IWbemClassObject*)>& fill, const wchar_t* result) {
    ComPtr<IWbemClassObject> type, signature, input, output;
    winrt::check_hresult(service->GetObject(Bstr(cls), 0, nullptr, &type, nullptr));
    winrt::check_hresult(type->GetMethod(method, 0, &signature, nullptr));
    winrt::check_hresult(signature->SpawnInstance(0, &input));
    fill(input.Get());
    winrt::check_hresult(service->ExecMethod(Bstr(path), Bstr(method), 0, nullptr, input.Get(), &output, nullptr));
    return uint32_property(output.Get(), result);
}
}
