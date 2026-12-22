#pragma once
#include "config_json.h"
#include <windows.h>
#include <memory>
#include <span>
#include <string_view>

// Advanced Optimus on boards whose BIOS hides its Dynamic display mode (re/notes/advanced_optimus.md). The BIOS loads the
// display switch's ACPI table in hybrid mode but leaves its mode byte DPMF at 3, so the NVIDIA driver offers no live
// switch. With DPMF at 4 when the driver starts, it does. The byte is in system memory, reset by the BIOS at every
// Windows start, and reachable through the Uniwill driver's memory calls (WriteGuard::display_mode).
// G-SYNC on the laptop panel needs a "GSync Ready Platform" key naming the host bridge, GPU and panel, which many
// BIOSes lack. The key is not a signature: its IDs are hidden by a cipher seeded from a name. The NVIDIA driver reads
// the registry value RMemNBSItable in its key before it asks the BIOS, so the key built here goes there. It is
// independent of the display switch: it matters wherever the NVIDIA GPU drives an adaptive-sync panel, also in a
// BIOS's dGPU-only mode.
namespace mech {
class EcTransport;
}
namespace mech::optimus {
using Bytes = std::vector<uint8_t>;
struct Tables {
    Bytes dsdt;
    std::vector<Bytes> ssdts;
};
// What the live ACPI tables say. dpmf is the physical address of the BIOS's display-mode byte.
struct Capability {
    std::string switching;        // OEM table ID of the loaded SSDT with MXDM, MXDS and MXID; empty when none
    bool memory_calls = false;    // The DSDT has INOU's MMRB and MMWB, which the Uniwill driver's memory calls run
    std::optional<uint32_t> dpmf; // A byte field in a SystemMemory region below 4 GB
    std::string reason;           // Why the feature is not offered; empty when the tables qualify
};
Capability inspect(const Tables&);
bool has_method(std::span<const uint8_t> table, std::string_view name);
// The GPU's PCI device ID sits in the two bytes before DPMF in the BIOS's NVIDIA area, on the Intel X6AR55xY and the
// AMD HYDROC-16; what precedes it differs (the vendor ID 10DE on the first, the subsystem ID on the second).
inline constexpr uint8_t hybrid = 3, dynamic = 4; // DPMF values

struct Ids {
    uint16_t vendor = 0, device = 0, subsystem_vendor = 0, subsystem = 0;
    bool operator==(const Ids&) const = default;
};
// The IDs in a PCI hardware ID, "PCI\VEN_8086&DEV_7D1C&SUBSYS_50001D05...".
std::optional<Ids> parse_pci(std::wstring_view hardware_id);
// The panel's EDID manufacturer and product words, bytes 8-9 and 10-11 read little-endian, as Windows reports them.
struct Panel {
    uint16_t manufacturer = 0, product = 0;
    bool operator==(const Panel&) const = default;
};
// The 2022 key: host bridge, GPU, panel and the panel firmware revision the driver compares with DPCD 0x40A-0x40B,
// or "XXXX" for none. The driver only reports a firmware mismatch.
std::string payload(const Ids& host, const Ids& gpu, const Panel&, std::optional<uint16_t> firmware);
// The key text for a 20-character name and a 44-character payload. The name seeds the cipher; the driver does not
// check it.
std::string key_text(std::string_view name, std::string_view payload);
inline constexpr std::string_view key_name = "MECHCONTROLGSYNCXKEY";
static_assert(key_name.size() == 20);
Bytes glob(std::string_view text);   // FNV-1a 64 hash, "KV", size, version 1, text
Bytes nbsi_table(const Bytes& glob); // The RMemNBSItable value: an NBSI directory holding the one glob
std::string hex4(uint16_t);          // "0D5A"
// Whether an EDID declares adaptive sync: a DisplayID 2.x Adaptive-Sync data block (tag 0x2B, how eDP panels declare
// it) or a CTA-861 vendor block with AMD's OUI 00001A (FreeSync). A range-limits descriptor alone is not taken as one,
// because fixed-rate panels carry it too.
bool adaptive_sync(std::span<const uint8_t> edid);
// The refresh range of an EDID 1.4 base block where Linux's drivers take it as the variable refresh range: a
// continuous-frequency display whose range-limits descriptor is the "range limits only" variant, the one that promises
// any timing inside the range rather than only a formula's (GTF, CVT). Panels without adaptive sync can carry the
// same, so it is weaker than adaptive_sync. Some eDP panels declare adaptive sync only this way: G-SYNC works with
// the key on the BOE NE156QHM-NY2 (Avell A70 MOB, dGPU-only mode, reported 2026-12-08).
// Empty unless the range is wider than one rate.
struct Refresh {
    int min = 0, max = 0;
};
std::optional<Refresh> variable_range(std::span<const uint8_t> edid);
// Whether an EDID says the screen is OLED: the display technology in a DisplayID 2.x Display Parameters block (tag
// 0x21, payload byte 27, bits 6:4 = 2). An EDID that does not say, or says LCD, is not OLED.
bool oled(std::span<const uint8_t> edid);
// The internal panel's EDID as Windows keeps it; empty if unread. Platform::panel_edid returns the same.
Bytes read_panel_edid();

// The Windows side, injected by the checks.
class Platform {
public:
    virtual ~Platform() = default;
    virtual Tables tables() = 0;
    virtual std::optional<Ids> host_bridge() = 0;      // PCI 00:00.0
    virtual std::optional<Ids> gpu() = 0;              // The NVIDIA display adapter
    virtual std::optional<Panel> panel() = 0;          // The internal panel
    virtual Bytes panel_edid() = 0;                    // The internal panel's EDID as Windows keeps it; empty if unread
    virtual std::optional<bool> panel_on_nvidia() = 0; // Empty when no active display shows the internal panel
    // The panel's firmware revision, DPCD 0x40A-0x40B, read from the panel while the NVIDIA GPU drives it; empty
    // while it does not.
    virtual std::optional<uint16_t> panel_firmware() = 0;
    virtual Bytes key() = 0;                // RMemNBSItable; empty when absent
    virtual void set_key(const Bytes&) = 0; // Empty deletes the value
    virtual void restart_gpu() = 0;
    // NVIDIA's display service (NVDisplay.ContainerLocalSystem). Stop: empty when it was not running or is not
    // installed; else whether it stopped within 10 s.
    virtual std::optional<bool> stop_display_service() = 0;
    virtual void start_display_service() = 0;
    // The BIOS's EC backlight method (WMI class NvWmiBrightness, ACPI AWMI.WMAA in the switching table). Level is
    // the EC's BLLV times 4, 0-800. Source 0 hands the backlight from the EC (BLSC) back to the GPU.
    virtual std::optional<int> brightness() = 0; // Empty when the method is not there
    virtual void backlight_to_gpu() = 0;         // Source 0
    // Where NVIDIA's display service sends Windows' brightness in the Dynamic display mode. It asks the BIOS's
    // method, which answers 2, the EC; the DWORD brSource in the service's display-switch key overrides the answer,
    // and with 3 it sets the brightness through the NVIDIA driver. On writes 3, off deletes the value; true when
    // that changed it. The service reads it only when it starts.
    virtual bool driver_brightness(bool on) = 0;
};
std::unique_ptr<Platform> windows_platform();
// The adapter of the active display that shows the internal panel; empty when none does. Reads Windows' display
// configuration only.
struct PanelAdapter {
    LUID adapter;
    std::wstring instance; // The adapter's PnP device instance
    std::wstring display;  // The display's GDI name, "\\.\DISPLAY1"
    bool nvidia() const { return _wcsnicmp(instance.c_str(), L"PCI\\VEN_10DE&", 13) == 0; }
};
std::optional<PanelAdapter> panel_adapter();
// Whether an active display is on the NVIDIA GPU; empty when no display is active or an adapter cannot be read.
std::optional<bool> nvidia_drives_display();
// A display's refresh rate and the lowest other rate it offers in its current resolution and colour depth; the
// second is 0 when there is none.
std::pair<DWORD, DWORD> refresh_rates(const std::wstring& display);
// After the NVIDIA driver hands the panel to the integrated GPU, the panel can stay in self-refresh and keep showing
// the frame it stored, because neither GPU takes it out (re/notes/advanced_optimus.md, "Freeze at the switch back").
// When the panel reports that (DPCD 0x2008 bits 2:0 = 2 with 0x170 bit 0 set), this clears the enable bit, which
// releases it; a mode set afterwards lets the integrated GPU set the panel up itself. It goes through that GPU's own
// library (Intel IGCL ControlLib.dll, AMD ADL atiadlxx.dll), which reaches the panel only while that GPU has it, so
// it never writes while NVIDIA has the panel, whose next hand-over needs the bit. Returns a line for the log.
std::string release_self_refresh();
// Why the G-SYNC key cannot be offered: no NVIDIA GPU, unreadable IDs or a panel EDID with neither adaptive sync nor a
// variable refresh range. Empty when it can. Reads only, and needs neither the display switch nor the Uniwill driver.
std::string gsync_reason(Platform&);
// The diagnostic report's section: what the check sees, the bytes around DPMF, the IDs, whether the key is in place
// and the backlight level. Reads only.
config::Json diagnostic(EcTransport&, Platform&);
}
