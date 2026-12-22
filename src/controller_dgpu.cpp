#include "controller.h"

// Fully disconnect dGPU: the BIOS ejects the sleeping NVIDIA GPU and powers it off (dgpu.h). A slot keeps the choice.
// Disconnecting waits, for as long as the choice stands, until the GPU sleeps, because the BIOS ejects no other.
// While the GPU is gone its driver connections are parked, so everything else sees a machine without NVIDIA control
// and still writes the EC's GPU limits.
namespace mech {
using namespace config;
void Controller::dgpu_start() {
    // Without an NVIDIA GPU in Windows, only where the EC knows a discrete GPU: then it was disconnected here.
    if (!dgpu_switch_ && nvidia_hardware_ && peripheral_hardware_ &&
        (nvidia_seen_ || session_.hardware.discrete_gpu() == true))
        dgpu_switch_ = dgpu::windows_switch();
    if (!dgpu_switch_) return;
    bool offered = false, present = true;
    std::string reason = "the BIOS does not report support";
    try {
        run_blocking_([&] {
            offered = dgpu_switch_->supported();
            present = dgpu_switch_->present();
        });
    } catch (const std::exception& ex) {
        offered = false;
        reason = std::string("the check failed: ") + ex.what();
    }
    if (!offered) {
        dgpu_switch_.reset();
        diagnostic_("[dGPU disconnect] Not offered: " + reason);
        return;
    }
    if (!present) {
        nvidia_offered_ = true; // The controls work again once it is reconnected.
        if (!optimus_platform_) optimus_platform_ = optimus::windows_platform();
        nvidia_gone();
    }
    note_dgpu(dgpu_state());
}
std::string Controller::dgpu_state() const {
    if (dgpu_absent_) return "The dGPU is disconnected.";
    if (dgpu_waiting()) return "Waiting for the dGPU to go to sleep. Apps and monitors that use it keep it awake.";
    return "The dGPU is connected.";
}
void Controller::note_dgpu(const std::string& text) {
    if (text == dgpu_status_) return;
    dgpu_status_ = text;
    diagnostic_("[dGPU disconnect] " + text);
}
void Controller::request_dgpu(bool disconnect) {
    if (!dgpu_switch_) return;
    dgpu_disconnect_ = disconnect;
    dgpu_at_ = disconnect;
    if (disconnect || !dgpu_absent_) note_dgpu(dgpu_state()); // Else the failed reconnect's reason stays.
}
void Controller::tick_dgpu(ULONGLONG now) {
    if (!dgpu_switch_ || !dgpu_at_ || now < dgpu_at_) return;
    dgpu_at_ = 0;
    if (dgpu_absent_ && dgpu_switch_->present()) { // Hibernation, or another tool.
        nvidia_returned();
        reapply_ = true;
    }
    if (dgpu_disconnect_ && !dgpu_absent_) dgpu_at_ = 1;
    if (!dgpu_waiting()) {
        note_dgpu(dgpu_state());
        return;
    }
    if (gpu_driver_uncertain_ || display_pending_) {
        note_dgpu("Restart Windows first: another NVIDIA change takes effect then.");
        return;
    }
    note_dgpu(dgpu_state());
    // Pending driver work would wake the GPU again.
    if (gpu_check_at_ || display_service_at_ || !dgpu_switch_->asleep()) return;
    bool safe = false, gone = false;
    try {
        nvidia_work([&] {
            safe = dgpu_switch_->safe_display();
            gone = safe && dgpu_switch_->disconnect();
        });
    } catch (const std::exception& ex) {
        dgpu_at_ = 0;
        note_dgpu(std::string("The dGPU could not be disconnected: ") + ex.what() +
                  ". Untick and tick the box to retry.");
        return;
    }
    if (!safe) note_dgpu("Waiting: a display is connected to the dGPU.");
    if (!gone) return;
    dgpu_at_ = 0;
    nvidia_gone();
    note_dgpu(dgpu_state());
}
void Controller::nvidia_gone() {
    dgpu_absent_ = true;
    parked_nvidia_ = std::move(nvidia_);
    parked_api_ = std::move(api_);
    gpu_unlocked_ = false;
    gpu_check_at_ = 0;
    thermal_->invalidate();
    thermal_->enforce();
}
// Throws when the GPU did not come back.
void Controller::reconnect_nvidia() {
    if (display_pending_)
        throw std::runtime_error("Restart Windows to reconnect the dGPU: another NVIDIA change takes effect then");
    try {
        nvidia_work([&] {
            // As in optimus_restart: with Advanced Optimus the display service must not run while the driver starts.
            if (optimus_platform_ && store_.settings().advanced_optimus && optimus_platform_->stop_display_service())
                display_service_at_ = GetTickCount64() + 10000;
            dgpu_switch_->reconnect();
        });
    } catch (const std::exception& ex) {
        note_dgpu(std::string("The dGPU could not be reconnected: ") + ex.what() + ".");
        throw std::runtime_error(dgpu_status_);
    }
    if (display_service_at_) display_service_at_ = GetTickCount64() + 10000;
    nvidia_returned();
    note_dgpu(dgpu_state());
}
void Controller::nvidia_returned() {
    dgpu_absent_ = false;
    auto power = std::move(parked_nvidia_);
    auto api = std::move(parked_api_);
    try {
        // The connections from before the eject are stale.
        if (power || api) nvidia_work([&] {
                if (power) power->reconnect();
                if (api) api->reconnect();
            });
        nvidia_ = std::move(power);
        api_ = std::move(api);
        if (nvidia_) gpu_unlocked_ = nvidia_->enabled;
    } catch (const std::exception& ex) {
        diagnostic_(std::string("NVIDIA connection not restored, opened again on use: ") + ex.what());
    }
    if (!nvidia_seen_) detect_nvidia(); // The app started with the GPU disconnected.
    connect_saved_nvidia();
    gpu_check_at_ = GetTickCount64() + 3000; // The driver started with its stock settings.
    thermal_->invalidate();
    thermal_->enforce();
}
// Before the slot is planned, so that its GPU settings find the driver. True when the GPU came back.
bool Controller::reconnect_for(const UserProfile& profile) {
    if (profile.disconnect_dgpu || !dgpu_switch_ || !dgpu_absent_) return false;
    profile.preflight(session_.profile.project_id);
    try {
        reconnect_nvidia();
        return true;
    } catch (const std::exception&) { // Noted. The rest of the slot does not depend on it.
        return false;
    }
}
// What only the driver knows cannot be read while the GPU is gone: a save keeps the last requested values.
void Controller::keep_driver_settings(GpuSettings& g, const std::optional<GpuSettings>& previous) const {
    const auto& kept = saved_profile_ && saved_profile_->gpu ? saved_profile_->gpu : previous;
    if (!kept) return;
    auto current = [&](auto member) { return last_gpu_ && (*last_gpu_).*member ? (*last_gpu_).*member : (*kept).*member; };
    g.nvvdd_ma = current(&GpuSettings::nvvdd_ma);
    g.msvdd_ma = current(&GpuSettings::msvdd_ma);
    g.board_input_ma = current(&GpuSettings::board_input_ma);
    g.bios_override_enabled = kept->bios_override_enabled;
    if (!g.temp_target) g.temp_target = kept->temp_target;
    // Without the driver, a slot's unlocked power limit is applied clamped to the normal range.
    if (g.tgp == std::clamp(kept->tgp, limits_.tgp.min, limits_.tgp.max)) g.tgp = kept->tgp;
}
ControlResult Controller::run(const DgpuDisconnect& c) {
    if (!dgpu_switch_) throw std::runtime_error("Disconnecting the dGPU is not available on this machine");
    request_dgpu(c.enabled);
    if (!c.enabled && dgpu_absent_) {
        reconnect_nvidia();
        reapply_ = true; // The next tick applies the active slot, whose GPU settings the driver lost.
    }
    return {.text = dgpu_status_, .applied = true};
}
}
