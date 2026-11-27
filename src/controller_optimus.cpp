#include "controller.h"
#include "config_text.h"

// The G-SYNC key and Advanced Optimus on boards whose BIOS lacks them (optimus.h): two independent opt-in settings.
// The key needs only an NVIDIA GPU and an adaptive-sync panel; Advanced Optimus needs the display switch's tables and
// sets the display-mode byte. Both take effect when the NVIDIA driver starts, so they share one GPU restart, withheld
// only while the display switch has the panel on the NVIDIA GPU (restart_hazard). Also the EC backlight for the NVIDIA
// side of the switch.
namespace mech {
using namespace config;
void Controller::optimus_start() {
    if (!optimus_platform_) return;
    auto& settings = store_.settings();
    try {
        gsync_reason_ = optimus::gsync_reason(*optimus_platform_);
    } catch (const std::exception& ex) {
        gsync_reason_ = std::string("the check failed: ") + ex.what();
    }
    gsync_offered_ = gsync_reason_.empty();
    diagnostic_(gsync_offered_ ? std::string("[G-SYNC key] Offered; setting ") + (settings.gsync_key ? "on" : "off")
                               : "[G-SYNC key] Not offered: " + gsync_reason_ +
                                     (settings.gsync_key ? "; the setting stays on, nothing written" : ""));
    std::optional<uint8_t> mode;
    try {
        optimus_ = optimus::inspect(optimus_platform_->tables());
        optimus_reason_ = optimus_.reason;
        if (optimus_reason_.empty()) {
            auto& ec = session_.transport();
            auto dpmf = *optimus_.dpmf;
            if (ec.read_memory(dpmf + optimus::vend_offset) != 0xDE ||
                ec.read_memory(dpmf + optimus::vend_offset + 1) != 0x10)
                optimus_reason_ = "the BIOS's NVIDIA vendor ID (VEND) does not read 10DE before its display-mode byte";
            else
                mode = ec.read_memory(dpmf);
        }
    } catch (const std::exception& ex) {
        optimus_reason_ = std::string("the check failed: ") + ex.what();
        switch_unknown_ = optimus_.switching.empty(); // The tables themselves were not read.
    }
    optimus_offered_ = optimus_reason_.empty();
    diagnostic_(optimus_offered_ ? "[Advanced Optimus] Offered: switch table " + optimus_.switching +
                                       ", display-mode byte at " + hex_text(*optimus_.dpmf, 8) + " reads " +
                                       std::to_string(*mode) + "; setting " + (settings.advanced_optimus ? "on" : "off")
                                 : "[Advanced Optimus] Not offered: " + optimus_reason_ +
                                       (settings.advanced_optimus ? "; the setting stays on, nothing written" : ""));
    // A key the driver lost (a driver install replaces its key) and the byte the BIOS reset, with one restart.
    std::string log = "[Display] At startup:";
    bool key = false, byte = false;
    if (gsync_offered_ && settings.gsync_key) try {
            key = gsync_store(true, log);
        } catch (const std::exception& ex) {
            gsync_note_ = ex.what();
            diagnostic_(std::string("[G-SYNC key] At startup: ") + ex.what());
        }
    if (optimus_offered_ && settings.advanced_optimus) try {
            byte = optimus_byte(log);
        } catch (const std::exception& ex) {
            optimus_note_ = ex.what();
            diagnostic_(std::string("[Advanced Optimus] At startup: ") + ex.what());
        }
    if (!key && !byte) {
        if (log.size() > 21) diagnostic_(log);
        return;
    }
    std::string note;
    try {
        note = restart_if_safe(log);
    } catch (const std::exception& ex) {
        note = ex.what();
        diagnostic_(std::string("[Display] At startup: ") + ex.what());
    }
    if (key) gsync_note_ = note;
    if (byte) optimus_note_ = note;
}
// The key's payload from the live IDs: the driver compares the host bridge and GPU with the machine and the panel with
// its EDID. The panel firmware word comes from the model profile where it is known.
std::string Controller::gsync_payload(std::string& log) {
    auto& p = *optimus_platform_;
    auto host = p.host_bridge();
    auto gpu = p.gpu();
    auto panel = p.panel();
    if (!host || !gpu || !panel)
        throw std::runtime_error(std::string("G-SYNC key not built: the ") +
                                 (!host  ? "host bridge's"
                                  : !gpu ? "NVIDIA GPU's"
                                         : "internal panel's EDID") +
                                 " IDs are unknown");
    std::optional<uint16_t> firmware;
    if (const auto& known = session_.profile.advanced_optimus) {
        auto i = known->panel_firmware.find(optimus::hex4(panel->manufacturer) + ":" + optimus::hex4(panel->product));
        if (i != known->panel_firmware.end()) firmware = optimus::parse_hex4(i->second);
    }
    auto payload = optimus::payload(*host, *gpu, *panel, firmware);
    log += " G-SYNC key for " + payload;
    return payload;
}
// Writes the key, or deletes it, where the driver key holds something else. A key for the same IDs and firmware word
// under another name (one built by hand) stays. True when it changed.
bool Controller::gsync_store(bool on, std::string& log) {
    auto& p = *optimus_platform_;
    auto stored = p.key();
    optimus::Bytes key;
    if (on) {
        auto payload = gsync_payload(log);
        if (auto held = optimus::key_payload(stored); held && equal_ignore_case(*held, payload)) {
            log += " in place;";
            return false;
        }
        key = optimus::nbsi_table(optimus::glob(optimus::key_text(optimus::key_name, payload)));
    } else if (stored.empty()) {
        log += " no G-SYNC key;";
        return false;
    }
    writes_started_ = true;
    p.set_key(key);
    log += on ? " written;" : " G-SYNC key removed;";
    return true;
}
// DPMF 3 -> 4. True when it changed. A resume can find the byte reset with the panel still on the NVIDIA GPU;
// restoring 4 then gives the BIOS methods the mode the driver started with, and only the restart waits.
bool Controller::optimus_byte(std::string& log) {
    writes_started_ = true;
    if (session_.guard->display_mode(*optimus_.dpmf)) {
        log += " display-mode byte 3 -> 4;";
        return true;
    }
    log += " display-mode byte already 4;";
    return false;
}
// Why a GPU restart now would leave the screen black; empty when it is safe. Both black screens came with the display
// switch live: its table loaded, the display-mode byte at 4 and the NVIDIA GPU driving the panel. Without the switch
// table (a BIOS's dGPU-only mode, the panel wired to the NVIDIA GPU) the unlock restarted the GPU many times without
// one. What cannot be read counts as live.
std::string Controller::restart_hazard() {
    if (!optimus_platform_ || (optimus_.switching.empty() && !switch_unknown_)) return {};
    std::optional<uint8_t> mode;
    if (optimus_offered_) try {
            mode = session_.transport().read_memory(*optimus_.dpmf);
        } catch (const std::exception&) {
        }
    if (mode && *mode != optimus::dynamic) return {};
    auto panel = optimus_platform_->panel_on_nvidia();
    if (panel == false) return {};
    return panel ? "the display switch has the screen on the NVIDIA GPU"
                 : "no active screen shows which GPU the display switch has the panel on";
}
std::string Controller::pending_restart(const std::string& hazard) {
    return "Takes effect the next time the GPU starts (restart Windows); the GPU was not restarted because " + hazard;
}
// The driver reads the key and the byte only when it starts. Returns the note for a withheld restart, empty after one.
std::string Controller::restart_if_safe(const std::string& log) {
    if (auto hazard = restart_hazard(); !hazard.empty()) {
        auto note = pending_restart(hazard);
        diagnostic_(log + " " + note);
        return note;
    }
    diagnostic_(log + " restarting the GPU");
    optimus_restart();
    diagnostic_("[Display] GPU restarted");
    return {};
}
void Controller::optimus_restart() {
    if (gpu_driver_uncertain_) throw std::runtime_error(nvidia_error_);
    try {
        nvidia_work([&] {
            optimus_platform_->restart_gpu();
            // NVAPI connections opened before the restart are stale.
            auto reopen = [](nv::Api& api) {
                for (int i = 0;; ++i) try {
                        api.reinitialize();
                        return;
                    } catch (...) {
                        if (i >= 19) throw;
                        Sleep(250);
                    }
            };
            if (nvidia_) reopen(nvidia_->api());
            if (api_) reopen(*api_);
        });
    } catch (...) {
        thermal_->invalidate();
        thermal_->enforce();
        throw;
    }
    // A GPU restart puts the power request, current limits, temperature target and V/F curve back to stock; the
    // delayed GPU check and the thermal enforcement put them back.
    driver_watts_ = {};
    gpu_check_at_ = GetTickCount64() + 3000;
    thermal_->invalidate();
    thermal_->enforce();
}
ControlResult Controller::run(const GsyncKeyApply& c) {
    if (!optimus_platform_) throw std::runtime_error("The G-SYNC key is not available here");
    if (c.enabled && !gsync_offered_) throw std::runtime_error("The G-SYNC key is not available: " + gsync_reason_);
    // On is kept even if this attempt fails, so the next start tries again; off only once the key is gone.
    if (c.enabled) store_.set_gsync_key(true);
    std::string log = std::string("[G-SYNC key] ") + (c.enabled ? "Turn-on:" : "Turn-off:");
    bool changed;
    try {
        gsync_note_.clear();
        changed = gsync_store(c.enabled, log);
        if (!c.enabled) store_.set_gsync_key(false);
        if (changed)
            gsync_note_ = restart_if_safe(log);
        else
            diagnostic_(log);
    } catch (const std::exception& ex) {
        gsync_note_ = ex.what();
        throw;
    }
    std::string text = c.enabled ? (changed ? "G-SYNC key stored." : "G-SYNC key already in place.")
                                 : (changed ? "G-SYNC key removed." : "No G-SYNC key was stored.");
    if (changed) text += gsync_note_.empty() ? " The GPU was restarted." : " " + gsync_note_ + ".";
    return {.text = text, .applied = true, .saved = true};
}
ControlResult Controller::run(const AdvancedOptimusApply& c) {
    if (!optimus_platform_) throw std::runtime_error("Advanced Optimus is not available here");
    if (!c.enabled) {
        store_.set_advanced_optimus(false);
        optimus_note_.clear();
        diagnostic_("[Advanced Optimus] Off");
        return {.text = "Advanced Optimus off. The display switch goes at the next Windows restart",
                .applied = true,
                .saved = true};
    }
    if (!optimus_offered_) throw std::runtime_error("Advanced Optimus is not available: " + optimus_reason_);
    store_.set_advanced_optimus(true); // Kept even if this attempt fails: the next start tries again.
    std::string log = "[Advanced Optimus] Turn-on:";
    try {
        optimus_note_.clear();
        if (optimus_byte(log))
            optimus_note_ = restart_if_safe(log);
        else
            diagnostic_(log);
    } catch (const std::exception& ex) {
        optimus_note_ = ex.what();
        throw;
    }
    return {.text = optimus_note_.empty()
                        ? "Advanced Optimus on. Switch the screen in NVIDIA Control Panel, Manage Display Mode"
                        : "Advanced Optimus on. " + optimus_note_,
            .applied = true,
            .saved = true};
}
// Owned state only. Each is shown where its check passed, and where it no longer does while its setting is on, so
// that it can still be turned off.
Json Controller::gsync_status() const {
    bool wanted = store_.settings().gsync_key;
    if (!gsync_offered_ && !wanted) return nullptr;
    const auto& known = session_.profile.advanced_optimus;
    return {{"available", gsync_offered_},
            {"reason", gsync_reason_},
            {"enabled", wanted},
            {"tested", known ? known->tested : std::string()},
            {"note", gsync_note_}};
}
Json Controller::optimus_status() const {
    bool wanted = store_.settings().advanced_optimus;
    if (!optimus_offered_ && !wanted) return nullptr;
    const auto& known = session_.profile.advanced_optimus;
    return {{"available", optimus_offered_},
            {"reason", optimus_reason_},
            {"enabled", wanted},
            {"tested", known ? known->tested : std::string()},
            {"note", optimus_note_}};
}
// The backlight slider exists only while the NVIDIA GPU drives the panel in the Dynamic display mode (DPMF 4, set by
// this app or anything else): the BIOS method then reports the EC as the backlight's source. Elsewhere the GPU's own
// brightness control works.
Json Controller::backlight_status() {
    if (!optimus_offered_) return nullptr;
    try {
        if (session_.transport().read_memory(*optimus_.dpmf) != optimus::dynamic) return nullptr;
        if (optimus_platform_->panel_on_nvidia() != true) return nullptr;
        auto level = optimus_platform_->brightness();
        if (!level) return nullptr;
        return {{"percent", (*level + 4) / 8}};
    } catch (const std::exception& ex) {
        return {{"error", ex.what()}};
    }
}
ControlResult Controller::run(const BacklightApply& c) {
    if (!optimus_offered_) throw std::runtime_error("The backlight control needs the BIOS's display switch");
    // Not lower: a dark screen would hide the slider that brings it back.
    if (c.percent < 10 || c.percent > 100) throw std::out_of_range("Backlight must be 10-100%");
    if (session_.transport().read_memory(*optimus_.dpmf) != optimus::dynamic ||
        optimus_platform_->panel_on_nvidia() != true)
        throw std::runtime_error("The NVIDIA GPU does not drive the screen in the Dynamic display mode; use Windows' "
                                 "brightness control");
    writes_started_ = true;
    optimus_platform_->set_brightness(c.percent * 8);
    diagnostic_("[Backlight] " + std::to_string(c.percent) + "% through the BIOS's EC method");
    return {.text = "Backlight " + std::to_string(c.percent) + "%", .applied = true};
}
}
