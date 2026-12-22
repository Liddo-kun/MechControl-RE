#pragma once
#include "ec.h"

namespace mech {
struct FanSnapshot {
    config::Curve cpu, gpu;
    std::array<uint8_t, 16> probe{};
    uint8_t enable = 0, mode = 0;
    int active_entries() const;
    bool valid() const;
    std::optional<bool> gpu_present() const;
    // The caller must supply a firmware-qualified latch mask. No universal whole-byte equality.
    bool custom_mode(uint8_t latch_mask) const { return (enable & 128) != 0 && (mode & latch_mask) == 4; }
};
FanSnapshot read_fans(EcTransport&, const config::FanTable&);
std::string describe(const FanSnapshot&, const std::string& title); // Hex dump for the diagnostic log.
struct Sensors {
    int cpu_rpm = 0, gpu_rpm = 0;
    std::optional<int> cpu_percent, gpu_percent, cpu_limit, battery_soc, battery_mode, battery_raw, cpu_temp, gpu_temp,
        db_live, tgp_live, input_watts;
    // Input power as the EC computes it every 100 ms (register_reference.md 11.9.4): adapter_amps 0x449 / 10 (the EC
    // divides the adapter-current ADC at 0x60C-0x60D, which only the diagnostic report reads, by a board-dependent
    // counts per amp and keeps the low byte, so it wraps above 25.5 A), input_volts 0x448 / 10 (on AC a nominal
    // adapter voltage the firmware picks, not measured), input_watts the EC's averaged 0x449 * 0x448 / 100
    // (0x700-0x701). On battery the EC fills 0x448, 0x449 and 0x700 from the battery. smoothed_watts is
    // 0x449 * 0x448 through InputPowerFilter, sampled at each EC update while System Info is shown.
    std::optional<double> adapter_amps, input_volts, smoothed_watts;
    std::optional<bool> boost, curve_enabled, on_ac;
};
// A One Euro filter (Casiez, Roussel and Vogel, CHI 2012) for input power: a low-pass filter whose cutoff rises with
// the rate of change, so it is steady under a steady load and follows a load step within about a second. The
// constants come from 50 Hz captures on IDY_7Y (re/evidence/input-power-probe), scored on error against the true
// 1 s average plus the change between values shown a second apart; beta assumes swings of a few hundred watts.
class InputPowerFilter {
public:
    double add(double watts, double seconds); // seconds since the previous value
    std::optional<double> value() const { return x_; }
    void reset() { x_.reset(); }

private:
    static constexpr double min_cutoff = 0.02, beta = 0.0003, derivative_cutoff = 0.5; // Hz, 1/W, Hz
    std::optional<double> x_;
    double dx_ = 0;
};
// Each EC byte costs about 1 ms of kernel time, so a sample reads only what is shown:
// RPM for the counters in the tray, the monitor bar when visible, temperatures for the
// Fans tab's markers and the remaining sensors for System Info.
enum class Detail { rpm, monitor, temperatures, full };
Sensors read_sensors(EcTransport&, const config::MachineProfile&, Detail, const std::optional<Sensors>& shared = {});
using ChannelFactory = std::function<std::unique_ptr<EcChannel>(const std::wstring&)>;
class EcSession {
private:
    // Declared first so the guard and all dependent session state die before the transport.
    std::unique_ptr<EcTransport> ec_;
    std::map<int, uint8_t> startup_reads_;
    bool read_only_;
    void describe(const std::function<void(const std::string&)>&, const config::Enrichment&, bool profile_modes);

public:
    EcSession(ChannelFactory, const std::function<void(const std::string&)>& diagnostic, bool read_only,
              std::function<void(unsigned)> wait = {},
              const std::filesystem::path& directory = config::profiles_directory(),
              std::optional<config::Identity> identity = {},
              const std::function<std::optional<std::filesystem::path>(const std::vector<std::filesystem::path>&)>&
                  manual = {});
    Sensors sample(Detail detail) { return read_sensors(*ec_, profile, detail); }
    EcTransport& transport() { return *ec_; }
    void snapshot_fans(); // Control startup calls this after activation; diagnostics never activate.
    config::Json diagnostic_report();
    // The EC's RAM from 0x300 up as rows of hex, read only; "*" stands for rows equal to the one before. A report
    // from an untested model otherwise lacks whichever byte its question turns on. Nothing the app or the notes
    // use is below 0x300, and the GMxTG0x firmware's keyboard code keeps working bytes there.
    std::vector<std::string> ram_dump();
    config::Identity identity;
    config::Selection selection;
    config::MachineProfile profile;
    config::Hardware hardware;
    config::Validation validation;
    std::optional<uint8_t> battery_bit3; // Unknown only when battery control is disabled.
    bool ac_auto_boot = false;           // The baseboard is listed for it in Profiles/boards.json.
    std::vector<std::string> button_colors; // From Profiles/boards.json; empty when not known for the baseboard.
    FanSnapshot fans;
    std::unique_ptr<WriteGuard> guard;
};
}
