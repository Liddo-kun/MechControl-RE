#pragma once
#include "config_json.h"
#include <functional>
#include <set>
#include <array>

namespace mech::config {
struct Curve {
    std::vector<int> temp_up, temp_down, duty;
};
struct FanDefaults {
    std::optional<Curve> cpu, gpu;
};
struct Limit {
    int min = 0, max = 0;
    std::string encoding = "direct";
    std::optional<int> tj_max, offset;
};
struct Bitfield {
    std::string reg;
    std::optional<int> bit;
    std::optional<std::string> mask;
    uint8_t get_mask() const;
};
struct Redirect {
    std::string read_addr, transform;
    std::optional<int> tj_max;
};
struct Logo {
    uint8_t r = 0, g = 0, b = 0, on_off = 0;
};
struct Mode {
    int pl1 = 0, pl2 = 0;
    std::optional<int> pl4, ctgp, dynamic_boost, tcc_offset;
    std::optional<FanDefaults> fan_curve;
};
// EC power-limit bypass, offered only on EC firmware ("0x454.0x47D" in decimal) whose image was checked.
using EcVersion = std::pair<int, int>; // Major, minor.
struct EcBypass {
    std::string value;
    std::vector<std::pair<EcVersion, EcVersion>> ec_versions; // Inclusive ranges from "M.m" or "M.m-M.m".
};
// The G-SYNC key and Advanced Optimus (optimus.h) are offered wherever the live checks pass; this only records model
// knowledge for both.
struct AdvancedOptimus {
    // Panel firmware revisions known for the G-SYNC key, by EDID manufacturer and product words ("E509:0D5A").
    std::map<std::string, uint16_t> panel_firmware;
};
struct FanTable {
    std::string format = "RamFan1", cpu_up, cpu_down, cpu_duty, gpu_up, gpu_down, gpu_duty;
    int entries = 16, active = 10, padding_temp = 255;
    bool has_gpu = true; // The second fan has its own curve. Hardware::discrete_gpu() replaces this when it knows.
};
struct MachineProfile {
    std::string project_id, device_path = R"(\\.\ACPIDriver)";
    int project_id_value = 0;
    bool tgp_fallback = false, cpu_fallback = false;
    std::vector<std::string> baseboard_patterns;
    std::optional<std::string> cpu_vendor;
    std::map<std::string, std::string> registers;
    std::map<std::string, Limit> limits;
    std::map<std::string, Bitfield> bitfields;
    std::map<std::string, Redirect> redirects;
    FanTable fan_table;
    std::optional<FanDefaults> default_fan;
    std::optional<Logo> default_logo;
    std::optional<std::map<std::string, Mode>> modes;
    std::optional<std::vector<std::string>> mode_presets; // EC presets extraction may expose; absent keeps all three.
    std::optional<EcBypass> ec_bypass;
    std::optional<AdvancedOptimus> advanced_optimus;
    // The EC clears 0x741 bit 2 once it has accepted activation. Firmware that gives the bit another use is told
    // to activate with bit 0 alone.
    bool activation_ack = true;
    // Bits 7 and 4 of 0x751 are the EC's operating mode (Office, Gaming, Turbo), which EC init then selects.
    bool operating_mode = false;
    int reg(const std::string& name) const;
    int tj_max() const;
    int tgp_offset() const;
    std::string cpu_encoding() const;
    // The CPU temperature limit is written in C, not as an offset below TjMax.
    bool cpu_direct() const { return cpu_encoding() == "direct"; }
    bool pl4_doubled() const;
    std::map<int, Redirect> expanded_redirects() const;
};
int hex(const std::string& value);
void from_json(const Json&, Curve&);
void to_json(Json&, const Curve&);
void from_json(const Json&, FanDefaults&);
void from_json(const Json&, Limit&);
void from_json(const Json&, Bitfield&);
void from_json(const Json&, Redirect&);
void from_json(const Json&, Logo&);
void from_json(const Json&, Mode&);
void from_json(const Json&, EcBypass&);
void from_json(const Json&, FanTable&);
void from_json(const Json&, AdvancedOptimus&);
void from_json(const Json&, MachineProfile&);
MachineProfile load_machine(const std::filesystem::path& path);
void apply_universal_defaults(MachineProfile&);
std::filesystem::path profiles_directory(const std::filesystem::path& start = executable_directory());
struct Identity {
    std::string baseboard, cpu_name;
    std::optional<std::string> cpu_vendor;
    std::optional<uint8_t> project_id;
};
// The optional EC reader must belong to the serialized EC owner. No transport or writes are opened here.
Identity collect_identity(const std::function<uint8_t(int)>& read_ec = {});
struct Selection {
    std::filesystem::path path;
    std::string method;
};
// Features that no EC byte announces are offered by baseboard name. Profiles/boards.json lists the names per
// feature; one matches a baseboard that contains it as a whole word, in any case. Throws if the file is unreadable.
bool board_listed(const std::filesystem::path& file, const char* feature, const std::string& baseboard);
// The performance button's colors in Office, Gaming and Turbo, 0xRRGGBB, where the same file has them for the board.
std::vector<std::string> board_button_colors(const std::filesystem::path& file, const std::string& baseboard);
std::vector<std::filesystem::path> manual_profiles(const std::filesystem::path& directory);
Selection select_profile(
    const std::filesystem::path&, const Identity&,
    const std::function<std::optional<std::filesystem::path>(const std::vector<std::filesystem::path>&)>& manual = {},
    const std::function<void(const std::string&)>& log = {});

using ReadByte = std::function<uint8_t(int)>;
struct Hardware {
    std::map<int, uint8_t> bytes;
    std::optional<std::array<uint32_t, 12>> ecspec;
    std::string ecspec_error;
    // Bytes whose startup read failed are absent and treated as unknown.
    std::optional<uint8_t> at(int address) const {
        auto i = bytes.find(address);
        if (i == bytes.end()) return {};
        return i->second;
    }
    bool decoded() const { return ecspec && ((*ecspec)[9] & 255) == 0xBB; }
    std::optional<bool> pl4_doubled() const {
        auto v = at(0x727);
        if (!v) return {};
        return (*v & 0x80) != 0;
    }
    bool liquid_cooling() const { return (at(0x7A4).value_or(0) & 0x80) != 0; }
    // What the preset at 0x7A7 is. The OEM service picks its RamFan1p5 fan managers by support byte 6 (0x78E) bit 6,
    // and those read it as the Turbo defaults; its older ones read it as Battery Saver.
    bool turbo_preset() const { return (at(0x78E).value_or(0) & 0x40) != 0; }
    // Firmware older than the GPU module ID (0x7D2): it leaves that 0 and reports a GPU in system ID (0x456)
    // bit 7. The one such image read (GMxTG0x, EC 79.0) also has no charge hold.
    bool before_gpu_module() const { return at(0x7D2) == 0 && (at(0x456).value_or(0) & 0x80) != 0; }
    // Whether a discrete GPU with EC power control is fitted; empty when the EC does not say. Firmware without the
    // module ID counts only if its limits table names a default TGP: the TUXEDO Linux driver knows older firmware
    // where the GPU power registers 0x743-0x747 are a manual fan curve.
    std::optional<bool> gpu() const {
        auto module = at(0x7D2);
        if (!module || *module == 255) return {};
        return *module != 0 || (before_gpu_module() && extract_limits().contains("TGP"));
    }
    // Whether a discrete GPU is fitted, with or without EC power control; empty when the EC does not say. It decides
    // whether the second fan has a curve of its own. The fan table cannot: the last program to write it decides
    // what it holds, and the EC zeroes it after losing power.
    std::optional<bool> discrete_gpu() const {
        auto module = at(0x7D2);
        if (!module || *module == 255) return {};
        return *module != 0 || before_gpu_module();
    }
    std::map<std::string, Limit> extract_limits() const;
    std::optional<std::map<std::string, Mode>> extract_modes(bool absolute) const;
};
Hardware collect_hardware(const ReadByte&, const std::function<uint32_t(int)>& read_spec);
struct Enrichment {
    std::set<std::string> limits;
    bool cpu_encoding_confirmed = false, pl4_unknown = false;
};
Enrichment enrich(MachineProfile&, const Hardware&);
// A feature is available unless startup validation recorded why it is not.
struct Validation {
    std::map<std::string, std::string> disabled; // The reason, by the feature's name in the UI state and the log.
    bool cpu_power() const { return !disabled.contains("cpuPower"); }
    bool gpu_power() const { return !disabled.contains("gpuPower"); }
    bool fan_control() const { return !disabled.contains("fanControl"); }
    bool battery() const { return !disabled.contains("battery"); }
    bool lighting() const { return !disabled.contains("lighting"); }
    std::set<std::string> enabled() const;
};
// gpu is Hardware::gpu().
Validation validate_startup(const MachineProfile&, const ReadByte&, std::optional<bool> gpu = {},
                            const Enrichment& enrichment = {}, const std::optional<std::string>& vendor = {});
std::string gpu_recovery_unavailable(const MachineProfile&,
                                     std::optional<bool> gpu); // Empty when a thermal trip can lower GPU power.

// Register encodings from re/register_reference.md. The first five refuse a value outside the register's known range.
namespace encoding {
inline constexpr int power_max = 210, dynamic_boost_max = 25; // PL1, PL2 and raw PL4; Dynamic Boost watts.
uint8_t pl1(int watts);
uint8_t pl4(int watts, bool doubled);
int decode_pl4(uint8_t, bool doubled);
uint8_t tgp(int watts, int offset = 95);
uint8_t dynamic_boost(int watts);
uint8_t cpu_temperature(int c, bool direct, int tj_max = 105);
int decode_cpu_temperature(uint8_t, bool direct, int tj_max = 105);
int decode_fan_duty(uint8_t);
uint8_t switch_speed(bool enabled, int ms);
std::pair<bool, int> decode_switch_speed(uint8_t);
uint8_t battery(int mode, uint8_t bit3);
int decode_battery(uint8_t);
}
}
