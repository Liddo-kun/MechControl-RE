#include "perf_key.h"
#include "wmi.h"
#include <algorithm>
#include <thread>

namespace mech::perf_key {
int next(int active, const std::array<bool, 5>& saved) {
    auto at = std::find(slots.begin(), slots.end(), active);
    size_t start = at == slots.end() ? 0 : size_t(at - slots.begin()) + 1;
    for (size_t i = 0; i < slots.size(); ++i)
        if (int slot = slots[(start + i) % slots.size()]; saved[size_t(slot - 1)]) return slot;
    return 0;
}
void listen(std::shared_ptr<Delivery> delivery) {
    std::thread([delivery] {
        try {
            wmi::Com com;
            winrt::check_hresult(com.hr);
            auto service = wmi::connect();
            wmi::ComPtr<IEnumWbemClassObject> events;
            winrt::check_hresult(service->ExecNotificationQuery(
                wmi::Bstr(L"WQL"),
                wmi::Bstr(L"SELECT * FROM AcpiTest_EventULong WHERE ULong = 176 OR ULong = 177 "
                          L"OR ULong = 178 OR ULong = 185"),
                WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &events));
            for (;;) {
                wmi::ComPtr<IWbemClassObject> event;
                ULONG returned = 0;
                winrt::check_hresult(events->Next(WBEM_INFINITE, 1, &event, &returned));
                if (!returned) continue;
                auto code = wmi::uint32_property(event.Get(), L"ULong");
                delivery->post({code == 0xB0 ? ResultKind::perfKey : ResultKind::keyboardBrightness, code});
            }
        } catch (const winrt::hresult_error& e) {
            delivery->post({ResultKind::perfKeyFailed, 0, e.message().c_str()});
        }
    }).detach();
}
}
