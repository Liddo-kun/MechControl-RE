#pragma once
#include "ec_session.h"
#include "settings.h"
#include "win_handle.h"

namespace mech {
using HidReport = std::array<uint8_t, 9>;
// What an ITE 8291 per-key keyboard is sent to show one color on every key, or to turn off: 9-byte feature reports,
// and after each row announcement that row's colors as a 65-byte output report (re/register_reference.md 7.1).
std::vector<std::vector<uint8_t>> per_key_reports(const config::Zone&, bool save);
class Lighting {
public:
    using Send = std::function<void(int, const HidReport&)>;
    Lighting(EcSession&, config::ProfileStore&, std::function<void(const std::string&)>, bool hardware, Send send = {},
             std::function<void(std::function<void()>)> run_io = {},
             std::function<void(const std::vector<EcWrite>&)> batch = {});
    bool open();
    bool available(int) const;
    void zone(int, const config::Zone&, bool flash = false, bool color_only = false);
    void change(int, const config::Zone&, bool flash = false, bool color_only = false);
    bool brightness_key(uint8_t event, ULONGLONG now); // WMI event 0xB1 down, 0xB2 up, 0xB9 up and then off.
    config::Zone logo();
    void apply(const config::LightingSettings&);
    void capture(config::LightingSettings&);
    // The EC keeps its single-zone keyboard's state and the Fn keys change it, so what the EC holds replaces the
    // intent before the intent is shown, saved or restored. Not while the idle timer has the backlight off.
    void sync();
    // The EC forgets its light bar at shutdown and EC initialization leaves it on the rainbow animation, so the
    // intent is written again after both, also when it is off.
    void restore_ec_bar();
    void idle(int);
    void resume(ULONGLONG now);
    void display_on(ULONGLONG now);
    void tick(ULONGLONG now, std::optional<DWORD> idle_ms = {});
    const config::LightingState& intent() const { return state_; }

private:
    bool open_device();
    bool keyboard_on_ec() const; // A single-zone RGB keyboard, which the EC drives and no HID controller does.
    void write_ec_keyboard(const config::Zone&);
    bool bar_on_ec() const; // A light bar that the EC drives and no HID controller does.
    void write_ec_bar(const config::Zone&);
    void io(const std::function<void()>&);
    void send(int, const HidReport&);
    void transmit(int, std::span<const uint8_t>);
    void restore(bool reopen);
    EcSession& session_;
    config::ProfileStore& store_;
    std::function<void(const std::string&)> log_;
    std::array<Handle, 4> handles_;
    bool hardware_, sleeping_ = false, resume_again_ = false;
    bool per_key_ = false; // The keyboard's controller is an ITE 8291 that takes a color for each key.
    bool four_zone_ = false; // The keyboard has four zones, each with its own color.
    ULONGLONG resume_at_ = 0, brightness_key_at_ = 0;
    Send output_;
    std::function<void(std::function<void()>)> run_io_;
    std::function<void(const std::vector<EcWrite>&)> batch_;
    bool io_busy_ = false;
    config::LightingState state_;
};
bool local_dimming_available();
// The BIOS's command for the Mini-LED panel's dimming line (GPIO), as Tuxedo's Linux driver sends it. Nothing reads
// the line back. Not 1/2, which reruns the BIOS's GPU power method and notifies the NVIDIA driver without reaching the
// panel (re/notes/Dimming.md).
void set_local_dimming(bool);
// The same BIOS method (GetSetULong) with another request; dgpu.cpp.
uint8_t bios_request(uint64_t data);
void ensure_uefi_flags(const std::function<void(const std::string&)>&);
// The OEM's UEFI variable as the BIOS holds it, for a diagnostic report: the BIOS keeps the Control Center's
// boot-time settings in it, and some BIOSes name it UniWillVariable (re/notes/ec_firmware_GMxTG0x_findings.md).
config::Json uefi_diagnostic();
// The CPU core voltage offset that a BIOS copies from its UniWillVariable into the CPU settings at boot, which is
// how the OEM app sets it (re/notes/ec_firmware_GMxTG0x_findings.md). The BIOS does not check the value, so it is
// offered only where the variable has what that BIOS was read to apply: 180 bytes, negative offsets only (range
// type 1) and a maximum the BIOS itself advertises.
struct VoltageOffset {
    std::string unavailable; // Why it is not offered; empty where it is.
    int millivolts = 0;      // Below stock: 50 is -50 mV.
    int max = 0;             // The largest the BIOS advertises, and never more than the OEM app's 100.
    bool recovery = false;   // The BIOS asks for the request to be reset: Ctrl+B at power-on, or its setup option.
};
VoltageOffset voltage_offset(std::span<const uint8_t> variable);
// The variable with that offset requested and a recovery request answered. Refuses an offset outside the range.
std::vector<uint8_t> with_voltage_offset(std::span<const uint8_t> variable, int millivolts);
// The UniWillVariable as the BIOS holds it; none where it has none or the UEFI privilege is unavailable.
std::vector<uint8_t> read_uniwill_variable();
// Writes held with that offset requested, unless it already holds it, and requires it to read back.
VoltageOffset store_voltage_offset(std::span<const uint8_t> held, int millivolts);
config::Json battery_telemetry(EcTransport&);
// What the EC's charge-voltage routine keeps (re/register_reference.md 11.6.1): the voltage the pack requests, the
// lower one the EC gives the charger, and the cell count. No profile or version number says which firmware has
// the routine and the charge hold beside it; these readings following its arithmetic do.
struct ChargeVoltage {
    int request_mv = 0, target_mv = 0, cells = 0;
    // A lithium pack's request, lowered by one of the routine's 50 mV-per-cell steps.
    bool recognized() const {
        int cell = cells ? request_mv / cells : 0, cut = request_mv - target_mv;
        return cell >= 3500 && cell <= 4600 && cut >= 0 && cut <= 250 * cells && cut % (50 * cells) == 0;
    }
};
ChargeVoltage charge_voltage(EcTransport&);
// Why the machine last powered down, as the EC recorded it. Empty when the EC does not record it this way.
std::string power_off_cause(EcTransport&);
}
