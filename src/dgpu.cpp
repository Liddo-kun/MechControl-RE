#include "dgpu.h"
#include "nvidia.h"
#include "optimus.h"
#include "peripherals.h"
#include <cfgmgr32.h>

namespace mech::dgpu {
namespace {
// GetSetULong requests, as the OEM service sends them. The DSDT's OEMG passes them to EC0.IGPS and EC0.DGPS.
constexpr uint64_t reconnectRequest = 0x30000000000, ejectRequest = 0x30000000001, powerRequest = 0x30000000002,
                   supportRequest = 0x30000000003;
constexpr uint8_t yes = 0x55; // Supported; for powerRequest: the GPU's power is off. 0xAA: it is on.
template <class F> bool within(DWORD ms, F done) {
    for (auto end = GetTickCount64() + ms;;) {
        if (done()) return true;
        if (GetTickCount64() >= end) return false;
        Sleep(200);
    }
}
bool power_off() { return bios_request(powerRequest) == yes; }

class Windows final : public Switch {
public:
    bool supported() override { return bios_request(supportRequest) == yes; }
    bool present() override {
        DEVINST node = 0;
        if (!instance_.empty() && CM_Locate_DevNodeW(&node, instance_.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
            return true;
        auto adapter = nv::Store::adapter();
        if (adapter) instance_ = adapter->instance;
        return adapter.has_value();
    }
    bool asleep() override { return present() && nv::Store::power_state(instance_) == 3; }
    bool safe_display() override { return optimus::nvidia_drives_display() == false; }
    bool disconnect() override {
        // With the power on, the request would only put the PCIe port to sleep under a running GPU.
        if (!power_off()) return false;
        auto result = bios_request(ejectRequest);
        if (result == 1 && within(10000, [&] { return !present(); })) return true;
        // The BIOS may already report the GPU absent, so Windows could drop it at any later rescan. Take that back.
        if (within(5000, power_off)) bios_request(reconnectRequest);
        throw std::runtime_error(result == 1 ? "Windows did not remove the GPU within 10 s"
                                             : "the BIOS did not eject the GPU (" + std::to_string(result) + ")");
    }
    void reconnect() override {
        // Right after an eject the BIOS reports the power on for a few seconds. A request then would be lost.
        if (!within(15000, power_off)) throw std::runtime_error("the BIOS still reports the GPU's power on");
        if (auto result = bios_request(reconnectRequest))
            throw std::runtime_error("the BIOS refused (" + std::to_string(result) + ")");
        auto started = [&] {
            DEVINST node = 0;
            ULONG status = 0, problem = 0;
            return present() && CM_Locate_DevNodeW(&node, instance_.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS &&
                   CM_Get_DevNode_Status(&status, &problem, node, 0) == CR_SUCCESS && (status & DN_STARTED);
        };
        if (!within(30000, started)) throw std::runtime_error("Windows did not start the GPU within 30 s");
    }

private:
    std::wstring instance_;
};
}
std::unique_ptr<Switch> windows_switch() { return std::make_unique<Windows>(); }
}
