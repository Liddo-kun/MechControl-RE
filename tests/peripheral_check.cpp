#include "peripherals.h"
#include "ble.h"
#include "ble_wait.h"
#include "worker.h"
#include <winrt/Windows.Foundation.Collections.h>
#include <iostream>
#include <atomic>
#include <cmath>

using namespace mech;
using namespace mech::config;
using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::Devices::Bluetooth;
namespace {
void check(bool ok, const char* name) {
    if (!ok) throw std::runtime_error(name);
    std::cout << "PASS " << name << std::endl;
}
template <class F> bool until(F f, DWORD ms = 3000) {
    auto end = GetTickCount64() + ms;
    do {
        if (f()) return true;
        Sleep(10);
    } while (GetTickCount64() < end);
    return false;
}
struct FakeState {
    std::map<int, uint8_t> bytes;
    std::vector<std::pair<int, int>> writes;
    FakeState() {
        for (auto [a, v] : {std::pair{0x740, 26}, {0x741, 1}, {0x727, 128}, {0x7D2, 1}, {0x7AB, 1}, {0x7C5, 0xC5}})
            bytes[a] = static_cast<uint8_t>(v);
    }
};
class Channel : public EcChannel {
    std::shared_ptr<FakeState> state;

public:
    explicit Channel(std::shared_ptr<FakeState> s) : state(std::move(s)) {}
    uint32_t ioctl(uint32_t code, std::span<const int32_t> w) override {
        if (code == ecSpecIoctl) {
            constexpr uint32_t spec[]{200, 200, 200, 10, 55, 25, 0, 95, 0, 0xBB, 0, 0};
            return spec[uint32_t(w[0]) >> 8];
        }
        if (code == ecReadIoctl) return state->bytes[w[0]];
        if (code == ecWriteIoctl) {
            state->bytes[w[0]] = uint8_t(w[1]);
            state->writes.emplace_back(w[0], w[1]);
            return 0;
        }
        throw std::runtime_error("Unknown IOCTL");
    }
    void reopen() override {}
};
void lighting(const std::filesystem::path& root) {
    auto state = std::make_shared<FakeState>();
    auto log = [](const std::string& s) { std::cout << s << '\n'; };
    EcSession session([&](const std::wstring&) { return std::make_unique<Channel>(state); }, log, false,
                      [](unsigned) {}, profiles_directory(), Identity{"X6AR55xY", "fixture", "intel", uint8_t(26)});
    ProfileStore store(root, false, log);
    std::vector<std::pair<int, HidReport>> reports;
    Lighting owner(session, store, log, false, [&](int z, const HidReport& r) { reports.emplace_back(z, r); });
    Zone green{true, 4, 255, 61, 41};
    owner.change(0, green);
    check(reports == std::vector<std::pair<int, HidReport>>{{0, {0, 0x1A, 0, 1, 4, 0, 0, 0, 1}},
                                                            {0, {0, 0x14, 0, 1, 4, 255, 61, 0, 0}},
                                                            {0, {0, 8, 2, 1, 1, 41, 8, 0, 0}}},
          "keyboard ON golden HID reports");
    reports.clear();
    state->writes.clear();
    owner.change(3, Zone{true, 255, 128, 0, 75});
    check(state->writes ==
              std::vector<std::pair<int, int>>{
                  {0x767, 0}, {0x769, 60}, {0x76A, 30}, {0x76B, 0}, {0x7AB, 0x61}, {0x78C, 0x10}},
          "logo ordered guarded writes scale RGB and leave the Whisper Mode switch in 0x7C5 alone");
    auto logo = owner.logo();
    check(logo.enabled && logo.brightness == 75 && logo.r == 255 && logo.g == 128,
          "logo source-compatible EC readback");
    reports.clear();
    state->writes.clear();
    owner.zone(3, Zone{});
    check(state->writes == std::vector<std::pair<int, int>>{{0x7AB, 1}, {0x78C, 0x10}} && reports.size() == 4,
          "logo OFF sequence");
    reports.clear();
    owner.zone(2, green, true);
    check(reports == std::vector<std::pair<int, HidReport>>{{2, {0, 0x1A, 0, 1, 4, 0, 0, 0, 1}},
                                                            {2, {0, 0x14, 2, 1, 4, 255, 61, 0, 1}},
                                                            {2, {0, 8, 0x22, 1, 1, 41, 1, 0, 1}}},
          "light-bar flash uses zone-zero power and save flags");
    reports.clear();
    owner.idle(10);
    owner.tick(100, 10000);
    check(reports.size() == 5 && reports.front().second == HidReport{0, 9, 2, 0, 0, 0, 0, 0, 0},
          "idle only turns off enabled keyboard, never logo");
    reports.clear();
    owner.tick(101, 1000);
    check(reports.size() == 3 && reports.front().first == 0, "input wake restores keyboard intent");
    reports.clear();
    owner.resume(1000);
    owner.tick(4999, 3000);
    check(reports.empty(), "resume respects four-second HID settle");
    owner.tick(5000, 3000);
    check(reports.size() == 3, "resume restores enabled keyboard only");
    owner.tick(8999, 3000);
    owner.tick(9000, 3000);
    owner.tick(13000, 3000);
    check(reports.size() == 6, "and once more four seconds later");
    reports.clear();
    owner.display_on(1000);
    owner.tick(5000, 3000);
    check(reports.size() == 3, "so does the display coming back on");
    owner.tick(5001, 10000);
    reports.clear();
    owner.display_on(1000);
    owner.tick(5000, 10000);
    check(reports.empty(), "but not a keyboard the idle timer turned off");
    owner.tick(9000, 1000);
    // The keyboard slider is not limited to the key's steps. The key must preserve RGB and change the
    // saved intent too, or resume and profile capture will undo the change.
    state->writes.clear();
    using Press = std::pair<int, int>;
    for (auto [event, level] :
         {Press{0xB9, 50}, {0xB2, 100}, {0xB9, 0}, {0xB2, 10}, {0xB1, 0}, {0xB9, 10}, {0xB9, 25}}) {
        reports.clear();
        auto expected = level ? HidReport{0, 8, 2, 1, 1, uint8_t(level), 8, 0, 0}
                              : HidReport{0, 0x1A, 0, 0, 0, 0, 0, 0, 1};
        check(owner.brightness_key(uint8_t(event), 10000) && !reports.empty() &&
                  reports.back() == std::pair{0, expected},
              "brightness keys step from 41, through off and back on");
    }
    for (int event : {0xB2, 0xB2}) owner.brightness_key(uint8_t(event), 10000);
    reports.clear();
    check(!owner.brightness_key(0xB2, 10000) && reports.empty(), "brightness up stops at 100");
    for (int event : {0xB1, 0xB1}) owner.brightness_key(uint8_t(event), 10000);
    reports.clear();
    owner.tick(11000, 15000);
    check(reports.empty() && state->writes.empty() &&
              read_json(root / "lighting_state.json").get<LightingState>().keyboard == Zone{true, 4, 255, 61, 25},
          "WMI key counts as activity, preserves keyboard color and writes no EC bytes");
    LightingState invalid;
    invalid.keyboard.reset();
    store.save_lighting(invalid);
    Lighting null_owner(session, store, log, false, [](int, const HidReport&) {});
    bool refused = false;
    try {
        LightingSettings s;
        null_owner.capture(s);
    } catch (const std::exception&) {
        refused = true;
    }
    check(refused, "explicit-null HID intent is not captured as all-off");
    auto per_key = per_key_reports(Zone{true, 255, 128, 1, 75}, false);
    std::vector<uint8_t> row(65, 128);
    row[0] = row[1] = 0;
    std::fill_n(row.begin() + 2, 21, uint8_t(1));
    std::fill_n(row.begin() + 44, 21, uint8_t(255));
    check(per_key.size() == 13 && per_key[0] == std::vector<uint8_t>{0, 8, 2, 0x33, 0, 38, 0, 0, 0} &&
              per_key[1] == std::vector<uint8_t>{0, 0x16, 0, 0, 0, 0, 0, 0, 0} && per_key[2] == row &&
              per_key[11] == std::vector<uint8_t>{0, 0x16, 0, 5, 0, 0, 0, 0, 0} && per_key[12] == row,
          "per-key keyboard: user mode at brightness 0-50, then six announced rows of blue, green, red");
    check(per_key_reports(Zone{true, 255, 128, 1, 100}, true)[0] ==
                  std::vector<uint8_t>{0, 8, 2, 0x33, 0, 50, 0, 0, 1} &&
              per_key_reports(Zone{false, 255, 128, 1, 75}, false) ==
                  std::vector<std::vector<uint8_t>>{{0, 8, 1, 0, 0, 0, 0, 0, 0}} &&
              per_key_reports(Zone{true, 255, 128, 1, 0}, false).size() == 1,
          "per-key keyboard: save flag, and off as one report");
    state->bytes[0x402] = 0x88;
    state->bytes[0x403] = 0x13;
    state->bytes[0x404] = 0x94;
    state->bytes[0x405] = 0x11;
    state->bytes[0x4A2] = 0xA5;
    state->bytes[0x4A3] = 0x0B;
    auto battery = battery_telemetry(session.transport());
    check(battery["designCapacityMah"] == 5000 && battery["fullChargeCapacityMah"] == 4500 &&
              battery["healthPercent"] == 90 && std::abs(battery["temperatureCelsius"].get<double>() - 24.95) < 0.001,
          "battery LE mAh and tenth-Kelvin decoding");
}
// A GM5TG0O as its owner's log shows it: detected as GK7NXXR, a single-zone RGB keyboard on the EC, no HID
// lighting controller and firmware without the GPU module ID.
void keyboard_on_ec(const std::filesystem::path& root) {
    auto state = std::make_shared<FakeState>();
    for (auto [a, v] : {std::pair{0x740, 16},
                        {0x7D2, 0},
                        {0x456, 0xC8},
                        {0x766, 0xF7},
                        {0x767, 0x01},
                        {0x769, 40},
                        {0x76A, 10},
                        {0x78C, 0x4B},
                        {0x7AB, 0}})
        state->bytes[a] = static_cast<uint8_t>(v);
    auto log = [](const std::string& s) { std::cout << s << '\n'; };
    EcSession session([&](const std::wstring&) { return std::make_unique<Channel>(state); }, log, false,
                      [](unsigned) {}, profiles_directory(),
                      Identity{"Avell A70 MOB", "fixture", "intel", uint8_t(16)});
    check(session.profile.project_id == "GK7NXXR" && session.validation.gpu_power(),
          "system ID bit 7 enables GPU power where the EC has no GPU module ID");
    auto path = root / "ec-keyboard";
    std::filesystem::create_directories(path);
    ProfileStore store(path, false, log);
    Lighting owner(session, store, log, false);
    check(owner.available(0) && !owner.available(2) && !owner.available(3),
          "support byte 2 bit 2 offers the keyboard without a HID controller, and nothing else");
    check(!owner.brightness_key(0xB9, 100) && state->writes.empty(), "the EC handles its own brightness key");
    owner.display_on(100);
    owner.tick(4200, 0);
    check(state->writes.empty(), "and its own keyboard when the display comes back on");
    {
        // A GM5AGFO (Monster ABRA A5 V19.3, EC 71.0) after boot, before any Fn backlight key: China mode is off.
        auto off = std::make_shared<FakeState>(*state);
        off->bytes[0x766] = 0x94;
        off->bytes[0x782] = 0x1D;
        off->writes.clear();
        auto session_of = [&](std::shared_ptr<FakeState> s) {
            return std::make_unique<EcSession>([s](const std::wstring&) { return std::make_unique<Channel>(s); }, log,
                                               false, [](unsigned) {}, profiles_directory(),
                                               Identity{"ABRA A5 V19.3", "fixture", "intel", uint8_t(16)});
        };
        auto other = session_of(off);
        Lighting china(*other, store, log, false);
        china.zone(0, Zone{true, 255, 128, 0, 75});
        china.zone(0, Zone{true, 255, 128, 0, 75});
        check(china.available(0) && off->writes == std::vector<std::pair<int, int>>{{0x766, 0xB4},
                                                                                    {0x782, 0x5D},
                                                                                    {0x769, 50},
                                                                                    {0x76A, 25},
                                                                                    {0x76B, 0},
                                                                                    {0x767, 0x21},
                                                                                    {0x78C, 0x79},
                                                                                    {0x769, 50},
                                                                                    {0x76A, 25},
                                                                                    {0x76B, 0},
                                                                                    {0x767, 0x21},
                                                                                    {0x78C, 0x79}},
              "China mode off: the keyboard is offered, and both bits are set alone once, before the first color");
        off->writes.clear();
        china.zone(0, Zone{false, 255, 128, 0, 75});
        off->bytes[0x766] = 0x94;
        china.zone(0, Zone{false, 255, 128, 0, 75});
        check(off->writes == std::vector<std::pair<int, int>>{{0x78C, 0x19}, {0x78C, 0x19}},
              "turning the EC keyboard off never sets China mode");
        off->bytes[0x766] = 0x90;
        check(!Lighting(*session_of(off), store, log, false).available(0), "no EC keyboard without support byte 2 bit 2");
    }
    Zone orange{true, 255, 128, 0, 75};
    owner.change(0, orange);
    check(state->writes ==
              std::vector<std::pair<int, int>>{{0x769, 50}, {0x76A, 25}, {0x76B, 0}, {0x767, 0x21}, {0x78C, 0x79}},
          "EC keyboard: color 0-50, apply bit set beside the other triggers, level 3 with the low bits kept");
    state->writes.clear();
    owner.zone(0, Zone{true, 255, 255, 255, 100});
    owner.zone(0, Zone{true, 255, 255, 255, 1});
    check(state->writes.size() == 10 && state->writes[4] == std::pair{0x78C, 0x99} &&
              state->writes[9] == std::pair{0x78C, 0x39},
          "EC keyboard brightness 100 % and 1 % are levels 4 and 1");
    state->writes.clear();
    owner.zone(0, Zone{true, 2, 2, 2, 100});
    owner.zone(0, Zone{false, 255, 0, 0, 100});
    check(state->writes == std::vector<std::pair<int, int>>{{0x78C, 0x19}, {0x78C, 0x19}},
          "EC keyboard off and black write level 0 and never an all-zero color");
    owner.change(0, orange);
    state->writes.clear();
    owner.idle(10);
    owner.tick(100, 10000);
    owner.tick(101, 1000);
    check(state->writes.size() == 6 && state->writes.front() == std::pair{0x78C, 0x19} &&
              state->writes.back() == std::pair{0x78C, 0x79},
          "idle timer turns the EC keyboard off and input restores its intent");
    check(read_json(path / "lighting_state.json").get<LightingState>().keyboard->brightness == 75,
          "EC keyboard intent is saved like a HID zone's");
    Zone grey{true, 100, 100, 100, 60};
    owner.change(0, grey);
    owner.sync();
    check(owner.intent().keyboard == grey, "an EC that holds what was applied does not round the intent to its steps");
    // The Fn keys: the EC rewrites the level, or sets the off bit.
    state->bytes[0x78C] = 0x29;
    owner.sync();
    check(owner.intent().keyboard == Zone{true, 100, 100, 100, 25}, "a level the EC changed replaces the brightness");
    state->bytes[0x78C] = 0x2B;
    state->bytes[0x76B] = 10;
    owner.sync();
    check(owner.intent().keyboard == Zone{false, 102, 102, 51, 25} &&
              read_json(path / "lighting_state.json").get<LightingState>().keyboard == owner.intent().keyboard,
          "EC off keeps the brightness to return to, a changed color is read back, and both are saved");
    state->bytes[0x78C] = 0x49;
    state->writes.clear();
    owner.tick(200, 10000);
    owner.sync();
    owner.tick(201, 1000);
    check(state->writes.front() == std::pair{0x78C, 0x19} && state->writes.back() == std::pair{0x78C, 0x59} &&
              owner.intent().keyboard == Zone{true, 102, 102, 51, 50},
          "the idle timer returns the EC keyboard to what it showed, not to an older intent");
}
// A GM7ZG as its owner's reports show it: support byte 1 reports a light bar, no HID controller has one, and EC
// initialization has left the control byte on the rainbow animation.
void light_bar_on_ec(const std::filesystem::path& root) {
    auto state = std::make_shared<FakeState>();
    for (auto [a, v] : {std::pair{0x740, 16}, {0x7D2, 0}, {0x456, 0x80}, {0x765, 0xE0}, {0x748, 0x81}, {0x749, 200}})
        state->bytes[a] = static_cast<uint8_t>(v);
    auto log = [](const std::string& s) { std::cout << s << '\n'; };
    EcSession session([&](const std::wstring&) { return std::make_unique<Channel>(state); }, log, false,
                      [](unsigned) {}, profiles_directory(), Identity{"GMxZGxx", "fixture", "amd", uint8_t(16)});
    auto path = root / "ec-light-bar";
    std::filesystem::create_directories(path);
    ProfileStore store(path, false, log);
    using Writes = std::vector<std::pair<int, int>>;
    Lighting owner(session, store, log, false);
    check(owner.available(2) && !owner.available(0) && state->writes == Writes{{0x748, 0x0D}},
          "support byte 1 bit 6 offers the light bar without a HID controller, and an unset intent turns it off");
    state->writes.clear();
    Zone orange{true, 255, 128, 0, 100};
    owner.change(2, orange);
    check(state->writes == Writes{{0x749, 200}, {0x74A, 100}, {0x74B, 0}, {0x748, 0x09}},
          "EC light bar: color as duty 0-200, then static color with the off and rainbow bits cleared");
    state->writes.clear();
    owner.zone(2, Zone{true, 255, 128, 0, 50});
    owner.zone(2, Zone{false, 255, 128, 0, 100});
    owner.zone(2, Zone{true, 0, 0, 0, 100});
    check(state->writes == Writes{{0x749, 100}, {0x74A, 50}, {0x74B, 0}, {0x748, 0x09}, {0x748, 0x0D}, {0x748, 0x0D}},
          "EC light bar brightness scales the duty, and off and black set the off bit without writing a color");
    state->bytes[0x748] = 0x81;
    state->writes.clear();
    owner.restore_ec_bar();
    check(state->writes == Writes{{0x749, 200}, {0x74A, 100}, {0x74B, 0}, {0x748, 0x09}} &&
              read_json(path / "lighting_state.json").get<LightingState>().light_bar == orange,
          "after EC initialization the saved light-bar intent replaces the rainbow animation");
}
struct Pending {
    Handle entered{CreateEventW(nullptr, TRUE, FALSE, nullptr)}, release{CreateEventW(nullptr, TRUE, FALSE, nullptr)},
        returned{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<int> active = 0, max_active = 0;
};
IAsyncOperation<BluetoothLEDevice> delayed(std::shared_ptr<Pending> p) {
    co_await resume_background();
    int active = ++p->active;
    p->max_active.store(std::max(p->max_active.load(), active));
    SetEvent(p->entered.get());
    // Deliberately ignores cancellation until the simulated driver returns.
    WaitForSingleObject(p->release.get(), INFINITE);
    --p->active;
    SetEvent(p->returned.get());
    co_return nullptr;
}
// The UniWillVariable a GM5TG0O (BIOS N.1.07A05) reported with the OEM app's offset at -50 mV.
std::vector<uint8_t> uniwill_variable() {
    std::vector<uint8_t> v(180, 0xFF);
    for (auto [at, bytes] : std::initializer_list<std::pair<int, std::vector<uint8_t>>>{
             {0x00, {0x05, 0x1D, 0x46, 0x11, 0xA0, 0xF4, 0x07, 0x01, 0xB4}},
             {0x0D, {0x00, 0x0A}},
             {0x2F, {0x01}},
             {0x33, {0x01, 0x00, 0x00, 0xD0, 0x07, 0x00, 0x00, 0x00, 0x00, 0x64}},
             {0x3D, std::vector<uint8_t>(0x20, 0)},
             {0x5D, {0x01, 0x01, 0x00, 0x01, 0x01, 0x04, 0x00, 0x32, 0x00, 0x01, 0x00, 0x56, 0x02, 0xEC, 0x10}},
             {0xB3, {0x00}}})
        std::ranges::copy(bytes, v.begin() + at);
    return v;
}
void voltage_offset_check() {
    auto held = uniwill_variable();
    auto v = voltage_offset(held);
    check(v.unavailable.empty() && v.millivolts == 50 && v.max == 100 && !v.recovery,
          "a reported UniWillVariable gives its offset and the range the BIOS advertises");
    auto differ = [&](const std::vector<uint8_t>& changed) {
        std::vector<int> at;
        for (int i = 0; i < 180; ++i)
            if (changed[i] != held[i]) at.push_back(i);
        return at;
    };
    auto lower = with_voltage_offset(held, 48);
    check(differ(lower) == std::vector{0x64} && lower[0x64] == 48, "a new offset changes only the request");
    // The positive offset the OEM app left at -50 mV in a later report, with ApExistFlag cleared and the recovery
    // request raised.
    auto odd = held;
    odd[0x3A] = 50;
    odd[0x5C] = 1;
    odd[0x5D] = 0;
    check(voltage_offset(odd).recovery, "the recovery request is read");
    auto reset = with_voltage_offset(odd, 0);
    // Apart from the request, as the first reported variable: no positive offset or recovery request, ApExistFlag set.
    check(reset[0x64] == 0 && differ(reset) == std::vector{0x64},
          "a request clears the positive offset and the recovery request and sets ApExistFlag");
    auto refused = [&](std::vector<uint8_t> data, int millivolts) {
        try {
            with_voltage_offset(data, millivolts);
        } catch (const std::exception&) {
            return true;
        }
        return false;
    };
    check(refused(held, 101) && refused(held, -1) && !refused(held, 100), "an offset outside 0 to -100 mV is refused");
    auto narrow = held;
    narrow[0x3C] = 30;
    narrow[0x64] = 20;
    check(voltage_offset(narrow).max == 30 && refused(narrow, 31) && !refused(narrow, 30),
          "the BIOS's own maximum limits the offset");
    auto wide = held;
    wide[0x3C] = 0xE8, wide[0x3D] = 0x03;
    check(voltage_offset(wide).max == 100 && refused(wide, 101),
          "a wider BIOS range still stops at the OEM app's 100 mV");
    // The X6AR's OemMagicVariable advertises no range, and its BIOS does not apply the request it holds.
    auto none = held, both = held, shorter = held, voltage = held, beyond = held;
    none[0x3C] = 0;
    both[0x66] = 2;
    shorter.pop_back();
    voltage[0x34] = 10; // The BIOS would apply it with the offset.
    beyond[0x65] = 1;   // -306 mV, which the slider could not show.
    for (const auto& data : {none, both, shorter, voltage, beyond, std::vector<uint8_t>{}})
        check(!voltage_offset(data).unavailable.empty() && refused(data, 10),
              "no range, another range type or size, a core voltage, an offset outside the range or no variable: not "
              "offered and never written");
}
void pending(const std::filesystem::path& root) {
    auto log = [](const std::string& s) { std::cout << s << std::endl; };
    ProfileStore store(root, false, log);
    for (int scenario = 0; scenario < 3; ++scenario) {
        auto p = std::make_shared<Pending>();
        IAsyncOperation<BluetoothLEDevice> op{nullptr};
        auto owner = std::make_unique<Cooler>(store, log, [&](uint64_t) {
            op = delayed(p);
            return op;
        });
        owner->request({CoolerAction::connect, 0x123456789ABC});
        check(WaitForSingleObject(p->entered.get(), 3000) == WAIT_OBJECT_0, "connection resolver genuinely pending");
        if (scenario == 0) {
            check(until(
                      [&] {
                          return owner->snapshot()["status"].get<std::string>().find("timed out") != std::string::npos;
                      },
                      18000),
                  "15-second connection timeout occurs while resolver remains outstanding");
        } else if (scenario == 1) {
            owner->request({CoolerAction::disconnect});
            check(until([&] { return owner->snapshot()["status"] == "Disconnected"; }),
                  "manual disconnect supersedes pending connect without waiting for driver");
        }
        auto start = GetTickCount64();
        owner.reset();
        check(GetTickCount64() - start < 1000,
              "shutdown releases BLE owner while connection completion is still pending");
        check(WaitForSingleObject(p->returned.get(), 0) == WAIT_TIMEOUT,
              "owner destruction did not falsely claim driver cancellation completed");
        SetEvent(p->release.get());
        check(WaitForSingleObject(p->returned.get(), 3000) == WAIT_OBJECT_0,
              "late driver returns after owner destruction");
        check(until([&] { return op.Status() != AsyncStatus::Started; }),
              "late WinRT operation reaches actual terminal status");
        std::cout << "Late WinRT result: "
                  << (op.Status() == AsyncStatus::Canceled    ? "Canceled"
                      : op.Status() == AsyncStatus::Completed ? "Completed"
                                                              : "Error")
                  << std::endl;
        check(p->max_active == 1, "single-attempt fixture owns one pending resolver");
    }
    {
        auto old = std::make_shared<Pending>(), current = std::make_shared<Pending>();
        std::atomic<int> calls = 0;
        Cooler owner(store, log, [&](uint64_t) { return delayed(++calls == 1 ? old : current); });
        owner.request({CoolerAction::connect, 1});
        check(WaitForSingleObject(old->entered.get(), 3000) == WAIT_OBJECT_0,
              "first manual connection pending before replacement");
        owner.request({CoolerAction::connect, 2});
        check(WaitForSingleObject(current->entered.get(), 3000) == WAIT_OBJECT_0,
              "replacement logical connect starts after superseded attempt returns");
        SetEvent(old->release.get());
        check(WaitForSingleObject(old->returned.get(), 3000) == WAIT_OBJECT_0,
              "old Windows completion can arrive during newer attempt");
        check(owner.snapshot()["connected"] == false && owner.snapshot()["status"] == "Connecting to cooler",
              "late obsolete completion cannot publish or revive a connection");
        owner.request({CoolerAction::disconnect});
        check(until([&] { return owner.snapshot()["status"] == "Disconnected"; }),
              "manual disconnect wins over replaced connection attempt");
        SetEvent(current->release.get());
        check(WaitForSingleObject(current->returned.get(), 3000) == WAIT_OBJECT_0,
              "replaced attempt returns without resurrecting disconnected owner");
    }
    CoolerSettings s;
    s.pump_on = true;
    s.voltage = PumpVoltage::V8;
    s.pump_duty = 63;
    s.rgb_on = true;
    s.r = 1;
    s.g = 2;
    s.b = 3;
    s.rgb_mode = CoolerRgbMode::BreatheColor;
    auto packets = cooler_packets(s);
    check(packets[1] == std::vector<uint8_t>{0xFE, 0x1C, 1, 63, 3, 0, 0, 0xEF} &&
              packets[2] == std::vector<uint8_t>{0xFE, 0x1E, 1, 1, 2, 3, 3, 0xEF} &&
              packets.back() == std::vector<uint8_t>{0xFE, 0x33, 0, 0, 0, 0, 0, 0xEF},
          "cooler wire enums and ordered commit bytes");
    for (auto section : {CoolerSection::fan, CoolerSection::pump, CoolerSection::rgb})
        check(cooler_packets(s, section) ==
                  std::vector<std::vector<uint8_t>>{packets[size_t(section) - 1], packets.back()},
              "manual section sends only its existing command and commit");
    {
        Cooler owner(store, log);
        owner.request({CoolerAction::apply, 0, s, false, false});
        check(owner.intent().pump_duty == 63 && !std::filesystem::exists(root / "liquid_cooler_state.json"),
              "slot cooler intent is available for reconnect without rewriting standalone state");
        bool refused = false;
        try {
            owner.request({CoolerAction::apply, 0, s, false, true, CoolerSection::pump});
        } catch (const std::exception& e) {
            refused = std::string(e.what()).find("not connected") != std::string::npos;
        }
        check(refused && !std::filesystem::exists(root / "liquid_cooler_state.json"),
              "disconnected manual Apply truthfully refuses without writing standalone state");
    }
    {
        auto path = root / "invalid-saved";
        std::filesystem::create_directories(path);
        write_json(path / "liquid_cooler_state.json",
                   Json{{"fanDuty", 150}, {"pumpDuty", -5}, {"pumpVoltage", 9}, {"rgbMode", 7}}, false);
        ProfileStore saved(path, false, log);
        Cooler owner(saved, log);
        auto i = owner.intent();
        check(i.fan_duty == 100 && i.pump_duty == 0 && i.voltage == PumpVoltage::V8 &&
                  i.rgb_mode == CoolerRgbMode::BreatheColor,
              "saved cooler file gets request limits before auto-connect can send it");
    }
    {
        auto path = root / "auto";
        std::filesystem::create_directories(path);
        ProfileStore saved(path, false, log);
        CoolerState preference;
        preference.address = 7;
        preference.auto_connect = true;
        saved.save_cooler(preference);
        auto p = std::make_shared<Pending>();
        SetEvent(p->release.get());
        std::atomic<int> calls = 0;
        auto start = GetTickCount64();
        std::atomic<bool> completion = false;
        Cooler owner(
            saved, log,
            [&](uint64_t) {
                ++calls;
                return delayed(p);
            },
            [&](Json value) {
                if (value["completed"] == true && value["ok"] == false) completion = true;
            });
        Sleep(100);
        check(calls == 0, "constructor does not race selected-slot intent with auto-connect");
        owner.request({CoolerAction::apply, 0, s, false, false});
        owner.start();
        check(until([&] { return calls >= 1; }) && owner.intent().pump_duty == 63,
              "explicit startup installs slot intent before saved auto-connect");
        owner.request({CoolerAction::auto_connect, 0, {}, false});
        check(until([&] { return calls >= 2; }, 11000) && GetTickCount64() - start >= 7900,
              "unreachable-cooler failure schedules event-driven eight-second reconnect backoff");
        check(completion, "real owner delivers failed completion values without UI polling");
        owner.request({CoolerAction::disconnect});
        check(until([&] { return owner.snapshot()["status"] == "Disconnected"; }),
              "manual disconnect stops pending auto-reconnect");
    }
    {
        auto path = root / "manual-retry";
        std::filesystem::create_directories(path);
        ProfileStore saved(path, false, log);
        CoolerState preference;
        preference.address = 7;
        preference.auto_connect = false;
        saved.save_cooler(preference);
        auto p = std::make_shared<Pending>();
        SetEvent(p->release.get());
        std::atomic<int> calls = 0;
        Cooler owner(saved, log, [&](uint64_t) {
            ++calls;
            return delayed(p);
        });
        owner.request({CoolerAction::connect, 7});
        check(until([&] { return calls >= 2; }, 11000),
              "manual failed connect retries saved address even with auto-connect preference off");
        owner.request({CoolerAction::disconnect});
    }
}
void live(const std::filesystem::path& root) {
    Handle mutex(CreateMutexW(nullptr, TRUE, L"Global\\MechControl"));
    check(mutex && GetLastError() != ERROR_ALREADY_EXISTS, "exclusive hardware-controller ownership");
    auto delivery = std::make_shared<Delivery>();
    Log log(root / "live.log");
    WorkerOptions options;
    options.state_directory = root;
    ControlWorker worker(delivery, log, options);
    auto read = worker.request(PeripheralRead{true}).get();
    check(read.code == 0 && read.peripherals.has_value(), "real worker peripheral and battery read");
    auto before = *read.peripherals;
    write_json(root / "before.json", before, false);
    std::cout << before.dump(2) << std::endl;
    auto saved = read_json(root / "lighting_state.json").get<LightingState>();
    if (before.contains("lightingIntent")) {
        for (auto [id, z] : {std::pair{0, saved.keyboard}, {2, saved.light_bar}})
            if (z && before["zones"][id == 0 ? 0 : 1] == true) {
                check(worker.request(LightingApply{id, Zone{}}).get().code == 0, "real HID zone OFF reports accepted");
                check(worker.request(LightingApply{id, *z}).get().code == 0,
                      "real HID saved-intent restore reports accepted");
            }
        auto logo = before["logo"].get<Zone>();
        check(worker.request(LightingApply{3, logo}).get().code == 0,
              "real logo same-state HID plus guarded EC sequence");
    }
    if (before.contains("localDimming")) // Only what this run set; the panel's line cannot be read.
        check(worker.request(DimmingApply{before["localDimming"].get<bool>()}).get().code == 0,
              "real WMI same-state local dimming");
    auto save = worker.request(SlotSave{1}).get();
    check(save.code == 0 && save.saved, "actual controller slot capture integrates peripheral owners");
    auto after = worker.request(PeripheralRead{true}).get();
    write_json(root / "after.json", *after.peripherals, false);
    check((*after.peripherals)["logo"] == before["logo"], "logo readback retained after physical workflow");
    worker.request(Visibility{true}).get();
    worker.request(BatteryPage{true}).get();
    delivery->take();
    Sleep(3200);
    auto messages = delivery->take();
    check(std::any_of(messages.begin(), messages.end(),
                      [](const auto& r) {
                          return r.kind == ResultKind::battery && r.control &&
                                 r.control->peripherals->contains("battery");
                      }),
          "actual visible-page battery subscription delivers physical telemetry values");
    worker.request(BatteryPage{false}).get();
    worker.request(Visibility{false}).get();
    if (before["coolerAvailable"] == true) {
        worker.request(CoolerRequest{CoolerAction::scan}).get();
        Sleep(6000);
        auto radio = worker.request(PeripheralRead{}).get();
        write_json(root / "ble-scan.json", *radio.peripherals, false);
        worker.request(CoolerRequest{CoolerAction::connect, 0x123456789ABC}).get();
        Sleep(1000);
        worker.request(CoolerRequest{CoolerAction::disconnect}).get();
        check(until([&] {
                  auto events = delivery->take();
                  return std::any_of(events.begin(), events.end(), [](const auto& r) {
                      return r.kind == ResultKind::ble && r.control &&
                             (*r.control->peripherals)["cooler"]["completed"] == true;
                  });
              }),
              "actual cooler owner completion reaches worker delivery without prototype discovery");
    }
    worker.stop();
    check(true, "real worker peripheral shutdown joined");
    // Exercise the actual HID owner with deterministic idle/resume time inputs,
    // not an asserted physical suspend or physical keyboard-input experiment.
    auto diagnostic = [&](const std::string& text) { log.write(text); };
    EcSession session([](const std::wstring& path) { return open_ec_channel(path, nullptr); }, diagnostic, false, {},
                      profiles_directory());
    ProfileStore store(root, true, diagnostic);
    Lighting lights(session, store, diagnostic, true);
    lights.idle(10);
    lights.tick(100, 10000);
    lights.tick(101, 1000);
    lights.resume(1000);
    lights.tick(5000, 0);
    check(true, "real HID idle-off/wake and delayed reopen/restore calls accepted with injected time inputs");
}
void radio_check(const std::filesystem::path& root) {
    Handle mutex(CreateMutexW(nullptr, TRUE, L"Global\\MechControl"));
    check(mutex && GetLastError() != ERROR_ALREADY_EXISTS, "exclusive cooler-check ownership");
    using namespace Windows::Devices::Radios;
    auto adapter = BluetoothAdapter::GetDefaultAsync().get();
    check(bool(adapter), "real Bluetooth adapter present");
    auto radio = adapter.GetRadioAsync().get();
    check(bool(radio), "real Bluetooth radio present");
    auto original = radio.State();
    struct Restore {
        Radio radio;
        RadioState state;
        ~Restore() {
            try {
                auto result = radio.SetStateAsync(state).get();
                std::cout << "Radio restoration: " << (result == RadioAccessStatus::Allowed ? "allowed" : "denied")
                          << std::endl;
            } catch (...) {
                std::cerr << "Radio restoration failed\n";
            }
        }
    };
    {
        Restore restore{radio, original};
        check(Radio::RequestAccessAsync().get() == RadioAccessStatus::Allowed, "radio-control access allowed");
        check(radio.SetStateAsync(RadioState::On).get() == RadioAccessStatus::Allowed &&
                  until([&] { return radio.State() == RadioState::On; }, 5000),
              "Bluetooth temporarily enabled and verified On");
        auto log = [](const std::string& s) { std::cout << s << std::endl; };
        ProfileStore store(root, false, log);
        Cooler owner(store, log);
        owner.request({CoolerAction::scan});
        check(until(
                  [&] {
                      auto s = owner.snapshot()["status"].get<std::string>();
                      return s == "Cooler scan complete" || s.starts_with("Cooler operation failed");
                  },
                  10000),
              "real active Bluetooth scan completes");
        auto scan = owner.snapshot();
        write_json(root / "radio-on-scan.json", scan, false);
        std::cout << scan.dump(2) << std::endl;
        auto address = scan["devices"].empty() ? 0x123456789ABCULL : scan["devices"][0]["address"].get<uint64_t>();
        owner.request({CoolerAction::connect, address});
        check(until(
                  [&] {
                      auto s = owner.snapshot();
                      return s["connected"] == true ||
                             s["status"].get<std::string>().starts_with("Cooler operation failed");
                  },
                  20000),
              "radio-on real connection attempt reaches a result");
        if (owner.snapshot()["connected"] == true) {
            Sleep(6000);
            write_json(root / "connected-firmware.json", owner.snapshot(), false);
            owner.request({CoolerAction::disconnect});
            check(until([&] { return owner.snapshot()["status"] == "Disconnected"; }),
                  "real cooler reset/disconnect completes");
            owner.request({CoolerAction::connect, address});
            check(until(
                      [&] {
                          auto s = owner.snapshot();
                          return s["connected"] == true ||
                                 s["status"].get<std::string>().starts_with("Cooler operation failed");
                      },
                      20000),
                  "real cooler reconnect reaches a result");
        }
        write_json(root / "radio-on-connect.json", owner.snapshot(), false);
        owner.request({CoolerAction::disconnect});
        check(until([&] { return owner.snapshot()["status"] == "Disconnected"; }),
              "radio-on cooler owner disconnects cleanly");
    }
    check(until([&] { return radio.State() == original; }, 5000),
          "original Bluetooth radio state restored and verified");
}
}
int wmain(int argc, wchar_t** argv) {
    try {
        init_apartment(apartment_type::multi_threaded);
        auto root = std::filesystem::path(L"C:/Temp/tandem/mechcontrol-check/peripheral") /
                    std::to_wstring(GetCurrentProcessId());
        for (int n = 0; !std::filesystem::create_directories(root); ++n)
            root = std::filesystem::path(L"C:/Temp/tandem/mechcontrol-check/peripheral") /
                   (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n));
        if (argc == 3 && std::wstring_view(argv[1]) == L"--live") {
            root = argv[2];
            std::filesystem::create_directories(root);
            live(root);
        } else if (argc == 3 && std::wstring_view(argv[1]) == L"--radio-check") {
            root = argv[2];
            std::filesystem::create_directories(root);
            radio_check(root);
        } else {
            lighting(root);
            keyboard_on_ec(root);
            light_bar_on_ec(root);
            voltage_offset_check();
            pending(root);
        }
        uninit_apartment();
        return 0;
    } catch (const hresult_error& e) {
        std::cerr << to_string(e.message()) << '\n';
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
