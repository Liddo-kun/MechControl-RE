#include "ec_session.h"
#include "worker.h"
#include "button_light.h"
#include <iostream>
#include <algorithm>
#include <atomic>
#include <system_error>

namespace {
using namespace mech;
struct Call {
    uint32_t code;
    std::vector<int32_t> input;
};
struct State {
    std::map<int32_t, uint8_t> bytes;
    std::vector<Call> calls;
    std::array<uint32_t, 12> spec{200, 200, 200, 10, 55, 25, 0, 95, 0, 0xBB, 0, 0};
    int failures = 0, reopens = 0, live = 0;
    std::set<int32_t> ignored;
    bool spec_fail = false, redirect_high = false;
    bool rpm_fail = false;
    std::optional<int32_t> fail_write;
};
class Fake final : public EcChannel {
public:
    explicit Fake(std::shared_ptr<State> s) : s_(std::move(s)) { ++s_->live; }
    ~Fake() { --s_->live; }
    uint32_t ioctl(uint32_t code, std::span<const int32_t> input) override {
        s_->calls.push_back({code, {input.begin(), input.end()}});
        if (s_->failures-- > 0 || (code == ecSpecIoctl && s_->spec_fail) ||
            (code == ecReadIoctl && input[0] == 0x464 && s_->rpm_fail) ||
            (code == ecWriteIoctl && s_->fail_write == input[0]))
            throw std::system_error(ERROR_GEN_FAILURE, std::system_category(), "injected driver failure");
        if (code == ecSpecIoctl) return s_->spec.at(static_cast<size_t>(input[0] >> 8));
        if (code == ecReadIoctl) return 0xABCD0000 | s_->bytes[input[0]];
        if (code == ecWriteIoctl && input.size() == 2) {
            if (!s_->ignored.contains(input[0])) {
                s_->bytes[input[0]] = static_cast<uint8_t>(input[1]);
                if (input[0] == 0x786)
                    s_->bytes[0x463] = static_cast<uint8_t>(s_->redirect_high ? input[1] : input[1] & 127);
            }
            return 0xFFFFFFFE;
        }
        throw std::runtime_error("Unexpected IOCTL format");
    }
    void reopen() override { ++s_->reopens; }

private:
    std::shared_ptr<State> s_;
};
void require(bool v, const char* name) {
    if (!v) throw std::runtime_error(name);
    std::cout << "PASS " << name << '\n';
}
template <class F> void refuses(F f, const char* name) {
    bool failed = false;
    try {
        f();
    } catch (const std::exception&) {
        failed = true;
    }
    require(failed, name);
}
std::vector<std::pair<int32_t, int32_t>> writes(const State& s) {
    std::vector<std::pair<int32_t, int32_t>> r;
    for (const auto& c : s.calls)
        if (c.code == ecWriteIoctl) {
            require(c.input.size() == 2, "EC write uses exactly two int32 words");
            r.emplace_back(c.input[0], c.input[1]);
        }
    return r;
}
config::MachineProfile profile(const wchar_t* name) {
    auto p = config::load_machine(config::profiles_directory() / name);
    config::apply_universal_defaults(p);
    return p;
}
std::shared_ptr<State> machine() {
    auto s = std::make_shared<State>();
    for (auto [a, v] : std::initializer_list<std::pair<int, int>>{{0x740, 26},
                                                                  {0x727, 128},
                                                                  {0x7D2, 1},
                                                                  {0x783, 100},
                                                                  {0x784, 150},
                                                                  {0x785, 100},
                                                                  {0x463, 10},
                                                                  {0x7A6, 0x18},
                                                                  {0x743, 7},
                                                                  {0x744, 45},
                                                                  {0x746, 15},
                                                                  {0x7C5, 0xE0},
                                                                  {0x7C6, 0xC4}})
        s->bytes[a] = static_cast<uint8_t>(v);
    for (int i = 0; i < 16; ++i) {
        s->bytes[0xF00 + i] = static_cast<uint8_t>(i < 3 ? 40 + i * 10 : 255);
        s->bytes[0xF30 + i] = 255;
    }
    return s;
}
void abi_and_guard() {
    auto p = profile(L"IDY_7Y.json");
    p.limits["PL4"].encoding = "double";
    auto s = machine();
    EcTransport ec(std::make_unique<Fake>(s));
    std::vector<unsigned> delays;
    WriteGuard g(ec, p, false, [&](unsigned ms) { delays.push_back(ms); });
    require(ec.read(0x740) == 26 && s->calls.back().code == ecReadIoctl &&
                s->calls.back().input == std::vector<int32_t>{0x740},
            "EC read 4-byte address / low output byte");
    ec.read(INT32_MIN);
    require(s->calls.back().input[0] == INT32_MIN, "signed int32 address is not truncated or capped at 16 bits");
    require(ec.spec(9) == 0xBB && s->calls.back().code == ecSpecIoctl &&
                s->calls.back().input == std::vector<int32_t>{0x9BB},
            "SMAPC exact 0xBB + index byte input");
    s->failures = 1;
    ec.read(0x740);
    require(s->reopens == 1, "read I/O failure reconnects once");
    s->failures = 2;
    refuses([&] { ec.read(0x740); }, "second driver failure propagates");
    require(s->reopens == 2, "reconnect is bounded");
    s->failures = 1;
    refuses([&] { ec.spec(0); }, "SMAPC failure propagates without reconnect");
    require(s->reopens == 2, "SMAPC preserves reference retry policy");
    s->calls.clear();
    g.apply(cpu_writes(p, {50, 80, 181, 95}));
    require(writes(*s) ==
                std::vector<std::pair<int32_t, int32_t>>{{0x783, 50}, {0x784, 80}, {0x785, 90}, {0x786, 0x8A}},
            "CPU group order, runtime doubled PL4 rounding and Intel offset");
    require(delays == std::vector<unsigned>{450}, "redirect waits and verifies payload with commit bit cleared");
    s->calls.clear();
    refuses([&] { g.apply(cpu_writes(p, {50, 80, 180, 120})); }, "invalid last CPU value refuses complete group");
    require(s->calls.empty(), "CPU bounds failure performs no I/O");
    std::array<EcWrite, 2> bad{{{0x783, 50}, {0x123456, 1}}};
    refuses([&] { g.apply(bad); }, "group allowlist preflight");
    require(s->calls.empty(), "all group addresses admitted before first write");
    auto undeclared = p;
    undeclared.ec_bypass.reset();
    g.admit(0x780);
    refuses([&] { WriteGuard(ec, undeclared, false).admit(0x780); },
            "only a profile that declares the EC bypass may write its register");
    s->bytes[0x743] = 0xA8;
    g.apply(gpu_writes(p, 140, true, 15));
    require(writes(*s) ==
                std::vector<std::pair<int32_t, int32_t>>{{0x743, 0xAF}, {0x744, 45}, {0x745, 255}, {0x746, 15}},
            "GPU on sequence preserves unrelated control bits and uses model offset");
    s->calls.clear();
    g.apply(gpu_writes(p, 140, false, 0));
    require(writes(*s) == std::vector<std::pair<int32_t, int32_t>>{{0x743, 0xAD}, {0x744, 45}, {0x745, 0}, {0x746, 0}},
            "GPU off retains OEM bits zero/two but clears enable bit one");
    s->calls.clear();
    refuses([&] { g.apply(gpu_writes(p, 140, true, 26)); }, "DB bounds rejected before grouped writes");
    require(s->calls.empty(), "invalid DB does not partially change TGP");
    s->bytes[0x751] = 0x91;
    auto boost = fan_boost_write(p, true);
    g.apply({&boost, 1});
    require(s->bytes[0x751] == 0xD1, "fan boost preserves mode bits");
    boost = fan_boost_write(p, false);
    g.apply({&boost, 1});
    require(s->bytes[0x751] == 0x91, "fan boost off preserves mode bits");
    s->calls.clear();
    g.write(0x741, 5);
    require(s->calls.size() == 1, "init skip-verify exception does not read transforming register");
    WriteGuard ro(ec, p, true);
    s->calls.clear();
    refuses([&] { ro.bitfield(0x751, 64, 64); }, "read-only guard blocks before even RMW read");
    require(s->calls.empty(), "read-only guard emits no driver calls");
    s->failures = 1;
    g.write(0x783, 30);
    require(s->reopens == 3 && s->bytes[0x783] == 30, "write I/O failure reopens and retries through guard");
    s->ignored.insert(0x783);
    s->calls.clear();
    refuses([&] { g.write(0x783, 40); }, "same-address verify failure propagates");
    require(writes(*s).size() == 2, "same-address mismatch retries write exactly once");
    int recovery = 0;
    g.recover = [&] {
        ++recovery;
        s->ignored.erase(0x783);
        return true;
    };
    s->calls.clear();
    g.write(0x783, 40);
    require(recovery == 1 && writes(*s).size() == 3, "one recovery after verify retry then one final write");
    s->ignored.insert(0x783);
    g.recover = [&] {
        ++recovery;
        g.write(0x783, 41);
        return true;
    };
    s->calls.clear();
    refuses([&] { g.write(0x783, 41); }, "nested recovery write failure escapes");
    require(recovery == 2 && writes(*s).size() == 4, "recovery hook cannot recurse");
    g.recover = [&] {
        ++recovery;
        return false;
    };
    refuses([&] { g.write(0x783, 41); }, "declined recovery retains failure");
    require(recovery == 3, "recovery scope resets after an exception");
    g.recover = {};
    s->ignored.insert(0x786);
    s->calls.clear();
    delays.clear();
    refuses([&] { g.write(0x786, 0x8B); }, "redirect mismatch fails after bounded backoff");
    require(delays.size() == 22 && delays[0] == 450 && std::count(delays.begin(), delays.end(), 50u) == 21 &&
                writes(*s).size() == 1,
            "a redirect is read back from 450 ms, every 50 ms up to 1500 ms, and the command is not rewritten");
    s->ignored.erase(0x786);
    s->calls.clear();
    g.write(0x786, 0x8A);
    require(s->bytes[0x463] == 10, "warm readback commit bit masking retained");
    auto deferred_write = [&](uint8_t value) {
        Raised defer(g.deferred);
        g.write(0x786, value);
    };
    delays.clear();
    s->calls.clear();
    deferred_write(0x8C);
    require(delays.empty() && s->calls.size() == 1, "a deferred redirect write neither waits nor reads back");
    g.settle();
    require(delays.size() == 1 && delays[0] > 300 && delays[0] <= 450 && s->calls.size() == 2,
            "settling waits out the rest of the first readback delay and reads back once");
    g.settle();
    require(s->calls.size() == 2, "nothing is owed after settling");
    deferred_write(0x8C);
    g.write(0x786, 0x8A);
    delays.clear();
    s->calls.clear();
    g.settle();
    require(delays.empty() && s->calls.empty(), "a later write to the address replaces the verification owed");
    deferred_write(0x8C);
    Sleep(500);
    s->calls.clear();
    g.settle();
    require(delays.empty() && s->calls.size() == 1, "settling does not wait again for time that has passed");
    s->ignored.insert(0x786);
    deferred_write(0x8D);
    refuses([&] { g.settle(); }, "a deferred mismatch fails when it is settled");
    require(delays.size() == 22 && delays[0] <= 450 && delays[1] == 50 && delays[21] == 50,
            "a deferred mismatch is read back up to the same 1500 ms");
    deferred_write(0x8D);
    g.recover = [&] {
        ++recovery;
        s->ignored.erase(0x786);
        return true;
    };
    s->calls.clear();
    g.settle();
    require(recovery == 4 && writes(*s) == std::vector<std::pair<int32_t, int32_t>>{{0x786, 0x8D}} &&
                s->bytes[0x463] == 0x0D,
            "a deferred mismatch recovers and writes again, as a direct one does");
    g.recover = {};
    s->redirect_high = true;
    g.write(0x786, 0x8B);
    require(s->bytes[0x463] == 0x8B, "cold readback may retain commit bit");
}
void snapshots_and_startup() {
    auto p = profile(L"X6FR5xxY.json");
    auto s = machine();
    EcTransport ec(std::make_unique<Fake>(s));
    auto fan = read_fans(ec, p.fan_table);
    require(fan.active_entries() == 3 && fan.valid() && fan.gpu_present() == false,
            "one-pass profile fan snapshot detects active entries and absent GPU");
    require(fan.mode == 0xC4 && fan.custom_mode(4),
            "qualified shared latch bit preserves raw unrelated bits, not whole-byte equality");
    fan.gpu.temp_up.assign(16, 0);
    require(!fan.gpu_present().has_value(), "cold zero GPU table is ambiguous");
    fan.cpu.temp_up.assign(16, 0);
    require(!fan.valid() && fan.active_entries() == 0, "cold CPU table is not a usable curve");
    s->bytes[0x464] = 0x12;
    s->bytes[0x465] = 0x34;
    s->bytes[0x46D] = 0x78;
    s->bytes[0x46C] = 0x56;
    s->bytes[0x463] = 0xD5;
    p.limits["cpuTempLimit"] = {80, 100, "direct", {}, {}};
    WriteGuard amd(ec, p, false, [](unsigned) {});
    amd.apply(cpu_writes(p, {50, 80, 180, 95}));
    require(s->bytes[0x786] == 0xDF && s->bytes[0x463] == 95,
            "AMD CPU group writes absolute temperature payload through redirect verification");
    s->bytes[0x463] = 0xD5;
    s->bytes[0x490] = 7;
    s->bytes[0x448] = 200;
    s->bytes[0x449] = 35;
    s->bytes[0x700] = 0x01; // Big-endian.
    s->bytes[0x701] = 0x9C;
    s->calls.clear();
    auto sample = read_sensors(ec, p, Detail::full);
    require(sample.cpu_rpm == 0x1234 && sample.gpu_rpm == 0x5678 && sample.cpu_limit == 85 && s->calls.size() == 21,
            "X6FR profile RPM byte order, direct high-bit masked temperature and 21-byte full sample");
    require(sample.on_ac == true && sample.input_volts == 20.0 && sample.adapter_amps == 3.5 &&
                sample.input_watts == 412,
            "full sample decodes the EC's input power registers");
    {
        InputPowerFilter filter;
        double y = 0;
        for (int i = 0; i < 10; ++i) y = filter.add(100, 0.1);
        require(y == 100, "input power filter holds a steady load");
        for (int i = 0; i < 10; ++i) y = filter.add(300, 0.1);
        require(y > 250 && y < 300,
                "input power filter follows most of a load step within a second, without overshoot");
        for (int i = 0; i < 20; ++i) y = filter.add(300, 0.1);
        require(y > 280 && y <= 300, "input power filter settles on the new load");
    }
    s->calls.clear();
    sample = read_sensors(ec, p, Detail::rpm);
    require(s->calls.size() == 4 && !sample.cpu_temp, "tray sample reads just four RPM bytes");
    s->calls.clear();
    sample = read_sensors(ec, p, Detail::monitor);
    require(s->calls.size() == 11 && sample.curve_enabled && !sample.cpu_temp && !sample.on_ac,
            "monitor bar sample skips temperatures and System Info sensors");
    s->calls.clear();
    sample = read_sensors(ec, p, Detail::temperatures, Sensors{.gpu_temp = 50});
    require(s->calls.size() == 12 && sample.cpu_temp && sample.gpu_temp == 50 && !sample.on_ac,
            "Fans tab sample adds temperatures, reusing a shared reading");
    s = machine();
    ChannelFactory factory = [s](const std::wstring& path) {
        require(path == LR"(\\.\ACPIDriver)", "profile device path passed to EC owner");
        return std::make_unique<Fake>(s);
    };
    {
        EcSession session(factory, {}, true, {}, config::profiles_directory(),
                          config::Identity{"YAOSHI Series-X6AR55xY", "fixture", "intel", uint8_t{26}});
        require(session.profile.project_id == "IDY_7Y" && session.selection.method == "baseboard pattern",
                "composed executable-relative startup selects by board before colliding EC ID");
        require(session.profile.pl4_doubled() && session.battery_bit3 == 8 && session.profile.fan_table.active == 3 &&
                    session.profile.fan_table.has_gpu,
                "runtime flags and snapshot enrich effective model before guard; the GPU module ID gives the GPU fan "
                "its curve although the GPU rows are unprogrammed");
        require(session.profile.limits.at("TGP").max == 150 && session.profile.limits.at("PL1").max == 200,
                "real transport callbacks feed ECSpec enrichment");
        require(session.validation.gpu_power(), "GPU capability uses module ID 0x7D2, not LED-support byte");
        require(session.diagnostic_report()["readOnly"] == true && writes(*s).empty(),
                "diagnostic workflow never activates or writes EC");
    }
    require(s->live == 0, "transport handle ownership ends with session");
    refuses(
        [&] {
            EcSession session(factory, {}, true, {}, config::profiles_directory(),
                              config::Identity{"unknown", "fixture", "intel", uint8_t{255}});
        },
        "failed automatic detection cancels without choosing first file");
    require(s->live == 0, "cancel path cleans transport");
    refuses(
        [&] {
            EcSession session(factory, {}, true, {}, config::profiles_directory(),
                              config::Identity{"unknown", "fixture", "intel", uint8_t{255}},
                              [](const auto& files) -> std::optional<std::filesystem::path> {
                                  for (const auto& file : files)
                                      if (file.filename() == L"IDY_7Y_defaults.json") return file;
                                  return {};
                              });
        },
        "manual invalid reference-only profile refuses startup");
    require(s->live == 0, "invalid selected profile cleans transport");
    s->spec_fail = true;
    EcSession fallback(factory, {}, true, {}, config::profiles_directory(),
                       config::Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}});
    require(!fallback.hardware.ecspec && !fallback.hardware.ecspec_error.empty(),
            "unavailable ECSpec records failure and retains profile limits");
}
void worker_owner(const std::filesystem::path& scratch) {
    auto s = machine();
    std::thread::id owner;
    Log log(scratch / L"worker.log");
    auto delivery = std::make_shared<Delivery>();
    WorkerOptions options;
    options.once = true;
    options.report = scratch / L"diagnostic.json";
    options.peripheral_hardware = false; // Keeps the report off this machine's UEFI variables.
    options.identity = config::Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}};
    options.channel_factory = [&](const std::wstring&, HANDLE) {
        owner = std::this_thread::get_id();
        return std::make_unique<Fake>(s);
    };
    ControlWorker worker(delivery, log, std::move(options));
    require(worker.wait() == 0 && owner != std::this_thread::get_id() && s->live == 0,
            "worker owns startup, EC I/O, delivery and destruction without a window");
    auto report = config::read_json(scratch / L"diagnostic.json");
    require(report["model"] == "IDY_7Y" && writes(*s).empty(), "worker diagnostic writes report, never hardware");
    auto ram = report["ecRam"].get<std::vector<std::string>>();
    require(ram.front().starts_with("300:") && std::ranges::count(ram, "*") > 0 &&
                std::ranges::count_if(ram, [](const auto& row) { return row.starts_with("740: 1A "); }) == 1,
            "the report carries the EC's RAM from 0x300 with repeated rows folded");
    require(log.first() && !Log(scratch / L"worker.log").first(),
            "only a log's first session is the one that records the EC's RAM unasked");
}
void button_light_checks() {
    auto p = profile(L"IDY_7Y.json");
    auto s = machine();
    s->bytes[0x72B] = 1;
    EcTransport ec(std::make_unique<Fake>(s));
    WriteGuard g(ec, p, false, [](unsigned) {});
    refuses([&] { g.admit(0x72B); }, "0x72B has no general write");
    g.button_light_hold(true);
    require(s->bytes[0x72B] == 5, "the button light hold sets its bit alone");
    s->calls.clear();
    s->bytes[0x751] = 0x80;
    refuses([&] { button_light::show(ec, g, button_light::Mode::turbo); }, "on battery it waits for the EC's events");
    require(std::ranges::none_of(writes(*s), [](auto& w) { return w.first == 0x727 && (w.second & 0x40); }) &&
                (s->bytes[0x751] & 0x90) == 0x80,
            "without ever selecting Custom, and puts the battery mode back");
    s->bytes[0x751] = 0;
    s->bytes[0x727] = 0xC0;
    refuses([&] { button_light::show(ec, g, button_light::Mode::turbo); }, "an EC whose events do not follow is refused");
    require(s->bytes[0x727] == 0xC0 && !(s->bytes[0x751] & 0x90), "after which its mode is as before");
    // Synthetic AML in the shape of both BIOSes seen: event 0x90 calls a method that reads the mode for some customers.
    auto offered = [](std::string event, std::string body) {
        std::string t(36, 0);
        for (auto& [name, code] : std::map<std::string, std::string>{{"QKUD", body}, {"_Q90", event}})
            t += std::string("\x14") + char(0x40 | ((code.size() + 7) & 15)) + char((code.size() + 7) >> 4) + name +
                 std::string(1, 0) + code;
        return button_light::colors({reinterpret_cast<const uint8_t*>(t.data()), t.size()}, 0xD7);
    };
    std::string modes = "CUME\xA0TBMEUFME";
    require(offered("QKUD", "\x93MOID\x0A\x05\x93MOID\x0A\x17" + modes).has_value(), "a listed customer has the light");
    require(!offered("QKUD", "\x93MOID\x0A\x05\x93MOID\x0A\x20" + modes), "an unlisted customer has not");
    require(!offered("PMSF", modes) && !offered("QKUD", "CUME"), "no light without its handler or the mode bits");
    // The pin calls as the BIOSes have them, for Turbo, Office and Gaming in that order.
    auto block = [](int turbo, int office, std::string calls) {
        return "\x93TBME" + std::string(1, char(turbo)) + "\x93UFME" + std::string(1, char(office)) + calls;
    };
    auto amd = [](int b, int g, int r) {
        return std::string("M010\x0A\x9C") + char(b) + "M010\x0A\x9B" + char(g) + "M010\x0A\x0B" + char(r);
    };
    auto intel = [](int b, int g, int r) {
        std::string calls;
        for (auto [pin, level] : {std::pair{0x11, b}, {0x10, g}, {0x0F, r}})
            calls += std::string("^^^^.PGPISGOV\x0C") + char(pin) + "\x05\x16" + '\0' + char(level);
        return calls;
    };
    using Colors = std::vector<std::string>;
    require(offered("QKUD", "CUME" + amd(0, 1, 0) + block(1, 0, amd(0, 0, 1)) + block(0, 1, amd(1, 1, 1)) +
                                block(0, 0, amd(0, 1, 1))) == Colors{"0xD0D4D8", "0xFFC400", "0xE53935"},
            "X6HP45xU: white, yellow, red");
    require(offered("QKUD", "CUME" + intel(1, 1, 1) + block(1, 0, intel(1, 0, 1)) + block(0, 1, intel(0, 1, 0)) +
                                block(0, 0, intel(1, 0, 0))) == Colors{"0x1DB954", "0x2F7BFF", "0xC94FE0"},
            "X6AR55xY: green, blue, purple");
    require(offered("QKUD", modes)->empty(), "a light whose pins cannot be read is offered without colors");
}
void ended_worker(const std::filesystem::path& scratch) {
    Log log(scratch / L"ended.log");
    auto delivery = std::make_shared<Delivery>();
    Handle release(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    WorkerOptions options;
    options.nvidia_hardware = false;
    options.peripheral_hardware = false;
    options.channel_factory = [&](const std::wstring&, HANDLE) -> std::unique_ptr<EcChannel> {
        WaitForSingleObject(release.get(), INFINITE);
        throw std::runtime_error("injected driver open failure");
    };
    ControlWorker worker(delivery, log, std::move(options));
    auto queued = worker.request(CpuApply{{50, 80, 180, 95}});
    SetEvent(release.get());
    require(worker.wait() == 1, "a failed startup ends the worker with an error outcome");
    auto late = worker.request(CpuApply{{50, 80, 180, 95}});
    auto ready = [](auto& f) { return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; };
    require(ready(queued) && queued.get().code == 1 && ready(late) && late.get().code == 1,
            "a worker that ended on its own answers queued and later commands instead of leaving them waiting");
}
void shutdown_io(const std::filesystem::path& scratch) {
    struct Pending {
        std::atomic<bool> entered = false, completed = false, destroyed = false;
    } pending;
    class Blocking final : public EcChannel {
    public:
        Blocking(Pending& p, HANDLE release) : p_(p), release_(release) {}
        ~Blocking() { p_.destroyed = true; }
        uint32_t ioctl(uint32_t, std::span<const int32_t>) override {
            p_.entered = true;
            WaitForSingleObject(release_, INFINITE);
            p_.completed = true;
            throw std::system_error(ERROR_OPERATION_ABORTED, std::system_category(),
                                    "injected synchronous I/O completed during shutdown");
        }
        void reopen() override { throw std::runtime_error("canceled I/O must not reconnect"); }

    private:
        Pending& p_;
        HANDLE release_;
    };
    Log log(scratch / L"shutdown.log");
    auto delivery = std::make_shared<Delivery>();
    Handle release(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    WorkerOptions options;
    options.nvidia_hardware = false;
    options.peripheral_hardware = false;
    options.identity = config::Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}};
    options.channel_factory = [&](const std::wstring&, HANDLE) {
        return std::make_unique<Blocking>(pending, release.get());
    };
    ControlWorker worker(delivery, log, std::move(options));
    for (int i = 0; i < 300 && !pending.entered; ++i) Sleep(10);
    require(pending.entered && !pending.destroyed, "pending driver work remains owned on worker");
    auto queued = worker.request(CpuApply{{50, 80, 180, 95}});
    std::atomic<bool> stopped = false;
    std::jthread stopping([&] {
        delivery->close();
        worker.stop();
        stopped = true;
    });
    Sleep(100);
    bool retained = !stopped && !pending.completed && !pending.destroyed;
    SetEvent(release.get()); // Test releases driver completion, not the worker stop signal.
    stopping.join();
    require(retained, "synchronous shutdown does not abandon or pretend to cancel blocked driver work");
    require(pending.completed && pending.destroyed && stopped && delivery->take().empty(),
            "shutdown joins completed synchronous I/O before transport destruction and rejects late delivery");
    require(queued.get().code == 1, "shutdown resolves a queued value-owned promise even while startup I/O is blocked");
}
void fan_batches() {
    auto p = profile(L"IDY_7Y.json");
    auto s = machine();
    EcTransport ec(std::make_unique<Fake>(s));
    WriteGuard g(ec, p, false, [](unsigned) {});
    config::Curve cpu{{40, 50, 60}, {199, 199, 199}, {66, 0, 99}}, gpu{{45, 55}, {199, 199}, {0, 200}};
    for (uint8_t mask : {uint8_t{255}, uint8_t{4}}) {
        s->calls.clear();
        s->bytes[0x7C5] = 0x60;
        s->bytes[0x7C6] = 0xC4;
        g.apply(fan_curve_writes(p, cpu, gpu, true, mask));
        std::vector<std::pair<int32_t, int32_t>> expected{{0x7C5, 0xE0}, {0x7C6, mask == 4 ? 0xC0 : 0}};
        const int cpu_up[]{40, 50, 60}, cpu_down[]{36, 46, 50};
        for (int i = 0; i < 16; ++i) expected.emplace_back(0xF00 + i, i < 3 ? cpu_up[i] : 255);
        for (int i = 1; i < 16; ++i) expected.emplace_back(0xF10 + i, i <= 3 ? cpu_down[i - 1] : 255);
        for (int i = 0; i < 16; ++i) expected.emplace_back(0xF20 + i, i == 0 ? 0 : i == 1 ? 2 : 98);
        for (int i = 0; i < 16; ++i) expected.emplace_back(0xF30 + i, i == 0 ? 45 : i == 1 ? 55 : 255);
        for (int i = 1; i < 16; ++i) expected.emplace_back(0xF40 + i, i == 1 ? 41 : i == 2 ? 45 : 255);
        for (int i = 0; i < 16; ++i) expected.emplace_back(0xF50 + i, i == 0 ? 0 : 200);
        expected.emplace_back(0x7C6, mask == 4 ? 0xC4 : 4);
        require(
            writes(*s) == expected,
            "complete fan batch: master, latch, CPU/GPU array order, rebuilt hysteresis/bridge, marker, rounded/minimum/padding duty, final latch");
    }
    s->calls.clear();
    auto bad = gpu;
    bad.duty.back() = 201;
    refuses([&] { g.apply(fan_curve_writes(p, cpu, bad, true, 4)); },
            "invalid GPU tail preflights before master/CPU writes");
    require(s->calls.empty(), "invalid fan group performs no I/O");
    auto misplaced = p;
    misplaced.fan_table.gpu_duty = "0xE00";
    refuses([&] { g.apply(fan_curve_writes(misplaced, cpu, gpu, true, 4)); },
            "fan batch admission rejects later unauthorized addresses before master write");
    require(s->calls.empty(), "fan address admission failure leaves hardware unchanged");
    refuses([&] { g.apply(fan_curve_writes(p, cpu, gpu, true, 0)); },
            "fan latch interpretation is never implicitly universal");
    auto cpu_only = p;
    cpu_only.fan_table.has_gpu = false;
    g.apply(fan_curve_writes(cpu_only, cpu, bad, true, 4));
    auto w = writes(*s);
    bool mirrored = true;
    for (int i = 0; i < 48; ++i) mirrored &= s->bytes[0xF30 + i] == s->bytes[0xF00 + i];
    require(w.size() == 97 && w.front() == std::pair<int32_t, int32_t>{0x7C5, 0x60} && mirrored,
            "fan batch without a GPU curve ignores the one supplied, repeats the CPU curve in the GPU rows and never "
            "sets the independent-fans bit, preserving its unrelated bits");
    s->calls.clear();
    s->fail_write = 0xF22;
    refuses([&] { g.apply(fan_curve_writes(p, cpu, gpu, true, 4)); },
            "mid-table driver failure propagates rather than reporting complete apply");
    w = writes(*s);
    require(w.back().first == 0xF22 && s->bytes[0x7C6] == 0xC0,
            "failed batch does not re-enable latch or roll back already-written bytes");
    s->fail_write.reset();
    s->calls.clear();
    g.apply(fan_curve_writes(p, cpu, gpu, true, 4));
    require(writes(*s).size() == 97 && s->bytes[0x7C6] == 0xC4,
            "retry resends complete fan batch and restores qualified latch only after success");
}
void recurring_worker(const std::filesystem::path& scratch) {
    for (bool fail : {false, true}) {
        auto s = machine();
        s->bytes[0x464] = 4;
        s->bytes[0x465] = 42;
        s->bytes[0x46C] = 4;
        s->bytes[0x46D] = 20;
        s->rpm_fail = fail;
        Log log(scratch / (fail ? L"sampling-failure.log" : L"sampling.log"));
        auto delivery = std::make_shared<Delivery>();
        WorkerOptions options;
        options.read_only = true;
        options.identity = config::Identity{"X6AR55xY", "fixture", "intel", uint8_t{26}};
        options.channel_factory = [s](const std::wstring&, HANDLE) { return std::make_unique<Fake>(s); };
        ControlWorker worker(delivery, log, std::move(options));
        bool observed = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(7);
        do {
            for (const auto& r : delivery->take()) {
                if (!fail && r.sensors) observed = r.sensors->cpu_rpm == 1066 && r.sensors->gpu_rpm == 1044;
                if (fail && r.text.find(L"stopped after five") != std::wstring::npos) observed = true;
            }
            if (!observed) Sleep(10);
        } while (!observed && std::chrono::steady_clock::now() < deadline);
        delivery->close();
        worker.stop();
        require(observed, fail ? "recurring worker reports stop after five failed real-path samples"
                               : "recurring worker publishes typed profile-decoded RPM via owned mailbox");
        require(s->live == 0 && writes(*s).empty(),
                "recurring read-only worker releases transport without hardware writes");
        // One more is the first session's RAM dump, which stops at its first failed read.
        if (fail) require(s->reopens == 6, "each failed sample has only one reconnect and polling stops");
    }
}
}
int wmain() {
    try {
        auto scratch =
            std::filesystem::path(L"C:/Temp/tandem/mechcontrol-check/ec") / std::to_wstring(GetCurrentProcessId());
        std::filesystem::create_directories(scratch);
        require(std::filesystem::is_directory(config::executable_directory() / L"Profiles/MECHREVO"),
                "profiles staged beside executable rather than source fallback");
        abi_and_guard();
        button_light_checks();
        snapshots_and_startup();
        worker_owner(scratch);
        ended_worker(scratch);
        shutdown_io(scratch);
        recurring_worker(scratch);
        fan_batches();
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL " << ex.what() << '\n';
        return 1;
    }
}
