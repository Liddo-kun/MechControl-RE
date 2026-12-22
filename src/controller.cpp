#include "controller.h"
#include "config_text.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <thread>
#include <typeinfo>

namespace mech {
using namespace config;
static constexpr int fixed_temps[]{19, 29, 39, 49, 57, 65, 73, 81, 97, 101};
static int ramp_start(int t) {
    return static_cast<int>(std::upper_bound(std::begin(fixed_temps), std::end(fixed_temps), t + 4) -
                            std::begin(fixed_temps));
}
static int nearest(float value) { return static_cast<int>(std::nearbyint(value)); } // Midpoints go to the even number.
Curve active_curve(const Curve& input, int entries) {
    Curve c;
    int previous = -1;
    for (size_t i = 0; i < input.temp_up.size(); ++i) {
        int t = input.temp_up[i];
        if (t == 0 || t >= 254 || t <= previous) break;
        if (i >= input.duty.size()) throw std::runtime_error("Fan duty array is incomplete");
        c.temp_up.push_back(t);
        c.duty.push_back(i ? input.duty[i] / 2 * 2 : 0);
        previous = t;
    }
    if (c.temp_up.size() > static_cast<size_t>(std::max(0, entries)))
        throw std::runtime_error("Fan curve has more active points than the model table");
    if (c.temp_up.empty()) throw std::runtime_error("Fan curve has no active points");
    for (size_t i = 0; i < c.temp_up.size(); ++i) {
        if (c.duty[i] < 0 || c.duty[i] > 200) throw std::runtime_error("Fan duty outside 0-200");
        if (i && (c.temp_up[i] - c.temp_up[i - 1] < 4 || c.duty[i] < c.duty[i - 1]))
            throw std::runtime_error("Fan points require 4 C spacing and monotonic duty");
        c.temp_down.push_back(i ? std::max(0, c.temp_up[i - 1] - 4) : 0);
    }
    return c;
}
Curve saved_curve(const Curve& input, const FanTable& ft) {
    auto c = active_curve(input, ft.entries);
    auto last = c.duty.back();
    while (c.temp_up.size() < static_cast<size_t>(ft.entries)) {
        c.temp_up.push_back(ft.padding_temp);
        c.temp_down.push_back(ft.padding_temp);
        c.duty.push_back(last);
    }
    return c;
}
int curve_duty(const Curve& c, int t) {
    if (t <= c.temp_up.front()) return c.duty.front() / 2;
    for (size_t i = 1; i < c.temp_up.size(); ++i)
        if (t <= c.temp_up[i])
            return nearest(c.duty[i - 1] / 2 + static_cast<float>(t - c.temp_up[i - 1]) /
                                                   (c.temp_up[i] - c.temp_up[i - 1]) *
                                                   (c.duty[i] / 2 - c.duty[i - 1] / 2));
    return c.duty.back() / 2;
}
Curve linked_curve(int duty, int ramp) {
    Curve c;
    duty = std::clamp(duty, 1, 100);
    int count = 10 - ramp;
    for (int i = 0; i < 10; ++i) {
        c.temp_up.push_back(fixed_temps[i]);
        c.temp_down.push_back(i ? fixed_temps[i - 1] - 4 : 0);
        int value = i == 0   ? 0
                    : i == 9 ? 100
                    : i < ramp || count <= 0
                        ? duty
                        : nearest(duty + static_cast<float>(i - ramp) / (count - 1) * (100 - duty));
        c.duty.push_back(value * 2);
    }
    return c;
}
// The EC charge hold as Controller::charge_limit uses it.
namespace {
constexpr int hold_minutes = 7 * 24 * 60, probe_minutes = 2, hold_band = 5;
struct HoldRegisters {
    int minutes;
    uint8_t target;
    bool ours() const { return minutes > 0 && minutes <= hold_minutes && target == 100; }
    bool idle() const { return !minutes && (!target || target == 100); }
};
HoldRegisters read_hold(EcTransport& ec) {
    using namespace charge_hold;
    return {ec.read(timer) << 8 | ec.read(timer + 1), ec.read(target)};
}
}
Controller::Controller(EcSession& session, std::filesystem::path directory,
                       std::function<void(const std::string&)> diagnostic, std::function<void(unsigned)> wait,
                       std::function<void(std::function<void()>)> run_blocking, bool nvidia_hardware,
                       std::unique_ptr<nv::Power> driver, bool peripheral_hardware,
                       std::function<void(Json)> cooler_delivery, Lighting::Send lighting_send)
    : vf_directory_(nvidia_hardware ? std::filesystem::path() : directory / L"VfCurve"), session_(session),
      features_(session.validation), limits_(control_limits(session.profile)),
      store_(std::move(directory), gpu_recovery_unavailable(session.profile, session.hardware.gpu()).empty(),
             diagnostic),
      diagnostic_(std::move(diagnostic)), wait_(std::move(wait)), run_blocking_(std::move(run_blocking)),
      cooler_delivery_(std::move(cooler_delivery)), lighting_send_(std::move(lighting_send)),
      nvidia_hardware_(nvidia_hardware), peripheral_hardware_(peripheral_hardware) {
    if (!wait_) wait_ = [](unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    if (!run_blocking_) run_blocking_ = [](std::function<void()> work) { work(); };
    detect_nvidia();
    if (nvidia_seen_) optimus_platform_ = optimus::windows_platform(); // Both features need an NVIDIA GPU.
    nvidia_ = std::move(driver);
    if (nvidia_) {
        nvidia_available_ = dlppc_available_ = temp_target_available_ = vf_available_ = hidden_temps_ = true;
        gpu_unlocked_ = nvidia_->enabled;
        nvidia_min_watts_ = nvidia_->minimum_watts();
    }
    nvidia_offered_ = nvidia_available_;
    SYSTEM_POWER_STATUS power{};
    on_ac_ = GetSystemPowerStatus(&power) && power.ACLineStatus == 1;
    const auto& p = session_.profile;
    // A profile fanCurveLatch bitfield qualifies shared mode bits at 0x7C6.
    // Other profiles retain the reference whole-byte contract, not inferred bit semantics.
    if (auto i = p.bitfields.find("fanCurveLatch"); i != p.bitfields.end()) latch_mask_ = i->second.get_mask();
    try {
        if (features_.cpu_power() && !p.cpu_fallback && p.limits.contains("PL1") && p.limits.contains("PL2") &&
            p.limits.contains("PL4")) {
            auto m = minimum_cpu();
            auto w = cpu_writes(p, m);
            // The minimum must be written exactly; a doubled PL4 register cannot hold an odd one.
            cpu_minimum_ = m.pl1 > 0 && m.pl2 > 0 && m.pl4 > 0 && (!p.pl4_doubled() || m.pl4 % 2 == 0);
            for (auto x : w) session_.guard->admit(x.address);
            for (size_t i = 0; i < 3; ++i)
                if (session_.transport().read(w[i].address) == 255) cpu_minimum_ = false;
        }
    } catch (const std::exception& ex) {
        diagnostic_(std::string("CPU emergency capability unavailable: ") + ex.what());
    }
    // The Thermal Failsafe tab shows why the GPU cannot be protected.
    try {
        gpu_unprotected_ = features_.gpu_power() ? gpu_recovery_unavailable(p, session.hardware.gpu())
                                                 : "GPU power control is disabled";
        if (gpu_unprotected_.empty() && !(p.limits.contains("TGP") && p.limits.at("TGP").offset))
            gpu_unprotected_ = "this model's GPU power register format is unsupported";
        if (gpu_unprotected_.empty()) {
            auto g = gpu();
            int minimum = limits_.tgp.min;
            auto w = gpu_writes(p, minimum, false, 0);
            gpu_minimum_ = minimum > 0 && g.tgp >= p.tgp_offset() && g.tgp <= limits_.tgp.max + 75 &&
                           g.dynamic_boost_watts <= limits_.dynamic_boost.max && read("tgpDbCtrl") != 255;
            for (auto x : w) session_.guard->admit(x.address);
            if (!gpu_minimum_) gpu_unprotected_ = "the EC's GPU power values are outside this model's range";
        }
    } catch (const std::exception& ex) {
        gpu_unprotected_ = ex.what();
        diagnostic_("GPU emergency capability unavailable: " + gpu_unprotected_);
    }
    try {
        session_.guard->admit(p.reg("fanControlMode"));
        fan_boost_ = features_.fan_control() && read("fanControlMode") != 255;
    } catch (...) {
    }
    int supported = (cpu_minimum_ ? Cpu : 0) | (gpu_minimum_ ? Gpu : 0) | (fan_boost_ ? Fan : 0);
    diagnostic_("[Thermal] Emergency actions: GPU " +
                (gpu_minimum_ ? "TGP " + std::to_string(limits_.tgp.min) + " W, Dynamic Boost off"
                              : "unavailable (" + gpu_unprotected_ + ")") +
                "; CPU " +
                (cpu_minimum_ ? "PL1/PL2/PL4 " + std::to_string(limits_.pl1.min) + "/" +
                                    std::to_string(limits_.pl2.min) + "/" + std::to_string(limits_.pl4.min) + " W"
                              : std::string("unavailable")) +
                "; fan boost " + (fan_boost_ ? "available" : "unavailable") +
                (p.registers.contains("gpuTemp") ? "" : "; no GPU temperature register"));
    thermal_ = std::make_unique<ThermalProtection>(
        store_, supported, [this](int a) { emergency(a); }, [this](int a) { return matches(a); },
        [this] { return temperature("gpuTemp"); }, diagnostic_);
    session_.guard->recover = [this] { return recover("write verify failure"); };
    // The Power tab shows why the bypass is unavailable.
    if (!features_.cpu_power())
        bypass_unavailable_ = "CPU power control is disabled";
    else if (!p.ec_bypass)
        bypass_unavailable_ = "this model's EC firmware has not been checked";
    else
        try {
            for (const char* name : {"ecBypass", "ecBypassLimits", "acStatus", "ecRunState"})
                if (!p.registers.contains(name))
                    throw std::runtime_error(std::string("profile has no ") + name + " register");
            session_.guard->admit(p.reg("ecBypass"));
            auto major = session.hardware.at(0x454), minor = session.hardware.at(0x47D);
            if (!major || !minor) throw std::runtime_error("EC version unread");
            EcVersion live{*major, *minor};
            auto version = std::to_string(live.first) + "." + std::to_string(live.second);
            if (std::ranges::none_of(p.ec_bypass->ec_versions,
                                     [&](const auto& r) { return r.first <= live && live <= r.second; }))
                throw std::runtime_error("EC version " + version + " has not been checked");
            bypass_supported_ = true;
            diagnostic_("EC power-limit bypass available (EC version " + version + ")");
        } catch (const std::exception& ex) {
            bypass_unavailable_ = ex.what();
        }
    if (!bypass_supported_) diagnostic_("EC power-limit bypass unavailable: " + bypass_unavailable_);
}
void Controller::detect_nvidia() {
    // The NVIDIA controls are offered only where they can work, which the adapter's PCI device ID shows without
    // waking the driver. Elsewhere the UI hides them.
    auto device = nvidia_hardware_ ? nv::Store::device() : std::nullopt;
    nvidia_seen_ = device.has_value();
    if (nvidia_hardware_ && features_.gpu_power()) {
        nvidia_available_ = dlppc_available_ = device && nv::supported_generation(*device);
        temp_target_available_ = vf_available_ = device.has_value(); // Any generation; the driver decides.
        hidden_temps_ = device && nv::rtx50(*device);
        char id[8]{};
        if (device) sprintf_s(id, "%04X", *device);
        if (!nvidia_available_)
            diagnostic_(device ? std::string("NVIDIA controls not offered: GPU 10DE:") + id + " is older than RTX 40"
                               : std::string("NVIDIA controls not offered: no NVIDIA GPU found"));
    }
}
Controller::~Controller() { session_.guard->recover = {}; } // Leave linked crash-safe tails and all EC state unchanged.
bool Controller::curves_supported() const {
    return features_.fan_control() && session_.profile.fan_table.format == "RamFan1";
}
void Controller::seed_fans() {
    if (!curves_supported()) return;
    const auto& p = session_.profile;
    const auto& s = session_.fans;
    fan_intent_.curve = s.custom_mode(latch_mask_);
    try {
        if (s.valid()) {
            fan_intent_.cpu_curve = active_curve(s.cpu, p.fan_table.entries);
            if (p.fan_table.has_gpu) fan_intent_.gpu_curve = active_curve(s.gpu, p.fan_table.entries);
            diagnostic_("Fan seed: EC snapshot");
            return;
        }
        if (p.default_fan && p.default_fan->cpu && p.default_fan->gpu) {
            fan_intent_.cpu_curve = active_curve(*p.default_fan->cpu, p.fan_table.entries);
            fan_intent_.gpu_curve = active_curve(*p.default_fan->gpu, p.fan_table.entries);
            diagnostic_("Fan seed: model defaults (EC snapshot invalid)");
            return;
        }
    } catch (const std::exception& ex) {
        diagnostic_(std::string("Fan seed unavailable: ") + ex.what());
    }
    // Reference editable starter, not a model-qualified automatic recovery table.
    Curve generic{{30, 40, 50, 60, 65, 70, 75, 80, 85, 90}, {}, {0, 50, 70, 90, 110, 130, 150, 170, 190, 200}};
    for (size_t i = 0; i < generic.temp_up.size(); ++i) generic.temp_down.push_back(i ? generic.temp_up[i - 1] - 4 : 0);
    fan_intent_.cpu_curve = generic;
    fan_intent_.gpu_curve = generic;
    fan_review_required_ = true;
    diagnostic_("Fan seed: generic editable starter; review before Apply, never used for automatic recovery");
}
uint8_t Controller::read(const char* name) { return session_.transport().read(session_.profile.reg(name)); }
std::optional<int> Controller::temperature(const char* name) {
    try {
        return read(name);
    } catch (...) {
        return {};
    }
}
// A PL register at 0 means no custom limit: the EC keeps one of its presets, and no known register says which.
// The Gaming preset (else the first) stands in, so Apply and Save never use 0 or the slider minimum.
CpuSettings Controller::cpu(std::string* preset) {
    auto& p = session_.profile;
    CpuSettings c{
        read("PL1"), read("PL2"), encoding::decode_pl4(read("PL4"), p.pl4_doubled()),
        encoding::decode_cpu_temperature(read("cpuTempLimitRead"), session_.profile.cpu_direct(), p.tj_max())};
    if ((!c.pl1 || !c.pl2 || !c.pl4) && p.modes && !p.modes->empty()) {
        auto mode = p.modes->find("gaming");
        if (mode == p.modes->end()) mode = p.modes->begin();
        bool filled = false;
        auto fill = [&](int& v, std::optional<int> d, const char* key) {
            if (!v && d && *d) {
                auto l = control_limit(p, key);
                v = std::clamp(*d, l.min, l.max);
                filled = true;
            }
        };
        fill(c.pl1, mode->second.pl1, "PL1");
        fill(c.pl2, mode->second.pl2, "PL2");
        fill(c.pl4, mode->second.pl4, "PL4");
        if (filled && preset) *preset = mode->first;
    }
    return c;
}
GpuSettings Controller::gpu(bool driver_read) {
    GpuSettings g;
    auto ctrl = read("tgpDbCtrl");
    g.tgp = read("tgp") + session_.profile.tgp_offset();
    g.dynamic_boost_watts = read("dbMaxTgp");
    g.dynamic_boost_enabled = (ctrl & 2) != 0;
    // Passive reads never contact NVIDIA, even at the EC floor. Retain our
    // lower request while asleep; only report it when the EC still matches it.
    if (g.tgp == limits_.tgp.min && gpu_unlocked_ && driver_watts_) {
        int below = *driver_watts_ - g.boost();
        if (below < g.tgp) g.tgp = std::max(below, gpu_min());
    }
    if (driver_read && gpu_unlocked_ && g.tgp <= limits_.tgp.min) {
        nv::PowerLimits power;
        nvidia_work([&] { power = nvidia_->limits(); });
        int floor = limits_.tgp.min;
        int below = power.requested ? int(*power.requested / 1000) - g.boost() : floor;
        g.tgp = std::clamp(below, gpu_min(), floor);
    }
    return g;
}
CpuSettings Controller::minimum_cpu() {
    auto& p = session_.profile;
    auto t = read("cpuTempLimitRead");
    int limit = encoding::decode_cpu_temperature(t, session_.profile.cpu_direct(), p.tj_max());
    const auto& bounds = limits_.cpu_temperature;
    if (t == 255 || limit < bounds.min)
        throw std::runtime_error("Current CPU temperature limit invalid; no fallback replacement");
    // Firmware presets can sit above the ECSpec maximum (one Turbo
    // preset sets 103 C against 95 C); lower those to the maximum.
    return {limits_.pl1.min, limits_.pl2.min, limits_.pl4.min, std::min(limit, bounds.max)};
}
void Controller::batch(const std::vector<EcWrite>& writes) {
    for (auto w : writes) session_.guard->admit(w.address);
    if (bypass_clearing_ && !emergency_)
        throw std::runtime_error(
            "The EC power-limit bypass could not be cleared; other EC writes are refused until it is");
    int epoch = epoch_;
    writes_started_ = true;
    session_.guard->apply(writes);
    if (epoch != epoch_)
        throw std::runtime_error("EC reactivated during application; complete group must be reapplied");
}
// Verifies what a batch left owed under WriteGuard::deferred.
void Controller::settle() {
    int epoch = epoch_;
    session_.guard->settle();
    if (epoch != epoch_)
        throw std::runtime_error("EC reactivated during application; complete group must be reapplied");
}
void Controller::log_cpu(const std::vector<EcWrite>& w) { // PL1, PL2, PL4, temperature limit from cpu_writes.
    auto& p = session_.profile;
    bool direct = session_.profile.cpu_direct();
    diagnostic_("[CPU Power] PL1=" + hex_text(w[0].value) + "(" + std::to_string(w[0].value) +
                "W) PL2=" + hex_text(w[1].value) + "(" + std::to_string(w[1].value) + "W) PL4=" + hex_text(w[2].value) +
                "(" + std::to_string(encoding::decode_pl4(w[2].value, p.pl4_doubled())) +
                "W effective) Temp=" + hex_text(w[3].value) + "(" +
                std::to_string(encoding::decode_cpu_temperature(w[3].value, direct, p.tj_max())) + "C, " +
                (direct ? std::string("absolute") : "offset, tjMax=" + std::to_string(p.tj_max())) + ")");
}
void Controller::dimming(bool value) {
    if (!peripheral_hardware_ || panel_oled_) throw std::runtime_error("Local dimming hardware unavailable");
    writes_started_ = true;
    dimming_.reset();
    run_blocking_([&] { set_local_dimming(value); });
    dimming_ = value;
    dimming_available_ = true;
    // Nothing reads the line back, so the log is the only record of it beside a display fault.
    diagnostic_(std::string("[Local dimming] ") + (value ? "On" : "Off"));
}
void Controller::emergency(int action) {
    auto& p = session_.profile;
    clear_bypass("thermal failsafe trip");
    // Emergency reductions proceed even while a failed bypass clear refuses normal writes.
    Raised scope(emergency_);
    // A hold is the failsafe's write. A command it interrupts, or a status query that enforces it, wrote nothing.
    struct Restore {
        bool& flag;
        bool value = flag;
        ~Restore() { flag = value; }
    } accounting{writes_started_};

    if (action == Gpu) {
        if (!gpu_minimum_) throw std::runtime_error("Model-specific GPU minimum unavailable");
        GpuSettings g;
        g.tgp = limits_.tgp.min;
        apply_gpu(g);
    }
    if (action == Cpu) {
        if (!cpu_minimum_) throw std::runtime_error("Model-specific CPU minimum unavailable");
        auto c = minimum_cpu();
        batch(cpu_writes(p, c));
    }
    if (action == Fan) {
        if (!fan_boost_) throw std::runtime_error("Fan boost unavailable");
        batch({fan_boost_write(p, true)});
    }
}
bool Controller::matches(int action) {
    auto& p = session_.profile;
    std::vector<EcWrite> w;
    if (action == Gpu) {
        if (!gpu_minimum_) return false;
        w = gpu_writes(p, limits_.tgp.min, false, 0);
    }
    if (action == Cpu) {
        if (!cpu_minimum_) return false;
        auto c = minimum_cpu();
        w = cpu_writes(p, c);
        w.pop_back();
    }
    if (action == Fan) {
        if (!fan_boost_) return false;
        w = {fan_boost_write(p, true)};
    }
    for (auto x : w)
        if (!session_.guard->verifies_same_address(x.address) ||
            (session_.transport().read(x.address) & x.mask) != (x.value & x.mask))
            return false;
    if (action == Gpu && (gpu_unlocked_ || gpu_driver_uncertain_)) {
        bool minimum = false;
        nvidia_work([&] { minimum = nvidia_->at_most(limits_.tgp.min); });
        return minimum;
    }
    return true;
}
bool Controller::initialize(std::vector<std::string>& errors) {
    const auto& p = session_.profile;
    // On firmware that reports acceptance, the EC clears bit 2 of the 5 written. Elsewhere bit 2 is the EC's own.
    bool ack = p.activation_ack;
    // Bits 6:5 of 0x7C5 are the NVIDIA Whisper Mode switch and the request that makes the EC pass it to the driver.
    // The reference set both, which keeps the frame-rate cap of the OEM app's quiet mode in force. This is the OEM
    // service's "off", which also clears a whisper level the driver left (re/register_reference.md section 10).
    std::vector<EcWrite> whisper{{0x7C5, 0x40, 0x60}};
    if (session_.transport().read(0x7C6) & 3) whisper.push_back({0x7C6, 0, 3});
    // On battery the EC keeps 0x727 bit 6 clear and runs its own fan and power policy; setting it there would keep
    // the custom table in force until the next unplug. watch_custom sets it once the adapter is connected.
    std::vector<EcWrite> management{{0x726, 128, 128}};
    if (session_.transport().read(0x490) & 1) management.push_back({0x727, 64, 64});
    // Each reference init step runs even after an independent step fails.
    std::vector<std::vector<EcWrite>> steps = {{{0x709, 5}, {0x708, 1}},
                                               {ack ? EcWrite{0x741, 5} : EcWrite{0x741, 1, 5}},
                                               {{0x748, 129}},
                                               management,
                                               whisper,
                                               {{0x7C7, uint8_t(cooler_flag_ ? 0x0E : 0x0C)}},
                                               {{0x706, 65}}};
    // Firmware with operating modes starts in Office, whose stock fan table stops at half speed and whose CPU
    // limits are the lowest. Select the highest mode, Turbo where 0x49F bit 1 reports it and Gaming elsewhere;
    // power limits and fan curves are then the user's (re/register_reference.md, 0x751).
    if (p.operating_mode) steps.push_back({{0x751, uint8_t(session_.transport().read(0x49F) & 2 ? 0x10 : 0), 0xB0}});
    std::string log = "--- EC Initialization ---";
    for (const auto& step : steps) {
        std::string label, detail;
        for (const auto& w : step) {
            auto address = hex_text(w.address, 3);
            label += (label.empty() ? "" : ", ") + address;
            detail += (detail.empty() ? "" : ", ") + address;
            if (w.mask == 255) {
                detail += "=" + hex_text(w.value);
                continue;
            }
            try {
                auto v = session_.transport().read(w.address);
                detail += ": " + hex_text(v) + " -> " + hex_text((v & ~w.mask) | (w.value & w.mask));
            } catch (const std::exception&) {
                detail += " |= " + hex_text(w.value);
            }
        }
        try {
            session_.guard->apply(step);
            log += "\n  [OK] " + detail;
        } catch (const std::exception& ex) {
            errors.push_back(label + ": " + ex.what());
            log += "\n  [FAIL] " + detail + ": " + ex.what();
        }
        wait_(150);
    }
    if (management.size() == 1) log += "\n  0x727 bit 6 not set: on battery";
    bool acknowledged = false;
    uint8_t state = 0;
    for (unsigned i = 0; i <= 30 && !acknowledged; ++i) {
        state = session_.transport().read(0x741);
        acknowledged = (state & (ack ? 5 : 1)) == 1;
        if (!acknowledged && i != 30) wait_(100);
    }
    std::string required = ack ? "bit 0 set, bit 2 cleared required" : "bit 0 set required";
    if (!acknowledged)
        errors.push_back("EC activation not acknowledged (0x741 " + required +
                         "); the EC may ignore power limit and fan writes");
    log += "\n  0x741 = " + hex_text(state) +
           (acknowledged ? ack ? ": activation acknowledged" : ": activated"
                         : ": activation not acknowledged (" + required + ")");
    diagnostic_(log + (errors.empty() ? "\n  All steps completed"
                                      : "\n  Completed with " + std::to_string(errors.size()) + " error(s)"));
    return acknowledged;
}
bool Controller::recover(const char* reason) {
    if (recovering_) return false;
    if (auto state = session_.transport().read(0x741); state & 1) {
        watch_custom();
        return false;
    } else
        diagnostic_("EC activation lost (0x741 = " + hex_text(state) + ", detected via " + reason +
                    "); re-running EC init");
    Raised scope(recovering_);
    ++epoch_;
    thermal_->invalidate();
    last_duty_ = -1;
    fan_application_ = FanApplication::unapplied;
    // Reinitialization restores the custom CPU gates even if this clear failed and keeps retrying.
    clear_bypass("EC reinitialization");
    std::vector<std::string> errors;
    if (!initialize(errors)) throw std::runtime_error(errors.back());
    ensure_auto_boot("EC re-activation");
    reapply_ = true;
    watchdog_ = GetTickCount64() + 30000;
    watch_custom(); // EC init sets 0x727 bit 6.
    return true;
}
// When the charger is unplugged the EC clears 0x727 bit 6 (CUME) and 0x786 bit 7 but leaves 0x741 bit 0 set, then
// ignores the custom fan table and runs its own fan policy (re/evidence/cume-battery, re/evidence/hydroc16-5080).
// Link Fans stops its periodic writes while it is clear, and the slot is re-applied once it is set again. The EC sets
// it again when the charger is plugged back in (re/evidence/cume-battery), but that was seen only after init had set
// it on AC. EC init leaves it clear on battery, so with the adapter present (0x490 bit 0, the EC's own state rather
// than a late Windows notification) and the bit still clear, it is set here as init does.
void Controller::watch_custom() {
    bool off;
    try {
        auto& ec = session_.transport();
        off = !(ec.read(0x727) & 0x40);
        if (off && (ec.read(0x490) & 1)) {
            const EcWrite cume{0x727, 64, 64};
            session_.guard->apply({&cume, 1});
            off = !(ec.read(0x727) & 0x40);
            if (!off) diagnostic_("Adapter connected with 0x727 bit 6 clear: set it as EC init does");
        }
    } catch (const std::exception&) {
        return; // The caller's own reads report a failing EC; the next check reads it again.
    }
    if (off == custom_off_) return;
    custom_off_ = off;
    if (off) {
        diagnostic_("Custom control off: the EC cleared 0x727 bit 6, as on battery; Link Fans paused");
        return;
    }
    diagnostic_("Custom control on again (0x727 bit 6 set); re-applying");
    last_duty_ = -1;
    reapply_ = true;
}
// The saved unlock and DLPPC choice, at startup and when the GPU is reconnected.
void Controller::connect_saved_nvidia() {
    if (dgpu_absent_ || !nvidia_available_ || (!nv::Store::saved() && !store_.settings().disable_dlppc)) return;
    try {
        open_nvidia();
    } catch (const std::exception& ex) {
        diagnostic_(std::string("Saved NVIDIA state not applied: ") + ex.what());
    }
    if (nvidia_ && gpu_extend()) {
        const auto& l = limits_.tgp;
        diagnostic_(std::string("GPU TGP unlock: ") + (gpu_unlocked_ ? "ON" : "OFF") + " (normal TGP " +
                    std::to_string(l.min) + "-" + std::to_string(l.max) + " W, unlocked " +
                    std::to_string(gpu_unlock_min()) + "-" + std::to_string(gpu_unlock_max()) + " W)");
    }
    if (store_.settings().disable_dlppc) try {
            open_dlppc();
            nvidia_work([&] { write_dlppc(false); });
            dlppc_disabled_ = true;
        } catch (const std::exception& ex) {
            diagnostic_(std::string("Saved DLPPC setting not applied: ") + ex.what());
        }
}
std::vector<std::string> Controller::start() {
    std::vector<std::string> init_errors;
    // As in the source, a missing acknowledgement is only a warning here; the watchdog retries it.
    {
        Raised scope(recovering_);
        // The bypass never survives a restart: a value left by a crash is cleared before EC init.
        if (bypass_supported_ && session_.transport().read(session_.profile.reg("ecBypass")) ==
                                     uint8_t(hex(session_.profile.ec_bypass->value))) {
            bypass_active_ = true;
            clear_bypass("left set by a previous run");
        }
        initialize(init_errors);
        watch_custom();
    }
    watchdog_ = GetTickCount64() + 30000;
    ensure_auto_boot("startup");
    try {
        auto& ec = session_.transport();
        power_off_ = power_off_cause(ec);
        if (!power_off_.empty()) diagnostic_("Last power-off, from the EC: " + power_off_);
        if (auto v = charge_voltage(ec); v.recognized())
            diagnostic_("Battery charge voltage: " + std::to_string(v.target_mv) + " mV, " +
                        std::to_string((v.request_mv - v.target_mv) / v.cells) + " mV per cell below the " +
                        std::to_string(v.request_mv) + " mV the pack requests; charge limit " +
                        (store_.settings().charge_limit < 100 ? std::to_string(store_.settings().charge_limit) + "%"
                                                              : std::string("off")));
        // A hold left in the EC by a run whose limit has since been lost would block charging with nothing to
        // explain it.
        if (store_.settings().charge_limit >= 100 && charge_unavailable().empty() && read_hold(ec).ours()) {
            batch(charge_hold_writes(0));
            diagnostic_("[Charge limit] Off: ended the hold left in the EC");
        }
    } catch (const std::exception& ex) {
        diagnostic_(std::string("Battery startup check failed: ") + ex.what());
    }
    auto& ft = session_.profile.fan_table;
    int profile_active = ft.active;
    session_.snapshot_fans();
    {
        const auto& s = session_.fans;
        auto log =
            describe(s, "Fan Table Dump") + "\n  Custom curve mode: " + (s.custom_mode(latch_mask_) ? "on" : "off");
        if (!s.valid())
            log +=
                "\n  Fan table detection skipped: snapshot is not a valid curve (cold boot or wiped EC); keeping profile default activeEntries=" +
                std::to_string(ft.active);
        else
            log += "\n  Active entries: " + std::to_string(ft.active) +
                   (ft.active == profile_active ? " (matches profile)"
                                                : " (profile default was " + std::to_string(profile_active) + ")");
        // Both readings, so a report from an unknown model shows where they disagree.
        auto fitted = session_.hardware.discrete_gpu();
        auto rows = s.gpu_present();
        log += std::string("\n  GPU fan curve: ") +
               (!ft.has_gpu ? "none (no discrete GPU); its rows repeat the CPU curve"
                : fitted    ? "own curve (discrete GPU fitted)"
                            : "own curve (profile default; the EC does not say whether a GPU is fitted)") +
               "; the EC's GPU rows hold " + (rows ? *rows ? "curve data" : "no curve, 0xFF only" : "zeros");
        if (ft.format != "RamFan1")
            log += "\n  Fan table format '" + ft.format + "' is not RamFan1; fan curve editing disabled";
        diagnostic_(log);
    }
    seed_fans();
    thermal_->enforce(); // Persisted obligations outrank optional NVIDIA startup work.
    lighting_ = std::make_unique<Lighting>(session_, store_, diagnostic_, peripheral_hardware_, lighting_send_,
                                           run_blocking_, [this](const auto& writes) { batch(writes); });
    if (peripheral_hardware_) {
        if (session_.identity.cpu_vendor != "intel")
            voltage_.unavailable = "the BIOS's voltage offset is known on Intel CPUs only";
        else if (auto held = read_uniwill_variable(); (voltage_ = voltage_offset(held)).recovery) {
            // The BIOS only raises the flag. The OEM app answers it by resetting its request, and nothing else does
            // where that app is not installed.
            int was = voltage_.millivolts;
            try {
                voltage_ = store_voltage_offset(held, 0);
                voltage_note_ = "The BIOS asked for an overclock recovery (Ctrl+B at power-on, or its setup option)" +
                                (was ? ", so the stored offset of -" + std::to_string(was) + " mV was reset to 0."
                                     : std::string("; the stored offset was already 0."));
                diagnostic_("[Voltage offset] " + voltage_note_);
            } catch (const std::exception& ex) {
                diagnostic_("[Voltage offset] The BIOS's recovery request was not answered");
                voltage_.unavailable = ex.what();
            }
        }
        diagnostic_(voltage_.unavailable.empty()
                        ? "[Voltage offset] BIOS request " + std::to_string(-voltage_.millivolts) +
                              " mV, range 0 to -" + std::to_string(voltage_.max) + " mV"
                        : "[Voltage offset] Not offered: " + voltage_.unavailable);
        // Local dimming drives a Mini-LED panel's zones, so a panel whose EDID says OLED gets none.
        run_blocking_([&] { panel_oled_ = optimus::oled(optimus::read_panel_edid()); });
        if (!panel_oled_) run_blocking_([&] { dimming_available_ = local_dimming_available(); });
        diagnostic_(panel_oled_
                        ? std::string("Local dimming not offered: the panel's EDID says OLED")
                        : std::string("Local dimming WMI ") + (dimming_available_ ? "available" : "unavailable"));
        if (session_.hardware.liquid_cooling())
            cooler_ = std::make_unique<Cooler>(store_, diagnostic_, Cooler::Resolver{}, cooler_delivery_);
        diagnostic_(cooler_ ? "Liquid cooler support enabled (0x7A4 bit 7 set)"
                            : "Liquid cooler support not shown (0x7A4 bit 7 clear or unread)");
    }
    if (peripheral_hardware_ && !button_show_) try {
            auto id = session_.transport().read(button_light::customer);
            std::string found = "Not offered: the BIOS has none";
            if (auto colors = button_light::colors(button_light::read_dsdt(), id)) {
                button_colors_ = *colors;
                button_show_ = [this](button_light::Mode mode) {
                    return button_light::show(session_.transport(), *session_.guard, mode);
                };
                found = button_colors_.empty() ? "Offered, colors not read" : "Offered, colors";
                for (auto& color : button_colors_) found += " " + color;
            }
            diagnostic_("[Button light] " + found + " (customer " + hex_text(id & 0x3F) + ")");
        } catch (const std::exception& ex) {
            diagnostic_(std::string("[Button light] Not offered: ") + ex.what());
        }
    dgpu_start();
    optimus_start(); // A GPU restart it makes comes before anything connects to the driver.
    connect_saved_nvidia();
    int slot = store_.settings().last_slot;
    std::optional<UserProfile> startup;
    nv::ProfilePlan gpu_plan_value;
    if (slot) try {
            startup = store_.load(slot);
            if (startup) {
                reconnect_for(*startup);
                gpu_plan_value = plan(*startup, true);
            }
        } catch (const std::exception& ex) {
            startup.reset();
            diagnostic_(std::string("Startup profile preflight refused: ") + ex.what());
        }
    thermal_->enforce(); // Recovered obligations precede all automatic normal settings.
    if (startup) try {
            apply_slot(*startup, gpu_plan_value, slot, false, false);
        } catch (const std::exception& ex) {
            startup.reset();
            diagnostic_(std::string("Startup profile not applied: ") + ex.what());
        }
    // 0x7C6 skips write verification, so this readback is the only proof that custom mode stuck.
    if (startup && curves_supported()) try {
            auto s = read_fans(session_.transport(), session_.profile.fan_table);
            diagnostic_(describe(s, "Fan Table Dump (post-write)") +
                        "\n  Custom curve mode: " + (s.custom_mode(latch_mask_) ? "on" : "off"));
        } catch (const std::exception& ex) {
            diagnostic_(std::string("Fan table verify-read failed: ") + ex.what());
        }
    if (!slot && features_.fan_control() && !session_.fans.valid()) try {
            batch({{session_.profile.reg("fanCurveEnable"), 0, 128}});
            fan_intent_.curve = false;
            diagnostic_("EC fan table invalid at startup; custom mode disabled without applying seed curves");
        } catch (const std::exception& ex) {
            diagnostic_(std::string("EC fan table invalid at startup; custom mode not disabled: ") + ex.what());
        }
    if (cooler_) cooler_->start(); // Selected-slot intent is installed before auto-connect can write it.
    return init_errors;
}
void Controller::explicit_apply(const std::function<void()>& apply) {
    thermal_->check_before_apply();
    if (thermal_->tripped()) throw std::runtime_error("Thermal failsafe is tripped; Reset or load a profile first");
    try {
        apply();
    } catch (...) {
        thermal_->enforce();
        throw;
    }
}
nv::ProfilePlan Controller::plan(const UserProfile& profile, bool automatic) {
    profile.preflight(session_.profile.project_id);
    thermal_->validate(*profile.protection);
    const auto& p = session_.profile;
    std::vector<EcWrite> writes;
    nv::ProfilePlan gpu_value;
    auto append = [&](std::vector<EcWrite> w) { writes.insert(writes.end(), w.begin(), w.end()); };
    if (features_.cpu_power() && profile.cpu) append(cpu_writes(p, *profile.cpu));
    if (features_.gpu_power() && profile.gpu) {
        gpu_value = plan_gpu(*profile.gpu, automatic);
        auto g = gpu_value.settings;
        const auto& l = limits_.tgp;
        append(gpu_writes(p, std::max(g.tgp, l.min), g.dynamic_boost_enabled, g.dynamic_boost_watts,
                          gpu_value.unlock && gpu_extend() ? gpu_unlock_max() : l.max));
    }
    if (features_.fan_control() && profile.fan) {
        if (curves_supported()) {
            auto c = active_curve(*profile.fan->cpu_curve, p.fan_table.entries);
            std::optional<Curve> g;
            if (p.fan_table.has_gpu) g = active_curve(*profile.fan->gpu_curve, p.fan_table.entries);
            append(fan_curve_writes(p, c, g, profile.fan->curve, latch_mask_));
        }
        append({fan_boost_write(p, profile.fan->boost)});
        append(
            {{p.reg("fanSwitchSpeed"), encoding::switch_speed(profile.fan->switch_enabled, profile.fan->switch_ms)}});
    }
    if (features_.battery() && profile.battery) {
        if (profile.battery->mode < 0 || profile.battery->mode > 2)
            throw std::runtime_error("Battery mode must be 0-2");
        append({{p.reg("batteryMode"), encoding::battery(profile.battery->mode, *session_.battery_bit3),
                 p.bitfields.at("batteryMode").get_mask()}});
    }
    for (auto w : writes) session_.guard->admit(w.address);
    return gpu_value;
}
void Controller::apply_profile(const UserProfile& profile, const nv::ProfilePlan& gpu_value) {
    auto& p = session_.profile;
    bool gpu_saved = features_.gpu_power() && profile.gpu, fan_saved = features_.fan_control() && profile.fan;
    if (gpu_saved) configure_gpu(gpu_value); // Driver ceilings/currents precede other feature writes.
    if (fan_saved && curves_supported()) fans(*profile.fan);
    if (features_.cpu_power() && profile.cpu) {
        if (thermal_->holds(Cpu)) {
            if (!thermal_->verified(Cpu) || !matches(Cpu)) emergency(Cpu);
        } else {
            auto w = cpu_writes(p, *profile.cpu);
            log_cpu(w);
            // The EC takes 450 ms or more to show the temperature limit. The GPU steps run in that time and
            // settle() verifies it after them, so the driver calls are not held apart by that wait.
            Raised defer(session_.guard->deferred);
            batch(w);
        }
    }
    try {
        if (gpu_saved) {
            auto g = gpu_value.settings;
            if (thermal_->holds(Gpu)) {
                if (!thermal_->verified(Gpu) || !matches(Gpu)) emergency(Gpu);
            } else
                apply_gpu(g);
            // Driver-only and independent of the rest of the slot, so a failure is logged like a peripheral's. While
            // the GPU is disconnected they are only remembered, for Save; the slot is applied again when it is back.
            if (g.temp_target) try {
                    if (!dgpu_absent_)
                        apply_temp_target(*g.temp_target);
                    else if (temp_target_)
                        temp_target_->current = *g.temp_target;
                } catch (const std::exception& e) {
                    diagnostic_(std::string("Slot GPU temperature target not applied: ") + e.what());
                }
            if (!g.vf_curve.is_null()) try {
                    auto curve = nv::vf::curve_from_json(g.vf_curve.at("curve"));
                    if (dgpu_absent_)
                        vf_curve_ = curve;
                    else
                        apply_vf(curve, "Slot V/F curve applied");
                    vf_tune_ = g.vf_curve.value("tune", Json());
                } catch (const std::exception& e) {
                    diagnostic_(std::string("Slot V/F curve not applied: ") + e.what());
                }
        }
    } catch (...) {
        // The GPU step's failure is the one to report; the limit is still verified.
        try {
            settle();
        } catch (const std::exception& e) {
            diagnostic_(std::string("CPU temperature limit not verified: ") + e.what());
        }
        throw;
    }
    settle();
    if (fan_saved) {
        boost(profile.fan->boost);
        speed(profile.fan->switch_enabled, profile.fan->switch_ms);
    }
    if (features_.battery() && profile.battery) battery(profile.battery->mode);
    if (session_.hardware.liquid_cooling() && profile.liquid_cooler_connected != cooler_flag_)
        cooler_flag(profile.liquid_cooler_connected);
    // Peripheral failures are independent and log-only, as in the source.
    if (lighting_) lighting_->apply(*profile.lighting);
    if (peripheral_hardware_ && !panel_oled_) try {
            dimming(profile.lighting->local_dimming);
        } catch (const std::exception& e) {
            diagnostic_(std::string("Slot local dimming failed: ") + e.what());
        }
    if (cooler_ && profile.cooler) cooler_->request({CoolerAction::apply, 0, *profile.cooler, false, false});
}
void Controller::load_slot(int slot, bool deliberate, bool preserve) {
    auto profile = store_.load(slot);
    if (!profile) throw std::runtime_error("Slot is empty");
    // The restart question was answered without a driver to ask, so a GPU just reconnected is not restarted.
    bool reconnected = !preserve && reconnect_for(*profile);
    // Complete enabled plans before release, curves, or unrelated writes.
    auto gpu_value = plan(*profile, !deliberate || reconnected);
    apply_slot(*profile, gpu_value, slot, deliberate, preserve);
}
void Controller::apply_slot(const UserProfile& profile, const nv::ProfilePlan& gpu_value, int slot, bool deliberate,
                            bool preserve) {
    if (deliberate) thermal_->release(); // A failed durable release cannot authorize any normal write.
    if (!preserve) {
        thermal_->configure(*profile.protection);
        if (dgpu_waiting()) request_dgpu(false); // The previous choice no longer counts, even if this load fails.
    }
    active_slot_ = 0;
    saved_profile_.reset();
    thermal_->check_before_apply();
    if (deliberate && thermal_->tripped()) throw std::runtime_error("Failsafe tripped before profile apply");
    try {
        apply_profile(profile, gpu_value);
    } catch (...) {
        thermal_->enforce();
        throw;
    }
    if (!preserve) request_dgpu(profile.disconnect_dgpu); // Last: the steps above wake the GPU.
    application_completed_ = true;
    active_slot_ = slot;
    saved_profile_ = profile;
    if (deliberate) store_.select(slot); // Hardware can be applied even when this save fails.
    auto unsaved = unsaved_groups(profile);
    diagnostic_("Slot " + std::to_string(slot) +
                " applied; peripheral failures are logged independently; BLE completion is asynchronous" +
                (unsaved.empty() ? "" : "; not saved in this slot, left unchanged: " + unsaved));
}
// The groups a slot does not hold although this run could apply them.
std::string Controller::unsaved_groups(const UserProfile& profile) const {
    std::string text;
    for (auto [missing, name] : {std::pair(features_.cpu_power() && !profile.cpu, "CPU power"),
                                 std::pair(features_.gpu_power() && !profile.gpu, "GPU power"),
                                 std::pair(features_.fan_control() && !profile.fan, "fans"),
                                 std::pair(features_.battery() && !profile.battery, "battery mode")})
        if (missing) text += (text.empty() ? "" : ", ") + std::string(name);
    return text;
}
void Controller::boost(bool value) {
    if (!features_.fan_control()) throw std::runtime_error("Fan control unavailable");
    if (thermal_->holds(Fan)) {
        value = true;
        if (thermal_->verified(Fan) && matches(Fan)) return;
    }
    batch({fan_boost_write(session_.profile, value)});
}
// With the setting on, slots 3, 4 and 5, which the performance key loads, show the button color of Office, Gaming and
// Turbo; everything else shows Custom's. The tick after each change compares the CPU limits the EC runs with those
// requested: had it seen the other mode, it would keep that mode's limits until they are written again.
void Controller::refresh_button(ULONGLONG now) {
    using button_light::Mode;
    auto& ec = session_.transport();
    const auto& p = session_.profile;
    auto limits_kept = [&] {
        return ec.read(0x46A) == ec.read(p.reg("PL1")) && ec.read(0x46B) == ec.read(p.reg("PL2"));
    };
    auto wanted = store_.settings().button_link && active_slot_ >= 3 ? Mode(active_slot_ - 2) : Mode::custom;
    try {
        if (std::exchange(button_check_, false) && !limits_kept() && !thermal_->holds(Cpu)) {
            batch(cpu_writes(p, cpu()));
            diagnostic_("[Button light] The EC took the shown mode's CPU limits; wrote the requested ones again");
        }
        if (wanted == button_shown_ || now < button_at_ || resume_at_ || reapply_ || thermal_->tripped()) return;
        button_check_ = wanted != Mode::custom && features_.cpu_power() && limits_kept();
        // Too late or the EC was busy: the next tick tries again, five times at most.
        bool shown = button_show_(wanted);
        if (!shown && ++button_tries_ < 5) return;
        static constexpr const char* names[]{"Custom", "Office", "Gaming", "Turbo"};
        diagnostic_(std::string("[Button light] ") + (shown ? "Shows the color of " : "Gave up after five tries on ") +
                    names[int(wanted)]);
    } catch (const std::exception& ex) {
        diagnostic_(std::string("[Button light] Not set: ") + ex.what());
        watch_custom();
    }
    button_shown_ = wanted; // After a failure too: no more tries until it changes.
    button_tries_ = 0;
}
void Controller::battery(int mode) {
    if (!features_.battery()) throw std::runtime_error("Battery control unavailable");
    if (mode < 0 || mode > 2) throw std::runtime_error("Battery mode must be 0-2");
    auto& p = session_.profile;
    batch({{p.reg("batteryMode"), encoding::battery(mode, *session_.battery_bit3),
            p.bitfields.at("batteryMode").get_mask()}});
}
// Charge limit. This firmware family has no percentage limit a host can use, but it has a timed hold that blocks
// charging (charge_hold in ec.h). The hold is armed when the battery reaches the limit on the adapter, and ended
// five points below it or when the adapter goes. It lasts a week, renewed hourly, so the battery does not fill
// while the machine is off, and it lapses by itself if the app never returns.
// No profile or EC version says which firmware has the hold. The EC's charge-voltage readings identify the
// family before anything is written, and each run's first hold is a two-minute one that the EC must be seen
// counting down. Firmware that does not count gets its registers back and no further writes.
// Why no hold can be armed, from reads alone. Empty when one can.
std::string Controller::charge_unavailable() {
    if (!features_.battery()) return "battery control is disabled";
    // Its charge-voltage readings are those of the firmware that has the hold, with the cell count kept
    // elsewhere, so they could pass the check below. 0x7F6 is an unrelated countdown there.
    if (session_.hardware.before_gpu_module()) return "this EC firmware has no charge hold";
    if (hold_ == Hold::unsupported) return charge_reason_;
    if (hold_ != Hold::unknown) return {};
    auto& ec = session_.transport();
    if ((ec.read(0x490) & 6) != 6) return "no working battery is detected";
    if (!charge_voltage(ec).recognized())
        return "the EC's charge-voltage readings do not match the firmware known to have a charge hold";
    // A hold armed by an earlier run is as expected as none. It does not replace the checks above: other
    // firmware could hold the same values there by chance.
    if (auto hold = read_hold(ec); !hold.ours() && !hold.idle())
        return "the EC's charge hold registers hold other values";
    return {};
}
// Battery telemetry with the charge limit: its setting, why it is unavailable, and the EC hold as it is now.
Json Controller::battery_status() {
    auto& ec = session_.transport();
    Json j = battery_telemetry(ec);
    if (session_.hardware.before_gpu_module()) return j; // The page has no Charge Limit section to fill.
    int limit = store_.settings().charge_limit;
    auto hold = read_hold(ec);
    auto why = charge_unavailable();
    bool held = why.empty() && hold.ours();
    j["chargeLimit"] = {{"percent", limit},
                        {"reason", why},
                        {"report", why.starts_with("the EC")}, // Worth an issue: firmware, not a missing battery.
                        {"resumePercent", limit - hold_band},
                        {"blocked", held},
                        {"minutesLeft", held ? hold.minutes : 0},
                        {"checking", hold_ == Hold::probing}};
    return j;
}
void Controller::charge_limit(ULONGLONG now) {
    int limit = store_.settings().charge_limit;
    if (limit >= 100 || hold_ == Hold::unsupported || !features_.battery() || now < charge_at_) return;
    charge_at_ = now + (hold_ == Hold::probing ? 5000 : 30000);
    auto note = [&](const std::string& text) { // A state is logged when it changes, not at every check.
        if (text != charge_note_) diagnostic_("[Charge limit] " + (charge_note_ = text));
    };
    auto percent = [](int n) { return std::to_string(n) + "%"; };
    try {
        // Nothing below writes until this run has recognized the firmware, whatever the hold registers read.
        if (hold_ == Hold::unknown)
            if (auto why = charge_unavailable(); !why.empty()) return note("Unavailable: " + why);
        auto& ec = session_.transport();
        int charge = ec.read(0x4AB);
        auto hold = read_hold(ec);
        bool held = hold.ours();
        // A hold exists only while the adapter is connected. One left armed on battery would keep a machine
        // that is plugged in again while asleep from charging, with the app frozen and unable to end it.
        bool adapter = ec.read(0x490) & 1;
        if (!adapter || (charge < limit && !(held && charge > limit - hold_band))) {
            if (held) {
                batch(charge_hold_writes(0));
                note(adapter ? "Battery at " + percent(charge) + ": charging to " + percent(limit)
                             : "On battery: charging is not blocked");
            }
            if (hold_ == Hold::probing) hold_ = Hold::unknown;
            return;
        }
        std::string blocked = "Battery at " + percent(charge) + ", limit " + percent(limit) + ": charging blocked";
        // A hold longer than the check's was extended by an earlier run, which saw it count.
        if (hold_ == Hold::unknown && held && hold.minutes > probe_minutes) hold_ = Hold::confirmed;
        switch (hold_) {
        case Hold::unknown:
            probe_restore_ = hold.target;
            probe_checks_ = 0;
            hold_ = Hold::probing;
            charge_at_ = now + 5000;
            batch(charge_hold_writes(probe_minutes));
            note(blocked + "; checking that the EC counts the hold down");
            break;
        case Hold::probing:
            if (hold.minutes == probe_minutes - 1) {
                hold_ = Hold::confirmed;
                batch(charge_hold_writes(hold_minutes));
                note("EC charge hold confirmed; charging resumes at " + percent(limit - hold_band));
            } else if (!hold.minutes)
                hold_ = Hold::unknown; // It ran out unseen, as across a sleep. The next check starts over.
            else if (hold.minutes != probe_minutes || hold.target != 100 || ++probe_checks_ >= 18) {
                hold_ = Hold::unsupported;
                charge_reason_ = "the EC did not count the charge hold down";
                auto restore = charge_hold_writes(0);
                restore.push_back({charge_hold::target, probe_restore_});
                batch(restore);
                note("Unavailable: " + charge_reason_ + "; its registers are restored");
            }
            break;
        case Hold::confirmed:
            if (hold.minutes >= hold_minutes - 60 && held) break;
            batch(charge_hold_writes(hold_minutes));
            if (!held) note(blocked + " until it falls to " + percent(limit - hold_band));
            break;
        case Hold::unsupported: break;
        }
    } catch (const std::exception& ex) {
        note(std::string("Check failed: ") + ex.what());
    }
}
void Controller::speed(bool enabled_value, int ms) {
    if (!features_.fan_control()) throw std::runtime_error("Fan control unavailable");
    batch({{session_.profile.reg("fanSwitchSpeed"), encoding::switch_speed(enabled_value, ms)}});
}
// EC power-limit bypass: the verified firmware skips its adaptive CPU-limit reduction and publishes the
// existing custom PL1/PL2/PL4 instead, but also runs the fans at full and changes protection outputs. Outside
// its normal running state the EC hangs with it set, so every power transition clears it first.
void Controller::bypass(bool on) {
    if (!on) {
        if (!clear_bypass("turned off"))
            throw std::runtime_error("EC power-limit bypass not cleared: " + bypass_status_);
        return;
    }
    if (!bypass_supported_)
        throw std::runtime_error("EC power-limit bypass is not available for this model and EC version");
    if (bypass_clearing_) throw std::runtime_error("The previous EC power-limit bypass has not been cleared");
    if (bypass_active_) return;
    auto& p = session_.profile;
    auto& ec = session_.transport();
    auto address = p.reg("ecBypass");
    auto value = uint8_t(hex(p.ec_bypass->value));
    if (!(ec.read(p.reg("acStatus")) & 1)) throw std::runtime_error("AC power is not connected");
    if (ec.read(p.reg("ecRunState")) != 1) throw std::runtime_error("The EC is not in its normal running state");
    if (ec.read(p.reg("ecBypassLimits")) != 0 || ec.read(address) != 0)
        throw std::runtime_error("EC bypass registers are not in their normal state");
    if (!(ec.read(0x741) & 1) || !(ec.read(0x727) & 0x40))
        throw std::runtime_error("Custom CPU control is not active (0x741 bit 0, 0x727 bit 6)");
    writes_started_ = true;
    bypass_active_ = true;
    try {
        session_.guard->write(address, value);
        if (ec.read(address) != value) throw std::runtime_error("EC power-limit bypass readback mismatch");
    } catch (...) {
        clear_bypass("turning on failed");
        throw;
    }
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    bypass_status_ = "Active";
    diagnostic_("[EC Bypass] " + hex_text(address, 3) + " = " + hex_text(value) +
                " verified; existing CPU limits apply within about 24 s; automatic sleep blocked");
}
// Returns false while the clear keeps failing; the tick retries it and batch() refuses normal writes.
bool Controller::clear_bypass(const std::string& reason) {
    if (!bypass_active_ && !bypass_clearing_) return true;
    auto address = session_.profile.reg("ecBypass");
    try {
        session_.guard->write(address, 0);
        if (session_.transport().read(address) != 0) throw std::runtime_error("readback mismatch");
    } catch (const std::exception& ex) {
        if (!bypass_clearing_)
            diagnostic_("[EC Bypass] Clearing failed (" + reason + "): " + ex.what() +
                        "; retrying every second, other EC writes refused");
        bypass_clearing_ = true;
        bypass_reason_ = reason;
        bypass_status_ = "NOT CLEARED (" + reason + "): " + ex.what();
        return false;
    }
    bypass_active_ = bypass_clearing_ = false;
    SetThreadExecutionState(ES_CONTINUOUS);
    bypass_status_ = "Off (" + reason + ")";
    diagnostic_("[EC Bypass] Cleared (" + reason + "); " + hex_text(address, 3) + " = 0x00 verified");
    return true;
}
void Controller::watch_bypass() {
    if (bypass_clearing_) {
        clear_bypass(bypass_reason_);
        return;
    }
    if (!bypass_active_) return;
    auto& p = session_.profile;
    auto& ec = session_.transport();
    std::string reason;
    if (thermal_->tripped())
        reason = "thermal failsafe trip";
    else
        try {
            auto current = ec.read(p.reg("ecBypass"));
            if (current == 0) {
                bypass_active_ = false;
                SetThreadExecutionState(ES_CONTINUOUS);
                bypass_status_ = "Off (cleared by the EC)";
                diagnostic_("[EC Bypass] The EC cleared it");
                return;
            }
            if (current != uint8_t(hex(p.ec_bypass->value)))
                reason = "unexpected EC value " + hex_text(current);
            else if (!(ec.read(p.reg("acStatus")) & 1))
                reason = "AC power lost";
            else if (ec.read(p.reg("ecRunState")) != 1)
                reason = "EC left its normal running state";
            else if (!(ec.read(0x741) & 1) || !(ec.read(0x727) & 0x40))
                reason = "custom CPU control lost";
        } catch (const std::exception& ex) {
            reason = std::string("EC read failed: ") + ex.what();
        }
    if (!reason.empty()) clear_bypass(reason);
}
// Host-reported liquid cooler connection (LCSE). Only bit 1 changes; the EC owns the OC level in bits 2-4.
void Controller::cooler_flag(bool connected) {
    if (!session_.hardware.liquid_cooling())
        throw std::runtime_error("The EC does not report liquid cooler support (0x7A4 bit 7)");
    batch({{0x7C7, uint8_t(connected ? 2 : 0), 2}});
    if (((session_.transport().read(0x7C7) & 2) != 0) != connected)
        throw std::runtime_error("Liquid cooler flag readback mismatch (0x7C7 bit 1)");
    cooler_flag_ = connected;
    diagnostic_(std::string("[Cooler flag] 0x7C7 bit 1 ") + (connected ? "set" : "cleared"));
}
// The EC clears the flag on power transitions; EC reinitialization writes it with the init byte.
void Controller::ensure_cooler_flag(const char* when) {
    if (!cooler_flag_) return;
    try {
        if (session_.transport().read(0x7C7) & 2) return;
        diagnostic_(std::string("Liquid cooler flag cleared by the EC; reapplying after ") + when);
        cooler_flag(true);
    } catch (const std::exception& ex) {
        diagnostic_(std::string("Liquid cooler flag not reapplied: ") + ex.what());
    }
}
// AC auto boot: with 0x726 bit 3 set, the EC powers the machine on when a power source is attached. No EC byte
// announces it, so it is offered by baseboard name (EcSession::ac_auto_boot). The bit is plain state on the firmware
// read, so it is read back here; the guard cannot verify this byte, whose other bits the EC changes.
void Controller::auto_boot(bool enabled) {
    using namespace ac_auto_boot;
    if (!session_.ac_auto_boot) throw std::runtime_error("AC auto boot is not known to work on this board");
    batch({{address, uint8_t(enabled ? bit : 0), bit}});
    if (((session_.transport().read(address) & bit) != 0) != enabled)
        throw std::runtime_error("AC auto boot readback mismatch (0x726 bit 3)");
    diagnostic_(std::string("[AC auto boot] 0x726 bit 3 ") + (enabled ? "set" : "cleared"));
}
// The setting keeps the bit set. Firmware stores the bit itself, but Intel EC 77.0 only when it shuts the machine off
// on battery, so an EC that lost all power can start without it. A bit set elsewhere is never cleared here.
void Controller::ensure_auto_boot(const char* when) {
    if (!session_.ac_auto_boot) return;
    try {
        bool set = (session_.transport().read(ac_auto_boot::address) & ac_auto_boot::bit) != 0,
             wanted = store_.settings().ac_auto_boot;
        diagnostic_(std::string("[AC auto boot] At ") + when + ": 0x726 bit 3 " + (set ? "set" : "clear") +
                    ", setting " + (wanted ? "on" : "off"));
        if (wanted && !set) auto_boot(true);
    } catch (const std::exception& ex) {
        diagnostic_(std::string("[AC auto boot] Not checked at ") + when + ": " + ex.what());
    }
}
void Controller::fans(const FanSettings& f) {
    auto& p = session_.profile;
    if (!features_.fan_control()) throw std::runtime_error("Fan control unavailable");
    if (!curves_supported()) throw std::runtime_error("Fan curve format unsupported");
    if (!f.cpu_curve || (p.fan_table.has_gpu && !f.gpu_curve)) throw std::runtime_error("Fan curves are null");
    auto c = active_curve(*f.cpu_curve, p.fan_table.entries);
    std::optional<Curve> g;
    if (p.fan_table.has_gpu) g = active_curve(*f.gpu_curve, p.fan_table.entries);
    auto w =
        fan_curve_writes(p, c, g, f.curve, latch_mask_); // Preflight even linked intent before changing live state.
    for (auto x : w) session_.guard->admit(x.address);
    linked_ = false;
    last_duty_ = -1;
    fan_intent_ = f;
    fan_intent_.cpu_curve = c;
    if (g) fan_intent_.gpu_curve = g;
    fan_review_required_ = false;
    fan_application_ = FanApplication::unapplied;
    fan_intent_.curve = f.curve && p.fan_table.has_gpu; // As written: the bit stays clear without a GPU curve.
    // Source single-fan UI has no linked controller; a saved linked flag cannot create one.
    fan_intent_.linked = f.linked && p.fan_table.has_gpu && p.fan_table.entries >= 10;
    if (fan_intent_.linked) {
        link(temperature("cpuTemp"), temperature("gpuTemp"));
        linked_ = true;
    } else {
        try {
            batch(w);
            fan_application_ = FanApplication::applied;
        } catch (...) {
            fan_application_ = FanApplication::partial;
            throw;
        }
    }
}
void Controller::link(std::optional<int> c, std::optional<int> g) {
    if (!c || !g || *c <= 0 || *g <= 0 || *c >= 128 || *g >= 128)
        throw std::runtime_error("Linked temperatures unavailable; retaining EC safety ramps");
    int cpu_duty = curve_duty(*fan_intent_.cpu_curve, *c), gpu_duty = curve_duty(*fan_intent_.gpu_curve, *g),
        duty = std::max(cpu_duty, gpu_duty);
    int cr = ramp_start(*c), gr = ramp_start(*g);
    auto ramp = [](int start) { return start < 10 ? fixed_temps[start] : 0; };
    linked_status_ = {{"duty", duty},  {"cpuTemp", *c},       {"cpuDuty", cpu_duty}, {"cpuRamp", ramp(cr)},
                      {"gpuTemp", *g}, {"gpuDuty", gpu_duty}, {"gpuRamp", ramp(gr)}};
    if (custom_off_) return; // The EC ignores the table; watch_custom resets last_duty_ when the bit returns.
    if (last_duty_ >= 0 && cr <= last_cpu_ramp_ && gr <= last_gpu_ramp_ &&
        (std::abs(duty - last_duty_) < 2 || (duty <= 7 && last_duty_ <= 7)))
        return;
    last_duty_ = -1;
    auto cpu = linked_curve(duty, cr), gpu = linked_curve(duty, gr);
    try {
        batch(fan_curve_writes(session_.profile, cpu, gpu, true, latch_mask_));
        fan_application_ = FanApplication::applied;
    } catch (...) {
        fan_application_ = FanApplication::partial;
        throw;
    }
    last_duty_ = duty;
    last_cpu_ramp_ = cr;
    last_gpu_ramp_ = gr;
}
UserProfile Controller::capture(int slot) {
    if (thermal_->tripped()) throw std::runtime_error("Reset thermal protection before saving normal profile settings");
    if (curves_supported() && fan_review_required_)
        throw std::runtime_error("Review and Apply the editable fallback fan curves before saving a profile");
    UserProfile profile;
    profile.project_id = session_.profile.project_id;
    profile.saved_at = timestamp_now();
    // A group whose feature is unavailable has nothing to read and is saved as null.
    profile.cpu = features_.cpu_power() ? std::optional(cpu()) : std::nullopt;
    profile.gpu = features_.gpu_power() ? std::optional(gpu(true)) : std::nullopt;
    if (profile.gpu && nvidia_) {
        if (gpu_driver_uncertain_) throw std::runtime_error(nvidia_error_);
        nv::Currents c;
        nvidia_work([&] { c = nvidia_->currents(); });
        auto& g = *profile.gpu;
        g.nvvdd_ma = c.nv.current;
        if (c.ms) g.msvdd_ma = c.ms->current;
        if (c.input) g.board_input_ma = c.input->current;
        const auto& l = limits_.tgp;
        g.bios_override_enabled =
            gpu_unlocked_ &&
            (g.tgp < l.min || g.tgp > l.max || g.total() > nvidia_->stock_watts() || c.nv.current > c.nv.stock_max ||
             (c.ms && c.ms->current > c.ms->stock_max) || (c.input && c.input->current > c.input->stock_max));
    }
    // The target as last read or written; never read, it is saved as null and loading leaves the driver's.
    if (profile.gpu && temp_target_) profile.gpu->temp_target = temp_target_->current;
    // The V/F curve this run last wrote, or else the one found on the GPU; with neither, the slot keeps its own
    // (below).
    if (auto& vf = vf_curve_ ? vf_curve_ : vf_found_; profile.gpu && vf)
        profile.gpu->vf_curve = {{"curve", nv::vf::to_json(*vf)}, {"tune", vf_tune_}};
    profile.protection = thermal_->settings();
    profile.fan.reset();
    if (features_.fan_control()) {
        profile.fan = fan_intent_;
        profile.fan->boost = (read("fanControlMode") & session_.profile.bitfields.at("fanBoost").get_mask()) != 0;
        profile.fan->curve =
            (read("fanCurveEnable") & 128) != 0 && (session_.transport().read(0x7C6) & latch_mask_) == 4;
        profile.fan->linked = linked_;
        auto [en, ms] = encoding::decode_switch_speed(read("fanSwitchSpeed"));
        profile.fan->switch_enabled = en;
        profile.fan->switch_ms = ms;
        // A curve this model does not use is saved with no active points, which no load can apply.
        const auto& table = session_.profile.fan_table;
        Curve unused;
        unused.temp_up.assign(table.entries, table.padding_temp);
        unused.temp_down = unused.temp_up;
        unused.duty.assign(unused.temp_up.size(), 0);
        if (!unused.temp_up.empty()) unused.temp_up[0] = unused.temp_down[0] = 0;
        bool curves = curves_supported();
        profile.fan->cpu_curve = curves ? saved_curve(*fan_intent_.cpu_curve, table) : unused;
        profile.fan->gpu_curve = curves && table.has_gpu ? saved_curve(*fan_intent_.gpu_curve, table) : unused;
    }
    profile.battery.reset();
    if (features_.battery()) profile.battery = BatterySettings{encoding::decode_battery(read("batteryMode"))};
    profile.liquid_cooler_connected = cooler_flag_;
    // Unavailable owners must not discard target-slot peripheral intent. An unreadable
    // existing slot refuses capture rather than being silently replaced with defaults.
    if (auto previous = store_.load(slot)) {
        profile.lighting = previous->lighting;
        profile.cooler = previous->cooler;
        if (profile.gpu && !vf_curve_ && !vf_found_ && previous->gpu) profile.gpu->vf_curve = previous->gpu->vf_curve;
        if (profile.gpu && dgpu_absent_) keep_driver_settings(*profile.gpu, previous->gpu);
        profile.disconnect_dgpu = previous->disconnect_dgpu;
    } else {
        auto lighting = store_.load_lighting();
        if (!lighting.logo || !lighting.keyboard || !lighting.light_bar)
            throw std::runtime_error("Cannot capture explicit-null saved lighting zones as off defaults");
        if (lighting.logo) profile.lighting->logo = *lighting.logo;
        if (lighting.keyboard) profile.lighting->keyboard = *lighting.keyboard;
        if (lighting.light_bar) profile.lighting->light_bar = *lighting.light_bar;
        profile.lighting->idle_seconds = lighting.idle_seconds;
        if (profile.gpu && dgpu_absent_) keep_driver_settings(*profile.gpu, {});
    }
    if (lighting_ && (peripheral_hardware_ || lighting_send_)) {
        if (!profile.lighting) profile.lighting = LightingSettings{};
        lighting_->capture(*profile.lighting);
    }
    if (dimming_) {
        if (!profile.lighting) profile.lighting = LightingSettings{};
        profile.lighting->local_dimming = *dimming_;
    }
    if (dgpu_switch_) profile.disconnect_dgpu = dgpu_disconnect_;
    if (cooler_) profile.cooler = cooler_->intent(); // Requested settings, never GATT readback.
    if (thermal_->tripped())
        throw std::runtime_error("Thermal protection tripped during capture; normal slot was not overwritten");
    return profile;
}
void Controller::recover_settings() {
    reapply_ = false;
    forget_button();
    thermal_->enforce();
    if (lighting_) lighting_->restore_ec_bar();
    int slot = active_slot_ ? active_slot_ : store_.settings().last_slot;
    if (slot) {
        diagnostic_("Re-applying slot " + std::to_string(slot));
        load_slot(slot, false, true);
        return;
    }
    if (curves_supported() && !read_fans(session_.transport(), session_.profile.fan_table).valid()) {
        if (!fan_review_required_ && fan_intent_.cpu_curve && !fan_intent_.cpu_curve->temp_up.empty()) {
            fans(fan_intent_);
            diagnostic_("EC fan table invalid after re-activation; rewrote the editor curves");
        } else {
            batch({{session_.profile.reg("fanCurveEnable"), 0, 128}});
            diagnostic_(
                "EC fan table invalid after re-activation and no reviewed curves; custom fan curve mode disabled");
        }
    }
}
// True when it re-initialized the EC.
bool Controller::watchdog(ULONGLONG now) {
    if (now < watchdog_) return false;
    watchdog_ = now + 30000;
    bool recovered = false;
    try {
        recovered = recover("watchdog");
    } catch (const std::exception& ex) {
        diagnostic_(ex.what());
    }
    ensure_cooler_flag("watchdog check");
    return recovered;
}
// A re-initialized EC has lost the holds, and recover_settings waits for the device operation. With the driver
// free they are enforced as usual. With it busy the GPU hold cannot verify, and an enforcement would report
// protection lost, so the EC requests are only written; recover_settings verifies them afterwards.
void Controller::rewrite_holds() {
    if (!nvidia_busy_) return thermal_->enforce();
    for (int action : {Gpu, Fan, Cpu})
        if (thermal_->holds(action)) try {
                emergency(action);
            } catch (const std::exception& ex) {
                diagnostic_(std::string("[Thermal] Hold rewritten after EC re-activation, unverified: ") + ex.what());
            }
}
void Controller::sample_thermal(Sensors& shared, bool defer_maintenance) {
    if (!thermal_->monitoring() && (!linked_ || custom_off_)) return;
    shared.gpu_temp = temperature("gpuTemp").value_or(0);
    thermal_->sample(shared.gpu_temp, defer_maintenance);
}
void Controller::poll_battery(ULONGLONG now) {
    if (!visible_ || !battery_page_ || !features_.battery() || now < battery_at_) return;
    battery_at_ = now + 2000;
    try {
        battery_sample_ = battery_status();
    } catch (const std::exception&) {
        // Source telemetry is best effort.
    }
}
std::optional<Sensors> Controller::telemetry(ULONGLONG now, const Sensors& shared) {
    bool subscribed = thermal_->monitoring() || linked_;
    if (monitor_stopped_ && !subscribed) {
        if (now < restart_at_) return {};
        monitor_stopped_ = false;
        telemetry_failures_ = 0;
    }
    try {
        auto detail = !visible_       ? Detail::rpm
                      : ui_page_ == 6 ? Detail::full
                      : ui_page_ == 1 ? Detail::temperatures
                                      : Detail::monitor;
        auto s = read_sensors(session_.transport(), session_.profile, detail, shared);
        if (detail == Detail::full) {
            input_volts_ = s.input_volts;
            s.smoothed_watts = input_power_.value();
        }
        telemetry_failures_ = 0;
        monitor_stopped_ = false;
        return s;
    } catch (const std::exception& ex) {
        ++telemetry_failures_;
        if (telemetry_failures_ <= 5 || telemetry_failures_ % 60 == 0)
            diagnostic_(std::string("EC telemetry failed: ") + ex.what());
        if (telemetry_failures_ >= 5 && !subscribed) {
            monitor_stopped_ = true;
            restart_at_ = now + 60000;
        }
        return {};
    }
}
unsigned Controller::input_power_poll(ULONGLONG now) {
    auto& ec = session_.transport();
    std::array bytes{ec.read(0x449), ec.read(0x701)};
    auto elapsed = now - input_power_at_;
    // A changed byte is a new EC update. At a steady load both can repeat, so 130 ms without a change counts as one.
    if (input_power_bytes_ && bytes == *input_power_bytes_ && elapsed < 130) return 20;
    if (input_volts_)
        input_power_.add(bytes[0] / 10.0 * *input_volts_,
                         input_power_bytes_ ? std::max(1.0, std::round(elapsed / 100.0)) * 0.1 : 0.1);
    input_power_bytes_ = bytes;
    input_power_at_ = now;
    return 90;
}
void Controller::input_power_stop() {
    input_power_.reset();
    input_power_bytes_.reset();
}
std::optional<Sensors> Controller::tick(ULONGLONG now) {
    watch_bypass();
    if (resume_at_ && now >= resume_at_) {
        resume_at_ = 0;
        watchdog_ = now + 30000;
        try {
            if (!recover("resume")) thermal_->enforce();
        } catch (const std::exception& ex) {
            diagnostic_(ex.what());
        }
        ensure_cooler_flag("resume");
    }
    watchdog(now);
    Sensors shared;
    sample_thermal(shared, false);
    if (lighting_) lighting_->tick(now);
    if (reapply_) try {
            recover_settings();
        } catch (const std::exception& ex) {
            diagnostic_(std::string("Recovery not applied: ") + ex.what());
        }
    if (optimus_at_ && now >= optimus_at_) {
        optimus_at_ = 0;
        // Some resumes run the BIOS code that sets the display-mode byte back to 3. The running driver keeps what it
        // read at its start, so the byte is only put back for the driver's next start.
        if (optimus_reason_.empty() && store_.settings().advanced_optimus) try {
                std::string log = "[Advanced Optimus] After resume:";
                if (session_.transport().read_memory(dpmf_) == optimus::hybrid && optimus_byte(log)) diagnostic_(log);
            } catch (const std::exception& ex) {
                optimus_note_ = ex.what();
                diagnostic_(std::string("[Advanced Optimus] After resume: ") + ex.what());
            }
    }
    if (display_service_at_ && now >= display_service_at_) {
        display_service_at_ = 0;
        try {
            optimus_platform_->start_display_service();
            diagnostic_("[Display] NVIDIA display service started again");
        } catch (const std::exception& ex) {
            diagnostic_(std::string("[Display] ") + ex.what());
        }
    }
    if (gpu_check_at_ && now >= gpu_check_at_) {
        gpu_check_at_ = 0;
        try {
            check_gpu();
        } catch (const std::exception& ex) {
            diagnostic_(std::string("NVIDIA delayed check failed: ") + ex.what());
        }
        thermal_->enforce(true);
    }
    if (button_show_) refresh_button(now);
    tick_dgpu(now);
    poll_battery(now);
    charge_limit(now);
    if (linked_ && !custom_off_) {
        shared.cpu_temp = temperature("cpuTemp").value_or(0);
        try {
            link(shared.cpu_temp, shared.gpu_temp);
            linked_error_.clear();
        } catch (const std::exception& ex) {
            if (linked_error_.empty()) diagnostic_(ex.what());
            linked_error_ = ex.what();
        }
    }
    return telemetry(now, shared);
}
// All that runs while a device operation is in flight on the helper thread: safety and telemetry. The resume
// settle, hold re-verification, slot re-apply, delayed GPU check and linked fans wait for tick(), because they
// write normal settings or need the device that is busy. A new trip still writes its EC holds from here.
std::optional<Sensors> Controller::wait_tick(ULONGLONG now) {
    watch_bypass();
    if (watchdog(now)) rewrite_holds();
    Sensors shared;
    sample_thermal(shared, true);
    if (lighting_) lighting_->tick(now);
    poll_battery(now);
    return telemetry(now, shared);
}
std::optional<Json> Controller::take_battery() { return std::exchange(battery_sample_, {}); }
ControlResult Controller::execute(const ControlCommand& command) {
    auto handle = [&] { return std::visit([&](const auto& c) { return run(c); }, command); };
    ControlResult result;
    // Lifecycle notifications may pass the exclusive NVIDIA wait. They and page reads skip the shared bookkeeping
    // below, so they do not reset the pending command's partial-application accounting.
    if (command_traits(command).notification)
        result = handle();
    else if (std::holds_alternative<UiRead>(command))
        try {
            result = handle();
        } catch (const std::exception& ex) {
            // A failed tab read must not end the worker, which also runs the thermal failsafe.
            result = {1, std::string("Read failed: ") + ex.what()};
            diagnostic_(result.text);
        }
    else {
        writes_started_ = false;
        application_completed_ = false;
        bool was_tripped = thermal_->tripped();
        Raised wake(nv::Api::wake);
        try {
            result = handle();
            thermal_->enforce(true);
        } catch (const std::exception& ex) {
            result.code = 1;
            result.partial = writes_started_;
            result.text = (writes_started_ ? "Partial application possible: " : "") + std::string(ex.what());
            if (dynamic_cast<const SlotSelectionSaveError*>(&ex)) {
                result.slot_committed = true;
                result.partial = true;
            }
            if (std::holds_alternative<SlotLoad>(command) && application_completed_) result.applied = true;
            if (std::holds_alternative<DefaultsApply>(command))
                result.text = "Defaults not fully completed: " + result.text;
            std::string_view name = std::visit([](const auto& c) { return typeid(c).name(); }, command);
            if (name.starts_with("struct mech::")) name.remove_prefix(13);
            diagnostic_("Controller command not completed (" + std::string(name) + "): " + result.text);
            // The command may have overwritten a hold, or a trip during its wait left one unverified.
            if (thermal_->tripped() && (writes_started_ || !was_tripped)) thermal_->enforce();
        }
    }
    if (result.text.empty())
        result.text = result.applied && thermal_->tripped()
                          ? "Completed with current thermal holds; normal held settings were not applied"
                          : "Completed";
    result.active_slot = active_slot_;
    result.fan_application = fan_application_;
    result.fan_review_required = fan_review_required_;
    result.linked = linked_;
    return result;
}
ControlResult Controller::run(const Visibility& c) {
    visible_ = c.visible;
    battery_at_ = GetTickCount64() + 2000;
    budget_at_ = 0;
    if (c.visible) {
        monitor_stopped_ = false;
        telemetry_failures_ = 0;
    } else
        battery_sample_.reset();
    return {};
}
ControlResult Controller::run(const BatteryPage& c) {
    battery_page_ = c.active;
    battery_at_ = GetTickCount64() + 2000;
    if (!c.active) battery_sample_.reset();
    return {};
}
ControlResult Controller::run(const UiPage& c) {
    ui_page_ = c.page;
    budget_at_ = 0;
    return {};
}
ControlResult Controller::run(const UiRead& c) {
    Json data = Json::object();
    if (c.page == 4 || c.page == 7) data = *execute(PeripheralRead{}).peripherals; // Lighting, Display
    if (c.page == 3 && features_.battery()) try {
            data["battery"] = battery_status();
        } catch (const std::exception& e) {
            data["batteryError"] = e.what();
        }
    if (c.page == 5) {
        data["coolerAvailable"] = bool(cooler_);
        if (cooler_) {
            data["cooler"] = cooler_->snapshot();
            if (data["cooler"]["bluetoothAvailable"].is_null()) cooler_->request({CoolerAction::availability});
        }
    }
    data["ui"] = presentation(true, false, c.page);
    return {.peripherals = std::move(data)};
}
ControlResult Controller::run(const AcEvent& c) {
    if (!c.on_ac) clear_bypass("AC power lost");
    charge_at_ = 0;                               // The charge hold follows the adapter.
    if (!c.on_ac) charge_limit(GetTickCount64()); // Now: on battery Windows may freeze the app in standby.
    if (on_ac_ != c.on_ac) {
        on_ac_ = c.on_ac;
        gpu_check_at_ = GetTickCount64() + 5000;
        watchdog_ = std::min(watchdog_, GetTickCount64() + 3000); // Its check of 0x727 bit 6 (watch_custom).
    }
    return {};
}
ControlResult Controller::run(const PowerTransition& c) {
    // A short Modern Standby sends no Resume, only display off and on. The keyboard can come back from it dark, and the
    // BIOS shows Custom's color on the performance button.
    if (c.kind == PowerTransition::display_on) {
        if (!std::exchange(display_off_, false)) return {}; // It was only dimmed.
        forget_button();
        button_at_ = GetTickCount64() + 3000;
        if (lighting_) lighting_->display_on(GetTickCount64());
        return {};
    }
    if (c.kind == PowerTransition::display_off) display_off_ = true;
    if (c.kind == PowerTransition::suspend && lighting_) lighting_->sync(); // Resume restores the saved intent.
    // The color stays until the next mode change, which the BIOS then shows as usual.
    if (c.kind == PowerTransition::shutdown && button_show_) try {
            session_.guard->button_light_hold(false);
        } catch (const std::exception& ex) {
            diagnostic_(std::string("[Button light] ") + ex.what());
        }
    if (clear_bypass(c.kind == PowerTransition::display_off ? "display off"
                     : c.kind == PowerTransition::suspend   ? "sleep"
                                                            : "exit or Windows shutdown"))
        return {};
    return {1, bypass_status_};
}
ControlResult Controller::run(const Resume&) {
    clear_bypass("resume");
    thermal_->invalidate();
    ++epoch_;
    fan_application_ = FanApplication::unapplied;
    resume_at_ = GetTickCount64() + 3000;
    watchdog_ = resume_at_;
    gpu_check_at_ = GetTickCount64() + 8000;
    optimus_at_ = GetTickCount64() + 6000;
    forget_button(); // Waking shows Custom's color.
    if (dgpu_switch_) dgpu_at_ = GetTickCount64() + 10000; // Hibernation can bring the GPU back.
    if (lighting_) lighting_->resume(GetTickCount64());
    return {};
}
ControlResult Controller::run(const CpuApply& c) {
    if (!features_.cpu_power()) throw std::runtime_error("CPU control unavailable");
    auto w = cpu_writes(session_.profile, c.settings);
    explicit_apply([&] {
        log_cpu(w);
        batch(w);
    });
    return {.applied = true};
}
ControlResult Controller::run(const GpuApply& c) {
    if (!features_.gpu_power()) throw std::runtime_error("GPU control unavailable");
    std::vector<EcWrite> cpu;
    if (c.cpu) {
        if (!features_.cpu_power()) throw std::runtime_error("CPU control unavailable");
        cpu = cpu_writes(session_.profile, *c.cpu);
    }
    const auto& g = c.settings;
    if (c.power) gpu_plan(g);
    // Thermal sampling continues during NVIDIA work; a
    // CPU hold latched there outranks the prepared writes.
    auto cpu_apply = [&] {
        if (!cpu.empty() && !thermal_->holds(Cpu)) {
            log_cpu(cpu);
            batch(cpu);
        }
    };
    if (c.restart_confirmed) {
        auto plan = plan_gpu(g, false);
        explicit_apply([&] {
            configure_gpu(plan);
            cpu_apply();
            if (c.power) apply_gpu(g);
            if (g.temp_target) apply_temp_target(*g.temp_target); // After the GPU restart, which resets it.
        });
    } else {
        validate_currents(g);
        explicit_apply([&] {
            // First, so a target outside the driver's range is refused before any other write.
            if (g.temp_target) apply_temp_target(*g.temp_target);
            if (g.nvvdd_ma || g.msvdd_ma || g.board_input_ma)
                nvidia_work([&] { nvidia_->configure(gpu_unlocked_, g, false); });
            cpu_apply();
            if (c.power) apply_gpu(g);
        });
    }
    return {.applied = true};
}
ControlResult Controller::run(const UiPreflight& c) {
    if (c.cpu && features_.cpu_power()) cpu_writes(session_.profile, *c.cpu);
    std::optional<UserProfile> profile;
    if (c.slot) {
        profile = store_.load(c.slot);
        if (!profile) throw std::runtime_error("Requested slot is missing");
    }
    auto g = profile ? profile->gpu : c.gpu;
    if (!profile && !g) throw std::runtime_error("GPU intent unavailable");
    auto value = !features_.gpu_power() ? nv::ProfilePlan{} : profile ? plan(*profile, false) : plan_gpu(*g, false);
    return {.peripherals = Json{{"plan",
                                 {{"restart", value.restart},
                                  {"unlock", value.unlock},
                                  {"wasUnlocked", gpu_unlocked_},
                                  {"slot", c.slot},
                                  {"gpu", nullable(g)},
                                  {"stockWatts", nvidia_ ? nvidia_->stock_watts() : 0}}}}};
}
ControlResult Controller::run(const EcBypassApply& c) {
    if (c.enabled)
        explicit_apply([&] { bypass(true); });
    else
        bypass(false);
    return {.text = c.enabled ? "EC power-limit bypass on (not saved)" : "EC power-limit bypass off", .applied = true};
}
ControlResult Controller::run(const CoolerFlag& c) {
    cooler_flag(c.connected);
    return {.applied = true};
}
ControlResult Controller::run(const FanBoost& c) {
    if (!c.enabled) {
        thermal_->check_before_apply();
        if (thermal_->holds(Fan)) throw std::runtime_error("Fan boost is held by thermal protection");
    }
    boost(c.enabled);
    return {.applied = true};
}
ControlResult Controller::run(const FanMaster& c) {
    if (!features_.fan_control()) throw std::runtime_error("Fan control unavailable");
    auto& p = session_.profile;
    auto mask = p.bitfields.at("fanCurveEnable").get_mask();
    batch({{p.reg("fanCurveEnable"), uint8_t(c.enabled ? mask : 0), mask}});
    fan_intent_.curve = c.enabled;
    return {.applied = true};
}
ControlResult Controller::run(const FanEdit& c) {
    if (!linked_ || !curves_supported()) throw std::runtime_error("Linked editor is not active");
    if (!c.settings.cpu_curve || !c.settings.gpu_curve) throw std::runtime_error("Linked editor curves are null");
    auto entries = session_.profile.fan_table.entries;
    auto cpu = active_curve(*c.settings.cpu_curve, entries), gpu = active_curve(*c.settings.gpu_curve, entries);
    fan_intent_.cpu_curve = std::move(cpu);
    fan_intent_.gpu_curve = std::move(gpu);
    fan_application_ = FanApplication::unapplied;
    return {};
}
ControlResult Controller::run(const FanRead&) {
    if (linked_) throw std::runtime_error("Disable linked fans before reading EC tables");
    if (curves_supported()) {
        auto& table = session_.profile.fan_table;
        auto snapshot = read_fans(session_.transport(), table);
        if (!snapshot.valid()) throw std::runtime_error("Current EC fan table is invalid; editor unchanged");
        auto cpu = active_curve(snapshot.cpu, table.entries);
        std::optional<Curve> gpu;
        if (table.has_gpu) gpu = active_curve(snapshot.gpu, table.entries);
        fan_intent_.cpu_curve = std::move(cpu);
        if (gpu) fan_intent_.gpu_curve = std::move(gpu);
        fan_intent_.curve = snapshot.custom_mode(latch_mask_);
    }
    return {.peripherals = Json{{"ui", presentation(true, false, 1)}}};
}
ControlResult Controller::run(const FanApply& c) {
    fans(c.settings);
    return {.applied = true};
}
ControlResult Controller::run(const BatteryApply& c) {
    battery(c.mode);
    return {.applied = true};
}
ControlResult Controller::run(const ChargeLimitApply& c) {
    if (c.percent < 100)
        if (auto why = charge_unavailable(); !why.empty()) throw std::runtime_error("Charge limit unavailable: " + why);
    store_.set_charge_limit(c.percent);
    charge_at_ = 0; // The next tick acts on it.
    if (c.percent < 100)
        return {.text = "Charge limit " + std::to_string(c.percent) + "%: charging stops there and resumes at " +
                        std::to_string(c.percent - hold_band) + "%",
                .applied = true};
    if (charge_unavailable().empty() && read_hold(session_.transport()).ours()) batch(charge_hold_writes(0));
    if (!charge_note_.empty()) diagnostic_("[Charge limit] " + (charge_note_ = "Off"));
    return {.text = "Charge limit off", .applied = true};
}
ControlResult Controller::run(const AcAutoBootApply& c) {
    auto_boot(c.enabled); // The EC first: the setting never claims a bit the EC refused.
    store_.set_ac_auto_boot(c.enabled);
    return {.text = c.enabled ? "The laptop turns on when power is connected"
                              : "The laptop stays off when power is connected",
            .applied = true};
}
ControlResult Controller::run(const GpuKeepAwakeApply& c) {
    store_.set_gpu_keep_awake(c.enabled); // The UI runs it; see GpuKeepAwake.
    return {.text = c.enabled ? "GPU keep-awake on" : "GPU keep-awake off", .applied = true};
}
ControlResult Controller::run(const UpdateCheckApply& c) {
    store_.set_update_check(c.enabled);
    return {.text = c.enabled ? "Update checks on" : "Update checks off", .applied = true};
}
ControlResult Controller::run(const VoltageOffsetApply& c) {
    if (!voltage_.unavailable.empty())
        throw std::runtime_error("CPU core voltage offset unavailable: " + voltage_.unavailable);
    try {
        voltage_ = store_voltage_offset(read_uniwill_variable(), c.millivolts);
    } catch (...) {
        voltage_ = voltage_offset(read_uniwill_variable()); // What the BIOS holds now, whatever became of the write.
        throw;
    }
    voltage_note_.clear();
    diagnostic_("[Voltage offset] BIOS request set to " + std::to_string(-c.millivolts) + " mV");
    return {.text = "CPU core voltage offset " + std::to_string(-c.millivolts) +
                    " mV stored in the BIOS; it takes effect after two restarts",
            .applied = true};
}
ControlResult Controller::run(const SwitchApply& c) {
    speed(c.enabled, c.milliseconds);
    return {.applied = true};
}
ControlResult Controller::run(const LightingApply& c) {
    if (!lighting_) throw std::runtime_error("Lighting owner unavailable");
    if (c.zone == 3 && !features_.lighting())
        throw std::runtime_error("Logo control is disabled: " + session_.validation.disabled.at("lighting"));
    if (!lighting_->available(c.zone)) throw std::runtime_error("HID lighting zone unavailable");
    writes_started_ = true;
    lighting_->change(c.zone, c.settings, c.flash, c.color_only);
    return {.text = "Lighting applied; intent updated, persistence failures are logged", .applied = true};
}
ControlResult Controller::run(const KeyboardBrightness& c) {
    if (!lighting_) return {};
    writes_started_ = true;
    return {.applied = lighting_->brightness_key(c.event, GetTickCount64())};
}
ControlResult Controller::run(const LightingIdle& c) {
    if (!lighting_) throw std::runtime_error("Lighting owner unavailable");
    lighting_->idle(c.seconds);
    store_.save_lighting(lighting_->intent());
    return {.text = "Lighting idle intent updated; persistence failures are logged"};
}
ControlResult Controller::run(const ButtonLinkApply& c) {
    store_.set_button_link(c.enabled); // The next tick shows it.
    return {.text = c.enabled ? "Button color linked to the profile" : "Button color not linked", .applied = true};
}
ControlResult Controller::run(const DimmingApply& c) {
    dimming(c.enabled);
    return {.applied = true};
}
ControlResult Controller::run(const PeripheralRead& c) {
    Json j = {{"dimmingAvailable", dimming_available_}, {"coolerAvailable", bool(cooler_)}};
    if (lighting_) {
        lighting_->sync();
        j["lightingIntent"] = lighting_->intent();
        j["zones"] = {lighting_->available(0), lighting_->available(2), lighting_->available(3)};
        if (features_.lighting()) try {
                j["logo"] = lighting_->logo();
            } catch (const std::exception& e) {
                j["logoError"] = e.what();
            }
    }
    if (peripheral_hardware_ && !panel_oled_ && !dimming_available_)
        run_blocking_([&] { dimming_available_ = local_dimming_available(); });
    j["dimmingAvailable"] = dimming_available_;
    if (dimming_available_ && dimming_) j["localDimming"] = *dimming_;
    if (cooler_) j["cooler"] = cooler_->snapshot();
    if (c.battery && features_.battery()) try {
            j["battery"] = battery_status();
        } catch (const std::exception& e) {
            j["batteryError"] = e.what();
        }
    return {.peripherals = std::move(j)};
}
ControlResult Controller::run(const CoolerRequest& c) {
    if (!cooler_) throw std::runtime_error("Model/runtime cooler support unavailable");
    cooler_->request(c);
    return {.text = "Cooler request queued; hardware completion is asynchronous"};
}
ControlResult Controller::run(const ProtectionApply& c) {
    thermal_->configure(c.settings);
    thermal_->check_before_apply();
    return {.applied = true};
}
ControlResult Controller::run(const SlotLoad& c) {
    load_slot(c.slot, c.deliberate);
    std::string text = thermal_->tripped()
                           ? "Profile applied with thermal-held substitutions; normal held power intent was not applied"
                           : "Profile applied; peripheral errors are log-only, BLE completion is asynchronous";
    if (!gpu_notice_.empty()) text += "; " + gpu_notice_;
    if (auto unsaved = unsaved_groups(*saved_profile_); !unsaved.empty())
        text += "; not saved in this profile, left unchanged: " + unsaved;
    return {.text = text, .applied = true, .saved = c.deliberate};
}
ControlResult Controller::run(const SlotSave& c) {
    auto& table = session_.profile.fan_table;
    int slot = c.slot ? c.slot : 1;
    auto profile = capture(slot);
    if (c.editor_fan && curves_supported()) {
        if (!c.editor_fan->cpu_curve || (table.has_gpu && !c.editor_fan->gpu_curve))
            throw std::runtime_error("Editor fan curves are null");
        profile.fan->cpu_curve = saved_curve(*c.editor_fan->cpu_curve, table);
        if (table.has_gpu) profile.fan->gpu_curve = saved_curve(*c.editor_fan->gpu_curve, table);
        profile.fan->linked = c.editor_fan->linked && table.has_gpu && table.entries >= 10;
    }
    if (c.editor_cooler && cooler_) profile.cooler = *c.editor_cooler;
    profile.name = store_.settings().names.at(slot - 1);
    store_.save(slot, profile);
    saved_profile_ = profile;
    active_slot_ = slot;
    diagnostic_("Saved settings to slot " + std::to_string(slot));
    return {
        .text =
            "Settings saved; peripheral reads are best effort, failures are logged; unavailable target intent preserved",
        .saved = true,
        .slot_committed = true};
}
ControlResult Controller::run(const SlotRename& c) {
    store_.rename(c.slot, c.name);
    return {.saved = true};
}
ControlResult Controller::run(const SlotClear& c) {
    store_.clear(c.slot);
    if (active_slot_ == c.slot) {
        active_slot_ = 0;
        saved_profile_.reset();
    }
    diagnostic_("Cleared slot " + std::to_string(c.slot));
    return {.saved = true};
}
ControlResult Controller::run(const ThermalReset&) {
    thermal_->reset();
    if (active_slot_) load_slot(active_slot_, false, true);
    return {.applied = true};
}
ControlResult Controller::run(const ThermalTest& c) {
    if (c.expected && Json(*c.expected) != Json(thermal_->settings()))
        throw std::runtime_error("Applied settings changed during confirmation; review the actions and test again");
    thermal_->test();
    if (thermal_->complete()) return {.applied = true};
    return {1, thermal_->status()};
}
// An empty mode restores firmware defaults.
ControlResult Controller::run(const DefaultsApply& request) {
    const auto& key = request.mode;
    auto& p = session_.profile;
    std::vector<EcWrite> w;
    auto append = [&](const std::vector<EcWrite>& more) { w.insert(w.end(), more.begin(), more.end()); };
    std::optional<FanSettings> fan;
    std::optional<GpuSettings> gpu_default;
    bool full_curves = false;
    if (!key.empty()) {
        if (!p.modes || !p.modes->contains(key))
            throw std::runtime_error("Requested defaults unavailable for this model");
        auto m = p.modes->at(key);
        if (features_.cpu_power()) {
            auto c = cpu();
            auto cw = cpu_writes(p, {m.pl1, m.pl2, m.pl4.value_or(c.pl4), m.tcc_offset.value_or(c.temp_limit)});
            log_cpu(cw);
            append(cw);
        }
        if (features_.gpu_power() && m.ctgp) {
            GpuSettings g;
            g.tgp = *m.ctgp;
            g.dynamic_boost_enabled = m.dynamic_boost.value_or(0) > 0;
            g.dynamic_boost_watts = m.dynamic_boost.value_or(0);
            gpu_plan(g);
            gpu_default = g;
        }
        if (curves_supported() && m.fan_curve && m.fan_curve->cpu) {
            auto c = active_curve(*m.fan_curve->cpu, p.fan_table.entries);
            std::optional<Curve> g;
            if (p.fan_table.has_gpu && m.fan_curve->gpu) g = active_curve(*m.fan_curve->gpu, p.fan_table.entries);
            append(fan_curve_writes(p, c, g, true, latch_mask_));
            fan = fan_intent_;
            fan->cpu_curve = c;
            if (g) fan->gpu_curve = g;
            fan->curve = p.fan_table.has_gpu;
            fan->linked = false;
            full_curves = !p.fan_table.has_gpu || g.has_value();
        }
    } else {
        if (features_.cpu_power()) {
            int temp = limits_.cpu_temperature.max;
            w = {{p.reg("PL1"), 0},
                 {p.reg("PL2"), 0},
                 {p.reg("PL4"), 0},
                 {p.reg("cpuTempLimitWrite"),
                  encoding::cpu_temperature(temp, session_.profile.cpu_direct(), p.tj_max())}};
        }
        if (features_.gpu_power()) {
            auto mask = p.bitfields.at("dynamicBoostEn").get_mask();
            append(
                {{p.reg("tgpDbCtrl"), 0, mask}, {p.reg("tgp"), 0}, {p.reg("dbTotalPower"), 0}, {p.reg("dbMaxTgp"), 0}});
        }
        if (features_.fan_control()) {
            append({fan_boost_write(p, false), {p.reg("fanCurveEnable"), 0, 128}});
            fan = fan_intent_;
            fan->linked = false;
            fan->curve = false;
        }
        if (curves_supported() && p.default_fan && p.default_fan->cpu && p.default_fan->gpu) {
            fan->cpu_curve = active_curve(*p.default_fan->cpu, p.fan_table.entries);
            auto g = active_curve(*p.default_fan->gpu, p.fan_table.entries);
            if (p.fan_table.has_gpu) fan->gpu_curve = g;
            append(fan_curve_writes(p, *fan->cpu_curve, p.fan_table.has_gpu ? std::optional(g) : std::nullopt, false,
                                    latch_mask_));
            full_curves = true;
        }
        if (features_.battery())
            append({{p.reg("batteryMode"), encoding::battery(0, *session_.battery_bit3),
                     p.bitfields.at("batteryMode").get_mask()}});
    }
    for (auto x : w) session_.guard->admit(x.address);
    explicit_apply([&] {
        if (fan) {
            // Stop linked tracking before the first write, including partial failure.
            linked_ = false;
            last_duty_ = -1;
            fan_intent_ = *fan;
            fan_application_ = FanApplication::unapplied;
        }
        try {
            batch(w);
            if (fan && (full_curves || !fan->curve)) fan_application_ = FanApplication::applied;
        } catch (...) {
            if (fan) fan_application_ = FanApplication::partial;
            throw;
        }
        // Disabling custom mode alone does not qualify an editable generic seed.
        if (full_curves) fan_review_required_ = false;
        if (gpu_default) apply_gpu(*gpu_default);
    });
    // Match source ordering: finish the EC restore before attempting NVIDIA.
    // There are no normal EC writes after a potentially slow driver operation.
    std::string driver_failure;
    if (key.empty() && nvidia_) {
        try {
            thermal_->check_before_apply();
            if (thermal_->holds(Gpu))
                throw std::runtime_error("NVIDIA defaults not applied: GPU held by thermal protection");
            if (gpu_unlocked_) {
                nv::ProfilePlan plan;
                plan.restart = true;
                configure_gpu(plan);
            } else {
                nv::Currents c;
                nvidia_work([&] { c = nvidia_->currents(); });
                if (thermal_->holds(Gpu))
                    throw std::runtime_error("NVIDIA defaults not applied: GPU held by thermal protection");
                GpuSettings g;
                g.nvvdd_ma = c.nv.def;
                if (c.ms) g.msvdd_ma = c.ms->def;
                if (c.input) g.board_input_ma = c.input->def;
                nvidia_work([&] { nvidia_->configure(false, g, false); });
            }
            driver_watts_ = {};
            last_gpu_ = {};
        } catch (const std::exception& e) {
            thermal_->enforce();
            driver_failure = e.what();
            diagnostic_("NVIDIA defaults failed independently: " + driver_failure);
        }
        thermal_->enforce();
    }
    if (key.empty() && temp_target_ && temp_target_->current != temp_target_->def) {
        try {
            apply_temp_target(temp_target_->def);
        } catch (const std::exception& e) {
            driver_failure += (driver_failure.empty() ? "" : "; ") + std::string(e.what());
            diagnostic_(std::string("NVIDIA temperature target default failed: ") + e.what());
        }
        thermal_->enforce();
    }
    bool logo_defaults = key.empty() && peripheral_hardware_ && p.default_logo && features_.lighting();
    if (logo_defaults) {
        // No held CPU/GPU/fan setting is rewritten after the slow NVIDIA wait.
        thermal_->enforce();
        auto logo = *p.default_logo;
        batch({{p.reg("logoTrigger"), 0},
               {p.reg("logoR"), logo.r},
               {p.reg("logoG"), logo.g},
               {p.reg("logoB"), logo.b},
               {p.reg("logoOnOff"), logo.on_off, 0x80}});
    }
    if (!driver_failure.empty())
        throw std::runtime_error("Core defaults completed; NVIDIA restoration failed: " + driver_failure);
    std::string text = "Core defaults applied (unsaved); ";
    if (key.empty()) text += nvidia_ ? "NVIDIA defaults restored; " : "NVIDIA defaults not active; ";
    text += logo_defaults ? "model logo defaults restored; other peripheral intent unchanged"
                          : "peripheral intent unchanged";
    if (thermal_->tripped()) text += "; thermal holds supersede normal defaults";
    if (!curves_supported())
        text += "; unsupported fan curves skipped";
    else if (fan && fan->curve && !full_curves)
        text += "; preset has no GPU curve, GPU table unchanged and full fan intent not applied";
    if (fan_review_required_) text += "; editable fan seed still requires review";
    diagnostic_((key.empty() ? std::string("Firmware") : key) + " defaults: " + text);
    return {.text = text, .applied = true};
}
}
