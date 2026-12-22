#pragma once
#include "ec.h"

// The performance button's light (re/notes/ec_firmware_X6HP45xU_findings.md). The BIOS picks its color from the EC's
// mode, so with the app's Custom mode it always has the Custom one, and no EC register holds a color. On a mode change
// the EC raises ACPI event 0x88, which applies the mode's power policy, and 150 ms later 0x90, which only sets the
// light. show() has the EC raise both with Custom selected, then selects the wanted mode for the few milliseconds in
// which 0x90 is handled. On battery the EC keeps Custom off and runs its own battery mode, which takes Custom's place.
namespace mech::button_light {
enum class Mode : int { custom, office, gaming, turbo };
inline constexpr int customer = 0x74C; // Bits 5:0 are the customer ID, which the BIOS checks as MOID.
// The light's Office, Gaming and Turbo colors, 0xRRGGBB, from the DSDT's handler for event 0x90. Null where that sets
// no light from the EC's mode bits for this customer ID; empty where it does in a form not understood.
std::optional<std::vector<std::string>> colors(std::span<const uint8_t> dsdt, uint8_t customer_id);
std::vector<uint8_t> read_dsdt();
// Shows the mode's color; for Custom on battery, that of the EC's own mode. The hold bit (button_light_hold in ec.h)
// stays set for any but Custom. Returns false when the EC had other events queued, the power source changed or Windows
// ran this too late. Throws when the EC does not follow.
bool show(EcTransport&, WriteGuard&, Mode);
}
