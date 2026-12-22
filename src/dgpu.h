#pragma once
#include <memory>

// The BIOS's switch that ejects the NVIDIA GPU from Windows and powers it off (the OEM app's iGPU Power Saving Mode,
// here Fully disconnect dGPU).
// Offered where the BIOS reports support: its DSDT answers from a constant the manufacturer sets per board (IGPM),
// and the requests are the same in the Intel and AMD BIOSes read. The BIOS starts Windows with the GPU connected
// every time.
namespace mech::dgpu {
class Switch {
public:
    virtual ~Switch() = default;
    virtual bool supported() = 0;
    virtual bool present() = 0; // Windows lists the NVIDIA GPU.
    virtual bool asleep() = 0;  // Windows' record of its power state. Wakes nothing and is cheap to poll.
    // A display is active and none is on the NVIDIA GPU.
    virtual bool safe_display() = 0;
    // Both block until Windows has followed, and throw when it does not. Disconnect returns false, with nothing
    // requested, while the BIOS still has the GPU powered: it ejects only a sleeping one.
    virtual bool disconnect() = 0;
    virtual void reconnect() = 0;
};
std::unique_ptr<Switch> windows_switch();
}
