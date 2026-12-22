#pragma once
#include "worker.h"
#include <array>

// The performance key. With activation set, the EC passes the key to the host as WMI event 0xB0
// (OSD_FanModeSwitch) instead of changing a mode itself, and the OEM service cycles its modes on it.
// MechControl cycles profile slots 3, 4 and 5 instead (re/register_reference.md, the event table).
namespace mech::perf_key {
inline constexpr std::array<int, 3> slots{3, 4, 5};
// The slot a press loads: the next saved one of slots after the active slot, wrapping, or the first saved one when
// the active slot is not among them. 0 when none is saved. saved[i] is slot i + 1.
int next(int active, const std::array<bool, 5>& saved);
// The same WMI subscription delivers the performance key and the keyboard brightness keys: down (0xB1),
// up (0xB2) and cycle (0xB9), whose code is the result's sequence.
// On failure the thread posts perfKeyFailed for the log and ends. Otherwise it stays blocked in WMI until
// process exit; Delivery drops a press that comes after the window closed.
void listen(std::shared_ptr<Delivery> delivery);
}
