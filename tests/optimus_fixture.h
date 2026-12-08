#pragma once
#include "optimus.h"

// Synthetic ACPI tables in the shape of an X6AR55xY BIOS in hybrid mode (not OEM AML): the DSDT declares the
// memory methods and DPMF at TPNB + 0x35, the SSDT the display switch's methods.
namespace optimus_fixture {
using mech::optimus::Bytes;
inline constexpr uint32_t region = 0x61C9B000, dpmf = region + 0x35;
inline Bytes header(const char* signature, const char* id) {
    Bytes t(36, 0);
    std::copy_n(signature, 4, t.begin());
    std::copy_n(id, 8, t.begin() + 16);
    return t;
}
inline void method(Bytes& t, const char* name) {
    t.insert(t.end(), {0x14, 0x06});
    t.insert(t.end(), name, name + 4);
    t.push_back(0x01);
    t.insert(t.end(), {0x70, 0x00, 0x60}); // Store (0, Local0), as filler the parser must skip
}
inline mech::optimus::Tables tables(bool switching = true, bool memory = true, uint8_t space = 0) {
    mech::optimus::Tables t;
    t.dsdt = header("DSDT", "FIXTURE ");
    if (memory) {
        method(t.dsdt, "MMRB");
        method(t.dsdt, "MMWB");
    }
    auto& d = t.dsdt;
    d.insert(d.end(), {0x08, 'T', 'P', 'N', 'B', 0x0C}); // Name (TPNB, 0x61C9B000)
    for (int i = 0; i < 4; ++i) d.push_back(uint8_t(region >> (8 * i)));
    d.insert(d.end(), {0x08, 'T', 'P', 'N', 'L', 0x0A, 0x59}); // Name (TPNL, 0x59)
    d.insert(d.end(),
             {0x5B, 0x80, 'T', 'P', 'N', 'V', space, 'T', 'P', 'N', 'B', 'T', 'P', 'N', 'L'}); // OperationRegion
    // Field (TPNV, ByteAcc) { Offset (0x31), VEND, 16, Offset (0x35), DPMF, 8 }
    d.insert(d.end(), {0x5B, 0x81, 0x15, 'T',  'P',  'N',  'V', 0x01, 0x00, 0x48, 0x18, 'V',
                       'E',  'N',  'D',  0x10, 0x00, 0x10, 'D', 'P',  'M',  'F',  0x08});
    auto ssdt = header("SSDT", "NvDDSN20");
    if (switching)
        for (auto name : {"MXDS", "MXDM", "MXID"}) method(ssdt, name);
    t.ssdts = {header("SSDT", "Cpu0Ist "), ssdt};
    return t;
}
// A synthetic EDID (not a real panel's): a base block, a CTA-861 block with a colorimetry block, and a DisplayID 2.0
// block holding a timing block before the Adaptive-Sync block (48-300 Hz) when adaptive, then a Display Parameters
// block whose display technology is technology (1 LCD, 2 OLED).
inline Bytes edid(bool adaptive = true, uint8_t technology = 1) {
    Bytes e(384, 0);
    std::copy_n("\x00\xFF\xFF\xFF\xFF\xFF\xFF\x00", 8, e.begin());
    e[126] = 2;
    auto cta = e.begin() + 128;
    std::copy_n("\x02\x03\x08\x00\xE3\x05\x80\x80", 8, cta);
    auto id = e.begin() + 256;
    Bytes blocks{0x22, 0x00, 0x04, 1, 2, 3, 4};
    if (adaptive) blocks.insert(blocks.end(), {0x2B, 0x00, 0x06, 0x27, 0x00, 0x30, 0x2B, 0x01, 0x00});
    blocks.insert(blocks.end(), {0x21, 0x00, 29});
    blocks.resize(blocks.size() + 29);
    blocks[blocks.size() - 2] = uint8_t(technology << 4 | 3); // 10 bpc
    id[0] = 0x70;
    id[1] = 0x20;
    id[2] = uint8_t(blocks.size());
    std::copy(blocks.begin(), blocks.end(), id + 5);
    return e;
}
// The same without adaptive sync but with an EDID 1.4 base block that declares a variable refresh range the way some
// eDP panels do: continuous frequency and a "range limits only" descriptor, 48-165 Hz.
inline Bytes range_edid() {
    auto e = edid(false);
    e[0x12] = 1;
    e[0x13] = 4;
    e[0x18] = 0x07;
    std::copy_n("\x00\x00\x00\xFD\x00\x30\xA5\xF4\xF4\x43\x01\x0A", 12, e.begin() + 72);
    return e;
}
struct Platform : mech::optimus::Platform {
    mech::optimus::Tables acpi = optimus_fixture::tables();
    std::optional<mech::optimus::Ids> host = mech::optimus::Ids{0x8086, 0x7D1C, 0x1D05, 0x5000},
                                      adapter = mech::optimus::Ids{0x10DE, 0x2C18, 0x1D05, 0x6040};
    std::optional<mech::optimus::Panel> screen = mech::optimus::Panel{0xE509, 0x0D5A};
    Bytes screen_edid = optimus_fixture::edid();
    std::optional<bool> on_nvidia = false;
    Bytes stored;
    int key_writes = 0, restarts = 0;
    std::optional<int> level = 800;
    int source = 0;
    mech::optimus::Tables tables() override { return acpi; }
    std::optional<mech::optimus::Ids> host_bridge() override { return host; }
    std::optional<mech::optimus::Ids> gpu() override { return adapter; }
    std::optional<mech::optimus::Panel> panel() override { return screen; }
    Bytes panel_edid() override { return screen_edid; }
    std::optional<bool> panel_on_nvidia() override { return on_nvidia; }
    std::optional<uint16_t> firmware = uint16_t(0xB46B);
    std::optional<uint16_t> panel_firmware() override { return on_nvidia == true ? firmware : std::nullopt; }
    Bytes key() override { return stored; }
    void set_key(const Bytes& b) override {
        ++key_writes;
        stored = b;
    }
    bool service = true; // NVIDIA's display service running
    int restarts_with_service = 0, service_starts = 0;
    void restart_gpu() override {
        ++restarts;
        restarts_with_service += service;
    }
    std::optional<bool> stop_display_service() override {
        if (!service) return {};
        service = false;
        return true;
    }
    void start_display_service() override {
        ++service_starts;
        service = true;
    }
    std::optional<int> brightness() override { return level; }
    std::function<void()> on_source; // The EC's side of a source change
    void backlight_to_gpu() override {
        source = 0;
        if (on_source) on_source();
    }
    std::optional<int> br_source; // brSource in NVIDIA's key
    bool driver_brightness(bool on) override {
        auto wanted = on ? std::optional(3) : std::nullopt;
        bool changed = br_source != wanted;
        br_source = wanted;
        return changed;
    }
};
}
