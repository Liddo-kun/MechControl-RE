#pragma once
#include "profiles.h"

namespace mech::config {
struct CpuSettings {
    int pl1 = 0, pl2 = 0, pl4 = 0, temp_limit = 0;
};
struct GpuSettings {
    int tgp = 0, dynamic_boost_watts = 0;
    bool dynamic_boost_enabled = false;
    std::optional<bool> bios_override_enabled;
    std::optional<int> nvvdd_ma, msvdd_ma, board_input_ma;
    std::optional<int> temp_target; // NVIDIA GPU temperature target, degrees C. Empty leaves the driver's as it is.
    // The V/F curve: {"curve": nv::vf::to_json, "tune": the V/F Curve tab's state}. Null leaves the GPU's as it is.
    Json vf_curve;
    int boost() const { return dynamic_boost_enabled ? dynamic_boost_watts : 0; }
    int total() const { return tgp + boost(); }
};
struct ProtectionSettings {
    bool enabled = false;
    int threshold = 50;
    bool reduce_cpu = false, fan_boost = false, show_window = true;
};
struct FanSettings {
    bool boost = false, curve = false, linked = false, switch_enabled = false;
    int switch_ms = 100;
    std::optional<Curve> cpu_curve = Curve{}, gpu_curve = Curve{};
};
struct BatterySettings {
    int mode = 0;
};
struct Zone {
    bool enabled = false;
    uint8_t r = 0, g = 0, b = 0;
    int brightness = 0;
    bool operator==(const Zone&) const = default;
};
struct LightingSettings {
    Zone logo, keyboard, light_bar;
    int idle_seconds = 0;
    bool local_dimming = false;
};
// Wire values are intentionally not ordered like the cooler's voltage UI.
enum class PumpVoltage : uint8_t { V11 = 0, V12 = 1, V7 = 2, V8 = 3 };
enum class CoolerRgbMode : uint8_t { Static = 0, Breathe = 1, Colorful = 2, BreatheColor = 3 };
struct CoolerSettings {
    bool fan_on = false, pump_on = false, rgb_on = false;
    int fan_duty = 50, pump_duty = 60;
    PumpVoltage voltage = PumpVoltage::V8;
    uint8_t r = 0, g = 0, b = 0;
    CoolerRgbMode rgb_mode = CoolerRgbMode::Static;
};
struct CoolerState : CoolerSettings {
    CoolerState() { g = 128; }
    uint64_t address = 0;
    std::optional<std::string> device_name;
    bool auto_connect = false;
};
struct LightingState {
    std::optional<Zone> keyboard = Zone{}, light_bar = Zone{}, logo = Zone{};
    int idle_seconds = 0;
};
struct UserProfile {
    std::optional<std::string> name = "", project_id = "";
    std::string saved_at = "0001-01-01T00:00:00";
    // cpu, gpu, fan and battery are null when the slot was saved while that feature was unavailable. Loading
    // such a slot leaves that hardware as it is.
    std::optional<CpuSettings> cpu = CpuSettings{};
    std::optional<GpuSettings> gpu = GpuSettings{};
    bool disconnect_dgpu = false; // Controller::request_dgpu. False reconnects it.
    std::optional<ProtectionSettings> protection = ProtectionSettings{};
    std::optional<FanSettings> fan = FanSettings{};
    std::optional<BatterySettings> battery = BatterySettings{};
    std::optional<LightingSettings> lighting = LightingSettings{};
    std::optional<CoolerSettings> cooler;
    // EC 0x7C7 bit 1; slots written before it existed leave it off, as the EC init did.
    bool liquid_cooler_connected = false;
    // Structural/model preflight only. Load owns threshold validation;
    // enabled controllers must validate ranges/plans before writes.
    void preflight(const std::string& current_project_id) const;
};
enum ThermalAction : int { None = 0, Gpu = 1, Cpu = 2, Fan = 4, All = 7 };
enum ThermalStage : int { Released = 0, Tripped = 2 };
struct Trip {
    std::optional<std::string> time;
    std::string reason, description;
    std::optional<int> temperature, threshold;
    int actions = None;
    bool show_window = true;
    std::map<std::string, std::optional<std::string>> results;
};
struct ThermalState {
    int stage = Released, held = None;
    std::optional<Trip> last_trip;
    std::string recovery_details;
};
ThermalState recover(const std::optional<ThermalState>& committed, const std::optional<ThermalState>& pending,
                     bool unreadable, bool gpu_supported);
inline constexpr int charge_limit_min = 20;
struct Settings {
    int last_slot = 0;
    std::vector<std::optional<std::string>> names = {"Profile 1", "Profile 2", "Profile 3", "Profile 4", "Profile 5"};

