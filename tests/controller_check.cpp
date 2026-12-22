#include "controller.h"
#include "vf_fixture.h"
#include "optimus_fixture.h"
#include "worker.h"
#ifdef MECHCONTROL_WITH_CLI
#include "cli_server.h"
#endif
#include <iostream>
#include <fstream>
#include <atomic>
#include <psapi.h>

using namespace mech;
using namespace mech::config;
namespace {
void check(bool ok, const char* text) {
    if (!ok) throw std::runtime_error(text);
    std::cout << "PASS " << text << '\n';
}
struct State {
    std::mutex mutex;
    std::map<int, uint8_t> bytes;
    std::vector<std::pair<int, int>> writes;
    std::map<int, int> reads;
    std::optional<int> fail_write, fail_read, ignore;
    bool recover_on_activation = false;
    bool activated = false, repair_fans_on_activation = false;
    int fan_reads_before_activation = 0;
    bool amd = false;
    std::optional<EcWrite> consumed;    // A request bit the EC clears as soon as it is written.
    std::map<uint32_t, uint8_t> memory; // Physical memory through the driver's memory calls.
    std::vector<std::pair<uint32_t, int>> memory_writes;
    State() {
        for (auto [a, v] : std::initializer_list<std::pair<int, int>>{
                 {0x740, 26},   {0x741, 1},    {0x727, 128},  {0x7D2, 1},  {0x783, 100}, {0x784, 150},
                 {0x785, 100},  {0x463, 10},   {0x743, 7},    {0x744, 45}, {0x746, 15},  {0x745, 255},
                 {0x7A6, 0xA0}, {0x751, 0x90}, {0x7C5, 0xE0}, {0x7C6, 4},  {0x43E, 40},  {0x44F, 40},
                 {0x464, 4},    {0x465, 42},   {0x46C, 4},    {0x46D, 20},  {0x490, 1}})
            bytes[a] = static_cast<uint8_t>(v);
        for (int i = 0; i < 16; ++i)
            for (int base : {0xF00, 0xF30}) {
                bytes[base + i] = static_cast<uint8_t>(i < 10 ? 19 + i * 8 : 255);
                bytes[base + 16 + i] = static_cast<uint8_t>(i == 0 ? 0 : i < 10 ? 11 + i * 8 : 255);
                bytes[base + 32 + i] = static_cast<uint8_t>(i < 10 ? i * 20 : 180);
            }
    }
};
class Fake : public EcChannel {
public:
    explicit Fake(std::shared_ptr<State> s) : s_(std::move(s)) {}
    uint32_t ioctl(uint32_t code, std::span<const int32_t> words) override {
        if (GetCurrentThreadId() != owner_) throw std::runtime_error("EC transport escaped its serialized owner");
        std::lock_guard lock(s_->mutex);
        int a = words[0];
        if (code == ecSpecIoctl) {
            static constexpr uint32_t spec[]{200, 200, 200, 10, 55, 25, 0, 95, 0, 0xBB, 0, 0};
            return (a >> 8) == 3 && s_->amd ? 95 : spec[a >> 8];
        }
        if (code == ecReadIoctl) {
            ++s_->reads[a];
            if (a >= 0xF00 && a < 0xF70 && !s_->activated) ++s_->fan_reads_before_activation;
            if (s_->fail_read == a) throw std::system_error(ERROR_GEN_FAILURE, std::system_category());
            return s_->bytes[a];
        }
        if (code == memReadIoctl) {
            auto i = s_->memory.find(uint32_t(a));
            return i == s_->memory.end() ? 0x100 : i->second;
        }
        if (code == memWriteIoctl) {
            s_->memory_writes.emplace_back(uint32_t(a), words[1]);
            s_->memory[uint32_t(a)] = static_cast<uint8_t>(words[1]);
            return 0;
        }
        if (code != ecWriteIoctl) throw std::runtime_error("Wrong IOCTL");
        if (s_->fail_write == a) throw std::system_error(ERROR_GEN_FAILURE, std::system_category());
        s_->writes.emplace_back(a, words[1]);
        if (s_->ignore != a) s_->bytes[a] = static_cast<uint8_t>(words[1]);
        if (s_->consumed && s_->consumed->address == a)
            s_->bytes[a] = static_cast<uint8_t>(s_->bytes[a] & ~s_->consumed->mask);
        if (a == 0x741 && words[1] == 5) {
            s_->activated = true;
            s_->bytes[a] = 1;
            if (s_->recover_on_activation) s_->ignore.reset();
            if (s_->repair_fans_on_activation)
                for (int i = 0; i < 16; ++i)
                    for (int base : {0xF00, 0xF30})
                        s_->bytes[base + i] = static_cast<uint8_t>(i < 10 ? 19 + i * 8 : 255);
        }
        if (a == 0x786 && s_->ignore != a) s_->bytes[0x463] = static_cast<uint8_t>(words[1] & 127);
        return 0;
    }
    void reopen() override {}

private:
    std::shared_ptr<State> s_;
    DWORD owner_ = GetCurrentThreadId();
};
struct Rig {
    std::shared_ptr<State> state = std::make_shared<State>();
    std::unique_ptr<EcSession> session;
    std::unique_ptr<Controller> controller;
    std::vector<std::string> diagnostics;
    Rig(const std::filesystem::path& path, bool start = true, std::unique_ptr<nv::Power> gpu = {},
        std::function<void(std::function<void()>)> restart = {}, Lighting::Send send = {},
        const std::function<void(State&)>& setup = {}) {
        std::filesystem::create_directories(path);
        if (setup) setup(*state);
        auto log = [this](const std::string& s) { diagnostics.push_back(s); };
        session = std::make_unique<EcSession>([this](const std::wstring&) { return std::make_unique<Fake>(state); },
                                              log, false, [](unsigned) {}, profiles_directory(),
                                              Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}});
        controller = std::make_unique<Controller>(
            *session, path, log, [](unsigned) {}, std::move(restart), false, std::move(gpu), false,
            std::function<void(Json)>{}, std::move(send));
        if (start) controller->start();
        state->writes.clear();
        state->reads.clear();
    }
};
UserProfile profile() {
    UserProfile p;
    p.project_id = "IDY_7Y";
    p.cpu = CpuSettings{100, 150, 200, 95};
    p.gpu->tgp = 120;
    p.gpu->dynamic_boost_enabled = true;
    p.gpu->dynamic_boost_watts = 15;
    Curve c;
    for (int i = 0; i < 10; ++i) {
        c.temp_up.push_back(19 + i * 8);
        c.duty.push_back(i * 20);
    }
    p.fan->cpu_curve = c;
    p.fan->gpu_curve = c;
    p.fan->curve = true;
    return p;
}
void peripheral_intent(const std::filesystem::path& root) {
    auto path = root / "peripheral-intent";
    Rig r(path);
    auto p = profile();
    p.lighting->keyboard = {true, 12, 34, 56, 45};
    p.lighting->idle_seconds = 30;
    write_json(path / "userprofile_1.json", p, true);
    auto result = r.controller->execute(SlotLoad{1});
    auto saved = read_json(path / "lighting_state.json").get<LightingState>();
    check(result.code == 0 && saved.keyboard->r == 12 && saved.idle_seconds == 30,
          "real slot orchestration installs and persists lighting intent even with unavailable HID");
    Handle locked(CreateFileW((path / "lighting_state.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, 0, nullptr));
    p.lighting->keyboard.r = 90;
    write_json(path / "userprofile_2.json", p, true);
    auto count = r.diagnostics.size();
    result = r.controller->execute(SlotLoad{2});
    auto live = r.controller->execute(PeripheralRead{});
    check(result.code == 0 &&
              std::any_of(r.diagnostics.begin() + count, r.diagnostics.end(),
                          [](auto& s) { return s.find("lighting_state.json save failed") != std::string::npos; }) &&
              (*live.peripherals)["lightingIntent"]["keyboard"]["r"] == 90 &&
              read_json(path / "lighting_state.json").get<LightingState>().keyboard->r == 12,
          "failed peripheral direct save logs without rolling back intent or failing core slot selection");
    result = r.controller->execute(LightingIdle{60});
    check(result.code == 0 && !result.saved && result.text.find("persistence failures are logged") != std::string::npos,
          "log-only lighting save cannot claim verified persistence");
}
struct GpuFixture : nv::Power {
    bool sleeping = false, dlppc_active = true, fail_configure = false, fail_currents = false, fail_budget = false;
    int reads = 0, sets = 0, restarts = 0;
    bool entry = false, no_entry = false; // The display entry among the override records.
    DWORD restart_delay = 0;
    std::atomic<DWORD> read_delay = 0;
    std::optional<uint32_t> request;
    nv::Currents rails{{1, 120000, 168000, 140000, 120000}, nv::Rail{1, 30000, 42000, 40000, 30000}, {}};
    GpuFixture() { enabled = true; }
    bool display_entry(bool on) override {
        if (no_entry) throw std::runtime_error("this NVIDIA BIOS has no free place for it");
        return std::exchange(entry, on) != on;
    }
    void reconnect() override {}
    int stock_watts() const override { return 175; }
    int minimum_watts() const override { return 5; }
    bool awake() const override { return !sleeping; }
    void read() {
        ++reads;
        if (sleeping) throw std::runtime_error("Fixture asleep GPU was contacted");
    }
    nv::PowerLimits limits() override {
        read();
        return {5000, 95000, enabled ? 250000u : 175000u, request.value_or(95000), request};
    }
    nv::Currents currents() override {
        read();
        if (auto delay = read_delay.exchange(0)) Sleep(delay);
        if (fail_currents) throw std::runtime_error("Fixture current read failure");
        return rails;
    }
    nv::Telemetry telemetry() override {
        read();
        nv::Telemetry t;
        t.nv = 123456;
        t.ms = 34567;
        return t;
    }
    nv::Budget budget() override {
        read();
        if (fail_budget) throw std::runtime_error("Unsupported fixture F7 value");
        return {250000, 350000};
    }
    std::optional<nv::Dlppc> dlppc() override {
        read();
        return nv::Dlppc{dlppc_active, 7, 2048};
    }
    void set_dlppc(bool active) override {
        ++sets;
        dlppc_active = active;
    }
    nv::TempTarget target{75, 87, 87, 87};
    std::optional<nv::TempTarget> temp_target() override {
        read();
        return target;
    }
    void set_temp_target(int celsius) override {
        ++sets;
        target.current = celsius;
    }
    bool needs_restart(bool unlock, const GpuSettings& g) override {
        return unlock != enabled || (g.nvvdd_ma && *g.nvvdd_ma > int(rails.nv.max)) ||
               (g.msvdd_ma && *g.msvdd_ma > int(rails.ms->max));
    }
    void configure(bool unlock, const GpuSettings& g, bool allow) override {
        modified = false;
        if (needs_restart(unlock, g)) {
            if (!allow) throw std::runtime_error("Fixture restart required");
            modified = uncertain = true;
            if (fail_configure) throw std::runtime_error("Fixture unverified staging/restart failure");
            if (restart_delay) Sleep(restart_delay);
            ++restarts;
            request = {};
            dlppc_active = true;
            rails.nv.max = unlock ? 168000 : 120000;
            rails.ms->max = unlock ? 42000 : 30000;
            uncertain = false;
        }
        if (g.nvvdd_ma || g.msvdd_ma || g.board_input_ma) modified = true;
        enabled = unlock;
        if (g.nvvdd_ma) rails.nv.current = *g.nvvdd_ma;
        if (g.msvdd_ma) rails.ms->current = *g.msvdd_ma;
        ++sets;
    }
    void apply(int watts, bool) override {
        read();
        request = watts * 1000;
        ++sets;
    }
    bool at_most(int watts) override {
        read();
        return request && *request <= uint32_t(watts * 1000);
    }
    bool applied(int watts) override {
        read();
        return request == uint32_t(watts * 1000);
    }
    bool restore_currents() override {
        read();
        return std::exchange(reloaded, false);
    }
    bool reloaded = false;
};
void peripheral_regressions(const std::filesystem::path& root) {
    auto path = root / "peripheral-regressions";
    int reports = 0;
    bool simulate_gpu = false;
    Controller* pending = nullptr;
    Rig r(
        path, true, std::make_unique<GpuFixture>(),
        [&](auto work) {
            if (simulate_gpu) {
                simulate_gpu = false;
                pending->wait_tick(GetTickCount64() + 9000);
            }
            work();
        },
        [&](int, const HidReport&) { ++reports; });
    pending = r.controller.get();
    check(pending->execute(LightingApply{0, {true, 12, 34, 56, 45}}).code == 0,
          "controller owns real lighting command orchestration");
    auto p = profile();
    p.lighting.reset();
    write_json(path / "userprofile_1.json", p, true);
    auto saved = pending->execute(SlotSave{1});
    auto captured = read_json(path / "userprofile_1.json");
    check(saved.code == 0 && captured["lighting"]["keyboardR"] == 12,
          "available lighting capture replaces a null target group");
    r.state->fail_read = 0x769;
    auto read = pending->execute(PeripheralRead{true});
    check(read.code == 0 && read.peripherals->contains("logoError") && read.peripherals->contains("battery") &&
              read.peripherals->contains("lightingIntent"),
          "failed logo query does not suppress independent lighting and battery snapshots");
    saved = pending->execute(SlotSave{1});
    check(saved.code == 0 && read_json(path / "userprofile_1.json")["lighting"]["keyboardR"] == 12,
          "failed logo capture retains target logo without suppressing HID intent");
    r.state->fail_read.reset();
    r.state->ignore = 0x769;
    r.state->bytes[0x741] = 0;
    r.state->recover_on_activation = true;
    auto result = pending->execute(LightingApply{3, {true, 255, 128, 0, 75}});
    check(result.code == 1 && result.partial && result.text.find("reactivated") != std::string::npos,
          "logo reactivation participates in controller epoch and partial-application accounting");
    pending->execute(Resume{});
    reports = 0;
    simulate_gpu = true;
    result = pending->execute(CliCommand{{"status", "--json"}});
    check(result.code == 0 && reports > 0,
          "HID resume runs during NVIDIA work instead of pausing behind its busy flag");
    pending->execute(BatteryPage{true});
    auto now = GetTickCount64() + 2001;
    pending->tick(now);
    check(!pending->take_battery(), "hidden active battery page has no telemetry subscription work");
    pending->execute(Visibility{true});
    now = GetTickCount64() + 2100;
    pending->tick(now);
    check(pending->take_battery().has_value(),
          "visible active battery page produces bindable telemetry on shared timer");
    pending->tick(now + 1000);
    check(!pending->take_battery(), "battery telemetry does not run at shared one-second cadence");
    pending->tick(now + 2000);
    check(pending->take_battery().has_value(), "battery telemetry uses existing two-second page cadence");
    pending->execute(BatteryPage{false});
    pending->tick(now + 4000);
    check(!pending->take_battery(), "leaving battery page stops telemetry without a second polling timer");
    Mode mode;
    mode.pl1 = 80;
    mode.pl2 = 120;
    mode.pl4 = 200;
    mode.tcc_offset = 95;
    r.session->profile.modes = std::map<std::string, Mode>{{"gaming", mode}};
    result = pending->execute(DefaultsApply{"gaming"});
    check(result.code == 0 && result.text.find("logo defaults restored") == std::string::npos,
          "mode defaults do not claim logo restoration");
}
void logo_validation(const std::filesystem::path& root) {
    auto path = root / "logo-validation";
    Rig r(path, true, {}, {}, [](int, const HidReport&) {});
    r.session->validation.disabled["lighting"] = "fixture";
    auto read = r.controller->execute(PeripheralRead{});
    auto applied = r.controller->execute(LightingApply{3, {true, 255, 128, 0, 75}});
    auto p = profile();
    p.lighting->logo = {true, 12, 34, 56, 80};
    write_json(path / "userprofile_1.json", p, true);
    auto loaded = r.controller->execute(SlotLoad{1});
    auto saved = r.controller->execute(SlotSave{1});
    check(read.peripherals->at("zones") == Json::array({true, true, false}) && !read.peripherals->contains("logo") &&
              applied.code == 1 && applied.text.find("fixture") != std::string::npos && loaded.code == 0 &&
              saved.saved && read_json(path / "userprofile_1.json")["lighting"]["logoR"] == 12 &&
              std::none_of(r.state->writes.begin(), r.state->writes.end(),
                           [](auto w) {
                               return w.first == 0x767 || (w.first >= 0x769 && w.first <= 0x76B) || w.first == 0x7AB ||
                                      w.first == 0x78C;
                           }),
          "a logo that startup validation rejected is not read, written by Apply or a slot, or captured");
}
void startup_degradation(const std::filesystem::path& root) {
    auto start = [&](const char* name, const std::function<void(State&)>& setup, bool& cpu,
                     std::vector<std::string>& errors) {
        auto path = root / name;
        std::filesystem::create_directories(path);
        auto s = std::make_shared<State>();
        setup(*s);
        EcSession session([&](const std::wstring&) { return std::make_unique<Fake>(s); }, [](const std::string&) {},
                          false, [](unsigned) {}, profiles_directory(),
                          Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}});
        cpu = session.validation.cpu_power();
        Controller c(session, path, [](const std::string&) {}, [](unsigned) {}, {}, false, {}, false);
        errors = c.start();
    };
    bool cpu = false;
    std::vector<std::string> errors;
    start("diagnostic-read-failure", [](State& s) { s.fail_read = 0x753; }, cpu, errors);
    check(cpu && errors.empty(), "failed diagnostic-only startup read leaves control and EC init intact");
    start("pl4-flag-read-failure", [](State& s) { s.fail_read = 0x727; }, cpu, errors);
    check(!cpu && errors.size() == 1 && errors[0].starts_with("0x726, 0x727: "),
          "unknown PL4 encoding disables CPU power and failed init step is reported");
    start(
        "activation-not-acknowledged",
        [](State& s) {
            s.bytes[0x741] = 0;
            s.fail_write = 0x741;
        },
        cpu, errors);
    check(errors.size() == 2 && errors[0].starts_with("0x741: ") &&
              errors[1].find("not acknowledged") != std::string::npos,
          "unacknowledged activation is a startup warning, not a controller failure");
}
// A GM7ZG as its owner's reports show it (baseboard GMxZGxx, EC 96.0): the EC keeps 0x741 bit 2 for itself, clears
// the Whisper Mode request (0x7C5 bit 6) once it has told the driver, holds a whisper level in 0x7C6 and is in
// Office mode (0x751), with or without a Turbo mode (0x49F bit 1).
void gmxzgxx_firmware(const std::filesystem::path& root, bool turbo) {
    auto path = root / (turbo ? "gmxzgxx-turbo" : "gmxzgxx");
    std::filesystem::create_directories(path);
    auto s = std::make_shared<State>();
    s->amd = true;
    s->consumed = EcWrite{0x7C5, 0, 0x40};
    for (auto [a, v] : {std::pair{0x740, 16},
                        {0x741, 0x24},
                        {0x7D2, 0},
                        {0x456, 0x80},
                        {0x7C5, 0xA0},
                        {0x7C6, 0x1B},
                        {0x751, 0xA0},
                        {0x49F, turbo ? 0x0A : 0x08}})
        s->bytes[a] = static_cast<uint8_t>(v);
    EcSession session([&](const std::wstring&) { return std::make_unique<Fake>(s); }, [](const std::string&) {}, false,
                      [](unsigned) {}, profiles_directory(), Identity{"GMxZGxx", "fixture", "amd", uint8_t{16}});
    Controller c(session, path, [](const std::string&) {}, [](unsigned) {}, {}, false, {}, false);
    auto errors = c.start();
    auto written = [&](int address) {
        std::vector<int> values;
        for (auto [a, v] : s->writes)
            if (a == address) values.push_back(v);
        return values;
    };
    check(session.profile.project_id == "GMxZGxx" && session.selection.method == "baseboard pattern",
          "the GMxZGxx baseboard selects its own profile ahead of the shared project ID");
    check(errors.empty() && written(0x741) == std::vector<int>{0x21},
          "activation sets bit 0 alone where the EC does not acknowledge with bit 2, and is not a warning");
    check(written(0x7C5).front() == 0xC0 && s->bytes[0x7C5] == 0x80 && written(0x7C6).front() == 0x18,
          "Whisper Mode is switched off and the driver told, the fan-curve bit kept and the request not rewritten");
    check(written(0x751).front() == (turbo ? 0x10 : 0x00),
          "init selects the highest operating mode: Turbo where the EC reports it, otherwise Gaming");
}
void gpu_integration(const std::filesystem::path& root) {
    auto backend = std::make_unique<GpuFixture>();
    auto driver = backend.get();
    Rig r(root / "gpu", true, std::move(backend));
    auto& c = *r.controller;
    GpuSettings combined;
    combined.tgp = 70;
    auto sets = driver->sets;
    check(c.execute(GpuApply{combined, true, false, CpuSettings{0, 0, 0, 0}}).code == 1 && r.state->writes.empty() &&
              driver->sets == sets,
          "combined UI power validates CPU before NVIDIA or EC writes");
    auto applied = c.execute(GpuApply{combined, true, false, CpuSettings{100, 150, 200, 95}});
    auto cpu = std::find_if(r.state->writes.begin(), r.state->writes.end(), [](auto w) { return w.first == 0x783; }),
         gpu = std::find_if(r.state->writes.begin(), r.state->writes.end(), [](auto w) { return w.first == 0x744; });
    check(applied.code == 0 && applied.applied && cpu < gpu && gpu != r.state->writes.end(),
          "combined UI power preserves CPU-before-GPU EC order in one explicit application");
    r.state->writes.clear();
    r.state->fail_write = 0x783;
    combined.tgp = 90;
    auto partial = c.execute(GpuApply{combined, true, false, CpuSettings{90, 150, 200, 95}});
    check(partial.code == 1 && partial.partial && driver->request == 70000u &&
              std::none_of(r.state->writes.begin(), r.state->writes.end(), [](auto w) { return w.first == 0x744; }),
          "failed combined CPU batch prevents subsequent GPU power application");
    r.state->fail_write.reset();
    r.state->writes.clear();
    GpuSettings g;
    g.tgp = 70;
    check(c.execute(GpuApply{g}).code == 0 && r.state->bytes[0x744] == 0 && driver->request == 70000u,
          "below-EC-floor request uses EC minimum plus real driver path");
    driver->sleeping = true;
    int before = driver->reads;
    auto status = c.execute(CliCommand{{"status", "--json"}});
    auto j = parse(status.text);
    check(status.code == 0 && j["gpu"]["tgp"]["value"] == 70 && j["gpu"]["requestedWatts"].is_null() &&
              driver->reads == before,
          "entire passive status path preserves below-floor intent without touching sleeping driver");
    c.execute(AcEvent{true});
    c.tick(GetTickCount64() + 9000);
    c.execute(Resume{});
    c.tick(GetTickCount64() + 9000);
    check(driver->reads == before, "AC/resume delayed checks do not contact sleeping GPU");
    driver->sleeping = false;
    auto response = c.execute(CliCommand{{"gpu", "--nvvdd", "125.001A", "--json"}});
    j = parse(response.text);
    check(response.code == 0 && driver->rails.nv.current == 125001 && j["nvvdd"]["limitMa"] == 125001 &&
              driver->request == 70000u,
          "current-only CLI parses exact milliamps once and does not rewrite GPU power");
    auto plain = c.execute(CliCommand{{"status"}});
    check(plain.code == 0 && plain.text.find("NVVDD limit 125.001 A") != std::string::npos &&
              plain.text.find("Clock caps: current controller") != std::string::npos &&
              plain.text.find("board input limiter (IPC)") != std::string::npos,
          "plain GPU status retains source current/telemetry fields and units");
    c.execute(Visibility{true});
    r.state->reads.clear();
    before = driver->reads;
    auto live = c.presentation(false, true, 0);
    check(r.state->reads.empty() && driver->reads == before + 1 && live["gpuLive"]["nvvdd"]["measuredMa"] == 123456,
          "Power tab live refresh reads only driver telemetry, no EC bytes");
    c.execute(UiPage{6});
    before = driver->reads;
    auto info = c.presentation(false, false, 6);
    auto again = c.presentation(false, false, 6);
    check(info["gpuBudget"]["laptopWatts"] == 250 && !again.contains("gpuBudget") && driver->reads == before + 1,
          "System Info reads driver budgets at most every five seconds");
    check(again.at("fan") == info.at("fan") && again.at("advanced") == info.at("advanced"),
          "a presentation the UI never received loses nothing: the next one carries the same owned state");
    Rig driverless(root / "nvidia-unoffered");
    check(c.presentation(true, false, -2)["nvidiaOffered"] == true &&
              driverless.controller->presentation(true, false, -2)["nvidiaOffered"] == false &&
              !nv::supported_generation(0x2520) && !nv::supported_generation(0x25FB) &&
              nv::supported_generation(0x2684) && nv::supported_generation(0x28A0) && nv::supported_generation(0x2C18),
          "NVIDIA controls are offered with a driver, and by device ID from RTX 40 on (not the RTX 3060 Laptop)");
    c.execute(UiPage{0});
    c.execute(Visibility{false});
    before = driver->sets;
    check(c.execute(CliCommand{{"gpu", "--nvvdd", "125.0001A"}}).code == 2 && driver->sets == before,
          "fractional milliamp request fails without writes");
    check(c.execute(CliCommand{{"gpu", "--nvvdd", "200A"}}).code == 1 && driver->sets == before,
          "CLI above active ceiling refuses without restart or current writes");
    driver->fail_budget = true;
    r.state->writes.clear();
    GpuSettings above;
    above.tgp = 200;
    auto refused_budget = c.execute(GpuApply{above});
    check(refused_budget.code == 1 && !refused_budget.partial && r.state->writes.empty() && driver->request == 70000u &&
              driver->enabled,
          "unsupported budget refuses above-stock GPU EC/F8 requests without discarding the working owner");
    above.tgp = 175;
    above.dynamic_boost_enabled = false;
    refused_budget = c.execute(GpuApply{above});
    check(
        refused_budget.code == 1 && !refused_budget.partial && r.state->writes.empty() && driver->request == 70000u,
        "unlocked stock-ceiling request also qualifies the live budget before EC/F8 writes when Dynamic Boost is off");
    driver->fail_budget = false;
    driver->request = {};
    status = c.execute(CliCommand{{"status", "--json"}});
    j = parse(status.text);
    check(j["gpu"]["tgp"]["value"] == 95 && j["gpu"]["requestedWatts"].is_null(),
          "awake status drops cached below-floor setpoint when driver reset cleared the actual request");
    auto p = profile();
    p.gpu->bios_override_enabled = false;
    write_json(root / "gpu/userprofile_1.json", p, true);
    auto loaded = c.execute(SlotLoad{1, false});
    check(loaded.code == 0 && driver->enabled && driver->rails.nv.current == 120000 &&
              driver->rails.ms->current == 30000,
          "automatic legacy slot retains unlock but restores unspecified stock currents");
    p.gpu->bios_override_enabled = true;
    p.gpu->nvvdd_ma = 160000;
    p.gpu->board_input_ma = 12000;
    driver->rails.nv.max = 130000;
    write_json(root / "gpu/userprofile_1.json", p, true);
    loaded = c.execute(SlotLoad{1, false});
    check(loaded.code == 0 && driver->restarts == 0 && driver->rails.nv.current == 130000 &&
              loaded.text.find("restart") != std::string::npos,
          "automatic slot clamps active currents, skips only unsupported board input, and reports notice");
    check(c.execute(DlppcApply{true}).code == 0 && read_json(root / "gpu/settings.json")["disableDlppc"] == true,
          "DLPPC uses existing global preference storage");
    driver->dlppc_active = true;
    c.execute(AcEvent{false});
    c.tick(GetTickCount64() + 6000);
    check(!driver->dlppc_active, "event-delayed DLPPC reapplication restores saved disable after driver reset");
    driver->reloaded = true;
    auto logged = r.diagnostics.size();
    c.execute(AcEvent{true});
    c.tick(GetTickCount64() + 6000);
    check(
        !driver->reloaded &&
            std::any_of(r.diagnostics.begin() + logged, r.diagnostics.end(),
                        [](auto& s) { return s.find("current limits were reset by the driver") != std::string::npos; }),
        "event-delayed check reapplies current limits a driver reload reset");
    auto saved = c.execute(SlotSave{2});
    auto capture = read_json(root / "gpu/userprofile_2.json");
    check(saved.code == 0 && capture["gpu"]["nvvddMilliamps"] == 130000 &&
              capture["gpu"]["biosOverrideEnabled"] == true,
          "real owner capture marks override only when captured settings need it");
    auto no_rails = profile();
    no_rails.gpu->bios_override_enabled = true;
    write_json(root / "gpu/userprofile_3.json", no_rails, true);
    driver->fail_currents = true;
    check(c.execute(SlotLoad{3, false}).code == 0,
          "explicit override profile without currents does not depend on current-policy preflight");
    driver->fail_currents = false;
    check(c.execute(ThermalTest{}).code == 0 && driver->request && *driver->request <= 95000,
          "GPU thermal hold includes verified lower driver request");
    auto other = std::make_unique<GpuFixture>();
    auto restart_driver = other.get();
    other->enabled = false;
    Rig* pending = nullptr;
    bool trip_pending = true;
    Rig restarted(root / "gpu-restart", true, std::move(other), [&](std::function<void()> work) {
        if (!pending || !trip_pending) {
            work();
            return;
        }
        trip_pending = false;
        auto& ctrl = *pending->controller;
        pending->state->bytes[0x44F] = 80;
        ctrl.wait_tick();
        ctrl.wait_tick();
        ctrl.wait_tick();
        check(ctrl.thermal().tripped(), "thermal sampling continues while restart work is outstanding");
        check(std::none_of(pending->state->writes.begin(), pending->state->writes.end(),
                           [](auto w) { return w.first >= 0xF00 && w.first < 0xF60; }),
              "normal linked-fan writes pause during GPU restart; emergency EC actions remain serialized");
        work();
    });
    pending = &restarted;
    auto linked_fan = *profile().fan;
    linked_fan.linked = true;
    restarted.controller->execute(FanApply{linked_fan});
    restarted.state->writes.clear();
    restarted.controller->execute(ProtectionApply{{true, 50, true, true, false}});
    auto unlocked = restarted.controller->execute(GpuUnlock{true});
    check(unlocked.code == 0 && restart_driver->restarts == 1 && restarted.controller->thermal().complete() &&
              restart_driver->request && *restart_driver->request <= 95000,
          "restart completion invalidates old verification and applies intervening thermal hold before normal power");
    auto failed_driver = std::make_unique<GpuFixture>();
    auto failed_gpu = failed_driver.get();
    failed_driver->enabled = false;
    failed_driver->fail_configure = true;
    Rig failed(root / "gpu-restart-failed", true, std::move(failed_driver));
    auto failure = failed.controller->execute(GpuUnlock{true});
    check(failure.code == 1 && failure.partial && failed.controller->execute(GpuApply{g}).code == 1,
          "failed restart cannot authorize or report normal GPU application");
    check(failed.controller->execute(ThermalTest{}).code == 0 && failed_gpu->request && *failed_gpu->request <= 95000,
          "uncertain restart still attempts and verifies both EC and driver emergency minimum");
    for (bool asleep : {false, true}) {
        auto unreadable = std::make_unique<GpuFixture>();
        auto blind_gpu = unreadable.get();
        (asleep ? unreadable->sleeping : unreadable->fail_budget) = true;
        Rig blind(root / (asleep ? "gpu-hold-asleep" : "gpu-hold-no-budget"), true, std::move(unreadable));
        auto& held = *blind.controller;
        held.execute(ProtectionApply{{false, 50, true, true, false}});
        held.execute(ThermalTest{});
        bool written = blind.state->bytes[0x744] == 0 && blind.state->bytes[0x745] == 0;
        check(written && held.thermal().complete() == !asleep,
              asleep ? "a hold reaches the EC and stays unverified while the unlocked driver cannot be read"
                     : "a failed budget read keeps a hold from neither the EC nor the driver");
        blind_gpu->sleeping = false;
        for (int i = 0; i < 5; ++i) held.tick();
        check(held.thermal().complete() && blind_gpu->request && *blind_gpu->request <= 95000,
              "the driver half of a hold is retried until it verifies");
    }
    auto untouched = std::make_unique<GpuFixture>();
    untouched->enabled = false;
    bool allocation_failure = true;
    Rig allocation(root / "gpu-allocation-failure", true, std::move(untouched), [&](std::function<void()> work) {
        if (allocation_failure) {
            allocation_failure = false;
            throw std::bad_alloc();
        }
        work();
    });
    auto no_change = allocation.controller->execute(GpuUnlock{true});
    g.tgp = 120;
    check(no_change.code == 1 && !no_change.partial && allocation.controller->execute(GpuApply{g}).code == 0,
          "pre-work allocation failure does not latch restart uncertainty or claim partial hardware changes");
    auto locked_driver = std::make_unique<GpuFixture>();
    locked_driver->enabled = false;
    locked_driver->fail_currents = true;
    Rig locked(root / "gpu-stock-no-rails", true, std::move(locked_driver));
    write_json(root / "gpu-stock-no-rails/userprofile_1.json", profile(), true);
    check(locked.controller->execute(SlotLoad{1, false}).code == 0,
          "connected locked stock profile does not read unused current policies");
    Rig* defaults_pending = nullptr;
    bool defaults_trip = true;
    auto default_driver = std::make_unique<GpuFixture>();
    auto defaults_gpu = default_driver.get();
    Rig defaults(root / "gpu-defaults-trip", true, std::move(default_driver), [&](std::function<void()> work) {
        if (defaults_pending && defaults_trip) {
            defaults_trip = false;
            auto& s = *defaults_pending->state;
            check(s.bytes[0x783] == 0 && s.bytes[0x744] == 0 && (s.bytes[0x751] & 64) == 0,
                  "firmware EC defaults finish before slow NVIDIA restoration begins");
            s.bytes[0x44F] = 80;
            for (int i = 0; i < 3; ++i) defaults_pending->controller->wait_tick();
        }
        work();
    });
    defaults_pending = &defaults;
    defaults.controller->execute(ProtectionApply{{true, 50, true, true, false}});
    auto reset = defaults.controller->execute(DefaultsApply{""});
    auto& ds = *defaults.state;
    check(reset.code == 0 && defaults_gpu->restarts == 1 && defaults.controller->thermal().complete() &&
              ds.bytes[0x783] == control_limit(defaults.session->profile, "PL1").min && ds.bytes[0x744] == 0 &&
              (ds.bytes[0x751] & 64) != 0,
          "trip during firmware defaults/restart retains GPU/CPU/fan holds without normal post-wait overwrite");
    Rig* capture_pending = nullptr;
    bool capture_trip = true;
    Rig interrupted_capture(root / "gpu-capture-trip", true, std::make_unique<GpuFixture>(),
                            [&](std::function<void()> work) {
                                if (capture_pending && capture_trip) {
                                    capture_trip = false;
                                    capture_pending->state->bytes[0x44F] = 80;
                                    for (int i = 0; i < 3; ++i) capture_pending->controller->wait_tick();
                                }
                                work();
                            });
    capture_pending = &interrupted_capture;
    interrupted_capture.controller->execute(ProtectionApply{{true, 50, true, true, false}});
    auto refused = interrupted_capture.controller->execute(SlotSave{1});
    check(refused.code == 1 && !std::filesystem::exists(root / "gpu-capture-trip/userprofile_1.json") &&
              interrupted_capture.controller->thermal().complete(),
          "trip during slow NVIDIA capture cannot overwrite a normal slot with emergency settings");
    check(!refused.partial && refused.text.find("Partial") == std::string::npos,
          "a command that wrote nothing is not called partial because a trip wrote during its wait");
    Rig* combined_pending = nullptr;
    bool combined_trip = true;
    auto combined_driver = std::make_unique<GpuFixture>();
    auto combined_gpu = combined_driver.get();
    size_t trip_writes = 0;
    Rig combined_rig(root / "gpu-combined-trip", true, std::move(combined_driver), [&](std::function<void()> work) {
        auto sets = combined_gpu->sets;
        work();
        if (combined_pending && combined_trip && combined_gpu->sets > sets) {
            combined_trip = false;
            combined_pending->state->bytes[0x44F] = 80;
            for (int i = 0; i < 3; ++i) combined_pending->controller->wait_tick();
            trip_writes = combined_pending->state->writes.size();
        }
    });
    combined_pending = &combined_rig;
    combined_rig.controller->execute(ProtectionApply{{true, 50, true, true, false}});
    GpuSettings with_currents;
    with_currents.tgp = 120;
    with_currents.nvvdd_ma = 125000;
    auto& cs = *combined_rig.state;
    combined_rig.controller->execute(GpuApply{with_currents, true, false, CpuSettings{110, 150, 200, 95}});
    check(!combined_trip && combined_rig.controller->thermal().tripped() &&
              std::none_of(cs.writes.begin() + trip_writes, cs.writes.end(),
                           [](auto w) { return w.first == 0x783 && w.second == 110; }) &&
              cs.bytes[0x783] == control_limit(combined_rig.session->profile, "PL1").min,
          "trip during NVIDIA work of a combined apply keeps the CPU hold without a transient normal write");
    auto startup_path = root / "gpu-saved-dlppc";
    std::filesystem::create_directories(startup_path);
    {
        ProfileStore store(startup_path, false);
        store.set_disable_dlppc(true);
    }
    auto saved_driver = std::make_unique<GpuFixture>();
    auto saved_gpu = saved_driver.get();
    Rig saved_rig(startup_path, true, std::move(saved_driver));
    check(!saved_gpu->dlppc_active, "only saved DLPPC disable is reapplied at controller startup");
    Handle lock(CreateFileW((startup_path / "settings.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, 0, nullptr));
    auto not_saved = saved_rig.controller->execute(DlppcApply{false});
    check(not_saved.code == 1 && not_saved.partial && saved_gpu->dlppc_active &&
              read_json(startup_path / "settings.json")["disableDlppc"] == true,
          "DLPPC save failure rolls back stored preference, reports unsaved hardware change without invented rollback");
}
// The GPU temperature target: per slot, within the driver's range, restored after a driver reset and by defaults.
void gpu_temp_target(const std::filesystem::path& root) {
    auto owned = std::make_unique<GpuFixture>();
    auto driver = owned.get();
    auto path = root / "gpu-temp-target";
    Rig r(path, true, std::move(owned));
    auto& c = *r.controller;
    auto status = parse(c.execute(CliCommand{{"status", "--json"}}).text);
    check(status["gpu"]["tempTarget"] == Json{{"value", 87}, {"min", 75}, {"max", 87}, {"default", 87}},
          "status reports the driver's GPU temperature target and range");
    int sets = driver->sets;
    check(c.execute(CliCommand{{"gpu", "--temp-target", "88"}}).code == 1 && driver->sets == sets,
          "a temperature target above the driver's maximum is refused without writes");
    auto set = c.execute(CliCommand{{"gpu", "--temp-target", "80", "--json"}});
    check(set.code == 0 && driver->target.current == 80 && parse(set.text)["tempTarget"]["value"] == 80 &&
              r.state->writes.empty(),
          "the CLI sets the temperature target through the driver alone");
    auto p = profile();
    p.gpu->temp_target = 70;
    write_json(path / "userprofile_1.json", p, true);
    r.state->writes.clear();
    check(c.execute(SlotLoad{1}).code == 0 && !r.state->writes.empty() && driver->target.current == 80,
          "a slot temperature target outside the GPU's range is skipped and the rest of the slot applies");
    p.gpu->temp_target = 78;
    write_json(path / "userprofile_1.json", p, true);
    check(c.execute(SlotLoad{1}).code == 0 && driver->target.current == 78, "a slot applies its temperature target");
    driver->target.current = 87; // A driver reload starts the target at its default again.
    c.execute(AcEvent{false});
    c.execute(AcEvent{true});
    c.tick(GetTickCount64() + 6000);
    check(driver->target.current == 78, "the delayed GPU check restores a temperature target the driver reset");
    check(c.execute(SlotSave{2}).code == 0 && read_json(path / "userprofile_2.json")["gpu"]["tempTargetC"] == 78,
          "a saved slot records the temperature target");
    write_json(path / "userprofile_3.json", profile(), true);
    check(c.execute(SlotLoad{3}).code == 0 && driver->target.current == 78,
          "a slot saved without a temperature target leaves the driver's as it is");
    c.execute(DefaultsApply{""});
    check(driver->target.current == 87, "firmware defaults restore the driver's default temperature target");
}
// Fully disconnect dGPU: the BIOS ejects only a sleeping GPU, and a slot keeps the choice.
struct DgpuFixture : dgpu::Switch {
    GpuFixture& driver; // Its sleeping flag makes any contact fail, here while the GPU is gone.
    bool gone = false, sleeps = false, safe = true, fail = false;
    int ejects = 0;
    explicit DgpuFixture(GpuFixture& d) : driver(d) {}
    bool supported() override { return true; }
    bool present() override { return !gone; }
    bool asleep() override { return !gone && sleeps; }
    bool safe_display() override { return safe; }
    bool disconnect() override {
        ++ejects;
        if (fail) throw std::runtime_error("fixture eject failure");
        return driver.sleeping = gone = true;
    }
    void reconnect() override {
        if (fail) throw std::runtime_error("fixture reconnect failure");
        driver.sleeping = gone = false;
        driver.target.current = 87; // The driver starts with its defaults.
    }
};
void dgpu_mode(const std::filesystem::path& root) {
    auto path = root / "dgpu-mode";
    std::filesystem::create_directories(path);
    auto owned = std::make_unique<GpuFixture>();
    auto& driver = *owned;
    auto gpu = std::make_unique<DgpuFixture>(driver);
    auto& sw = *gpu;
    auto slot = [&](int n, bool dgpu, int tgp, std::optional<int> target, std::optional<int> ma) {
        auto p = profile();
        p.disconnect_dgpu = dgpu;
        p.gpu->tgp = tgp;
        p.gpu->temp_target = target;
        p.gpu->nvvdd_ma = ma;
        write_json(path / ("userprofile_" + std::to_string(n) + ".json"), p, true);
    };
    slot(1, true, 120, 80, 125000);
    slot(2, true, 110, 78, {});
    slot(3, false, 115, 79, {});
    {
        ProfileStore store(path, false);
        store.select(1);
    }
    Rig r(path, false, std::move(owned));
    auto& c = *r.controller;
    c.dgpu_switch(std::move(gpu));
    c.start();
    ULONGLONG now = GetTickCount64() + 5000;
    auto ticks = [&] {
        for (int i = 0; i < 3; ++i) c.tick(now += 5000);
    };
    auto shown = [&](const char* text) {
        return c.presentation()["dgpuStatus"].get<std::string>().find(text) != std::string::npos;
    };
    ticks();
    check(!sw.gone && !sw.ejects && shown("Waiting") && c.presentation()["dgpuDisconnect"] == true,
          "the startup slot waits while another app keeps the GPU awake");
    sw.sleeps = true;
    sw.safe = false;
    ticks();
    check(!sw.ejects && shown("display"), "a GPU that drives a display is not disconnected");
    sw.safe = true;
    ticks();
    check(sw.gone && sw.ejects == 1 && shown("is disconnected"), "it is disconnected once it sleeps");
    check(c.execute(SlotSave{1}).code == 0, "a slot saves while the GPU is gone");
    auto saved = read_json(path / "userprofile_1.json");
    check(saved["disconnectDgpu"] == true && saved["gpu"]["nvvddMilliamps"] == 125000 &&
              saved["gpu"]["tempTargetC"] == 80,
          "that save keeps the choice and the settings only the driver knows");
    r.state->writes.clear();
    check(c.execute(SlotLoad{2}).code == 0 && sw.gone && !r.state->writes.empty() &&
              c.presentation()["dgpuDisconnect"] == true,
          "another slot that disconnects applies its EC settings and leaves the GPU disconnected");
    check(c.execute(GpuUnlock{false}).code == 1, "driver commands are refused while the GPU is gone");
    saved = c.execute(SlotSave{4}).code == 0 ? read_json(path / "userprofile_4.json") : Json{};
    check(saved["gpu"]["tempTargetC"] == 78, "a slot loaded while the GPU is gone saves its own driver settings");
    c.execute(SlotLoad{2});
    check(c.execute(DgpuDisconnect{false}).code == 0 && !sw.gone, "a manual reconnect brings the GPU back");
    ticks();
    check(!sw.gone && driver.target.current == 78, "the active slot is then applied again");
    c.execute(DgpuDisconnect{true});
    ticks();
    check(sw.gone && c.execute(SlotLoad{3}).code == 0 && !sw.gone && driver.target.current == 79,
          "a slot with it off reconnects the GPU before its GPU settings");
    sw.sleeps = false;
    c.execute(SlotLoad{1});
    ticks();
    c.execute(SlotLoad{3});
    sw.sleeps = true;
    ticks();
    check(!sw.gone && c.presentation()["dgpuDisconnect"] == false, "a slot with it off cancels a waiting disconnect");
    sw.fail = true;
    int ejects = sw.ejects;
    c.execute(DgpuDisconnect{true});
    ticks();
    check(sw.ejects == ejects + 1 && shown("fixture eject failure"), "a failed disconnect is reported, not repeated");
    sw.fail = false;
    c.execute(DgpuDisconnect{true});
    ticks();
    sw.fail = true;
    r.state->writes.clear();
    check(c.execute(SlotLoad{3}).code == 0 && !r.state->writes.empty() && shown("fixture reconnect failure"),
          "a failed reconnect is reported and the rest of the slot applies");
    sw.fail = false;
    check(c.execute(DgpuDisconnect{false}).code == 0 && shown("is connected"), "applying again retries it");
    Rig other(root / "dgpu-unsupported");
    check(other.controller->execute(DgpuDisconnect{true}).code == 1 &&
              other.controller->presentation()["dgpuStatus"] == "",
          "it is refused on other boards");
}
// A GPU with the V/F curve packets of vf_fixture. Its restart puts the driver's equations and offsets back to stock, as
// measured on the RTX 5090 Laptop GPU.
struct VfGpu : GpuFixture {
    vf_fixture::Driver driver;
    std::map<uint32_t, int> calls;
    nv::Api connection{[this](uint32_t id, nv::Bytes& b) {
        ++calls[id];
        driver.call(id, b);
    }};
    VfGpu() {
        connection.identity.device = 0x2c58;
        connection.identity.bios = "98.03.5e.00.1e";
        connection.identity.driver = "621.24";
    }
    nv::Api& api() override { return connection; }
    void configure(bool unlock, const GpuSettings& g, bool allow) override {
        int before = restarts;
        GpuFixture::configure(unlock, g, allow);
        if (restarts != before) {
            driver.live = driver.s.records;
            driver.offsets = {};
        }
    }
};
// A slot's V/F curve: written through vf::apply alone and only where the GPU differs, stored by Save, written again
// after a GPU restart, and skipped like the temperature target where it cannot apply.
void gpu_vf_curve(const std::filesystem::path& root) {
    auto path = root / "gpu-vf-curve";
    auto owned = std::make_unique<VfGpu>();
    auto gpu = owned.get();
    auto& d = gpu->driver;
    auto identity = nv::vf::gpu(gpu->connection.identity, d.s.info_trimmed());
    nv::vf::save_stock(path / "VfCurve", identity, d.s.records_trimmed());
    // The low line moved (k0 of equation 6) and one point offset.
    auto curve = [&](float k0, int offset) {
        nv::vf::Curve c{identity};
        auto r = nv::vf::record(d.s.records, 6);
        c.records[6] = nv::Bytes(r.begin(), r.end());
        vf_fixture::put_f32(c.records[6], 76, k0);
        c.offsets_khz.assign(96, 0);
        c.offsets_khz[90] = offset;
        return c;
    };
    auto stock = nv::vf::Curve{identity, {}, std::vector<int>(96, 0), 0};
    auto on_gpu = [&](const nv::vf::Curve& c) {
        for (int i = 0; i < d.s.equations; ++i)
            if (!std::ranges::equal(nv::vf::record(d.live, i), c.records.contains(i)
                                                                   ? std::span<const uint8_t>(c.records.at(i))
                                                                   : nv::vf::record(d.s.records, i)))
                return false;
        return std::equal(c.offsets_khz.begin(), c.offsets_khz.end(), d.offsets.begin()) &&
               (!c.memory_khz || (d.offsets[99] == *c.memory_khz && d.offsets[100] == *c.memory_khz));
    };
    auto slot_json = [&](const nv::vf::Curve& c, int global) {
        return Json{{"curve", nv::vf::to_json(c)}, {"tune", {{"global", global}}}};
    };
    auto slot = [&](int n, Json vf) {
        auto p = profile();
        p.gpu->vf_curve = std::move(vf);
        write_json(path / ("userprofile_" + std::to_string(n) + ".json"), p, true);
    };
    auto c1 = curve(320, 15000), c2 = curve(340, 30000), other = c1;
    c2.memory_khz = 500000;
    other.gpu.driver = "620.00";
    slot(1, slot_json(c1, 5));
    slot(2, slot_json(c2, 10));
    slot(3, nullptr);
    slot(4, slot_json(other, 1));
    Rig r(path, true, std::move(owned));
    auto& c = *r.controller;
    check(c.execute(SlotLoad{1}).code == 0 && on_gpu(c1) && d.sets == std::vector{6} && d.offset_sets == 1 &&
              !gpu->calls.contains(0xb9da41d6),
          "a slot writes its V/F curve through the apply path alone, without the tuner's variable reads");
    d.sets.clear();
    d.offset_sets = 0;
    auto logged = r.diagnostics.size();
    check(c.execute(SlotLoad{2}).code == 0 && on_gpu(c2) && d.sets == std::vector{6} && d.offset_sets == 1 &&
              std::find(r.diagnostics.begin() + logged, r.diagnostics.end(),
                        "Slot V/F curve applied: 1 equation, 1 offset and the memory offset written") !=
                  r.diagnostics.end(),
          "switching slots writes only the equations and offsets that differ, the memory offset with the offsets");
    d.sets.clear();
    d.offset_sets = 0;
    check(c.execute(SlotLoad{2}).code == 0 && d.sets.empty() && d.offset_sets == 0,
          "a slot whose curve is already on the GPU writes nothing to it");
    check(c.execute(SlotLoad{3}).code == 0 && on_gpu(c2), "a slot without a V/F curve leaves the GPU's");
    check(c.execute(SlotSave{3}).code == 0 &&
              read_json(path / "userprofile_3.json")["gpu"]["vfCurve"] == slot_json(c2, 10),
          "Save stores the curve on the GPU with its tune");
    // What the tab says about the loaded profile beside its status.
    auto saved = [&] { return c.execute(UiRead{0}).peripherals->at("ui").value("vfSaved", -1); };
    check(saved() == 1, "the status says that the loaded profile has the curve on the GPU");
    check(c.execute(VfRead{}).vf->tune == Json{{"global", 10}}, "the tab reads the tune of the applied slot's curve");
    check(c.execute(GpuUnlock{false}).code == 0 && gpu->restarts == 1 && on_gpu(stock),
          "a GPU restart puts the stock curve back");
    c.tick(GetTickCount64() + 4000);
    check(on_gpu(c2), "the delayed GPU check writes the slot's curve again after the restart");
    check(!c.execute(UiRead{0}).peripherals->at("ui").at("vfForeign"),
          "switching between slots' curves and a GPU restart are not another tool's overclock");
    d.offsets[10] = 45000; // another tool's offset over the slot's curve
    check(c.execute(SlotLoad{2}).code == 0 && on_gpu(c2) && c.execute(UiRead{0}).peripherals->at("ui").at("vfForeign"),
          "a slot's curve replaces another tool's offsets and the status says so");
    logged = r.diagnostics.size();
    r.state->writes.clear();
    check(c.execute(SlotLoad{4}).code == 0 && !r.state->writes.empty() && on_gpu(c2) &&
              std::any_of(r.diagnostics.begin() + logged, r.diagnostics.end(),
                          [](auto& s) {
                              return s.starts_with(
                                  "Slot V/F curve not applied: This V/F curve was made for driver 620.00");
                          }),
          "a curve made for another driver is logged and skipped before any write, and the rest of the slot applies");
    check(saved() == 2, "the status says that the loaded profile has another curve than the GPU");
    check(c.execute(VfApply{std::nullopt, {{"global", 0}}}).code == 0 && on_gpu(stock) &&
              c.execute(SlotSave{5}).code == 0 &&
              read_json(path / "userprofile_5.json")["gpu"]["vfCurve"] == slot_json(stock, 0),
          "after Restore stock, Save stores stock as a curve without records and with the memory offset 0");
    check(c.execute(SlotLoad{1}).code == 0 && on_gpu(c1) && c.execute(SlotLoad{5}).code == 0 && on_gpu(stock),
          "a slot saved at stock puts stock back");
    auto slot5 = [&] { return read_json(path / "userprofile_5.json")["gpu"]["vfCurve"]; };
    check(c.execute(VfForget{}).code == 0 && slot5().is_null() && c.execute(SlotSave{5}).code == 0 &&
              slot5().is_null() && c.execute(SlotLoad{1}).code == 0 && c.execute(SlotLoad{5}).code == 0 && on_gpu(c1),
          "Remove from profile takes the curve out of the loaded slot, a later Save keeps it out, and loading the "
          "slot then leaves the GPU's curve");
    check(saved() == 0, "the status says that the loaded profile has no V/F curve");
    // A run that wrote no curve sends no V/F packet, and its Save keeps the slot's own curve.
    auto quiet_path = root / "gpu-vf-curve-untouched";
    auto quiet_owned = std::make_unique<VfGpu>();
    auto quiet = quiet_owned.get();
    std::filesystem::create_directories(quiet_path);
    write_json(quiet_path / "userprofile_1.json", read_json(path / "userprofile_2.json"), true);
    Rig q(quiet_path, true, std::move(quiet_owned));
    check(q.controller->execute(SlotSave{1}).code == 0 &&
              read_json(quiet_path / "userprofile_1.json")["gpu"]["vfCurve"] == slot_json(c2, 10) &&
              quiet->calls.empty(),
          "without a curve written this run, nothing calls the V/F packets and Save keeps the slot's curve");
}
void integration(const std::filesystem::path& root) {
    Rig r(root / "integrated");
    auto& c = *r.controller;
    auto s = r.state;
    check(c.execute(CpuApply{{0, 0, 0, 0}}).code == 1 && s->writes.empty(),
          "zero-valued CPU group fails before any write");
    auto partial_limits = r.session->profile;
    partial_limits.limits.erase("PL1");
    check(cpu_writes(partial_limits, {15, 150, 200, 95}).front().value == 15 && !partial_limits.limits.contains("PL1"),
          "per-key controller fallback does not change whole-map default semantics");
    write_json(root / "integrated/userprofile_1.json", {{"gpuFailsafe", nullptr}}, false);
    check(c.execute(SlotLoad{1}).code == 1 && s->writes.empty(), "null required persisted group fails before writes");
    write_json(root / "integrated/userprofile_1.json", {{"fan", {{"cpuCurve", {{"tempUp", nullptr}}}}}}, false);
    check(c.execute(SlotLoad{1}).code == 1 && s->writes.empty(),
          "null required fan array is not defaulted into an applicable curve");
    auto oversized = *profile().fan;
    Curve large;
    for (int i = 0; i < 17; ++i) {
        large.temp_up.push_back(19 + i * 4);
        large.duty.push_back(i * 10);
    }
    oversized.cpu_curve = large;
    check(c.execute(FanApply{oversized}).code == 1 && s->writes.empty(),
          "oversized active fan curve is refused rather than silently truncated");
    auto p = profile();
    p.cpu->temp_limit = 200;
    write_json(root / "integrated/userprofile_1.json", p, true);
    check(c.execute(SlotLoad{1}).code == 1 && s->writes.empty(),
          "invalid final CPU profile field blocks unrelated fan writes");
    p = profile();
    p.project_id = "other-model";
    write_json(root / "integrated/userprofile_1.json", p, true);
    check(c.execute(SlotLoad{1}).code == 1 && s->writes.empty(), "foreign-model slot refuses before any core write");
    p = profile();
    write_json(root / "integrated/userprofile_1.json", p, true);
    check(c.execute(SlotLoad{1}).code == 0 && c.active_slot() == 1,
          "real slot load applies on controller and commits selection");
    check(s->bytes[0x783] == 100 && s->bytes[0x744] == 25 && s->bytes[0x7A6] == 0x80,
          "slot values and runtime battery bit3 preserve unrelated bits");
    check(s->writes.front().first == 0x7C5 && s->writes[96].first == 0x7C6, "slot fan tables precede CPU/GPU settings");
    s->writes.clear();
    auto status = c.execute(CliCommand{{"status", "--json"}});
    auto j = parse(status.text);
    check(status.code == 0 && j["model"] == "IDY_7Y" && j["cpu"]["pl4"]["value"] == 200 && s->writes.empty(),
          "native status JSON reads live settings without writes");
    for (auto args : std::vector<std::vector<std::string>>{{"cpu", "--pl1", "80", "--pl1", "90"},
                                                           {"cpu", "--pl1", "80", "--temp-limit", "no"},
                                                           {"fan", "boost", "ON"}})
        check(c.execute(CliCommand{args}).code == 2 && s->writes.empty(),
              "invalid CLI request refuses without hardware writes");
    check(c.execute(CliCommand{{"gpu", "--nvvdd", "0.0001A"}}).code == 1 && s->writes.empty(),
          "disconnected current request refuses before numeric parsing, matching source ordering");
    check(c.execute(CliCommand{{"cpu", "--pl1", "80", "--json"}}).code == 0 && s->bytes[0x783] == 80,
          "native CLI uses real CPU controller");
    s->writes.clear();
    s->fail_write = 0xF22;
    auto failed = c.execute(FanApply{*p.fan});
    check(failed.code == 1 && failed.partial && failed.fan_application == FanApplication::partial &&
              s->writes.back().first != 0x7C6,
          "partial fan write loses applied confidence and reports failure without final latch");
    s->fail_write.reset();
    s->writes.clear();
    check(c.execute(FanApply{*p.fan}).fan_application == FanApplication::applied && s->writes.size() == 97,
          "fan retry sends entire required batch and commits applied confidence");
    auto f = *p.fan;
    f.linked = true;
    s->writes.clear();
    check(c.execute(FanApply{f}).code == 0 && c.linked() && s->writes.size() == 97,
          "linked enable synchronously writes fresh safety curves");
    s->writes.clear();
    c.tick();
    c.tick();
    check(s->writes.empty(), "stable linked duty/headroom does not rewrite curves");
    auto edit = f;
    edit.cpu_curve->temp_up[1] += 1;
    check(c.execute(FanEdit{edit}).code == 0 && s->writes.empty() &&
              c.fan_intent().cpu_curve->temp_up[1] == edit.cpu_curve->temp_up[1],
          "linked editor updates owned intent without immediate or redundant hardware writes");
    check(c.execute(FanRead{}).code == 1 && c.linked(),
          "EC Read cannot replace the linked editor with temporary safety ramps");
    s->fail_read = 0x44F;
    c.tick();
    check(s->writes.empty() && s->bytes[0xF29] == 200 && s->bytes[0xF59] == 200,
          "invalid sensors retain crash-safe tails");
    s->fail_read.reset();
    s->bytes[0x43E] = 70;
    s->fail_write = 0xF22;
    c.tick();
    s->fail_write.reset();
    s->writes.clear();
    c.tick();
    check(s->writes.size() == 97, "partial linked batch is retried even when duty request repeats");
    f.linked = false;
    c.execute(FanApply{f});
    s->writes.clear();
    c.tick();
    check(s->writes.empty(), "linked disable writes panel curves once and unsubscribes");
    auto save = c.execute(SlotSave{2});
    check(save.saved && save.code == 0, "controller captures and saves a normal slot");
    auto saved = read_json(root / "integrated/userprofile_2.json").get<UserProfile>();
    check(saved.fan->cpu_curve->temp_up.size() == 16 && saved.fan->cpu_curve->temp_down[1] == 15 &&
              saved.fan->cpu_curve->temp_down[15] == 255,
          "capture recomputes hysteresis and padding before serialization");
    {
        Handle lock(CreateFileW((root / "integrated/settings.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, 0, nullptr));
        auto partial = c.execute(SlotSave{3});
        check(partial.code == 1 && !partial.saved && partial.partial && partial.slot_committed &&
                  c.active_slot() == 2 && std::filesystem::exists(root / "integrated/userprofile_3.json") &&
                  partial.text.find("was saved") != std::string::npos,
              "committed slot plus failed selection save reports partial outcome and retains selection");
        partial = c.execute(SlotLoad{1});
        check(partial.code == 1 && partial.applied && !partial.saved && c.active_slot() == 1,
              "successful synchronous load plus failed selection save does not claim rollback");
    }
    c.execute(SlotLoad{2});
    s->bytes[0x741] = 0;
    s->ignore = 0x783;
    s->recover_on_activation = true;
    s->bytes[0x783] = 100;
    auto lost = c.execute(CpuApply{{90, 150, 200, 95}});
    check(lost.code == 1 && lost.partial, "activation loss cannot falsely complete a recovered single-write retry");
    c.tick();
    check(s->bytes[0x783] == 80, "deferred nonrecursive recovery reapplies active saved slot once");
    c.execute(Resume{});
    s->reads.clear();
    c.tick();
    check(!s->reads.empty() && !s->reads.contains(0x741),
          "resume keeps monitoring and defers activation probing during three-second settle");
    Sleep(3100);
    s->reads.clear();
    c.tick();
    check(s->reads[0x741] == 1, "settled resume and watchdog share one activation probe");
}
// A slot verifies its CPU temperature limit after the GPU step, which runs during the EC's readback delay.
void deferred_cpu_limit(const std::filesystem::path& root) {
    auto path = root / "deferred-cpu-limit";
    Rig r(path);
    auto& s = *r.state;
    write_json(path / "userprofile_1.json", profile(), true);
    auto wrote = [&](int address) {
        return std::ranges::any_of(s.writes, [&](const auto& w) { return w.first == address; });
    };
    auto loaded = r.controller->execute(SlotLoad{1});
    check(loaded.code == 0 && s.bytes[0x463] == 10 && s.reads[0x463] == 1 && wrote(0x744),
          "a slot load reads the CPU temperature limit back once, with the GPU group written");
    s.writes.clear();
    s.ignore = 0x786; // The readback never shows the new limit.
    s.bytes[0x463] = 20;
    auto failed = r.controller->execute(SlotLoad{1});
    check(failed.code == 1 && failed.partial && failed.text.find("verification failed") != std::string::npos &&
              wrote(0x744),
          "a CPU temperature limit that never reads back fails the slot load after its GPU step");
    s.ignore.reset();
    s.writes.clear();
    s.reads.clear();
    check(r.controller->execute(CpuApply{{100, 150, 200, 95}}).code == 0 && s.reads[0x463] == 1,
          "a CPU apply outside a slot still verifies the limit with its own write");
}
void thermal(const std::filesystem::path& root) {
    auto path = root / "thermal";
    Rig r(path);
    auto& c = *r.controller;
    auto s = r.state;
    ProtectionSettings settings;
    settings.enabled = true;
    settings.threshold = 50;
    settings.reduce_cpu = true;
    settings.fan_boost = true;
    c.execute(ProtectionApply{settings});
    s->writes.clear();
    s->bytes[0x44F] = 55;
    c.tick();
    check(!c.thermal().tripped(), "thermal minimum valid sample count prevents early trip");
    c.tick();
    check(c.thermal().tripped() && c.thermal().state().held == 7 && c.thermal().complete(),
          "three valid samples trip shared thermal controller and verify all actions");
    check(c.thermal().peak_temperature() == 55 && c.thermal().temperature() == 55,
          "controller retains peak and current thermal readings independently of UI delivery");
    auto first_cpu = std::find_if(s->writes.begin(), s->writes.end(), [](auto w) { return w.first == 0x783; });
    auto first_fan = std::find_if(s->writes.begin(), s->writes.end(), [](auto w) { return w.first == 0x751; });
    check(first_fan < first_cpu && read_json(path / "settings.json")["thermalProtection"]["Held"] == 7,
          "GPU then fan then CPU actions precede durable trip state");
    s->writes.clear();
    for (int i = 0; i < 5; ++i) c.tick();
    check(s->writes.empty(), "five-tick held maintenance uses verified same-epoch readback");
    check(c.execute(ThermalReset{}).code == 1 && c.thermal().tripped(),
          "enabled reset refuses a fresh valid reading while rolling average remains above trigger");
    s->bytes[0x751] &= ~64;
    for (int i = 0; i < 5; ++i) c.tick();
    check((s->bytes[0x751] & 64) != 0 && c.thermal().lost_alerts() == 0,
          "maintenance reasserts firmware-cleared boost without a lost-protection alert");
    c.execute(Resume{});
    Sleep(3100);
    c.tick();
    check(c.thermal().complete() && c.thermal().lost_alerts() == 0,
          "resume invalidation alone does not raise a lost-protection alert");
    s->bytes[0x751] &= ~64;
    s->fail_write = 0x751;
    for (int i = 0; i < 5; ++i) c.tick();
    check(!c.thermal().complete() && c.thermal().lost_alerts() == 1,
          "failed maintenance write counts one lost-protection alert");
    s->fail_write.reset();
    for (int i = 0; i < 5; ++i) c.tick();
    check(c.thermal().complete() && c.thermal().lost_alerts() == 1, "restored protection does not alert again");
    s->writes.clear();
    check(c.execute(CpuApply{{80, 150, 200, 95}}).code == 1 && s->writes.empty(),
          "held state blocks deliberate power writes");
    check(c.execute(FanBoost{false}).code == 1 && c.execute(FanBoost{true}).code == 0,
          "fan hold refuses off but allows added cooling");
    check(c.execute(SlotSave{1}).code == 1 && !std::filesystem::exists(path / "userprofile_1.json"),
          "tripped emergency settings cannot overwrite a normal slot");
    s->fail_read = 0x44F;
    check(c.execute(ThermalReset{}).code == 1, "enabled reset requires fresh valid temperature");
    s->fail_read.reset();
    settings.enabled = false;
    c.execute(ProtectionApply{settings});
    check(c.thermal().tripped(), "disabling detection does not release hold");
    Handle lock(CreateFileW((path / "settings.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                            nullptr));
    auto failed = c.execute(ThermalReset{});
    check(failed.code == 1 && c.thermal().tripped(), "failed release persistence retains controller authority");
    s->writes.clear();
    check(c.execute(CpuApply{{80, 150, 200, 95}}).code == 1 && s->writes.empty(),
          "failed release cannot authorize subsequent command");
    lock.reset();
    check(c.execute(ThermalReset{}).code == 0 && !c.thermal().tripped(),
          "durable reset releases hold when detection disabled");
    check(!c.thermal().average() && !c.thermal().temperature(),
          "disabled reset clears live temperature window without discarding trip history");
    settings.enabled = true;
    c.execute(ProtectionApply{settings});
    s->fail_read = 0x44F;
    for (int i = 0; i < 4; ++i) c.tick();
    check(!c.thermal().tripped(), "four invalid recurring samples do not trip");
    c.tick();
    check(c.thermal().tripped(), "fifth invalid sample trips even hidden");
    // All independent actions are still attempted when GPU verification fails.
    s->fail_read.reset();
    c.execute(ProtectionApply{ProtectionSettings{}});
    c.execute(ThermalReset{});
    settings.enabled = false;
    c.execute(ProtectionApply{settings});
    s->fail_write = 0x744;
    s->writes.clear();
    c.execute(ThermalTest{});
    check(c.thermal().tripped() && !c.thermal().complete() && (s->bytes[0x751] & 64) && s->bytes[0x783] == 10,
          "failed GPU action does not suppress independent fan/CPU emergency writes");
}
void recovery(const std::filesystem::path& root) {
    auto path = root / "recovery";
    std::filesystem::create_directories(path);
    write_json(path / "settings.json", {{"thermalProtection", {{"Stage", 0}, {"Held", 0}}}}, false);
    write_json(path / "settings.json.tmp", {{"thermalProtection", {{"Stage", 0}, {"Held", 6}}}}, false);
    Rig r(path, false);
    r.controller->start();
    check(r.controller->thermal().state().held == 7 && r.controller->thermal().complete(),
          "restart retains invalid-pending CPU/Fan obligations and enforces before normal writes");
    r.state->writes.clear();
    check(r.controller->execute(CpuApply{{80, 150, 200, 95}}).code == 1 && r.state->writes.empty(),
          "recovered hold actually blocks normal command");
    auto p = profile();
    write_json(path / "userprofile_1.json", p, true);
    auto automatic = r.controller->execute(SlotLoad{1, false});
    check(automatic.code == 0 && r.controller->thermal().tripped() && r.state->bytes[0x783] == 10 &&
              r.state->bytes[0x744] == 0,
          "automatic slot application retains and substitutes recovered held intent");
    check(std::none_of(r.state->writes.begin(), r.state->writes.end(),
                       [](auto w) { return w.first == 0x783 || w.first == 0x744; }),
          "same-epoch verified holds are not duplicated by automatic slot recovery");
    r.state->writes.clear();
    r.controller->execute(ProtectionApply{{true, 50, false, false, false}});
    r.state->bytes[0x44F] = 70;
    check(r.controller->execute(ThermalReset{}).code == 1 && r.controller->thermal().tripped(),
          "hot fresh startup mean cannot release recovered hold before three detector samples");
    Handle lock(CreateFileW((path / "settings.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                            nullptr));
    check(r.controller->execute(SlotLoad{1, true}).code == 1 && r.controller->thermal().tripped() &&
              r.state->writes.empty(),
          "deliberate profile release failure performs no normal writes");
    lock.reset();
    check(r.controller->execute(SlotLoad{1, true}).code == 0 && !r.controller->thermal().tripped(),
          "deliberate profile release commits before synchronous application");
    auto no_gpu = root / "no-gpu";
    std::filesystem::create_directories(no_gpu);
    write_json(no_gpu / "settings.json", {{"thermalProtection", {{"Stage", 0}, {"Held", 0}}}}, false);
    write_json(no_gpu / "settings.json.tmp", {{"thermalProtection", {{"Stage", 0}, {"Held", 6}}}}, false);
    auto s = std::make_shared<State>();
    s->bytes[0x7D2] = 0;
    EcSession session([&](const std::wstring&) { return std::make_unique<Fake>(s); }, [](const std::string&) {}, false,
                      [](unsigned) {}, profiles_directory(), Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}});
    Controller c(session, no_gpu, [](const std::string&) {}, [](unsigned) {}, {}, false, {}, false);
    c.start();
    check(c.thermal().state().held == 6 && c.thermal().complete(),
          "no-GPU recovery preserves Held 6 without inventing GPU fallback");
    auto turbo = root / "turbo-tcc";
    std::filesystem::create_directories(turbo);
    auto t = std::make_shared<State>();
    t->bytes[0x463] = 2; // Firmware Turbo preset: 103 C, above the fixture's 95 C ECSpec maximum.
    EcSession turbo_session([&](const std::wstring&) { return std::make_unique<Fake>(t); }, [](const std::string&) {},
                            false, [](unsigned) {}, profiles_directory(),
                            Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}});
    Controller turbo_controller(turbo_session, turbo, [](const std::string&) {}, [](unsigned) {}, {}, false, {}, false);
    turbo_controller.start();
    turbo_controller.execute(ProtectionApply{{false, 50, true, true, false}});
    turbo_controller.execute(ThermalTest{});
    check(turbo_controller.thermal().complete() && (turbo_controller.thermal().state().held & 2) &&
              t->bytes[0x783] == 10 && t->bytes[0x786] == 0x8A,
          "CPU emergency lowers a firmware limit above the ECSpec maximum to that maximum");
    auto failed_path = root / "failed-trip";
    std::filesystem::create_directories(failed_path);
    write_json(failed_path / "settings.json", {{"thermalProtection", {{"Stage", 0}, {"Held", 0}}}}, false);
    Rig failed(failed_path);
    failed.controller->execute(ProtectionApply{{false, 50, true, true, false}});
    Handle trip_lock(CreateFileW((failed_path / "settings.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, 0, nullptr));
    failed.controller->execute(ThermalTest{});
    check(failed.controller->thermal().tripped() && !failed.controller->thermal().complete() &&
              failed.state->bytes[0x783] == 10 && (failed.state->bytes[0x751] & 64),
          "failed trip save retains intent after all hardware emergency actions");
    trip_lock.reset();
    for (int i = 0; i < 5; ++i) failed.controller->tick();
    check(failed.controller->thermal().complete() &&
              read_json(failed_path / "settings.json")["thermalProtection"]["Held"] == 7,
          "held maintenance retries a failed trip save without losing obligations");
    Rig reset(root / "reset-profile");
    write_json(root / "reset-profile/userprofile_1.json", profile(), true);
    reset.controller->execute(SlotLoad{1});
    reset.controller->execute(ProtectionApply{{false, 50, true, true, false}});
    reset.controller->execute(ThermalTest{});
    check(reset.controller->execute(ThermalReset{}).code == 0 && reset.state->bytes[0x783] == 100 &&
              reset.state->bytes[0x744] == 25 && reset.controller->active_slot() == 1,
          "successful durable reset reapplies active normal profile");
}
// On battery the EC clears 0x727 bit 6 and ignores the fan table while 0x741 bit 0 stays set: Link Fans stops its
// periodic writes and temperature reads until the bit is back, then the slot is re-applied.
void custom_off(const std::filesystem::path& root) {
    auto path = root / "custom-off";
    Rig r(path);
    auto& s = *r.state;
    auto& c = *r.controller;
    auto table = [&] {
        return std::ranges::any_of(s.writes, [](const auto& w) { return w.first >= 0xF00 && w.first < 0xF60; });
    };
    auto logged = [&](const char* text) {
        return std::ranges::count_if(r.diagnostics, [&](const auto& m) { return m.find(text) != std::string::npos; });
    };
    auto shown = [&](bool off) {
        auto status = Json::parse(c.execute(CliCommand{{"status", "--json"}}).text);
        return status["fans"]["customOff"] == off && c.execute(UiRead{1}).peripherals->at("ui")["customOff"] == off;
    };
    auto p = profile();
    p.fan->linked = true;
    write_json(path / "userprofile_1.json", p, true);
    check(c.execute(SlotLoad{1}).code == 0 && c.linked(), "linked slot loaded before custom control goes off");
    auto now = GetTickCount64();
    s.bytes[0x490] = 0; // The adapter goes, and the EC clears the bit.
    s.bytes[0x727] = 0x80;
    s.writes.clear();
    c.tick(now + 31000);
    check(logged("Custom control off") == 1 && shown(true) &&
              std::ranges::none_of(s.writes, [](const auto& w) { return w.first == 0x727; }),
          "custom control off is logged and shown in status, without writing 0x727");
    s.bytes[0x43E] = 70;
    s.reads.clear();
    c.tick(now + 31000);
    check(!table() && !s.reads.contains(0x43E), "Link Fans neither reads temperatures nor writes while it is off");
    auto f = *p.fan;
    f.linked = false;
    auto off = c.execute(FanApply{f});
    check(off.code == 0 && off.applied && !c.linked() && table(),
          "turning Link Fans off still applies the editor curves, so the Fan page is read again");
    s.writes.clear();
    f.linked = true;
    auto on = c.execute(FanApply{f});
    check(on.code == 0 && on.applied && c.linked() && !table(),
          "turning Link Fans on reports an apply but writes no table while custom control is off");
    s.bytes[0x490] = 1;
    s.bytes[0x727] = 0xC0;
    s.writes.clear();
    c.tick(now + 62000);
    check(logged("Custom control on again") == 1 && logged("Re-applying slot 1") == 1 && table() && shown(false) &&
              std::ranges::none_of(s.writes, [](const auto& w) { return w.first == 0x727; }),
          "the slot is re-applied once the EC sets custom control again, without writing 0x727");
}
// Issue #10: init on battery (a start, or a resume after the EC lost its state) must not set 0x727 bit 6, which
// the EC clears only at the next unplug and which keeps the custom fan table running on battery meanwhile.
void custom_battery_init(const std::filesystem::path& root) {
    auto path = root / "custom-battery-init";
    Rig r(path, true, {}, {}, {}, [](State& s) { s.bytes[0x490] = 0; });
    auto& s = *r.state;
    auto& c = *r.controller;
    c.execute(AcEvent{false}); // Windows' view, which the controller otherwise reads from this PC at construction.
    auto logged = [&](const char* text) {
        return std::ranges::count_if(r.diagnostics, [&](const auto& m) { return m.find(text) != std::string::npos; });
    };
    auto cume_writes = [&] {
        return std::ranges::count_if(s.writes, [](const auto& w) { return w.first == 0x727; });
    };
    check(s.bytes[0x727] == 0x80 && s.bytes[0x741] == 1 && logged("0x727 bit 6 not set: on battery") == 1 &&
              logged("Custom control off") == 1,
          "a start on battery activates the EC but leaves 0x727 bit 6 clear");
    auto p = profile();
    p.fan->linked = true;
    write_json(path / "userprofile_1.json", p, true);
    check(c.execute(SlotLoad{1}).code == 0, "a slot loads on battery");
    s.bytes[0x741] = 0; // The EC lost its state over hibernation.
    s.writes.clear();
    c.execute(Resume{});
    auto now = GetTickCount64();
    c.tick(now + 4000);
    check(logged("EC activation lost") == 1 && s.bytes[0x741] == 1 && cume_writes() == 0 && s.bytes[0x727] == 0x80,
          "a resume on battery re-initializes the EC without setting 0x727 bit 6");
    s.bytes[0x490] = 1; // Plugged in; the EC leaves the bit clear.
    s.writes.clear();
    c.execute(AcEvent{true});
    c.tick(now + 8000);
    check(cume_writes() == 1 && s.bytes[0x727] == 0xC0 && logged("Adapter connected with 0x727 bit 6 clear") == 1 &&
              logged("Custom control on again") == 1 && logged("Re-applying slot 1") >= 1,
          "on the adapter the check sets 0x727 bit 6 and re-applies the slot");
}
void defaults_and_no_slot(const std::filesystem::path& root) {
    Rig r(root / "defaults");
    auto& c = *r.controller;
    auto s = r.state;
    Mode mode;
    mode.pl1 = 80;
    mode.pl2 = 120;
    mode.pl4 = 200;
    mode.tcc_offset = 95;
    mode.ctgp = 110;
    mode.dynamic_boost = 15;
    r.session->profile.modes = std::map<std::string, Mode>{{"gaming", mode}};
    check(c.execute(DefaultsApply{"gaming"}).code == 0 && s->bytes[0x783] == 80 && s->bytes[0x744] == 15,
          "model-derived mode defaults apply through guarded core controller");
    r.session->profile.modes->at("gaming").ctgp = 500;
    s->writes.clear();
    check(c.execute(DefaultsApply{"gaming"}).code == 1 && s->writes.empty(),
          "invalid later GPU default preflights before unrelated CPU writes");
    check(c.execute(DefaultsApply{""}).code == 0 && s->bytes[0x783] == 0 && s->bytes[0x743] % 8 == 0 &&
              s->bytes[0x744] == 0 && (s->bytes[0x7C5] & 128) == 0,
          "firmware defaults hand core power/fan control back without inferred preset");
    Rig no_slot(root / "no-slot");
    auto n = no_slot.state;
    for (int i = 0; i < 16; ++i) n->bytes[0xF00 + i] = 0;
    n->bytes[0x741] = 0;
    n->ignore = 0x783;
    n->recover_on_activation = true;
    no_slot.controller->execute(CpuApply{{90, 150, 200, 95}});
    n->writes.clear();
    no_slot.controller->tick();
    check(n->bytes[0xF00] == 19 && n->bytes[0xF09] == 91 && n->writes.size() == 97,
          "no-slot activation recovery repairs invalid tables from retained controller curves");
    auto f = *profile().fan;
    f.linked = true;
    c.execute(FanApply{f});
    mode.fan_curve = FanDefaults{Curve{{30, 40, 50}, {}, {0, 80, 200}}, Curve{{35, 45, 55}, {}, {0, 90, 200}}};
    r.session->profile.modes->at("gaming") = mode;
    s->fail_write = 0xF22;
    s->writes.clear();
    auto partial = c.execute(DefaultsApply{"gaming"});
    check(partial.code == 1 && partial.partial && !partial.applied && !c.linked() &&
              partial.fan_application == FanApplication::partial && c.fan_intent().cpu_curve->temp_up[0] == 30,
          "partial mode defaults retain requested intent without claiming success and stop linked writes");
    s->fail_write.reset();
    s->writes.clear();
    c.tick();
    check(s->writes.empty(), "linked tracking cannot undo partially applied mode defaults on the next tick");
    auto done = c.execute(DefaultsApply{"gaming"});
    check(done.applied && !done.saved && done.fan_application == FanApplication::applied &&
              done.text.find("unsaved") != std::string::npos,
          "completed mode defaults report unsaved core application and successful fan request");
    check(c.execute(SlotSave{4}).saved &&
              read_json(root / "defaults/userprofile_4.json")["fan"]["cpuCurve"]["tempUp"][0] == 30,
          "capture after defaults saves the new fan intent rather than stale pre-default curves");
    c.execute(FanApply{f});
    s->fail_write = 0x744;
    s->writes.clear();
    partial = c.execute(DefaultsApply{""});
    check(partial.code == 1 && partial.partial && !c.linked() && partial.fan_application == FanApplication::partial,
          "early firmware-default failure also disables linking before its first write");
    s->fail_write.reset();
    s->writes.clear();
    c.tick();
    check(s->writes.empty(), "partial firmware defaults are not overwritten by an old linked request");
}
void startup_and_eligibility(const std::filesystem::path& root) {
    Rig post(root / "post-activation", false);
    auto s = post.state;
    for (int i = 0; i < 16; ++i) s->bytes[0xF00 + i] = 0;
    s->repair_fans_on_activation = true;
    post.controller->start();
    check(s->fan_reads_before_activation == 0 && post.session->fans.valid() &&
              post.controller->fan_intent().cpu_curve->temp_up.front() == 19,
          "control fan detection and seeding observe the post-activation table only");
    Rig cold(root / "cold", false);
    s = cold.state;
    for (int i = 0; i < 16; ++i) {
        s->bytes[0xF00 + i] = 0;
        s->bytes[0xF30 + i] = 255;
    }
    cold.session->profile.default_fan = FanDefaults{Curve{{42, 52}, {}, {0, 200}}, std::nullopt};
    cold.controller->start();
    auto tables = [](auto w) { return w.first >= 0xF00 && w.first < 0xF60; };
    check(cold.session->profile.fan_table.has_gpu && (s->bytes[0x7C5] & 128) == 0 &&
              std::none_of(s->writes.begin(), s->writes.end(), tables),
          "invalid no-slot startup retains profile GPU presence and parks custom mode without seed writes");
    check(cold.controller->fan_review_required() && cold.controller->fan_application() == FanApplication::unapplied &&
              cold.controller->fan_intent().cpu_curve->temp_up.front() == 30 &&
              cold.controller->fan_intent().gpu_curve->duty[1] == 50,
          "missing GPU default uses the reference editable starter, not a CPU-derived GPU default");
    check(cold.controller->execute(SlotSave{1}).code == 1 && !std::filesystem::exists(root / "cold/userprofile_1.json"),
          "unreviewed generic seed cannot be saved into an automatically applied slot");
    s->bytes[0x741] = 0;
    s->ignore = 0x783;
    s->recover_on_activation = true;
    cold.controller->execute(CpuApply{{90, 150, 200, 95}});
    s->writes.clear();
    cold.controller->tick();
    check(std::none_of(s->writes.begin(), s->writes.end(), tables) && cold.controller->fan_review_required(),
          "no-slot recovery cannot auto-qualify or write an editable generic starter");
    auto reviewed = cold.controller->fan_intent();
    reviewed.curve = true;
    check(cold.controller->execute(FanApply{reviewed}).code == 0 && !cold.controller->fan_review_required() &&
              cold.controller->execute(SlotSave{1}).saved,
          "explicit reviewed Apply makes fallback intent eligible for capture");
    // No discrete GPU (the XMG EVO report): the second fan has no curve of its own, whatever the GPU rows hold.
    auto integrated = [](State& state) {
        state.bytes[0x7D2] = 0;
        state.bytes[0x456] = 0x08;
    };
    auto mirrored = [](State& state) {
        for (int i = 0; i < 48; ++i)
            if (state.bytes[0xF30 + i] != state.bytes[0xF00 + i]) return false;
        return state.bytes[0xF51] != 0 && (state.bytes[0x7C5] & 128) == 0;
    };
    auto p = profile();
    {
        Rig single(root / "single", true, {}, {}, {}, integrated);
        s = single.state;
        check(!single.session->profile.fan_table.has_gpu,
              "a model without a discrete GPU has no GPU fan curve, although its GPU rows hold another program's");
        p.fan->gpu_curve = Curve{};
        p.fan->linked = true;
        write_json(root / "single/userprofile_1.json", p, true);
        check(
            single.controller->execute(SlotLoad{1}).code == 0 && !single.controller->linked() && mirrored(*s) &&
                !single.controller->fan_intent().curve,
            "its slot needs no GPU curve or linked mode, repeats the CPU curve in the GPU rows and leaves the independent-fans bit clear");
        check(single.controller->execute(SlotSave{1}).saved, "its capture does not require a GPU curve");
    }
    Rig reset(root / "single", true, {}, {}, {}, [&](State& state) {
        integrated(state);
        for (int a = 0xF00; a < 0xF60; ++a) state.bytes[a] = 0;
    });
    check(mirrored(*reset.state) && reset.controller->fan_application() == FanApplication::applied,
          "that slot still applies at startup after the EC lost power and zeroed both tables");
    Rig unsupported(root / "unsupported", false);
    unsupported.session->profile.fan_table.format = "unsupported";
    unsupported.controller->start();
    s = unsupported.state;
    s->writes.clear();
    p = profile();
    p.fan->cpu_curve = Curve{};
    p.fan->gpu_curve = Curve{};
    write_json(root / "unsupported/userprofile_1.json", p, true);
    check(unsupported.controller->execute(SlotLoad{1}).code == 0 && s->bytes[0x783] == 100 &&
              std::none_of(s->writes.begin(), s->writes.end(), tables),
          "unsupported curve format skips curves without blocking power, boost, switch or battery slot controls");
    check(unsupported.controller->execute(FanApply{*p.fan}).code == 1,
          "direct unsupported curve request does not falsely report application");
}
void capture_preservation(const std::filesystem::path& root) {
    auto path = root / "capture";
    Rig r(path);
    auto p = profile();
    p.lighting->local_dimming = true;
    p.lighting->logo = {true, 12, 34, 56, 80};
    p.lighting->idle_seconds = 73;
    p.cooler = CoolerSettings{};
    p.cooler->fan_duty = 82;
    p.cooler->voltage = PumpVoltage::V11;
    p.cooler->rgb_mode = CoolerRgbMode::BreatheColor;
    write_json(path / "userprofile_1.json", p, true);
    auto before = read_json(path / "userprofile_1.json");
    auto saved = r.controller->execute(SlotSave{1});
    auto after = read_json(path / "userprofile_1.json");
    check(
        saved.saved && saved.text.find("preserved") != std::string::npos && before["lighting"] == after["lighting"] &&
            before["liquidCooler"] == after["liquidCooler"],
        "core-only overwrite preserves every known target-slot lighting/dimming/cooler field without claiming hardware capture");
    write_json(path / "userprofile_2.json", {{"lighting", nullptr}, {"liquidCooler", nullptr}}, false);
    check(r.controller->execute(SlotSave{2}).saved && read_json(path / "userprofile_2.json")["lighting"].is_null(),
          "core-only capture preserves explicit-null peripheral intent rather than replacing it");
    for (const char* feature : {"cpuPower", "gpuPower", "fanControl"})
        r.session->validation.disabled[feature] = "fixture";
    saved = r.controller->execute(SlotSave{3});
    after = read_json(path / "userprofile_3.json");
    check(saved.saved && after["cpu"].is_null() && after["gpu"].is_null() && after["fan"].is_null(),
          "unavailable groups are saved as null, not as values nobody chose");
    r.state->writes.clear();
    auto defaults = r.controller->execute(DefaultsApply{});
    check(defaults.code == 0 && std::none_of(r.state->writes.begin(), r.state->writes.end(),
                                             [](auto w) {
                                                 return (w.first >= 0x743 && w.first <= 0x746) ||
                                                        (w.first >= 0x783 && w.first <= 0x786) || w.first == 0x751 ||
                                                        w.first == 0x7C5 || w.first >= 0xF00;
                                             }),
          "firmware defaults leave the groups startup validation disabled untouched");
    r.session->validation.disabled.clear();
    r.state->writes.clear();
    auto loaded = r.controller->execute(SlotLoad{3});
    check(loaded.code == 0 && loaded.text.find("left unchanged: CPU power, GPU power, fans") != std::string::npos &&
              std::none_of(r.state->writes.begin(), r.state->writes.end(),
                           [](auto w) {
                               return (w.first >= 0x743 && w.first <= 0x746) ||
                                      (w.first >= 0x783 && w.first <= 0x787) || w.first == 0x751 || w.first == 0x7C5 ||
                                      w.first >= 0xF00;
                           }),
          "a slot saved without a group loads once that feature works, leaves its hardware alone and says so");
    {
        std::ofstream bad(path / "userprofile_4.json");
        bad << "{broken";
    }
    check(r.controller->execute(SlotSave{4}).code == 1 && std::filesystem::file_size(path / "userprofile_4.json") == 7,
          "unreadable existing target refuses core-only overwrite instead of discarding unknown peripheral intent");
}
struct Bench {
    std::unique_ptr<EcSession> session;
    std::unique_ptr<Controller> controller;
};
// EC power-limit bypass (0x780) and the liquid cooler connection flag (0x7C7 bit 1). The fixture reports the
// verified Intel EC version so IDY_7Y offers the bypass; existing fixtures omit 0x454 and keep it unavailable.
void charge_limit(const std::filesystem::path& root) {
    // The battery readings of the firmware that has the charge hold: four cells asking for 17.8 V, given 16.8 V.
    auto battery = [](State& s) {
        s.bytes[0x490] = 7;
        s.bytes[0x4AB] = 90;
    };
    auto firmware = [&](State& s) {
        battery(s);
        for (auto [a, v] : std::initializer_list<std::pair<int, int>>{
                 {0x491, 0xC0}, {0x30E, 0x45}, {0x30F, 0x88}, {0x522, 0xA0}, {0x523, 0x41}})
            s.bytes[a] = static_cast<uint8_t>(v);
    };
    auto hold = [](State& s) { return std::pair(int(s.bytes[0x7F6]), s.bytes[0x7F4] << 8 | s.bytes[0x7F5]); };
    auto hold_writes = [](State& s) {
        return std::ranges::count_if(s.writes, [](const auto& w) { return w.first >= 0x7F4 && w.first <= 0x7F6; });
    };
    const int week = 7 * 24 * 60;
    auto path = root / "charge-limit";
    Rig r(path, true, {}, {}, {}, firmware);
    auto& c = *r.controller;
    auto& s = *r.state;
    auto now = GetTickCount64() + 100000;
    check(c.execute(ChargeLimitApply{80}).code == 0 && read_json(path / "settings.json")["chargeLimit"] == 80 &&
              !hold_writes(s),
          "charge limit is saved with the application settings and writes nothing by itself");
    c.tick(now);
    check(hold(s) == std::pair(100, 2), "a battery above the limit starts a two-minute hold with target 100");
    c.tick(now += 5000);
    check(hold(s) == std::pair(100, 2) && hold_writes(s) == 3, "a hold being checked is not rewritten");
    s.bytes[0x7F5] = 1; // The EC counts a minute.
    c.tick(now += 5000);
    check(hold(s) == std::pair(100, week), "a hold the EC counted down is extended to a week");
    s.writes.clear();
    s.bytes[0x4AB] = 76;
    c.tick(now += 30000);
    check(!hold_writes(s), "a held battery inside the band stays held without writes");
    s.bytes[0x4AB] = 75;
    c.tick(now += 30000);
    check(hold(s) == std::pair(100, 0), "five points below the limit the hold ends");
    s.bytes[0x4AB] = 80;
    c.tick(now += 30000);
    check(hold(s) == std::pair(100, week), "back at the limit a confirmed hold is armed at full length");
    s.bytes[0x490] = 6; // The adapter goes.
    c.execute(AcEvent{false});
    check(hold(s) == std::pair(100, 0), "losing the adapter ends the hold at once, without waiting for a tick");
    s.writes.clear();
    c.tick(now += 30000);
    check(!hold_writes(s), "no hold is armed on battery, even at the limit");
    s.bytes[0x490] = 7;
    c.execute(AcEvent{true});
    c.tick(now += 1000);
    check(hold(s) == std::pair(100, week), "the adapter's return arms the hold again at the next tick");
    auto read = *c.execute(PeripheralRead{true}).peripherals;
    check(read["battery"]["chargeVoltage"]["targetMv"] == 16800 && read["battery"]["chargeVoltage"]["agedMv"] == 250 &&
              read["battery"]["chargeLimit"]["blocked"] == true &&
              read["battery"]["chargeLimit"]["minutesLeft"] == week,
          "battery telemetry carries the charge voltage and the hold");
    check(c.execute(ChargeLimitApply{100}).code == 0 && hold(s) == std::pair(100, 0),
          "turning the limit off ends the hold at once");

    std::filesystem::create_directories(root / "charge-limit-restarted");
    write_json(root / "charge-limit-restarted/settings.json", Json{{"chargeLimit", 80}}, false);
    Rig restarted(root / "charge-limit-restarted", true, {}, {}, {}, [&](State& state) {
        firmware(state);
        state.bytes[0x7F6] = 100;
        state.bytes[0x7F5] = 200;
    });
    restarted.controller->tick(now);
    check(hold(*restarted.state) == std::pair(100, week),
          "a hold left by an earlier run is renewed without being checked again");

    Rig other(root / "charge-limit-other", true, {}, {}, {}, battery);
    check(other.controller->execute(ChargeLimitApply{80}).code == 1 && other.state->writes.empty() &&
              !std::filesystem::exists(root / "charge-limit-other/settings.json"),
          "firmware without the charge-voltage readings is refused before any write or save");
    // Values that read like a hold of ours do not stand in for recognizing the firmware.
    for (int limit : {80, 100}) {
        auto dir = root / ("charge-limit-lookalike-" + std::to_string(limit));
        std::filesystem::create_directories(dir);
        write_json(dir / "settings.json", Json{{"chargeLimit", limit}}, false);
        Rig lookalike(dir, true, {}, {}, {}, [&](State& state) {
            battery(state);
            state.bytes[0x7F6] = 100;
            state.bytes[0x7F5] = 200;
        });
        lookalike.controller->tick(now);
        auto shown = *lookalike.controller->execute(PeripheralRead{true}).peripherals;
        check(lookalike.controller->execute(ChargeLimitApply{100}).code == 0 && !hold_writes(*lookalike.state) &&
                  shown["battery"]["chargeLimit"]["blocked"] == false,
              limit < 100 ? "unrecognized firmware whose registers read like a hold is not written with a limit set"
                          : "unrecognized firmware whose registers read like a hold is not written with the limit off");
    }

    // GM5TG0O (EC 79.0): the same charge-voltage variables, a GPU without a module ID and no charge hold.
    Rig older(root / "charge-limit-older", true, {}, {}, {}, [&](State& state) {
        firmware(state);
        state.bytes[0x7D2] = 0;
        state.bytes[0x456] = 0xC8;
    });
    auto unoffered = *older.controller->execute(PeripheralRead{true}).peripherals;
    check(older.controller->execute(ChargeLimitApply{80}).code == 1 && older.state->writes.empty() &&
              !unoffered["battery"].contains("chargeLimit") && unoffered["battery"].contains("chargeVoltage") &&
              older.controller->presentation(true, false, -2)["chargeLimitOffered"] == false &&
              c.presentation(true, false, -2)["chargeLimitOffered"] == true,
          "firmware older than the GPU module ID gets no charge limit, whatever its charge-voltage readings");

    Rig stuck(root / "charge-limit-stuck", true, {}, {}, {}, firmware);
    check(stuck.controller->execute(ChargeLimitApply{80}).code == 0, "recognized firmware accepts a limit");
    for (int i = 0; i < 20; ++i) stuck.controller->tick(now += 5000);
    check(hold(*stuck.state) == std::pair(0, 0) && stuck.controller->execute(ChargeLimitApply{70}).code == 1,
          "an EC that does not count the hold down gets its registers back and no further holds");
}
// AC auto boot (0x726 bit 3), offered by baseboard name. The rigs' board, X6AR55xY, is listed; bits 0 and 2 stand
// for the rest of the byte, which only EC init (bit 7) may change.
void auto_boot(const std::filesystem::path& root) {
    auto other_bits = [](State& s) { s.bytes[0x726] = 5; };
    auto writes = [](State& s) { return std::ranges::count_if(s.writes, [](auto w) { return w.first == 0x726; }); };
    auto shown = [](Controller& c) { return c.presentation(true, false, 3)["acAutoBoot"]; };
    auto path = root / "auto-boot";
    Rig r(path, true, {}, {}, {}, other_bits);
    auto& c = *r.controller;
    auto& s = *r.state;
    check(s.bytes[0x726] == 0x85 && c.presentation(true, false, -2)["acAutoBootOffered"] == true && shown(c) == false,
          "a listed board is offered AC auto boot, and startup leaves a clear bit clear");
    check(c.execute(AcAutoBootApply{true}).code == 0 && s.bytes[0x726] == 0x8D && writes(s) == 1 &&
              read_json(path / "settings.json")["acAutoBoot"] == true && shown(c) == true,
          "turning it on sets bit 3 alone and saves the setting");
    check(c.execute(AcAutoBootApply{false}).code == 0 && s.bytes[0x726] == 0x85 &&
              read_json(path / "settings.json")["acAutoBoot"] == false,
          "turning it off clears bit 3 alone and saves the setting");
    s.ignore = 0x726;
    check(c.execute(AcAutoBootApply{true}).code == 1 && read_json(path / "settings.json")["acAutoBoot"] == false,
          "a bit the EC does not keep is an error and is not saved");
    s.ignore.reset();
    c.execute(AcAutoBootApply{true});
    s.bytes[0x741] = 0; // The EC lost power: activation and the bit are gone.
    s.bytes[0x726] = 5;
    c.tick(GetTickCount64() + 31000);
    check(s.bytes[0x726] == 0x8D, "EC re-activation sets the bit again while the setting is on");

    for (bool setting : {true, false}) {
        auto dir = root / (setting ? "auto-boot-restored" : "auto-boot-foreign");
        std::filesystem::create_directories(dir);
        write_json(dir / "settings.json", Json{{"acAutoBoot", setting}}, false);
        Rig restarted(dir, true, {}, {}, {}, [&](State& state) { state.bytes[0x726] = setting ? 5 : 0x0D; });
        check(restarted.state->bytes[0x726] == 0x8D,
              setting ? "startup sets the bit again while the setting is on"
                      : "startup leaves a bit another program set, with the setting off");
    }

    // An unlisted board gets no write, whatever the settings file says.
    auto dir = root / "auto-boot-unlisted";
    std::filesystem::create_directories(dir);
    write_json(dir / "settings.json", Json{{"acAutoBoot", true}}, false);
    auto u = std::make_shared<State>();
    other_bits(*u);
    EcSession session([&](const std::wstring&) { return std::make_unique<Fake>(u); }, [](const std::string&) {}, false,
                      [](unsigned) {}, profiles_directory(), Identity{"X9ZZ99xY", "fixture", "intel", uint8_t{26}});
    Controller unlisted(session, dir, [](const std::string&) {}, [](unsigned) {}, {}, false, {}, false);
    unlisted.start();
    u->writes.clear();
    check(u->bytes[0x726] == 0x85 && unlisted.execute(AcAutoBootApply{true}).code == 1 && u->writes.empty() &&
              unlisted.presentation(true, false, -2)["acAutoBootOffered"] == false &&
              !unlisted.presentation(true, false, 3).contains("acAutoBoot"),
          "a board that is not listed is not offered AC auto boot and never has the bit written");
}
// The G-SYNC key and Advanced Optimus (optimus.h): each on its own setting, the display entry and the startup GPU
// restart they share, the check boxes and the resume without a restart, with the platform side injected.
void advanced_optimus(const std::filesystem::path& root) {
    using optimus_fixture::dpmf;
    namespace o = mech::optimus;
    // The GPU's device ID 2C18 before the byte, after the subsystem ID as on the AMD HYDROC-16.
    auto memory = [](State& s, uint8_t mode, uint8_t device_low = 0x18) {
        s.memory = {{dpmf - 5, uint8_t{0x52}}, {dpmf - 4, uint8_t{0x60}}, {dpmf - 3, uint8_t{0x00}},
                    {dpmf - 2, device_low},    {dpmf - 1, uint8_t{0x2C}}, {dpmf, mode}};
    };
    auto key = [](uint16_t firmware) {
        return o::nbsi_table(o::glob(
            o::key_text(o::key_name, o::payload({0x8086, 0x7D1C, 0x1D05, 0x5000}, {0x10DE, 0x2C18, 0x1D05, 0x6040},
                                                {0xE509, 0x0D5A}, firmware))));
    };
    auto expected = key(0xB46B); // From the X6AR55xY profile for panel E509:0D5A.
    struct Run {
        std::unique_ptr<Rig> rig;
        optimus_fixture::Platform* platform;
        GpuFixture* gpu;
    };
    auto run = [&](const char* name, Json settings, const std::function<void(State&)>& setup,
                   const std::function<void(optimus_fixture::Platform&, GpuFixture&)>& adjust = {}) {
        auto dir = root / name;
        std::filesystem::create_directories(dir);
        if (!settings.is_null()) write_json(dir / "settings.json", settings, false);
        auto gpu = std::make_unique<GpuFixture>();
        auto* driver = gpu.get();
        Run r{std::make_unique<Rig>(dir, false, std::move(gpu), std::function<void(std::function<void()>)>{},
                                    Lighting::Send{}, setup),
              nullptr, driver};
        auto p = std::make_unique<optimus_fixture::Platform>();
        if (adjust) adjust(*p, *r.gpu);
        r.platform = p.get();
        r.rig->controller->optimus_platform(std::move(p));
        r.rig->controller->start();
        return r;
    };
    auto status = [](Controller& c, const char* name = "advancedOptimus") {
        return c.presentation(true, false, 0)["advanced"][name];
    };
    auto setting = [&](const char* dir, const char* name) { return read_json(root / dir / "settings.json")[name]; };
    const Json both{{"gsyncKey", true}, {"advancedOptimus", true}};

    auto off = run("optimus-off", nullptr, [&](State& s) { memory(s, 3); });
    auto& c = *off.rig->controller;
    auto& s = *off.rig->state;
    check(status(c)["available"] == true && status(c)["enabled"] == false &&
              status(c, "gsyncKey")["available"] == true && status(c, "gsyncKey")["enabled"] == false &&
              s.memory_writes.empty() && off.platform->key_writes == 0 && off.platform->restarts == 0,
          "qualifying tables and panel offer both settings, off by default, and startup writes nothing");
    check(
        c.execute(GsyncKeyApply{true}).code == 0 && off.platform->stored == expected && off.gpu->entry &&
            s.memory_writes.empty() && off.platform->restarts == 0 && setting("optimus-off", "gsyncKey") == true &&
            setting("optimus-off", "advancedOptimus") == false,
        "the G-SYNC key writes the key with the profile's firmware word and the display entry, without a GPU restart");
    check(c.execute(GsyncKeyApply{true}).code == 0 && off.platform->key_writes == 1,
          "turning the key on again with it in place writes nothing");
    check(c.execute(AdvancedOptimusApply{true}).code == 0 && s.memory_writes.empty() && off.platform->key_writes == 1 &&
              off.platform->restarts == 0 && setting("optimus-off", "advancedOptimus") == true,
          "Advanced Optimus is saved for the next start, without the byte, the key or a GPU restart");
    // A resume that reset the byte, with the NVIDIA GPU on the panel.
    off.platform->on_nvidia = true;
    c.execute(Resume{});
    c.tick(GetTickCount64() + 7000);
    check(s.memory[dpmf] == 4 && s.memory_writes.size() == 1 && off.platform->restarts == 0,
          "after a resume that reset the byte it is set again, without a GPU restart");
    check(c.execute(GsyncKeyApply{false}).code == 0 && off.platform->stored.empty() && off.gpu->entry &&
              setting("optimus-off", "gsyncKey") == false,
          "turning the key off deletes it but keeps the display entry while Advanced Optimus is on");
    check(c.execute(AdvancedOptimusApply{false}).code == 0 && setting("optimus-off", "advancedOptimus") == false &&
              !off.gpu->entry && s.memory_writes.size() == 1 && off.platform->restarts == 0,
          "turning Advanced Optimus off as well removes the display entry and writes no memory");
    check(c.execute(GpuUnlock{false}).code == 1 && off.gpu->enabled && off.gpu->restarts == 0,
          "after a check box change the GPU unlock refuses its GPU restart until Windows restarts");

    auto on = run("optimus-start", both, [&](State& st) { memory(st, 3); });
    check(on.rig->state->memory[dpmf] == 4 && on.platform->stored == expected && on.platform->restarts == 1,
          "with both on, startup writes the key and the byte and restarts the GPU once");
    check(on.platform->restarts_with_service == 0 && !on.platform->service,
          "NVIDIA's display service is stopped before the GPU restart");
    on.rig->controller->tick(GetTickCount64() + 5000);
    check(on.platform->service_starts == 0, "5 s later the display service is still stopped");
    on.rig->controller->tick(GetTickCount64() + 11000);
    on.rig->controller->tick(GetTickCount64() + 12000);
    check(on.platform->service_starts == 1 && on.platform->service,
          "10 s after the GPU restart the display service is started again, once");
    auto again = run(
        "optimus-start", both, [&](State& st) { memory(st, 4); },
        [&](optimus_fixture::Platform& p, GpuFixture& g) {
            p.stored = expected;
            p.br_source = 3;
            g.entry = true;
        });
    check(again.rig->state->memory_writes.empty() && again.platform->key_writes == 0 && again.platform->restarts == 0 &&
              again.platform->service,
          "a second start of the app in the same Windows session changes nothing and leaves the display service alone");
    // Advanced Optimus alone without the display entry (a driver install dropped it): the entry alone restarts the GPU.
    auto entry = run("optimus-entry", Json{{"advancedOptimus", true}}, [&](State& st) { memory(st, 4); });
    check(entry.gpu->entry && entry.platform->key_writes == 0 && entry.platform->restarts == 1,
          "a start with Advanced Optimus alone stages the missing display entry and restarts the GPU");
    auto bare = run(
        "optimus-no-entry", Json{{"gsyncKey", true}}, [&](State& st) { memory(st, 3); },
        [](optimus_fixture::Platform&, GpuFixture& g) { g.no_entry = true; });
    check(bare.platform->stored == expected && bare.platform->restarts == 1 &&
              status(*bare.rig->controller, "gsyncKey")["note"].get<std::string>().find("test mode") !=
                  std::string::npos,
          "where the BIOS has no place for the display entry the key is still written and the box says so");
    // Screen brightness. The EC's backlight source bit (0x456 bit 5) left set by the switch or by the slider this app
    // had; the rest of the byte is the EC's.
    State* held = nullptr;
    auto stuck = [&](uint8_t mode) {
        return [&, mode](State& st) {
            memory(st, mode);
            st.bytes[0x456] = 0xE8;
            held = &st;
        };
    };
    auto bios = [&](optimus_fixture::Platform& p) {
        p.source = 2;
        p.on_source = [s = held, &p] { s->bytes[0x456] = p.source == 2 ? 0xE8 : 0xC8; };
    };
    auto ec_written = [](const Run& r) {
        std::vector<int> v;
        for (auto [a, value] : r.rig->state->writes)
            if (a == 0x456) v.push_back(value);
        return v;
    };
    // The Dynamic mode found on at a start, as after an update of the app: no GPU restart.
    auto dynamic = run("backlight-dynamic", nullptr, stuck(4), [&](optimus_fixture::Platform& p, GpuFixture&) {
        bios(p);
        p.on_nvidia = true;
    });
    check(dynamic.platform->br_source == 3 && dynamic.platform->source == 0 &&
              dynamic.rig->state->bytes[0x456] == 0xC8 && ec_written(dynamic).empty(),
          "in the Dynamic display mode, whatever the check boxes say, NVIDIA's service is told to set the brightness "
          "through the driver and the backlight is handed from the EC to the GPU through the BIOS's method");
    check(dynamic.platform->restarts == 0 && !dynamic.platform->service && dynamic.platform->service_starts == 0,
          "the display service is stopped to read the new source, without a GPU restart");
    dynamic.rig->controller->tick(GetTickCount64() + 2000);
    check(dynamic.platform->service && dynamic.platform->service_starts == 1, "and started again");
    auto started = run("backlight-start", Json{{"advancedOptimus", true}}, stuck(3),
                       [&](optimus_fixture::Platform& p, GpuFixture&) { bios(p); });
    started.rig->controller->tick(GetTickCount64() + 2000);
    check(started.rig->state->memory[dpmf] == 4 && started.platform->br_source == 3 && started.platform->source == 0 &&
              started.rig->state->bytes[0x456] == 0xC8 && started.platform->restarts == 1 &&
              started.platform->restarts_with_service == 0 && started.platform->service_starts == 0,
          "a start that turns the Dynamic display mode on does the same before its GPU restart, which the display "
          "service waits out as before");
    auto hybrid = run("backlight-hybrid", nullptr, stuck(3), [&](optimus_fixture::Platform& p, GpuFixture&) {
        bios(p);
        p.br_source = 3;
    });
    check(hybrid.platform->source == 0 && hybrid.rig->state->bytes[0x456] == 0xC8 && ec_written(hybrid).empty() &&
              !hybrid.platform->br_source && hybrid.platform->service,
          "outside the Dynamic display mode the source override is removed, the display service left alone and a set "
          "backlight source bit cleared through the BIOS's method");
    auto dgpu = run("backlight-dgpu", nullptr, stuck(3), [](optimus_fixture::Platform& p, GpuFixture&) {
        p.acpi = optimus_fixture::tables(false);
        p.on_nvidia = true;
        p.source = 2;
    });
    check(ec_written(dgpu) == std::vector<int>{0xC8} && dgpu.platform->source == 2,
          "in dGPU-only mode, where the BIOS's method is not loaded, only the bit is written clear");

    auto strange = run("optimus-mode", both, [&](State& st) { memory(st, 2); });
    check(strange.rig->state->memory_writes.empty() && strange.platform->stored == expected &&
              strange.platform->restarts == 1 && !status(*strange.rig->controller)["note"].get<std::string>().empty(),
          "a display-mode byte that is neither 3 nor 4 is left alone and reported; the key is still written");
    auto device = run("optimus-device", both, [&](State& st) { memory(st, 3, 0x86); });
    check(device.rig->state->memory_writes.empty() && device.platform->stored == expected &&
              status(*device.rig->controller)["available"] == false &&
              status(*device.rig->controller)["reason"].get<std::string>().ends_with("read 60 00 86 2C 03") &&
              device.rig->controller->execute(AdvancedOptimusApply{true}).code == 1,
          "without the GPU's device ID before the byte no memory is written and the reason shows the bytes; a stored "
          "setting keeps the box to turn it off");
    // A board without the display switch, the NVIDIA GPU on the panel (a BIOS's dGPU-only mode).
    auto hidden = run(
        "optimus-hidden", Json{{"gsyncKey", true}}, [&](State& st) { memory(st, 3); },
        [](optimus_fixture::Platform& p, GpuFixture&) {
            p.acpi = optimus_fixture::tables(false);
            p.on_nvidia = true;
        });
    check(status(*hidden.rig->controller)["available"] == false &&
              status(*hidden.rig->controller)["reason"].get<std::string>().find("MSHybrid") != std::string::npos &&
              hidden.rig->controller->execute(AdvancedOptimusApply{true}).code == 1 &&
              hidden.rig->state->memory_writes.empty() && hidden.platform->stored == expected &&
              hidden.platform->restarts == 1 &&
              status(*hidden.rig->controller, "gsyncKey")["note"].get<std::string>().empty(),
          "in dGPU-only mode Advanced Optimus asks for MSHybrid and is refused, and the key is written with a GPU "
          "restart");
    // Another revision of the panel: its own word, read once the NVIDIA GPU drives it, replaces the profile's.
    auto revision = run(
        "optimus-revision", Json{{"gsyncKey", true}}, [&](State& st) { memory(st, 3); },
        [](optimus_fixture::Platform& p, GpuFixture&) { p.firmware = uint16_t(0xB470); });
    check(revision.platform->stored == expected && revision.platform->restarts == 1,
          "with the integrated GPU on the panel, startup writes the key with the profile's word");
    revision.platform->on_nvidia = true;
    revision.rig->controller->execute(PanelOnNvidia{});
    check(revision.platform->stored == key(0xB470) && revision.platform->restarts == 1 &&
              setting("optimus-revision", "panelFirmware")["E509:0D5A"] == 0xB470 &&
              revision.rig->controller->execute(GpuUnlock{false}).code == 1,
          "when the NVIDIA GPU takes the panel, the word read from it is saved and rewrites the key for the next "
          "Windows start, without a GPU restart");
    auto reread = run("optimus-revision", nullptr, [&](State& st) { memory(st, 3); });
    check(reread.platform->stored == key(0xB470), "the next start writes the key with the saved word");
    auto fixed = run(
        "optimus-fixed", nullptr, [&](State& st) { memory(st, 3); },
        [](optimus_fixture::Platform& p, GpuFixture&) { p.screen_edid = optimus_fixture::edid(false); });
    check(status(*fixed.rig->controller, "gsyncKey").is_null() &&
              fixed.rig->controller->execute(GsyncKeyApply{true}).code == 1 && fixed.platform->key_writes == 0 &&
              status(*fixed.rig->controller)["available"] == true,
          "a panel without adaptive sync is not offered the key; Advanced Optimus does not depend on it");
    auto ranged = run(
        "optimus-range", nullptr, [&](State& st) { memory(st, 3); },
        [](optimus_fixture::Platform& p, GpuFixture&) { p.screen_edid = optimus_fixture::range_edid(); });
    check(status(*ranged.rig->controller, "gsyncKey")["available"] == true &&
              status(*ranged.rig->controller, "gsyncKey")["edidRange"] == "48-165 Hz" &&
              status(*hidden.rig->controller, "gsyncKey")["edidRange"] == "",
          "a panel whose EDID gives only a variable refresh range is offered the key with that range to warn about");
}
void ec_bypass(const std::filesystem::path& root) {
    std::vector<std::string> logs;
    auto fresh = [](const std::function<void(State&)>& extra) {
        auto s = std::make_shared<State>();
        s->bytes[0x454] = 0x4D;
        s->bytes[0x47D] = 0;
        s->bytes[0x6E6] = 1;
        s->bytes[0x490] = 1;
        if (extra) extra(*s);
        return s;
    };
    auto open = [&](std::shared_ptr<State> s, const std::filesystem::path& path) {
        std::filesystem::create_directories(path);
        auto log = [&logs](const std::string& m) { logs.push_back(m); };
        auto b = std::make_unique<Bench>();
        b->session = std::make_unique<EcSession>([s](const std::wstring&) { return std::make_unique<Fake>(s); }, log,
                                                 false, [](unsigned) {}, profiles_directory(),
                                                 Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}});
        b->controller = std::make_unique<Controller>(
            *b->session, path, log, [](unsigned) {}, std::function<void(std::function<void()>)>{}, false,
            std::unique_ptr<nv::Power>{}, false, std::function<void(Json)>{}, Lighting::Send{});
        return b;
    };
    auto wrote = [](const std::shared_ptr<State>& s, int a) {
        return std::any_of(s->writes.begin(), s->writes.end(), [&](auto w) { return w.first == a; });
    };
    {
        auto s = fresh({});
        auto b = open(s, root / "bypass-on");
        b->controller->start();
        s->writes.clear();
        auto on = b->controller->execute(EcBypassApply{true});
        check(on.code == 0 && on.applied && !on.saved && s->bytes[0x780] == 0xA2,
              "EC bypass writes 0xA2 on all preconditions and is never saved");
        auto status = parse(b->controller->execute(CliCommand{{"status", "--json"}}).text);
        check(status["ecBypass"]["active"] == true && status["ecBypass"]["available"] == true,
              "status reports the live bypass state");
        auto off = b->controller->execute(EcBypassApply{false});
        check(off.code == 0 && s->bytes[0x780] == 0, "turning the bypass off clears 0x780");
        // The fixture reads no firmware variables.
        check(status["voltageOffset"]["available"] == false && b->controller->execute(VoltageOffsetApply{10}).code == 1,
              "a voltage offset is refused where the BIOS variable was not read");
    }
    // Each precondition failure refuses the bypass before any 0x780 write.
    struct Case {
        const char* name;
        std::function<void(State&)> setup;
        std::function<void(Controller&, State&)> after;
    };
    std::vector<Case> cases = {{"no-ac", [](State& s) { s.bytes[0x490] = 0; }, {}},
                               {"not-running", [](State& s) { s.bytes[0x6E6] = 2; }, {}},
                               {"limits-set", [](State& s) { s.bytes[0x781] = 1; }, {}},
                               {"already-set", [](State& s) { s.bytes[0x780] = 0x50; }, {}},
                               {"custom-off", {}, [](Controller&, State& s) { s.bytes[0x741] = 0; }},
                               {"failsafe", {}, [](Controller& c, State&) {
                                    ProtectionSettings p;
                                    p.enabled = true;
                                    p.threshold = 50;
                                    c.execute(ProtectionApply{p});
                                    c.execute(ThermalTest{});
                                }}};
    for (auto& c : cases) {
        auto s = fresh(c.setup);
        auto b = open(s, root / ("bypass-" + std::string(c.name)));
        b->controller->start();
        if (c.after) c.after(*b->controller, *s);
        s->writes.clear();
        auto r = b->controller->execute(EcBypassApply{true});
        auto advanced = parse(b->controller->execute(CliCommand{{"status", "--json"}}).text)["ecBypass"];
        check(r.code == 1 && !wrote(s, 0x780) && advanced["active"] == false,
              (std::string("bypass refused without writing 0x780 when ") + c.name).c_str());
    }
    // Every lifecycle transition clears an active bypass.
    for (auto [name, command] : std::vector<std::pair<const char*, ControlCommand>>{
             {"display-off", PowerTransition{PowerTransition::display_off}},
             {"suspend", PowerTransition{PowerTransition::suspend}},
             {"shutdown", PowerTransition{PowerTransition::shutdown}},
             {"ac-loss", AcEvent{false}}}) {
        auto s = fresh({});
        auto b = open(s, root / ("bypass-clear-" + std::string(name)));
        b->controller->start();
        check(b->controller->execute(EcBypassApply{true}).code == 0 && s->bytes[0x780] == 0xA2,
              "bypass on before transition");
        s->writes.clear();
        b->controller->execute(command);
        check(s->bytes[0x780] == 0 && wrote(s, 0x780), (std::string("bypass cleared on ") + name).c_str());
    }
    {
        auto s = fresh([](State& st) { st.bytes[0x780] = 0xA2; });
        auto b = open(s, root / "bypass-leftover");
        logs.clear();
        b->controller->start();
        check(s->bytes[0x780] == 0 &&
                  std::any_of(logs.begin(), logs.end(),
                              [](auto& m) { return m.find("left set by a previous run") != std::string::npos; }),
              "a leftover 0xA2 is cleared at startup and logged");
    }
    // Liquid cooler connection flag: bit 1 only, saved per slot, reapplied after resume.
    {
        auto s = fresh([](State& st) { st.bytes[0x7A4] = 0x80; });
        auto b = open(s, root / "cooler-flag");
        b->controller->start();
        s->writes.clear();
        check(s->bytes[0x7C7] == 0x0C, "cooler flag starts clear (0x0C)");
        auto on = b->controller->execute(CoolerFlag{true});
        check(on.code == 0 && !on.saved && s->bytes[0x7C7] == 0x0E,
              "cooler flag sets bit 1 only, leaving OCPL bits, without saving");
        check(b->controller->execute(SlotSave{1}).code == 0 &&
                  read_json(root / "cooler-flag/userprofile_1.json")["liquidCoolerConnected"] == true,
              "saving a slot captures the live cooler flag");
        check(b->controller->execute(CoolerFlag{false}).code == 0 && s->bytes[0x7C7] == 0x0C,
              "clearing the cooler flag leaves the other bits alone");
        check(b->controller->execute(SlotSave{2}).code == 0 && b->controller->execute(SlotLoad{1}).code == 0 &&
                  s->bytes[0x7C7] == 0x0E,
              "loading a slot applies its cooler flag");
        check(b->controller->execute(SlotLoad{2}).code == 0 && s->bytes[0x7C7] == 0x0C,
              "loading a slot saved without the flag clears it");
        b->controller->execute(SlotLoad{1});
        b->controller->execute(CoolerFlag{true});
        s->bytes[0x7C7] = 0x0C; // The EC clears bit 1 on a power transition.
        auto now = GetTickCount64();
        b->controller->execute(Resume{});
        b->controller->tick(now + 3100);
        check(s->bytes[0x7C7] == 0x0E, "the cooler flag is reapplied after resume");
    }
    {
        auto s = fresh({});
        auto b = open(s, root / "cooler-flag-unsupported");
        b->controller->start();
        s->writes.clear();
        check(b->controller->execute(CoolerFlag{true}).code == 1 && !wrote(s, 0x7C7),
              "the cooler flag is refused without EC liquid cooler support");
    }
}
void button_color(const std::filesystem::path& root) {
    using button_light::Mode;
    using Shown = std::vector<Mode>;
    auto path = root / "button-color";
    Rig r(path, false);
    auto& c = *r.controller;
    Shown shown;
    bool busy = false;
    c.button_show([&](Mode m) {
        shown.push_back(m);
        return !busy;
    });
    c.start();
    for (int slot : {1, 3, 5}) write_json(path / ("userprofile_" + std::to_string(slot) + ".json"), profile(), true);
    auto load = [&](int slot) {
        shown.clear();
        c.execute(SlotLoad{slot});
        c.tick();
        c.tick();
        return shown;
    };
    check(load(3).empty(), "the button light is left alone while it is not linked");
    c.execute(ButtonLinkApply{true});
    c.tick();
    check(shown == Shown{Mode::office} && read_json(path / "settings.json")["linkButtonColor"] == true,
          "linking shows the loaded profile's color and is saved");
    check(load(5) == Shown{Mode::turbo} && load(1) == Shown{Mode::custom} && load(1).empty(),
          "each profile shows its color once, and profile 1 Custom's");
    load(3);
    shown.clear();
    c.execute(Resume{});
    c.tick();
    check(shown.empty(), "the color waits for the resume settle");
    c.tick(GetTickCount64() + 3100);
    c.tick();
    check(shown == Shown{Mode::office}, "and is shown again after it");
    auto& b = r.state->bytes;
    b[0x46A] = b[0x783];
    b[0x46B] = b[0x784];
    c.execute(SlotLoad{5});
    c.tick();
    b[0x46A] = 210;
    r.state->writes.clear();
    c.tick();
    check(std::ranges::any_of(r.state->writes, [](auto& w) { return w.first == 0x783; }),
          "CPU limits the EC took from the shown mode are written again");
    b[0x490] = 0; // The adapter goes, and the EC clears the bit.
    b[0x727] &= ~0x40;
    c.tick(GetTickCount64() + 31000);
    check(load(3) == Shown{Mode::office} && load(1) == Shown{Mode::custom}, "the color follows the profile on battery");
    b[0x490] = 1;
    b[0x727] |= 0x40;
    c.tick(GetTickCount64() + 62000);
    c.tick();
    busy = true;
    shown.clear();
    c.execute(SlotLoad{3});
    for (int i = 0; i < 8; ++i) c.tick();
    check(shown.size() == 5, "a color the EC never shows is tried five times, then left");
    b[0x72B] = 5;
    c.execute(PowerTransition{PowerTransition::shutdown});
    check(b[0x72B] == 1, "exit releases the button light hold");
    busy = false;
    shown.clear();
    c.execute(PowerTransition{PowerTransition::display_off});
    c.tick(GetTickCount64() + 5000);
    c.execute(PowerTransition{PowerTransition::display_on});
    c.tick();
    check(shown.empty(), "the light is left alone while the display is off and just after");
    c.tick(GetTickCount64() + 3100);
    check(shown == Shown{Mode::office}, "a short standby, which sends no resume, gets the color back too");
}
void monitor(const std::filesystem::path& root) {
    Rig r(root / "monitor");
    auto& c = *r.controller;
    auto s = r.state;
    auto p = profile();
    p.fan->linked = true;
    c.execute(FanApply{*p.fan});
    ProtectionSettings protection;
    protection.enabled = true;
    protection.threshold = 95;
    c.execute(ProtectionApply{protection});
    s->reads.clear();
    c.tick();
    check(s->reads[0x44F] == 1 && s->reads[0x43E] == 1 && s->reads[0x464] == 1 && s->reads.size() == 6,
          "hidden tick shares each required temperature once plus four RPM bytes");
    c.execute(Visibility{true});
    s->reads.clear();
    c.tick();
    int count = 0;
    for (auto [a, n] : s->reads) count += n;
    check(count == 13 && s->reads[0x44F] == 1 && s->reads[0x43E] == 1 && !s->reads.contains(0x449),
          "visible Power tab tick reads the monitor bar, not System Info sensors");
    c.execute(UiPage{6});
    s->reads.clear();
    c.tick();
    count = 0;
    for (auto [a, n] : s->reads) count += n;
    check(count == 21 && s->reads[0x44F] == 1 && s->reads[0x43E] == 1,
          "System Info tick reuses shared samples for twenty-one EC bytes");
    check(c.input_power_wanted(), "System Info wants the input power poll");
    s->bytes[0x448] = 200; // 20.0 V
    s->bytes[0x449] = 50;  // 5.0 A
    s->bytes[0x701] = 1;
    c.tick();
    auto t0 = GetTickCount64();
    s->reads.clear();
    check(c.input_power_poll(t0) == 90 && s->reads.size() == 2 && s->reads[0x449] == 1 && s->reads[0x701] == 1,
          "input power poll reads two bytes, then waits for the next EC update");
    check(c.input_power_poll(t0 + 90) == 20, "an EC that has not updated yet is polled again shortly");
    check(c.input_power_poll(t0 + 130) == 90, "130 ms without a change counts as an update at a steady load");
    s->bytes[0x449] = 100;
    check(c.input_power_poll(t0 + 150) == 90, "a changed byte is the next EC update");
    auto smoothed = c.tick()->smoothed_watts;
    check(smoothed && *smoothed > 100 && *smoothed < 200,
          "System Info sample carries the smoothed input power, between the old and new loads");
    c.execute(UiPage{0});
    check(!c.input_power_wanted(), "other tabs do not poll input power");
    s->fail_read = 0x464;
    s->bytes[0x44F] = 110;
    for (int i = 0; i < 5; ++i) c.tick();
    check(c.thermal().tripped(), "unrelated RPM/telemetry failures cannot suppress safety dispatch");
    Rig retry(root / "monitor-restart");
    auto t = GetTickCount64();
    auto rs = retry.state;
    rs->fail_read = 0x464;
    for (int i = 0; i < 5; ++i) retry.controller->tick(t);
    rs->fail_read.reset();
    rs->reads.clear();
    retry.controller->tick(t + 59999);
    check(retry.controller->monitor_stopped() && !rs->reads.contains(0x464),
          "telemetry stop does not continue RPM polling before retry deadline");
    auto resumed = retry.controller->tick(t + 60000);
    check(resumed.has_value() && !retry.controller->visible() && !retry.controller->monitor_stopped(),
          "hidden RPM monitoring restarts at sixty seconds without a visible window");
    rs->fail_read = 0x464;
    for (int i = 0; i < 5; ++i) retry.controller->tick(t + 60001);
    rs->fail_read.reset();
    rs->reads.clear();
    retry.controller->execute(Visibility{true});
    check(retry.controller->tick(t + 60002).has_value() && rs->reads.contains(0x464),
          "Show immediately restarts stopped monitoring without waiting out the old retry deadline");
}
void x6fr(const std::filesystem::path& root) {
    auto path = root / "x6fr";
    std::filesystem::create_directories(path);
    auto s = std::make_shared<State>();
    s->amd = true;
    s->bytes[0x463] = 95;
    s->bytes[0x7C6] = 0xC4;
    s->bytes[0x7A7] = 145;
    s->bytes[0x7A8] = 145;
    s->bytes[0x7A9] = 80;
    EcSession session([&](const std::wstring&) { return std::make_unique<Fake>(s); }, [](const std::string&) {}, false,
                      [](unsigned) {}, profiles_directory(), Identity{"X6FR5xxY", "fixture", "amd", uint8_t{26}});
    check(session.profile.project_id == "X6FR5xxY" && session.profile.modes &&
              !session.profile.modes->contains("batterySaver") && !session.profile.modes->contains("turbo"),
          "X6FR reviewed 145 W preset is not exposed");
    Controller c(session, path, [](const std::string&) {}, [](unsigned) {}, {}, false, {}, false);
    c.start();
    s->writes.clear();
    auto f = *profile().fan;
    check(c.execute(FanApply{f}).code == 0 && s->bytes[0x7C6] == 0xC4,
          "X6FR controller preserves shared latch bits around real fan batch");
    c.execute(SlotSave{1});
    check(read_json(path / "userprofile_1.json")["fan"]["curveEnabled"] == true,
          "X6FR capture readback agrees with shared-bit write semantics");
    // The bypass covers the checked EC version range only; PL registers at 0 (no custom limits) show the Gaming preset.
    for (auto [major, offered] : {std::pair(117, true), std::pair(118, false)}) {
        auto t = std::make_shared<State>();
        t->amd = true;
        t->bytes[0x463] = 95;
        t->bytes[0x454] = uint8_t(major);
        t->bytes[0x47D] = 0;
        t->bytes[0x727] = 0x40;
        for (int a : {0x783, 0x784, 0x785}) t->bytes[a] = 0;
        t->bytes[0x730] = 75;
        t->bytes[0x731] = 85;
        t->bytes[0x732] = 85;
        std::vector<std::string> logs;
        auto log = [&logs](const std::string& m) { logs.push_back(m); };
        auto dir = path / std::to_string(major);
        std::filesystem::create_directories(dir);
        EcSession es([&](const std::wstring&) { return std::make_unique<Fake>(t); }, log, false, [](unsigned) {},
                     profiles_directory(), Identity{"X6FR5xxY", "fixture", "amd", uint8_t{26}});
        Controller ec(es, dir, log, [](unsigned) {}, {}, false, {}, false);
        check(std::ranges::any_of(
                  logs, [](auto& m) { return m.find("EC power-limit bypass available") != std::string::npos; }) ==
                  offered,
              offered ? "X6FR EC 117.0 is inside the checked bypass range"
                      : "X6FR EC 118.0 is outside the checked bypass range");
        auto ui = ec.execute(UiRead{0}).peripherals->at("ui");
        if (!offered) {
            auto b = ui.at("advanced").at("ecBypass");
            check(b["available"] == false && b["reason"] == "EC version 118.0 has not been checked",
                  "an unchecked EC version tells the Power tab why the bypass is unavailable");
            continue;
        }
        auto cpu = ui.at("cpu");
        check(cpu["preset"] == "gaming" && cpu["pl1"]["value"] == 75 && cpu["pl2"]["value"] == 85 &&
                  cpu["pl4"]["value"] == 85,
              "PL registers at 0 show the Gaming preset, not 0 W");
    }
}
// What the controller does while a device operation is in flight. The fake wait runs `during` once, in place of the
// worker's nested loop, before the operation itself.
void waits(const std::filesystem::path& root) {
    struct Wait {
        std::function<void()> during;
        GpuFixture* driver = new GpuFixture;
        int reports = 0;
        Rig rig;
        Wait(const std::filesystem::path& path, const std::function<void(State&)>& setup = {})
            : rig(
                  path, true, std::unique_ptr<nv::Power>(driver),
                  [this](std::function<void()> work) {
                      // The controller would absorb a failed check thrown through its own call.
                      if (auto nested = std::exchange(during, {})) try {
                              nested();
                          } catch (const std::exception& ex) {
                              std::cerr << "FAIL " << ex.what() << '\n';
                              std::exit(1);
                          }
                      work();
                  },
                  [this](int, const HidReport&) { ++reports; }, setup) {}
    };
    const ProtectionSettings protect{true, 50, true, true, false};
    const ControlCommand slow_read = CliCommand{{"status", "--json"}};
    auto held = [](State& s) { return s.bytes[0x744] == 0 && s.bytes[0x783] == 10 && (s.bytes[0x751] & 64) != 0; };
    auto later = [](ULONGLONG ms) { return GetTickCount64() + ms; };

    Wait w(root / "wait-nvidia");
    auto& c = *w.rig.controller;
    auto& s = *w.rig.state;
    auto slot = profile();
    slot.gpu->bios_override_enabled = false;
    write_json(root / "wait-nvidia/userprofile_1.json", slot, true);
    c.execute(SlotLoad{1, false});
    c.execute(ProtectionApply{protect});
    w.during = [&] {
        int reads = w.driver->reads, sets = w.driver->sets;
        s.bytes[0x44F] = 80;
        for (int i = 0; i < 3; ++i) c.wait_tick();
        auto live = c.presentation(false, true, 0);
        check(c.thermal().tripped() && !c.thermal().complete() && held(s) && w.driver->reads == reads &&
                  w.driver->sets == sets,
              "a trip during NVIDIA work writes every EC hold before the work returns, without a driver call");
        check(live["gpuLive"]["nvidia"] == "NVIDIA operation in progress" && w.driver->reads == reads,
              "the Power tab reports NVIDIA work in progress instead of reading the driver");
    };
    auto status = c.execute(slow_read);
    check(status.code == 0 && !w.during && c.thermal().complete() && w.driver->request && *w.driver->request <= 95000,
          "the driver half of the hold follows when the NVIDIA work returns");
    check(!status.applied, "a status query is not reported as a write because a trip wrote during it");
    w.during = [&] {
        s.bytes[0x751] &= ~64;
        s.writes.clear();
        for (int i = 0; i < 6; ++i) c.wait_tick();
        check(s.writes.empty() && c.thermal().complete() && c.thermal().lost_alerts() == 0,
              "hold re-verification waits for NVIDIA work instead of reporting lost protection");
    };
    c.execute(slow_read);
    check(held(s) && c.thermal().lost_alerts() == 0, "a hold the firmware cleared meanwhile is rewritten afterwards");
    w.during = [&] {
        c.execute(Resume{});
        s.writes.clear();
        s.reads.clear();
        c.wait_tick(later(3100));
        check(s.writes.empty() && s.reads[0x741] == 1 && !c.thermal().complete() && c.thermal().lost_alerts() == 0,
              "resume during NVIDIA work probes EC activation and leaves the holds for the work's return");
    };
    c.execute(slow_read);
    check(c.thermal().complete() && c.thermal().lost_alerts() == 0,
          "holds are verified again after a resume during NVIDIA work, without a lost-protection alert");
    auto reapplied = [&] {
        return std::ranges::any_of(w.rig.diagnostics,
                                   [](auto& m) { return m.find("Re-applying slot 1") != std::string::npos; });
    };
    w.during = [&] {
        // The EC reset: activation and the held values are gone.
        s.bytes[0x741] = 0;
        s.bytes[0x744] = 45;
        s.bytes[0x783] = 90;
        s.bytes[0x751] &= ~64;
        int sets = w.driver->sets;
        c.wait_tick(later(100000));
        check(s.bytes[0x741] == 1 && !reapplied() && w.driver->sets == sets && c.thermal().lost_alerts() == 0,
              "activation loss during NVIDIA work re-initializes the EC there and leaves the slot for later");
        check(held(s) && !c.thermal().complete() && w.driver->sets == sets && c.thermal().lost_alerts() == 0,
              "holds the EC forgot are rewritten there, unverified and without a lost-protection alert");
    };
    c.execute(slow_read);
    c.tick(later(100000));
    check(reapplied() && held(s) && c.thermal().complete() && c.thermal().lost_alerts() == 0,
          "the holds and the slot follow after the NVIDIA work, without a lost-protection alert");

    Wait b(root / "wait-bypass", [](State& st) {
        st.bytes[0x454] = 0x4D;
        st.bytes[0x6E6] = 1;
        st.bytes[0x490] = 1;
    });
    auto& bc = *b.rig.controller;
    auto& bs = *b.rig.state;
    bc.execute(ProtectionApply{protect});
    const std::vector<std::pair<std::string, std::function<void()>>> events = {
        {"sleep", [&] { bc.execute(PowerTransition{PowerTransition::suspend}); }},
        {"AC loss",
         [&] {
             bs.bytes[0x490] = 0;
             bc.wait_tick();
             bs.bytes[0x490] = 1;
         }},
        {"a trip", [&] {
             bs.bytes[0x44F] = 80;
             for (int i = 0; i < 3; ++i) bc.wait_tick();
         }}};
    for (const auto& event : events) {
        bool on = bc.execute(EcBypassApply{true}).code == 0 && bs.bytes[0x780] == 0xA2, cleared = false;
        b.during = [&] {
            event.second();
            cleared = bs.bytes[0x780] == 0;
        };
        bc.execute(slow_read);
        check(on && cleared, ("the EC bypass is cleared during NVIDIA work on " + event.first).c_str());
    }

    Wait h(root / "wait-hid");
    auto& hc = *h.rig.controller;
    auto& hs = *h.rig.state;
    auto wrote = [&](int low, int high) {
        return std::ranges::any_of(hs.writes, [&](auto x) { return x.first >= low && x.first <= high; });
    };
    auto fan = *profile().fan;
    fan.linked = true;
    hc.execute(FanApply{fan});
    hc.execute(ProtectionApply{protect});
    hc.execute(ThermalTest{});
    const ControlCommand slow_hid = LightingApply{0, {true, 1, 2, 3, 50}};
    h.during = [&] {
        int reads = h.driver->reads;
        hs.bytes[0x43E] = 70;
        hs.bytes[0x751] &= ~64;
        hs.writes.clear();
        for (int i = 0; i < 5; ++i) hc.wait_tick();
        check(!wrote(0xF00, 0xF5F), "linked fans wait for a HID operation");
        check((hs.bytes[0x751] & 64) == 0 && h.driver->reads == reads,
              "hold re-verification waits for a HID operation and nests no driver read in it");
    };
    check(hc.execute(slow_hid).code == 0 && !h.during && held(hs),
          "a hold the firmware cleared during a HID operation is rewritten when it returns");
    hs.writes.clear();
    hc.tick();
    check(wrote(0xF00, 0xF5F), "linked fans catch up on the first tick after a HID operation");
    h.during = [&] {
        int reports = h.reports;
        hc.execute(Resume{});
        hs.writes.clear();
        hs.reads.clear();
        hc.wait_tick(later(9000));
        check(!wrote(0x783, 0x783) && hs.reads[0x741] == 1,
              "the resume settle waits for a HID operation; the activation probe does not");
        check(h.reports == reports, "lighting restore never starts a second HID operation inside one in flight");
    };
    hc.execute(slow_hid);
    int reports = h.reports;
    hs.writes.clear();
    hc.tick(later(9000));
    check(h.reports > reports && wrote(0x783, 0x783) && held(hs) && hc.thermal().complete(),
          "the resume settle and the lighting restore follow after the HID operation");
}
void worker(const std::filesystem::path& root) {
    auto path = root / "worker";
    std::filesystem::create_directories(path);
    auto state = std::make_shared<State>();
    auto delivery = std::make_shared<Delivery>();
    Log log(path / "worker.log");
    WorkerOptions options;
    options.nvidia_hardware = false;
    options.peripheral_hardware = false;
    options.identity = Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}};
    options.state_directory = path;
    options.wait = [](unsigned) {};
    options.channel_factory = [state](const std::wstring&, HANDLE) { return std::make_unique<Fake>(state); };
    ControlWorker worker(delivery, log, std::move(options));
    auto ui = worker.request(UiRead{}).get();
    check(ui.code == 0 && ui.peripherals && ui.peripherals->at("ui").at("fan").contains("cpuCurve"),
          "UI receives an owned editor snapshot through the real worker queue");
    size_t write_count;
    {
        std::lock_guard lock(state->mutex);
        write_count = state->writes.size();
        state->fail_read = 0x783;
    }
    auto independent = worker.request(UiRead{0}).get().peripherals->at("ui");
    {
        std::lock_guard lock(state->mutex);
        state->fail_read.reset();
        check(state->writes.size() == write_count, "UI Read does not apply editor intent or write hardware");
    }
    check(independent.contains("cpuError") && independent.contains("gpu") && !independent["gpu"].is_null(),
          "failed UI CPU read preserves independent successful GPU values");
    auto editor = ui.peripherals->at("ui").at("fan").get<FanSettings>();
    editor.cpu_curve->duty[1] += 2;
    check(worker.request(ProtectionApply{{false, 65, false, false, true}}).get().code == 0,
          "applied protection is explicitly configured before profile capture");
    SlotSave save{5};
    save.editor_fan = editor;
    auto saved = worker.request(save).get();
    auto saved_profile = read_json(path / "userprofile_5.json");
    auto after_save = worker.request(UiRead{}).get().peripherals->at("ui");
    {
        std::lock_guard lock(state->mutex);
        check(state->writes.size() == write_count, "saving pending UI editor settings does not apply them to hardware");
    }
    check(saved.saved && saved.slot_committed && saved_profile["fan"]["cpuCurve"]["duty"][1] == 22 &&
              saved_profile["gpuFailsafe"]["thresholdC"] == 65 && after_save["protection"]["thresholdC"] == 65,
          "original Save captures pending fan curves but applied thermal settings, without changing either live group");
    {
        std::lock_guard lock(state->mutex);
        state->reads.clear();
    }
    worker.request(UiRead{-1}).get();
    worker.request(UiRead{2}).get();
    {
        std::lock_guard lock(state->mutex);
        check(state->reads.empty(), "catalog and thermal presentation do not reread unrelated hardware");
    }
#ifdef MECHCONTROL_WITH_CLI
    std::wstring pipe_name = L"MechControl.Native.ControllerFixture." + std::to_wstring(GetCurrentProcessId());
    auto server = std::make_unique<CliServer>(worker, log, pipe_name);
    auto reply = cli::exchange({"status", "--json"}, pipe_name);
    check(reply.code == 0 && parse(reply.text)["model"] == "IDY_7Y",
          "real native server routes framed status through controller worker");
    reply = cli::exchange({"cpu", "--pl1", "81", "--json"}, pipe_name);
    check(reply.code == 0 && parse(reply.text)["pl1"]["value"] == 81,
          "real pipe write returns actual controller readback");
    {
        auto name = L"\\\\.\\pipe\\" + pipe_name;
        Handle pipe;
        for (int i = 0; i < 100 && !pipe; ++i) {
            pipe = Handle(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_OVERLAPPED, nullptr));
            if (!pipe) Sleep(10);
        }
        check(static_cast<bool>(pipe), "fixture pipe accepts next connection");
        auto frame = cli::request({"status", "--json"});
        frame[0] = 2;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (auto& byte : frame) cli::transfer(pipe.get(), std::span(&byte, 1), true, deadline);
        std::array<uint8_t, 8> prefix;
        cli::transfer(pipe.get(), prefix, false, deadline);
        std::vector<uint8_t> response(cli::integer(prefix.data() + 4));
        cli::transfer(pipe.get(), response, false, deadline);
        check(cli::integer(prefix.data()) == 2,
              "fragmented wrong-version request is consumed and rejected by production server");
    }
#endif
    int gpu_reads;
    {
        std::lock_guard lock(state->mutex);
        gpu_reads = state->reads[0x744];
    }
    std::vector<std::future<ControlResult>> futures;
    for (int i = 0; i < 12; ++i) futures.push_back(worker.request(CpuApply{{80 + i, 150, 200, 95}}));
    for (auto& f : futures)
        check(f.wait_for(std::chrono::seconds(5)) == std::future_status::ready && f.get().code == 0,
              "simultaneous commands serialize through single worker owner");
    {
        std::lock_guard lock(state->mutex);
        check(state->bytes[0x783] == 91, "FIFO command results reflect final complete CPU group");
        check(state->reads[0x744] == gpu_reads, "hidden CPU commands do not trigger unrelated GPU presentation reads");
    }
    int hidden_reads;
    {
        std::lock_guard lock(state->mutex);
        hidden_reads = state->reads[0x464];
    }
    delivery->take();
    Sleep(1200);
    auto hidden = delivery->take();
    check(
        std::none_of(hidden.begin(), hidden.end(),
                     [](const auto& r) { return r.kind == ResultKind::sample || r.kind == ResultKind::presentation; }),
        "hidden real controller does not format or enqueue presentation samples");
    {
        std::lock_guard lock(state->mutex);
        check(state->reads[0x464] > hidden_reads,
              "hidden sampling continues for passive counters without UI sample delivery");
    }
    worker.request(Visibility{true}).get();
    Sleep(1200);
    auto shown = delivery->take();
    check(std::any_of(shown.begin(), shown.end(),
                      [](const auto& r) { return r.kind == ResultKind::sample && r.sensors.has_value(); }),
          "Show restores owned visible sample delivery");
    worker.request(Visibility{false}).get();
    delivery->take();
    // Not draining delivery simulates a slow/hidden UI; the monitor keeps working.
    auto future = worker.request(ProtectionApply{{true, 50, false, false, false}});
    future.get();
    {
        std::lock_guard lock(state->mutex);
        state->bytes[0x44F] = 70;
    }
    Sleep(3200);
    auto status = worker.request(CliCommand{{"status", "--json"}}).get();
    check(parse(status.text)["failsafe"]["tripped"] == true,
          "thermal recovery is independent of blocked/undrained UI delivery");
    auto notices = delivery->take();
    check(std::any_of(notices.begin(), notices.end(),
                      [](const auto& r) {
                          return r.kind == ResultKind::command && r.text.find(L"TRIPPED") != std::wstring::npos;
                      }),
          "hidden presentation suppression retains significant protection transitions");
#ifdef MECHCONTROL_WITH_CLI
    server.reset();
#endif
    delivery->close();
    worker.stop();
    check(worker.request(ThermalReset{}).get().code == 1, "shutdown rejects subsequent typed control commands");
}
void worker_restart(const std::filesystem::path& root) {
    auto path = root / "worker-gpu-restart";
    std::filesystem::create_directories(path);
    auto state = std::make_shared<State>();
    auto delivery = std::make_shared<Delivery>();
    Log log(path / "worker.log");
    WorkerOptions options;
    options.nvidia_hardware = false;
    options.peripheral_hardware = false;
    options.identity = Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}};
    options.state_directory = path;
    options.wait = [](unsigned) {};
    options.channel_factory = [state](const std::wstring&, HANDLE) { return std::make_unique<Fake>(state); };
    GpuFixture* driver = nullptr;
    options.nvidia_factory = [&] {
        auto gpu = std::make_unique<GpuFixture>();
        driver = gpu.get();
        gpu->enabled = false;
        gpu->restart_delay = 3500;
        return gpu;
    };
    ControlWorker worker(delivery, log, std::move(options));
    check(worker.request(ProtectionApply{{true, 50, true, true, false}}).get().code == 0,
          "restart workflow arms shared thermal sampling");
    {
        std::lock_guard lock(state->mutex);
        state->bytes[0x44F] = 80;
    }
    auto future = worker.request(GpuUnlock{true});
    Sleep(3100);
    auto messages = delivery->take();
    check(future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
              std::any_of(messages.begin(), messages.end(),
                          [](auto& r) {
                              return r.text.find(L"TRIPPED") != std::wstring::npos ||
                                     r.text.find(L"PROTECTION INCOMPLETE") != std::wstring::npos;
                          }),
          "real worker timer trips and delivers thermal state before slow GPU restart completes");
    auto result = future.get();
    check(result.code == 0 && driver->request && *driver->request <= 95000,
          "owned GPU completion returns to serialized worker and preserves intervening hold");
    {
        std::lock_guard lock(state->mutex);
        state->bytes[0x44F] = 40;
    }
    check(worker.request(ProtectionApply{{false, 50, true, true, false}}).get().code == 0 &&
              worker.request(ThermalReset{}).get().code == 0,
          "slow-read workflow releases prior hold deliberately");
    check(worker.request(ProtectionApply{{true, 50, true, true, false}}).get().code == 0,
          "slow-read workflow rearms protection");
    driver->read_delay = 3500;
    {
        std::lock_guard lock(state->mutex);
        state->bytes[0x44F] = 80;
    }
    auto reading = worker.request(CliCommand{{"status", "--json"}});
    Sleep(100);
    auto queued = worker.request(CpuApply{{100, 150, 200, 95}});
    auto visibility = worker.request(Visibility{true});
    auto sleeping = worker.request(PowerTransition{PowerTransition::suspend});
    check(visibility.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready &&
              visibility.get().code == 0 &&
              sleeping.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready,
          "lifecycle notifications pass an exclusive slow NVIDIA read");
    Sleep(3000);
    messages = delivery->take();
    check(reading.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
              std::any_of(messages.begin(), messages.end(),
                          [](auto& r) {
                              return r.text.find(L"TRIPPED") != std::wstring::npos ||
                                     r.text.find(L"PROTECTION INCOMPLETE") != std::wstring::npos;
                          }),
          "actual worker keeps safety sampling ahead of completion of an ordinary slow NVIDIA read");
    check(reading.get().code == 0 && driver->request && *driver->request <= 95000,
          "slow-read completion returns to the same owner and enforces the intervening hold");
    check(queued.get().code == 1,
          "ordinary queued feature work resumes after NVIDIA completion and respects the new hold");
    delivery->close();
    worker.stop();
}
void worker_hid_delay(const std::filesystem::path& root) {
    auto path = root / "worker-hid-delay";
    std::filesystem::create_directories(path);
    auto state = std::make_shared<State>();
    auto delivery = std::make_shared<Delivery>();
    Log log(path / "worker.log");
    WorkerOptions options;
    options.nvidia_hardware = false;
    options.peripheral_hardware = false;
    options.identity = Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}};
    options.state_directory = path;
    options.wait = [](unsigned) {};
    options.channel_factory = [state](const std::wstring&, HANDLE) { return std::make_unique<Fake>(state); };
    std::atomic<bool> delay = true;
    options.lighting_send = [&](int, const HidReport&) {
        if (delay.exchange(false)) Sleep(3500);
    };
    ControlWorker worker(delivery, log, std::move(options));
    worker.request(LightingIdle{0}).get();
    worker.request(ProtectionApply{{true, 50, false, true, false}}).get();
    {
        std::lock_guard lock(state->mutex);
        state->bytes[0x44F] = 80;
    }
    auto operation = worker.request(LightingApply{0, {true, 1, 2, 3, 50}});
    Sleep(100);
    auto page = worker.request(BatteryPage{true});
    auto visible = worker.request(Visibility{true});
    check(page.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready &&
              visible.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready,
          "page and lifecycle delivery remain responsive during delayed HID");
    Sleep(3100);
    auto messages = delivery->take();
    check(operation.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready &&
              std::any_of(messages.begin(), messages.end(),
                          [](const auto& r) { return r.text.find(L"TRIPPED") != std::wstring::npos; }),
          "shared EC safety sampling trips before delayed HID completion");
    check(std::any_of(messages.begin(), messages.end(),
                      [](const auto& r) {
                          return r.kind == ResultKind::battery && r.control &&
                                 r.control->peripherals->contains("battery");
                      }),
          "visible-page battery values reach the real worker delivery mailbox during delayed HID");
    check(operation.get().code == 0, "delayed HID completion rejoins controller without moving EC transport ownership");
    delivery->close();
    worker.stop();
}
}
int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--nvidia-same-values") {
            Handle mutex(CreateMutexW(nullptr, TRUE, L"Global\\MechControl"));
            if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS)
                throw std::runtime_error("A controller already owns Global\\MechControl");
            std::filesystem::path directory = argv[2];
            std::filesystem::create_directories(directory);
            bool active = false;
            {
                nv::Api api;
                auto d = api.dlppc();
                if (!d) throw std::runtime_error("No DLPPC policy for same-value check");
                active = d->active;
                nv::Store store(api.identity);
                auto image = api.bios();
                bool staged = false, discarded = false;
                auto original = store.open(image, staged, discarded);
                auto c = api.currents();
                auto rail = [](nv::Rail r, nv::Field f, uint32_t percent = 140) {
                    r.def = f.def;
                    r.stock_max = f.max;
                    r.unlock_percent = percent;
                    return nv::RailOverride{r.current, static_cast<uint32_t>(r.allowed(true))};
                };
                if (staged) {
                    nv::Override same;
                    same.power = original.power.max + 75000;
                    same.nv = rail(c.nv, original.nv);
                    if (c.ms && original.ms) same.ms = rail(*c.ms, *original.ms);
                    if (c.input && original.input) same.input = rail(*c.input, *original.input, 154);
                    check(store.matches(original.build(same)),
                          "same-value current workflow will not change existing BIOS override records");
                }
                auto start = GetTickCount64();
                for (int i = 0; i < 100; ++i) api.telemetry();
                PROCESS_MEMORY_COUNTERS memory{};
                K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory));
                std::cout << "Telemetry 100 fresh reads: " << GetTickCount64() - start << " ms; working set "
                          << memory.WorkingSetSize << "; peak " << memory.PeakWorkingSetSize << " bytes\n";
            }
            {
                auto log = [](const std::string& s) { std::cout << s << '\n'; };
                EcSession session([](const std::wstring& p) { return open_ec_channel(p, nullptr); }, log, true);
                nv::Power power(control_limit(session.profile, "TGP").min, log);
                std::cout << "Verified owned override enabled: " << power.enabled << '\n';
                bool budget_supported = true;
                try {
                    power.budget();
                } catch (const std::exception& ex) {
                    budget_supported = false;
                    std::cout << "Budget unavailable: " << ex.what() << '\n';
                }
                if (!budget_supported && power.enabled) {
                    auto before = power.limits();
                    bool refused = false;
                    try {
                        power.apply(power.stock_watts() + 1, true);
                    } catch (const std::exception& ex) {
                        refused = true;
                        std::cout << ex.what() << '\n';
                    }
                    auto after = power.limits();
                    check(refused && before.requested == after.requested,
                          "invalid budget refuses above-stock F8 raise without changing the driver request");
                }
            }
            auto delivery = std::make_shared<Delivery>();
            Log log(directory / "worker.log");
            WorkerOptions options;
            options.state_directory = directory;
            ControlWorker worker(delivery, log, std::move(options));
            auto status = worker.request(CliCommand{{"status", "--json"}}).get();
            check(status.code == 0, "integrated NVIDIA worker status succeeds");
            auto before = parse(status.text);
            write_json(directory / "status-before.json", before, false);
            auto& gpu = before["gpu"];
            check(gpu["nvidia"].is_null() && !gpu["nvvdd"].is_null(),
                  "F7 failure does not discard known override state, telemetry or rail policies");
            std::vector<std::string> args = {"gpu", "--nvvdd",
                                             std::to_string(gpu["nvvdd"]["limitMa"].get<int>()) + "mA", "--json"};
            if (!gpu["msvdd"].is_null()) {
                args.insert(args.end(), {"--msvdd", std::to_string(gpu["msvdd"]["limitMa"].get<int>()) + "mA"});
            }
            if (!gpu["boardInput"].is_null()) {
                args.insert(args.end(),
                            {"--board-input", std::to_string(gpu["boardInput"]["limitMa"].get<int>()) + "mA"});
            }
            auto currents = worker.request(CliCommand{args}).get();
            check(currents.code == 0, "integrated same-value current command succeeds through the real owner");
            write_json(directory / "currents.json", parse(currents.text), false);
            auto dlp = worker.request(DlppcApply{!active}).get();
            check(dlp.code == 0 && dlp.saved, "integrated same-value DLPPC applies and saves through the same worker");
            auto after = worker.request(CliCommand{{"status", "--json"}}).get();
            check(after.code == 0, "integrated readback after same-value operations succeeds");
            write_json(directory / "status-after.json", parse(after.text), false);
            worker.stop();
            delivery->close();
            {
                nv::Api api;
                check(api.dlppc()->active == active, "physical DLPPC readback agrees after worker shutdown");
            }
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--capture-physical") {
            Handle mutex(CreateMutexW(nullptr, TRUE, L"Global\\MechControl"));
            if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS)
                throw std::runtime_error("A controller already owns Global\\MechControl");
            std::filesystem::path directory = argv[2];
            std::filesystem::create_directories(directory);
            auto log = [](const std::string& s) { std::cout << s << '\n'; };
            EcSession session([](const std::wstring& p) { return open_ec_channel(p, nullptr); }, log, false);
            Controller controller(session, directory, log);
            controller.start();
            auto result = controller.execute(SlotSave{1});
            check(result.code == 0 && result.saved, "physical current-state capture saves a source-compatible slot");
            auto status = controller.execute(CliCommand{{"status", "--json"}});
            check(status.code == 0, "physical controller status succeeds");
            write_json(directory / "capture-status.json", parse(status.text), false);
            return 0;
        }
        if (argc != 1) throw std::runtime_error("Unexpected check arguments");
        auto base = std::filesystem::path("C:/Temp/tandem/mechcontrol-check/controller");
        std::filesystem::create_directories(base);
        auto stem = std::to_string(GetCurrentProcessId());
        auto root = base / stem;
        for (unsigned suffix = 1; !std::filesystem::create_directory(root); ++suffix)
            root = base / (stem + "-" + std::to_string(suffix));
        integration(root);
        deferred_cpu_limit(root);
        startup_degradation(root);
        gmxzgxx_firmware(root, true);
        gmxzgxx_firmware(root, false);
        gpu_integration(root);
        gpu_temp_target(root);
        dgpu_mode(root);
        gpu_vf_curve(root);
        thermal(root);
        recovery(root);
        custom_off(root);
        custom_battery_init(root);
        defaults_and_no_slot(root);
        startup_and_eligibility(root);
        capture_preservation(root);
        peripheral_intent(root);
        logo_validation(root);
        peripheral_regressions(root);
        ec_bypass(root);
        charge_limit(root);
        auto_boot(root);
        advanced_optimus(root);
        button_color(root);
        monitor(root);
        x6fr(root);
        waits(root);
        worker(root);
        worker_restart(root);
        worker_hid_delay(root);
        check(!GetModuleHandleW(L"nvapi64.dll") && !GetModuleHandleW(L"nvml.dll"),
              "injected/stock controller status and capture do not load physical NVIDIA libraries");
        std::cout << "Evidence: " << root.string() << '\n';
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL " << ex.what() << '\n';
        return 1;
    }
}
