#pragma once
#include <windows.h>
#include "settings.h"
#include <array>
#include <functional>
#include <memory>
#include <span>

namespace mech::nv {
using Bytes = std::vector<uint8_t>;
uint32_t u32(std::span<const uint8_t>, size_t);
void put(std::span<uint8_t>, size_t, uint32_t);
Bytes packet(size_t, uint32_t);
struct Field {
    int offset;
    uint32_t min, def, max;
};
struct RailOverride {
    uint32_t def, max;
};
struct Override {
    std::optional<uint32_t> power;
    std::optional<RailOverride> nv, ms, input;
    bool display_entry = false; // Bios::entry
};
// Entry 0 of the DCB's I2C devices table, E0 C2 10 00, in the BIOS of every laptop sold with G-SYNC on its own panel
// and unused (FF 00 00 00) in the others. Without it the driver runs G-SYNC with a "test mode, uncertified display"
// text on the screen (re/notes/advanced_optimus.md).
inline constexpr uint32_t display_entry = 0x0010c2e0;
// The range (1/5001000/5001000) that every unused RTX 50 policy entry holds, in the BIOS and as the driver reports it.
inline constexpr uint32_t unused_limit = 5001000;
// Whether a BIOS image holds display_entry. Reads only that table and checks nothing else, so it also answers for an
// image that other tools' override records changed (Api::bios reports the image with the records applied).
bool holds_display_entry(std::span<const uint8_t> image);
struct Record {
    std::string name;
    Bytes data;
};
struct Bios {
    Bytes image;
    std::array<uint8_t, 5> version_bytes{};
    uint16_t device = 0;
    Field power{}, nv{};
    std::optional<Field> ms, input;
    bool ada = false;         // RTX 40 table: no MSVDD policy; board input patches only its maximum, as mVolt does.
    std::optional<int> entry; // Where display_entry is or can go; empty when the table's entry 0 holds something else.
    bool certified = false;   // The image holds it.
    static Bios parse(Bytes);
    std::string version() const;
    std::vector<int> offsets() const;
    std::vector<Record> build(const Override&) const;
};
struct Identity {
    uint16_t device = 0;
    uint32_t subsystem = 0, domain = 0, bus = 0, slot = 0, function = 0;
    std::string bios, name, driver;
    bool operator==(const Identity&) const = default;
};
struct PowerLimits {
    uint32_t min, def, max, enforced;
    std::optional<uint32_t> requested;
};
struct Rail {
    uint32_t min, def, max, current, stock_max = 0, unlock_percent = 140;
    int allowed(bool unlock) const;
    bool operator==(const Rail&) const = default;
};
struct Currents {
    Rail nv;
    std::optional<Rail> ms, input;
};
struct Budget {
    uint32_t f7, platform;
    Budget raise(uint32_t, Budget baseline) const;
    bool operator==(const Budget&) const = default;
};
struct Dlppc {
    bool active;
    int policy;
    uint32_t controllers;
};
// The GPU temperature target in whole degrees C. The GPU BIOS sets the range; laptops usually allow only lowering it.
struct TempTarget {
    int min, def, max, current;
    bool operator==(const TempTarget&) const = default;
};
struct Telemetry {
    uint32_t nv = 0;
    std::optional<uint32_t> ms, input, nv_prediction, ms_prediction, nv_limit, ms_limit, input_limit;
    std::optional<uint32_t> current_khz, power_khz, ceiling_khz, clock_mhz, gpu_mw, core_mw, enforced_mw;
    std::optional<double> ipc;
};
// Raw versioned packet seam is used by the ABI fixtures; production resolves NVAPI.
class Api {
public:
    using Call = std::function<void(uint32_t, Bytes&)>;
    Api();
    explicit Api(Call call);
    ~Api();
    Api(const Api&) = delete;
    Api& operator=(const Api&) = delete;
    // Set while a command the user started runs: NVIDIA work then wakes a GPU that Windows powered down. Automatic
    // work leaves it down, because waking it soon after a power-down can lose the display (gpu_keepawake.cpp).
    static inline bool wake = false;
    // The milliseconds that power-ups took since the controller last logged them.
    static inline unsigned wake_ms = 0;
    void power_up();
    Identity identity;
    void reinitialize();
    void reconnect(); // reinitialize() after a GPU restart, tried for 5 s while the driver comes back.
    Bytes bios();
    PowerLimits power();
    void set_power(uint32_t);
    Currents currents();
    Currents set_currents(std::optional<int>, std::optional<int>, std::optional<int>);
    Telemetry telemetry();
    Budget budget();
    void set_budget(Budget);
    std::optional<Dlppc> dlppc();
    void set_dlppc(bool);
    std::optional<TempTarget> temp_target(); // Empty when the driver has no client thermal policy for this GPU.
    void set_temp_target(int celsius);
    // What a diagnostic report records: every reading above, each on its own, plus the driver's policy tables as it
    // returns them. Reads only. A reading the driver or this code refuses becomes {"error": text}.
    config::Json diagnostic();
    // RTX 50 temperatures in degrees C that the driver's thermal channels hide (the About tab). Reads only.
    config::Json hidden_temps();
    // One raw packet call on this GPU, for the V/F curve (vf_curve.*). Throws when the driver refuses it.
    void call(uint32_t id, Bytes& b) { call_(id, b); }

private:
    struct Native;
    std::unique_ptr<Native> native_;
    Call call_;
    struct Board {
        int index;
        uint32_t min, def, max;
    };
    struct Policy {
        int index;
        uint32_t type, min, def, max;
    };
    struct Rails {
        Policy nv;
        std::optional<Policy> ms, input;
        uint32_t mask;
        Bytes info;
    };
    Board board();
    Rails rails();
    Bytes control(uint32_t);
    Rail rail(const Policy&, const Bytes&);
    Bytes power_control(int);
    Bytes policy_control(int);
    std::optional<std::pair<int, uint32_t>> find_dlppc();
    Bytes temp_status(uint32_t controller, size_t& entry);
    std::optional<double> inline_activity();
    uint32_t inline_mask_ = 0, inline_khz_ = 0;
    bool inline_unsupported_ = false;
    std::array<uint64_t, 32> inline_counts_{};
    int64_t inline_time_ = 0;
    Bytes status_;
    std::vector<uint32_t> memory_sites_; // hidden_temps' memory sites, without those its first read found absent
    bool memory_checked_ = false;
};
// Whether a GPU is of a generation these controls can work on: RTX 40 or later. RTX 30 BIOSes lack the tables
// Bios::parse needs. In the PCI ID list RTX 30 ends at 0x25FB and RTX 40 starts at 0x2681.
constexpr bool supported_generation(uint16_t device) { return device >= 0x2680; }
// RTX 50 (GB20x): 0x2B85-0x2F58 in the PCI ID list; data-center chips follow from 0x3000.
constexpr bool rtx50(uint16_t device) { return device >= 0x2b80 && device < 0x3000; }
// Exact PCI-bound registry/recovery owner. The alternate key/path are fixture-only.
class Store {
public:
    explicit Store(const Identity&);
    Store(HKEY key, std::filesystem::path recovery); // Takes ownership of the test key.
    ~Store();
    // The NVIDIA display adapter's PCI device ID as Windows lists it. Does not touch the driver or the GPU.
    static std::optional<uint16_t> device();
    static std::filesystem::path recovery_path();
    static bool saved();
    bool awake() const;
    // The device's last power state as Windows recorded it: 0-3 for D0-D3, -1 when unknown. Does not touch the GPU.
    static int power_state(const std::wstring& instance);
    static int adapter_power_state(); // power_state of the adapter device() finds, for callers without a Store.
    // The adapter device() finds: its first hardware ID and its instance. Does not touch the driver or the GPU.
    struct Adapter {
        std::wstring hardware, instance;
    };
    static std::optional<Adapter> adapter();
    // RMemNBSItable in that adapter's driver key, beside the romOverride records: an NBSI table the driver reads
    // before it asks the BIOS, which holds the G-SYNC key of Advanced Optimus (optimus.h). Empty when absent;
    // setting an empty table deletes the value. Neither needs NVAPI.
    static Bytes nbsi_table();
    static void set_nbsi_table(const Bytes&);
    Bios open(const Bytes&, bool& staged, bool& discarded);
    void stage(const Bios&, const std::vector<Record>&);
    bool matches(const std::vector<Record>&);
    bool has(int offset); // A record for this offset is staged.
    void delete_recovery();
    bool modified = false; // A registry write was attempted by the last stage operation.
    std::wstring instance;

private:
    struct Recovery {
        std::string version;
        std::map<int, uint32_t> originals;
    };
    HKEY key_ = nullptr;
    std::filesystem::path path_;
    std::map<std::string, Bytes> records();
    std::optional<Recovery> recovery();
    static bool owned(const Bytes&, const Recovery&);
    static void require_owned(const std::map<std::string, Bytes>&, const std::optional<Recovery>&);
};
class Power {
public:
    explicit Power(int model_min, std::function<void(const std::string&)>);
    virtual ~Power() = default;
    bool enabled = false;
    bool uncertain = false;       // Owned overrides may have changed without active-image verification.
    bool modified = false;        // The current configure operation reached a possible hardware write.
    bool input_unmatched = false; // The BIOS has a board input limit that no driver policy matches.
    virtual int stock_watts() const { return static_cast<int>(original_.power.max / 1000); }
    virtual int minimum_watts() const { return static_cast<int>((original_.power.min + 999) / 1000); }
    virtual bool awake() const { return store_->awake(); }
    virtual PowerLimits limits() { return api_->power(); }
    virtual Currents currents();
    virtual Telemetry telemetry();
    virtual Budget budget() { return api_->budget(); }
    virtual std::optional<Dlppc> dlppc() { return api_->dlppc(); }
    virtual void set_dlppc(bool active) { api_->set_dlppc(active); }
    virtual std::optional<TempTarget> temp_target() { return api_->temp_target(); }
    virtual void set_temp_target(int celsius) { api_->set_temp_target(celsius); }
    virtual bool needs_restart(bool, const config::GpuSettings&);
    virtual void configure(bool, const config::GpuSettings&, bool allow_restart);
    // Stages display_entry, or takes it out, beside the unlock's records; the driver loads it when the GPU next
    // starts. True when the records changed. Throws where the BIOS has no place for it.
    virtual bool display_entry(bool on);
    virtual void apply(int watts, bool dynamic_boost);
    virtual bool at_most(int);
    virtual bool applied(int);
    virtual bool restore_currents(); // Reapplies current limits a driver reload reset; true when it wrote.
    virtual Api& api();              // The connection, for the V/F curve's raw packets (vf_curve.*).
    virtual void reconnect() { api_->reconnect(); } // After a GPU restart made elsewhere.
protected:
    Power() = default; // Injected controller fixtures provide the same narrow backend operations.
private:
    void verify(const Bytes&);
    void settle(const config::GpuSettings&);
    void restore_budget(bool restore_f7 = true);
    void restart();
    Override request(bool unlock, const Currents&);
    std::unique_ptr<Api> api_;
    std::unique_ptr<Store> store_;
    Bios original_;
    std::optional<Currents> expected_;
    bool board_verified_ = false;
    std::optional<Budget> budget_original_, budget_applied_;
    std::optional<bool> budget_boost_;
    std::function<void(const std::string&)> log_;
};
// Restarts a PnP device with pnputil and waits up to 60 s for it. started runs once pnputil is running.
void restart_device(const std::wstring& instance, const std::function<void()>& started = {});
// The report's NVIDIA section: null without an NVIDIA adapter, otherwise its device ID and Api::diagnostic().
// Connects to the driver, which wakes a sleeping GPU.
config::Json diagnostic();
// Value-only profile planning: never opens NVIDIA for automatic or stock-current loads.
struct ProfilePlan {
    config::GpuSettings settings;
    bool unlock = false, restart = false;
    std::string notice;
};
ProfilePlan plan_profile(const config::GpuSettings&, bool automatic, bool extend, int normal_min, int normal_max,
                         int unlock_min, int unlock_max, bool unlocked, bool available, const std::optional<Currents>&,
                         const std::function<bool(bool, const config::GpuSettings&)>& needs_restart);
}
