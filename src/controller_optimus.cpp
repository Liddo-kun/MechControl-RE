#include "controller.h"
#include "config_text.h"

// The G-SYNC key and Advanced Optimus on boards whose BIOS lacks them (optimus.h): two independent opt-in settings.
// The key needs only an NVIDIA GPU and an adaptive-sync panel; Advanced Optimus needs the display switch's tables and
// sets the display-mode byte. Both take effect when the NVIDIA driver starts, so a change waits for the next Windows
// start: a live GPU restart has left the screen black. Also where the screen brightness comes from (backlight_start).
namespace mech {
using namespace config;
void Controller::optimus_start() {
    if (!optimus_platform_) return;
    auto& settings = store_.settings();
    auto& p = *optimus_platform_;
    try {
        gsync_reason_ = optimus::gsync_reason(p);
        // The key's payload: the driver compares the host bridge and GPU with the machine and the panel with its EDID.
        if (gsync_reason_.empty()) {
            auto edid = p.panel_edid();
            if (!optimus::adaptive_sync(edid)) {
                auto range = optimus::variable_range(edid).value();
                gsync_range_ = std::to_string(range.min) + "-" + std::to_string(range.max) + " Hz";
            }
            auto panel = p.panel().value();
            gsync_panel_ = optimus::hex4(panel.manufacturer) + ":" + optimus::hex4(panel.product);
            gsync_payload_ = optimus::payload(p.host_bridge().value(), p.gpu().value(), panel, panel_firmware());
        }
    } catch (const std::exception& ex) {
        gsync_reason_ = std::string("the check failed: ") + ex.what();
    }
    diagnostic_(gsync_reason_.empty()
                    ? std::string("[G-SYNC key] Offered") +
                          (gsync_range_.empty() ? "" : " on the EDID's variable refresh range alone, " + gsync_range_) +
                          "; setting " + (settings.gsync_key ? "on" : "off")
                    : "[G-SYNC key] Not offered: " + gsync_reason_ +
                          (settings.gsync_key ? "; the setting stays on, nothing written" : ""));
    std::optional<uint8_t> mode;
    optimus::Capability tables;
    try {
        tables = optimus::inspect(p.tables());
        optimus_reason_ = tables.reason;
        // No switch table with the NVIDIA GPU on the panel is the BIOS's dGPU-only mode: the box stays, to say so.
        optimus_dgpu_ = tables.switching.empty() && tables.memory_calls && p.panel_on_nvidia() == true;
        if (optimus_dgpu_) optimus_reason_ = "the BIOS display mode must be MSHybrid, not dGPU Only";
        if (optimus_reason_.empty()) {
            auto& ec = session_.transport();
            dpmf_ = *tables.dpmf;
            auto gpu = p.gpu();
            gpu_device_ = gpu ? gpu->device : 0;
            if (!gpu || ec.read_memory(dpmf_ - 2) != (gpu_device_ & 0xFF) ||
                ec.read_memory(dpmf_ - 1) != gpu_device_ >> 8) {
                // With the bytes, so that a log is enough to see another BIOS's layout.
                optimus_reason_ =
                    "the GPU's device ID does not precede the BIOS's display-mode byte; the bytes up to " +
                    hex_text(dpmf_, 8) + " read";
                for (auto a = dpmf_ - 4; a <= dpmf_; ++a)
                    optimus_reason_ += " " + optimus::hex4(ec.read_memory(a)).substr(2);
            } else
                mode = ec.read_memory(dpmf_);
        }
    } catch (const std::exception& ex) {
        optimus_reason_ = std::string("the check failed: ") + ex.what();
    }
    bool offered = optimus_reason_.empty();
    diagnostic_(offered ? "[Advanced Optimus] Offered: switch table " + tables.switching + ", display-mode byte at " +
                              hex_text(dpmf_, 8) + " reads " + std::to_string(*mode) + "; setting " +
                              (settings.advanced_optimus ? "on" : "off")
                        : "[Advanced Optimus] Not offered: " + optimus_reason_ +
                              (settings.advanced_optimus ? "; the setting stays on, nothing written" : ""));
    // A key or display entry the driver lost (a driver install replaces its key) and the byte the BIOS reset, with one
    // restart. The check boxes only write the registry, for the next Windows start.
    std::string log = "[Display] At startup:";
    bool gsync = gsync_reason_.empty() && settings.gsync_key, optimus = offered && settings.advanced_optimus;
    bool changed = false;
    if (gsync) try {
            panel_read(log);
            changed = gsync_store(true, log);
        } catch (const std::exception& ex) {
            gsync_note_ = ex.what();
            diagnostic_(std::string("[G-SYNC key] At startup: ") + ex.what());
        }
    if (gsync || optimus) changed |= entry_store(log);
    if (optimus) try {
            changed |= optimus_byte(log);
        } catch (const std::exception& ex) {
            optimus_note_ = ex.what();
            diagnostic_(std::string("[Advanced Optimus] At startup: ") + ex.what());
        }
    bool source = backlight_start(!tables.switching.empty()); // After the byte: the brightness source follows it
    if (changed) try {
            optimus_restart(log);
        } catch (const std::exception& ex) {
            if (gsync) gsync_note_ = ex.what();
            if (optimus) optimus_note_ = ex.what();
            diagnostic_(std::string("[Display] At startup: ") + ex.what());
        }
    else if (log.size() > 21)
        diagnostic_(log);
    // A new brightness source without a GPU restart (the app started again in a Windows session that already had the
    // Dynamic mode): the service is restarted alone.
    if (source && !display_service_at_ && p.stop_display_service()) {
        display_service_at_ = GetTickCount64() + 1000;
        diagnostic_("[Display] NVIDIA display service stopped, to start again with the new brightness source");
    }
}
// Screen brightness in the Dynamic display mode (X6AR55xY, 2026-11-29, re/notes/advanced_optimus.md). NVIDIA's display
// service sends Windows' brightness where the BIOS says, and these BIOSes say the EC, whose backlight the panel
// ignores in HDR. Told to use the driver instead (Platform::driver_brightness), the NVIDIA driver sets it: over the
// GPU's backlight line in SDR and in the picture in HDR, so the brightness keys work on both GPUs in both.
// That, like every other mode, needs the EC's backlight source bit (ec_backlight) clear, and nothing else clears it:
// the driver's switch leaves it alone and the EC keeps it through restarts and power-offs. It is cleared through the
// switch table's method where the BIOS loaded it, else (dGPU-only mode) by writing the bit.
// True when NVIDIA's service has to start again to read the new source.
bool Controller::backlight_start(bool switching) {
    auto& p = *optimus_platform_;
    bool restart = false;
    try {
        bool dynamic = optimus_reason_.empty() && session_.transport().read_memory(dpmf_) == optimus::dynamic;
        // Before the bit: if this fails, a backlight the EC drives stays as it is.
        if (p.driver_brightness(dynamic)) {
            restart = dynamic;
            diagnostic_(dynamic ? "[Backlight] Dynamic display mode: NVIDIA's display service told to set the "
                                  "brightness through the driver (brSource 3)"
                                : "[Backlight] Dynamic display mode off: NVIDIA's brightness source override removed");
        }
        if (!optimus_dgpu_ && !switching) return restart;
        std::function<void()> bios;
        if (!optimus_dgpu_) bios = [&] { p.backlight_to_gpu(); };
        if (session_.guard->backlight_to_gpu(bios))
            diagnostic_(std::string("[Backlight] The EC drove the backlight (0x456 bit 5); ") +
                        (optimus_dgpu_ ? "bit cleared" : "handed to the GPU through the BIOS's method") +
                        ", so Windows' brightness control works");
    } catch (const std::exception& ex) {
        diagnostic_(std::string("[Backlight] Brightness source not checked or not changed: ") + ex.what());
    }
    return restart;
}
// The panel firmware word the driver compares with the panel, and shows an "uncertified display" text with NVIDIA's
// G-SYNC indicator when they differ: the one read from the panel, else the model profile's, else none ("XXXX").
std::optional<uint16_t> Controller::panel_firmware() const {
    const auto& read = store_.settings().panel_firmware;
    if (auto i = read.find(gsync_panel_); i != read.end()) return i->second;
    if (const auto& known = session_.profile.advanced_optimus)
        if (auto i = known->panel_firmware.find(gsync_panel_); i != known->panel_firmware.end()) return i->second;
    return {};
}
// Reads the word from the panel once a run, while the key is on and the NVIDIA GPU drives the panel. One that differs
// from the payload's is saved and goes into the payload, so the next gsync_store rewrites the key. Failures are logged.
void Controller::panel_read(std::string& log) {
    if (firmware_read_ || !gsync_reason_.empty() || !store_.settings().gsync_key) return;
    try {
        auto word = optimus_platform_->panel_firmware();
        if (!word) return;
        firmware_read_ = true;
        auto text = optimus::hex4(*word);
        log += " panel firmware " + text + " read;";
        if (gsync_payload_.ends_with(text)) return;
        store_.set_panel_firmware(gsync_panel_, *word);
        gsync_payload_.replace(gsync_payload_.size() - 4, 4, text);
    } catch (const std::exception& ex) {
        log += std::string(" panel firmware not read: ") + ex.what() + ";";
    }
}
// Writes the key, or deletes it, where the driver key holds something else. True when it changed.
bool Controller::gsync_store(bool on, std::string& log) {
    auto& p = *optimus_platform_;
    optimus::Bytes key;
    if (on) {
        key = optimus::nbsi_table(optimus::glob(optimus::key_text(optimus::key_name, gsync_payload_)));
        log += " G-SYNC key for " + gsync_payload_;
    }
    bool changed = p.key() != key;
    if (changed) {
        writes_started_ = true;
        p.set_key(key);
    }
    log += changed ? (on ? " written;" : " G-SYNC key removed;") : (on ? " in place;" : " no G-SYNC key;");
    return changed;
}
// The BIOS entry that makes the driver treat the panel as a certified G-SYNC display (nv::display_entry), among the
// NVIDIA override records, while either box is on: the driver's own switch to the NVIDIA GPU has failed without it
// (re/advanced-optimus/docs/findings.md). True when it changed.
bool Controller::entry_store(std::string& log) {
    auto& settings = store_.settings();
    bool gsync = settings.gsync_key && gsync_reason_.empty();
    bool on = gsync || (settings.advanced_optimus && optimus_reason_.empty());
    try {
        auto& driver = open_nvidia();
        bool staged = false;
        nvidia_work([&] { staged = driver.display_entry(on); });
        if (staged) log += on ? " display entry staged;" : " display entry removed;";
        return staged;
    } catch (const std::exception& ex) {
        log += std::string(" display entry not ") + (on ? "written: " : "removed: ") + ex.what() + ";";
        if (on && entry_loaded())
            log += " the driver has it already;";
        else if (gsync)
            gsync_note_ =
                std::string("G-SYNC runs in the driver's test mode, with its red text on the screen: ") + ex.what();
        return false;
    }
}
// Whether the driver runs with the display entry, from its BIOS or from a record staged earlier: then the BIOS image
// it reports holds it. Where other tools' override records stop MechControl staging the entry, this tells whether
// that matters. False when the image cannot be read. Like the temperature target it needs only NVAPI, so the same flag
// says whether an NVIDIA GPU is there to ask.
bool Controller::entry_loaded() {
    if (dgpu_absent_ || (!nvidia_ && !api_ && !temp_target_available_)) return false;
    try {
        bool loaded = false;
        nvidia_work([&] {
            if (!nvidia_ && !api_) api_ = std::make_unique<nv::Api>();
            loaded = nv::holds_display_entry(nvidia_ ? nvidia_->api().bios() : api_->bios());
        });
        return loaded;
    } catch (const std::exception&) {
        return false;
    }
}
// DPMF 3 -> 4. True when it changed.
bool Controller::optimus_byte(std::string& log) {
    writes_started_ = true;
    if (session_.guard->display_mode(dpmf_, gpu_device_)) {
        log += " display-mode byte 3 -> 4;";
        return true;
    }
    log += " display-mode byte already 4;";
    return false;
}
// The driver reads the key and the byte only when it starts. NVIDIA's display service carries out the saved display
// mode once the driver is back; running through the restart, it broke that switch in about 1 start in 3 (back to the
// integrated GPU, sometimes a black screen), and started after it, 15 of 15 were clean (re/advanced-optimus/docs/
// findings.md, 2026-11-28). So it is stopped first and tick starts it again 10 s later.
void Controller::optimus_restart(const std::string& log) {
    if (gpu_driver_uncertain_) throw std::runtime_error(nvidia_error_);
    auto service = optimus_platform_->stop_display_service();
    if (service) display_service_at_ = GetTickCount64() + 10000;
    diagnostic_(log +
                (!service   ? ""
                 : *service ? " NVIDIA display service stopped;"
                            : " NVIDIA display service still stopping after 10 s;") +
                " restarting the GPU");
    try {
        nvidia_work([&] {
            optimus_platform_->restart_gpu();
            // NVAPI connections opened before the restart are stale.
            if (nvidia_) nvidia_->reconnect();
            if (api_) api_->reconnect();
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
    if (c.enabled && !gsync_reason_.empty())
        throw std::runtime_error("The G-SYNC key is not available: " + gsync_reason_);
    // On is kept even if this attempt fails, so the next start tries again; off only once the key is gone.
    if (c.enabled) store_.set_gsync_key(true);
    std::string log = std::string("[G-SYNC key] ") + (c.enabled ? "Turn-on:" : "Turn-off:");
    try {
        gsync_note_.clear();
        panel_read(log);
        display_pending_ |= gsync_store(c.enabled, log);
        if (!c.enabled) store_.set_gsync_key(false);
    } catch (const std::exception& ex) {
        gsync_note_ = ex.what();
        throw;
    }
    display_pending_ |= entry_store(log);
    diagnostic_(log);
    return {.text = std::string("G-SYNC key ") + (c.enabled ? "on" : "off") + " from the next Windows restart",
            .applied = true,
            .saved = true};
}
// The BIOS resets the byte at boot; startup sets it.
ControlResult Controller::run(const AdvancedOptimusApply& c) {
    if (!optimus_platform_) throw std::runtime_error("Advanced Optimus is not available here");
    if (c.enabled && !optimus_reason_.empty())
        throw std::runtime_error("Advanced Optimus is not available: " + optimus_reason_);
    store_.set_advanced_optimus(c.enabled);
    optimus_note_.clear();
    std::string log = std::string("[Advanced Optimus] ") + (c.enabled ? "On:" : "Off:");
    display_pending_ |= entry_store(log);
    diagnostic_(log);
    return {.text = std::string("Advanced Optimus ") + (c.enabled ? "on" : "off") + " from the next Windows restart",
            .applied = true,
            .saved = true};
}
// A changed firmware word rewrites the key for the driver's next start, as the check box does.
ControlResult Controller::run(const PanelOnNvidia&) {
    if (!optimus_platform_ || firmware_read_ || !gsync_reason_.empty() || !store_.settings().gsync_key) return {};
    std::string log = "[G-SYNC key] Panel on the NVIDIA GPU:", payload = gsync_payload_;
    panel_read(log);
    if (log.ends_with(':')) return {}; // Not on the NVIDIA GPU after all
    if (gsync_payload_ != payload) try {
            display_pending_ |= gsync_store(true, log);
            log += " from the next Windows start;";
        } catch (const std::exception& ex) {
            log += std::string(" ") + ex.what();
        }
    diagnostic_(log);
    return {};
}
// Owned state only. Each is shown where its check passed, where it no longer does while its setting is on, so that it
// can still be turned off, and where the reason is one the user can fix.
Json Controller::optimus_status(bool wanted, const std::string& reason, const std::string& note, bool fixable) const {
    if (!reason.empty() && !wanted && !fixable) return nullptr;
    return {{"available", reason.empty()}, {"reason", reason}, {"enabled", wanted}, {"note", note}};
}
}
