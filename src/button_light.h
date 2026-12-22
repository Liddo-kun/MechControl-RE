#pragma once
#include "ec.h"

// The performance button's light (re/notes/ec_firmware_X6HP45xU_findings.md). The BIOS picks its color from the EC's
// mode, so with the app's Custom mode it always has the Custom one, and no EC register holds a color. On a mode change
// the EC raises ACPI event 0x88, which applies the mode's power policy, and 150 ms later 0x90, which only sets the
// light. show() has the EC raise both with Custom selected, then selects the wanted mode for the few milliseconds in
// which 0x90 is handled.
namespace mech::button_light {
enum class Mode : int { custom, office, gaming, turbo };
inline constexpr int customer = 0x74C; // Bits 5:0 are the customer ID, which the BIOS checks as MOID.
// Whether the DSDT's handler for event 0x90 sets a light from the EC's mode bits, for this customer ID.
bool supported(std::span<const uint8_t> dsdt, uint8_t customer_id);
std::vector<uint8_t> read_dsdt();
// Shows the mode's color. The hold bit (button_light_hold in ec.h) stays set for any but Custom. Returns false when the
// EC had other events queued or Windows ran this too late. Throws when Custom is not selected or the EC does not follow.
bool show(EcTransport&, WriteGuard&, Mode);
}