    bool disable_dlppc = false;
    bool gpu_keep_awake = false;   // See GpuKeepAwake in gpu_keepawake.cpp.
    int charge_limit = 100;        // Percent at which charging stops; 100 is no limit.
    bool ac_auto_boot = false;     // Keeps the EC's AC auto boot bit set; see Controller::ensure_auto_boot.
    bool update_check = true;      // The UI asks GitHub for the latest release once a day; see update.h.
    bool vf_intro = true;          // The V/F Curve tab's intro card, until it is hidden.
    bool gsync_key = false;        // Opt-in; see Controller::run(const GsyncKeyApply&).
    bool advanced_optimus = false; // Opt-in; see Controller::run(const AdvancedOptimusApply&).
    bool button_link = false;      // The performance button's color follows the profile; see Controller::refresh_button.
    std::map<std::string, uint16_t> panel_firmware; // Panel "E509:0D5A" -> firmware word read from it, for the key
    ThermalState thermal;
};
#define MECH_JSON(Type)                 \
    void from_json(const Json&, Type&); \
    void to_json(Json&, const Type&)
MECH_JSON(CpuSettings);
MECH_JSON(GpuSettings);
MECH_JSON(ProtectionSettings);
MECH_JSON(FanSettings);
MECH_JSON(BatterySettings);
MECH_JSON(Zone);
MECH_JSON(LightingSettings);
MECH_JSON(CoolerSettings);
MECH_JSON(CoolerState);
MECH_JSON(LightingState);
MECH_JSON(UserProfile);
MECH_JSON(Trip);
MECH_JSON(ThermalState);
#undef MECH_JSON
void to_json(Json&, const Settings&);

class SlotSelectionSaveError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
class ProfileStore {
public:
    using Warning = std::function<void(const std::string&)>;
    explicit ProfileStore(std::filesystem::path directory = executable_directory(), bool gpu_recovery_supported = true,
                          Warning log = {});
    const Settings& settings() const { return settings_; }
    const std::string& warning() const { return warning_; }
    void select(int slot);
    void set_disable_dlppc(bool disabled);
    void set_gpu_keep_awake(bool enabled);
    void set_charge_limit(int percent);
    void set_ac_auto_boot(bool enabled);
    void set_update_check(bool enabled);
    void set_vf_intro(bool open);
    void set_gsync_key(bool enabled);
    void set_advanced_optimus(bool enabled);
    void set_button_link(bool enabled);
    void set_panel_firmware(const std::string& panel, uint16_t word);
    void rename(int slot, const std::string& name);
    void clear(int slot);
    bool exists(int slot) const;
    std::optional<UserProfile> load(int slot);
    // The exception reports a partial save if the slot commits but selection fails.
    void save(int slot, const UserProfile& profile);
    void save_thermal(const ThermalState& state);
    LightingState load_lighting();
    CoolerState load_cooler();
    void save_lighting(const LightingState&);
    void save_cooler(const CoolerState&);

private:
    std::filesystem::path slot_path(int slot) const;
    void warn(const std::string&);
    void load_settings();
    void save_settings();
    template <class T> void set(T Settings::* field, T value);
    template <class T> T load_direct(const char* filename);
    template <class T> void save_direct(const char* filename, const T&);
    std::filesystem::path directory_;
    bool gpu_supported_;
    Warning log_;
    std::string warning_;
    Settings settings_;
};
}
