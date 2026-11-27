#include "controller.h"
#include "config_text.h"

// Advanced Optimus on boards whose BIOS hides it (optimus.h): the capability check at startup, the G-SYNC key, the
// display-mode byte with the GPU restart that makes the driver read it, and the EC backlight for the NVIDIA side.
namespace mech {
using namespace config;
void Controller::optimus_start() {
    if (!optimus_platform_) return;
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
    }
    optimus_offered_ = optimus_reason_.empty();
    bool wanted = store_.settings().advanced_optimus;
    diagnostic_(optimus_offered_ ? "[Advanced Optimus] Offered: switch table " + optimus_.switching +
                                       ", display-mode byte at " + hex_text(*optimus_.dpmf, 8) + " reads " +
                                       std::to_string(*mode) + "; setting " + (wanted ? "on" : "off")
                                 : "[Advanced Optimus] Not offered: " + optimus_reason_ +
                                       (wanted ? "; the setting stays on, nothing written" : ""));
    if (optimus_offered_ && wanted) try {
            optimus_apply("startup");
        } catch (const std::exception& ex) {
            optimus_note_ = ex.what();
            diagnostic_(std::string("[Advanced Optimus] At startup: ") + ex.what());
        }
}
// The key from the live IDs: the driver compares the host bridge and GPU with the machine and the panel with its
// EDID. The panel firmware word comes from the model profile where it is known.
optimus::Bytes Controller::optimus_key(std::string& log) {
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
    return optimus::nbsi_table(optimus::glob(optimus::key_text(optimus::key_name, payload)));
}
// Key, display-mode byte, then one GPU restart for both. The driver reads them only when it starts, and a GPU
// restart while the NVIDIA GPU drives the panel leaves the screen black, so then the restart waits for the next start.
void Controller::optimus_apply(const char* when) {
    auto& platform = *optimus_platform_;
    std::string log = std::string("[Advanced Optimus] At ") + when + ":";
    bool restart = false;
    auto key = optimus_key(log);
    if (platform.key() != key) {
        writes_started_ = true;
        platform.set_key(key);
        restart = true;
        log += " written;";
    } else
        log += " in place;";
    // A resume can find the byte reset with the panel still on the NVIDIA GPU. Restoring 4 then gives the BIOS
    // methods the mode the driver started with; only the restart waits.
    writes_started_ = true;
    if (session_.guard->display_mode(*optimus_.dpmf)) {
        restart = true;
        log += " display-mode byte 3 -> 4";
    } else
        log += " display-mode byte already 4";
    optimus_note_.clear();
    if (restart) {
        auto panel = platform.panel_on_nvidia();
        if (panel != false) {
            optimus_note_ = panel ? "The NVIDIA GPU drives the screen, so the GPU was not restarted; the change takes "
                                    "effect at the next Windows start"
                                  : "No active screen found, so the GPU was not restarted; the change takes effect at "
                                    "the next Windows start";
            diagnostic_(log + "; " + optimus_note_);
            return;
        }
        diagnostic_(log + "; restarting the GPU (Intel drives the screen)");
        optimus_restart();
        diagnostic_("[Advanced Optimus] GPU restarted; NVIDIA Control Panel offers Manage Display Mode");
        return;
    }
    diagnostic_(log);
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
ControlResult Controller::run(const AdvancedOptimusApply& c) {
    if (!optimus_platform_) throw std::runtime_error("Advanced Optimus is not available here");
    if (!c.enabled) {
        writes_started_ = true;
        optimus_platform_->set_key({});
        store_.set_advanced_optimus(false);
        optimus_note_.clear();
        diagnostic_("[Advanced Optimus] Off: G-SYNC key removed");
        return {.text = "Advanced Optimus off. The G-SYNC key is removed; the display switch goes at the next Windows "
                        "restart",
                .applied = true,
                .saved = true};
    }
    if (!optimus_offered_) throw std::runtime_error("Advanced Optimus is not available: " + optimus_reason_);
    store_.set_advanced_optimus(true); // Kept even if this attempt fails: the next start tries again.
    try {
        optimus_apply("turn-on");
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
// Owned state only. Shown where the tables qualify, and where they no longer do while the setting is on, so that it
// can still be turned off.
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
// The backlight slider exists only while the NVIDIA GPU drives the panel under this feature; the BIOS method then
// reports the EC as the backlight's source. Elsewhere the GPU's own brightness control works.
Json Controller::backlight_status() {
    if (!optimus_offered_ || !store_.settings().advanced_optimus) return nullptr;
    try {
        if (optimus_platform_->panel_on_nvidia() != true) return nullptr;
        auto level = optimus_platform_->brightness();
        if (!level) return nullptr;
        return {{"percent", (*level + 4) / 8}};
    } catch (const std::exception& ex) {
        return {{"error", ex.what()}};
    }
}
ControlResult Controller::run(const BacklightApply& c) {
    if (!optimus_offered_ || !store_.settings().advanced_optimus)
        throw std::runtime_error("The backlight control needs Advanced Optimus");
    // Not lower: a dark screen would hide the slider that brings it back.
    if (c.percent < 10 || c.percent > 100) throw std::out_of_range("Backlight must be 10-100%");
    if (optimus_platform_->panel_on_nvidia() != true)
        throw std::runtime_error("The NVIDIA GPU does not drive the screen; use Windows' brightness control");
    writes_started_ = true;
    optimus_platform_->set_brightness(c.percent * 8);
    diagnostic_("[Advanced Optimus] Backlight " + std::to_string(c.percent) + "% through the BIOS's EC method");
    return {.text = "Backlight " + std::to_string(c.percent) + "%", .applied = true};
}
}
