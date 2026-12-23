#include "peripherals.h"
#include "config_text.h"
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include "wmi.h"
#include <algorithm>
#include <cmath>

namespace mech {
using namespace config;
using namespace wmi;
namespace {
int rounded(double value) { return static_cast<int>(std::nearbyint(value)); } // Midpoints go to the even number.
uint8_t request(IWbemServices* service, uint64_t data) {
    auto put = [&](IWbemClassObject* input) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(std::to_wstring(data).c_str());
        auto hr = input->Put(L"Data", 0, &v, CIM_UINT64);
        VariantClear(&v);
        winrt::check_hresult(hr);
    };
    return static_cast<uint8_t>(call(service, L"AcpiTest_MULong", L"GetSetULong",
                                     L"AcpiTest_MULong.InstanceName='ACPI\\PNP0C14\\1_1'", put, L"Return"));
}
// What the EC holds for its single-zone keyboard: a color of 0-50 a channel and a brightness level of 0-4, which
// it multiplies without a range check. It takes an all-zero color as a request for its default one, so black is
// off.
struct EcKeyboard {
    std::array<uint8_t, 3> color{};
    int level = 0;
};
EcKeyboard ec_keyboard_state(const Zone& v) {
    auto scale = [](uint8_t c) { return static_cast<uint8_t>(rounded(c * 50.0 / 255)); };
    EcKeyboard k{{scale(v.r), scale(v.g), scale(v.b)}};
    if (v.enabled && k.color != std::array<uint8_t, 3>{}) k.level = (std::clamp(v.brightness, 0, 100) + 24) / 25;
    return k;
}
}
// Brightness is 0-50. The row report is the report ID, a zero, then 21 blue, 21 green and 21 red values. The
// keyboard keeps the rows across a restart only when the mode report asks it to save.
std::vector<std::vector<uint8_t>> per_key_reports(const Zone& v, bool save) {
    int level = v.enabled ? (std::clamp(v.brightness, 0, 100) + 1) / 2 : 0;
    if (!level) return {{0, 8, 1, 0, 0, 0, 0, 0, 0}};
    std::vector<std::vector<uint8_t>> reports{{0, 8, 2, 0x33, 0, static_cast<uint8_t>(level), 0, 0, save}};
    std::vector<uint8_t> row(65);
    std::fill_n(row.begin() + 2, 21, v.b);
    std::fill_n(row.begin() + 23, 21, v.g);
    std::fill_n(row.begin() + 44, 21, v.r);
    for (uint8_t i = 0; i < 6; ++i) {
        reports.push_back({0, 0x16, 0, i, 0, 0, 0, 0, 0});
        reports.push_back(row);
    }
    return reports;
}
Lighting::Lighting(EcSession& s, ProfileStore& store, std::function<void(const std::string&)> log, bool hardware,
                   Send send, std::function<void(std::function<void()>)> run_io,
                   std::function<void(const std::vector<EcWrite>&)> batch)
    : session_(s), store_(store), log_(std::move(log)), hardware_(hardware), output_(std::move(send)),
      run_io_(std::move(run_io)), batch_(std::move(batch)), state_(store.load_lighting()) {
    // Standalone packet fixture/live probe only.
    if (!batch_) batch_ = [this](const auto& writes) { session_.guard->apply(writes); };
    if (hardware_) open();
    if (keyboard_on_ec()) log_("Keyboard backlight: single-zone RGB driven by the EC");
    if (bar_on_ec()) {
        log_("Light bar: RGB driven by the EC");
        restore_ec_bar();
    }
    for (auto* zone : {&state_.logo, &state_.keyboard, &state_.light_bar})
        if (!*zone) log_("Lighting intent contains an explicit-null zone; it is unavailable, not an all-off default");
}
bool Lighting::open() {
    bool found = false;
    io([&] { found = open_device(); });
    return found;
}
void Lighting::io(const std::function<void()>& work) {
    Raised busy(io_busy_);
    if (run_io_)
        run_io_(work);
    else
        work();
}
bool Lighting::open_device() {
    for (auto& h : handles_) h.reset();
    GUID guid;
    HidD_GetHidGuid(&guid);
    auto devices = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE) return false;
    struct List {
        HDEVINFO h;
        ~List() { SetupDiDestroyDeviceInfoList(h); }
    } cleanup{devices};
    struct Controller {
        std::wstring path;
        USHORT usage;
        bool per_key, light_bar, four_zone;
    };
    // The OEM app's light-bar products (ITE_SPEC LBPIDList). Some report usage 1, as keyboards do, so a machine
    // can show two usage-1 controllers.
    constexpr USHORT light_bar_products[]{0x7000, 0x7001, 0x6005, 0x6008, 0x6010};
    std::vector<Controller> paths;
    std::string probes;
    int found = 0;
    SP_DEVICE_INTERFACE_DATA iface{sizeof(iface)};
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devices, nullptr, &guid, i, &iface); ++i) {
        DWORD bytes = 0;
        SetupDiGetDeviceInterfaceDetailW(devices, &iface, nullptr, 0, &bytes, nullptr);
        std::vector<uint8_t> storage(bytes);
        if (bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        auto detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &iface, detail, bytes, nullptr, nullptr)) continue;
        std::wstring path = detail->DevicePath;
        if (lower_invariant(path).find(L"vid_048d") == std::wstring::npos) continue;
        ++found;
        probes += "\n  " + winrt::to_string(path) + ": ";
        Handle probe;
        for (DWORD access : {DWORD(0), DWORD(GENERIC_READ | GENERIC_WRITE), DWORD(GENERIC_WRITE)}) {
            probe = Handle(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                       0, nullptr));
            if (probe) break;
        }
        PHIDP_PREPARSED_DATA data = nullptr;
        HIDP_CAPS caps{};
        if (!probe)
            probes += "cannot open (error " + std::to_string(GetLastError()) + ")";
        else if (!HidD_GetPreparsedData(probe.get(), &data))
            probes += "GetPreparsedData failed";
        else {
            auto status = HidP_GetCaps(data, &caps);
            HidD_FreePreparsedData(data);
            probes += "caps status=" + hex_text(unsigned(status), 8) +
                      " feature=" + std::to_string(caps.FeatureReportByteLength) +
                      " input=" + std::to_string(caps.InputReportByteLength) +
                      " output=" + std::to_string(caps.OutputReportByteLength) + " usage=" + hex_text(caps.Usage, 4) +
                      " usagePage=" + hex_text(caps.UsagePage, 4);
            HIDD_ATTRIBUTES id{sizeof(id)};
            if (HidD_GetAttributes(probe.get(), &id))
                probes += " pid=" + hex_text(id.ProductID, 4) + " rev=" + hex_text(id.VersionNumber, 4);
            if (status == HIDP_STATUS_SUCCESS && caps.FeatureReportByteLength == 9) {
                // The one ITE 8291 the Linux drivers agree takes a color for each key (re/register_reference.md 7.1).
                bool per_key = id.ProductID == 0xCE00 && id.VersionNumber == 3 && caps.OutputReportByteLength == 65;
                bool light_bar = std::ranges::find(light_bar_products, id.ProductID) != std::end(light_bar_products);
                // The usage page by which the OEM app knows a four-zone keyboard (re/register_reference.md 7).
                paths.push_back({path, caps.Usage, per_key, light_bar, caps.UsagePage == 0xFF12});
                probes += per_key     ? " -> per-key lighting controller"
                          : light_bar ? " -> light-bar controller"
                                      : " -> lighting controller";
            }
        }
    }
    log_("[HID] Found " + std::to_string(found) + " ITE (VID 048D) HID device paths" + probes);
    std::sort(paths.begin(), paths.end(), [](const auto& a, const auto& b) {
        return CompareStringOrdinal(a.path.c_str(), -1, b.path.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    auto write = [&](int z, const std::wstring& path) {
        handles_[z] = Handle(CreateFileW(path.c_str(), GENERIC_WRITE, 3, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!handles_[z])
            handles_[z] =
                Handle(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 3, nullptr, OPEN_EXISTING, 0, nullptr));
    };
    // A light-bar product is never the keyboard, even with usage 1.
    auto kb = std::find_if(paths.begin(), paths.end(), [](auto& p) { return p.usage == 1 && !p.light_bar; });
    auto bar = std::find_if(paths.begin(), paths.end(), [](auto& p) { return p.usage == 2; });
    per_key_ = four_zone_ = false;
    if (std::any_of(paths.begin(), paths.end(), [](auto& p) { return p.usage == 1 || p.usage == 2; })) {
        if (kb != paths.end()) {
            write(0, kb->path);
            per_key_ = kb->per_key && handles_[0];
            four_zone_ = kb->four_zone && handles_[0];
        }
        if (bar != paths.end()) {
            write(2, bar->path);
            write(3, bar->path);
        }
    } else
        for (size_t i = 0; i < std::min<size_t>(paths.size(), 4); ++i) write(static_cast<int>(i), paths[i].path);
    log_("HID lighting zones: keyboard=" + std::to_string(bool(handles_[0])) +
         (per_key_ ? " (per-key)" : four_zone_ ? " (four-zone)" : "") + " bar=" + std::to_string(available(2)) + " logo=" + std::to_string(available(3)));
    return std::any_of(handles_.begin(), handles_.end(), [](auto& h) { return bool(h); });
}
// Support byte 2 reports the keyboard in bit 2 (re/register_reference.md 6.1). Startup validation has checked the
// color registers' range.
bool Lighting::keyboard_on_ec() const {
    return (session_.hardware.at(ec_keyboard::support).value_or(0) & 4) && session_.validation.lighting() &&
           !handles_[0];
}
// The EC keeps what it is given, so there is nothing separate to flash.
void Lighting::write_ec_keyboard(const Zone& v) {
    auto k = ec_keyboard_state(v);
    std::vector<EcWrite> writes;
    if (k.level) {
        // China mode lets the host set the color. The EC turns it on at the first Fn backlight key after boot, so
        // until then it is set the same way: both bits, each alone.
        if (!(session_.transport().read(ec_keyboard::support) & 0x20)) {
            writes.push_back({ec_keyboard::support, 0x20, 0x20});
            writes.push_back({ec_keyboard::china_mode, 0x40, 0x40});
            log_("Keyboard backlight: turning on China mode, which lets the host set the color");
        }
        for (int i = 0; i < 3; ++i) writes.push_back({ec_keyboard::color + i, k.color[i]});
        // Bit 5 alone: the register's other bits are one-shot requests for other things.
        writes.push_back({ec_keyboard::apply, 0x20, 0x20});
    }
    // The level with its apply bit, and bit 1 cleared. The bits the EC sets for itself are kept.
    writes.push_back({ec_keyboard::status, static_cast<uint8_t>(k.level << 5 | 0x10), 0xF2});
    batch_(writes);
}
void Lighting::sync() {
    if (!keyboard_on_ec() || sleeping_ || !state_.keyboard) return;
    try {
        auto& ec = session_.transport();
        auto status = ec.read(ec_keyboard::status);
        EcKeyboard held{{}, status & 2 ? 0 : std::min(status >> 5, 4)};
        for (int i = 0; i < 3; ++i) held.color[i] = ec.read(ec_keyboard::color + i);
        // Only what the EC disagrees with is replaced: its coarser steps would otherwise round the intent.
        auto z = *state_.keyboard;
        if (held.color != std::array<uint8_t, 3>{} && held.color != ec_keyboard_state(z).color) {
            auto wide = [](uint8_t c) { return static_cast<uint8_t>(std::min(rounded(c * 255.0 / 50), 255)); };
            z.r = wide(held.color[0]);
            z.g = wide(held.color[1]);
            z.b = wide(held.color[2]);
        }
        if (held.level != ec_keyboard_state(z).level) {
            z.enabled = held.level > 0;
            if (held.level) z.brightness = held.level * 25; // Off keeps the brightness to come back to.
        }
        if (z == *state_.keyboard) return;
        state_.keyboard = z;
        store_.save_lighting(state_);
        log_("Keyboard backlight read from the EC: level " + std::to_string(held.level) + ", color " +
             std::to_string(held.color[0]) + "/" + std::to_string(held.color[1]) + "/" + std::to_string(held.color[2]));
    } catch (const std::exception& e) {
        log_(std::string("Keyboard readback failed; intent retained: ") + e.what());
    }
}
// Support byte 1 reports a light bar in bit 6. Without a HID controller for it, the EC drives it
// (re/register_reference.md 6.2).
bool Lighting::bar_on_ec() const {
    return (session_.hardware.at(ec_light_bar::support).value_or(0) & 0x40) && !output_ && !handles_[2];
}
// The color registers are the PWM duty of the three LED channels, so brightness scales the color. The control
// byte selects that static color or off, never the rainbow animation, and keeps the bar dark during sleep.
void Lighting::write_ec_bar(const Zone& v) {
    auto duty = [&](uint8_t c) { return static_cast<uint8_t>(rounded(c * v.brightness / 100.0 * 200 / 255)); };
    std::array<uint8_t, 3> color{duty(v.r), duty(v.g), duty(v.b)};
    bool on = v.enabled && color != std::array<uint8_t, 3>{};
    std::vector<EcWrite> writes;
    if (on)
        for (int i = 0; i < 3; ++i) writes.push_back({ec_light_bar::color + i, color[i]});
    writes.push_back({ec_light_bar::control, static_cast<uint8_t>(on ? 0x08 : 0x0C), 0x8C});
    batch_(writes);
}
void Lighting::restore_ec_bar() {
    if (!bar_on_ec() || !state_.light_bar) return;
    try {
        zone(2, sleeping_ ? Zone{} : *state_.light_bar);
    } catch (const std::exception& e) {
        log_(std::string("Light bar restore failed: ") + e.what());
    }
}
bool Lighting::available(int z) const {
    if (z == 0 && keyboard_on_ec()) return true;
    if (z == 2 && bar_on_ec()) return true;
    // The logo is also written to EC registers, which startup validation may have rejected.
    if (z == 3 && !session_.validation.lighting()) return false;
    return z >= 0 && z < 4 && (output_ || bool(handles_[z]));
}
void Lighting::send(int z, const HidReport& report) {
    if (output_) {
        output_(z, report);
        return;
    }
    transmit(z, report);
}
// Nine bytes are a feature report; anything else is an output report.
void Lighting::transmit(int z, std::span<const uint8_t> report) {
    if (!available(z)) throw std::runtime_error("HID lighting zone unavailable");
    std::vector<uint8_t> packet(report.begin(), report.end());
    auto write = [&] {
        DWORD written = 0;
        return packet.size() == 9 ? HidD_SetFeature(handles_[z].get(), packet.data(), 9) != 0
                                  : WriteFile(handles_[z].get(), packet.data(), static_cast<DWORD>(packet.size()),
                                              &written, nullptr) != 0;
    };
    if (write()) return;
    auto error = GetLastError();
    if (error == 6 || error == 31 || error == 55 || error == 433 || error == 1167 || error == 1617) {
        open_device();
        if (available(z) && write()) return;
    }
    throw std::system_error(GetLastError(), std::system_category(),
                            packet.size() == 9 ? "HidD_SetFeature" : "HID output report");
}
void Lighting::zone(int z, const Zone& value, bool flash, bool color_only) {
    if (z != 0 && z != 2 && z != 3) throw std::invalid_argument("Unknown lighting zone");
    auto v = value;
    v.brightness = std::clamp(v.brightness, 0, 100);
    uint8_t zone = static_cast<uint8_t>(z),
            mask = z == 0   ? 2
                   : z == 2 ? 0x22
                            : 0x23,
            speed = z == 0 ? 8 : 1, b = static_cast<uint8_t>(v.brightness);
    if (z == 0 && keyboard_on_ec()) return write_ec_keyboard(v);
    if (z == 2 && bar_on_ec()) return write_ec_bar(v);
    if (z == 0 && per_key_)
        return io([&] {
            for (const auto& report : per_key_reports(v, flash)) transmit(z, report);
        });
    // A four-zone keyboard takes the color once for each zone, 4 down to 1 as the OEM app sends them.
    auto color = [&](uint8_t save) {
        for (uint8_t i = z == 0 && four_zone_ ? 4 : 1; i; --i) send(z, {0, 0x14, zone, i, v.r, v.g, v.b, 0, save});
    };
    io([&] {
        if (flash) {
            if (z == 3) throw std::invalid_argument("Logo persists through EC, not HID flash");
            if (z == 0) send(z, {0, 0x14, zone, 9, v.r, v.g, v.b, 0, 0});
            send(z, {0, 0x1A, static_cast<uint8_t>(z == 2 ? 0 : z), 1, 4, 0, 0, 0, 1});
            color(1);
            send(z, {0, 8, mask, 1, 1, b, speed, 0, 1});
            if (!v.enabled) send(z, {0, 0x1A, zone, 0, 0, 0, 0, 0, 1});
        } else if (!v.enabled || !b) {
            if (z == 0) send(z, {0, 9, 2, 0, 0, 0, 0, 0, 0});
            send(z, {0, 0x12, 0, 3, 0, 0, 0, 0, 0});
            send(z, {0, 8, 5, 0, 0, 0, 0, 0, 0});
            send(z, {0, 8, 1, zone, 0, 0, 0, 0, 0});
            send(z, {0, 0x1A, zone, 0, 0, 0, 0, 0, 1});
        } else {
            if (!color_only) send(z, {0, 0x1A, zone, 1, 4, 0, 0, 0, 1});
            color(0);
            send(z, {0, 8, mask, 1, 1, b, speed, 0, 0});
        }
    });
    if (z == 3 && !flash) {
        auto& p = session_.profile;
        std::vector<EcWrite> writes;
        if (v.enabled && b) {
            if (!color_only) writes = {{p.reg("logoTrigger"), 0}};
            for (auto [name, c] : {std::pair{"logoR", v.r}, {"logoG", v.g}, {"logoB", v.b}})
                writes.push_back({p.reg(name), static_cast<uint8_t>(rounded(c * 60.0 / 255))});
            constexpr uint8_t levels[]{1, 0x21, 0x41, 0x61, 0x81};
            writes.push_back({p.reg("logoOnOff"), levels[(b - 1) / 25 + 1]});
        } else
            writes.push_back({p.reg("logoOnOff"), 1});
        writes.push_back({p.reg("logoCommit"), 0x10});
        batch_(writes);
    }
}
Zone Lighting::logo() {
    auto& p = session_.profile;
    auto& ec = session_.transport();
    auto on = ec.read(p.reg("logoOnOff"));
    Zone z;
    z.brightness = on & 0x80 ? 100 : on & 0x40 ? 75 : on & 0x20 ? 50 : on != 1 ? 25 : 0;
    z.enabled = z.brightness > 0;
    z.r = static_cast<uint8_t>(std::clamp(rounded(ec.read(p.reg("logoR")) * 255.0 / 60), 0, 255));
    z.g = static_cast<uint8_t>(std::clamp(rounded(ec.read(p.reg("logoG")) * 255.0 / 60), 0, 255));
    z.b = static_cast<uint8_t>(std::clamp(rounded(ec.read(p.reg("logoB")) * 255.0 / 60), 0, 255));
    return z;
}
void Lighting::change(int z, const Zone& v, bool flash, bool color_only) {
    zone(z, v, flash, color_only);
    if (z == 0)
        state_.keyboard = v;
    else if (z == 2)
        state_.light_bar = v;
    else
        state_.logo = v;
    store_.save_lighting(state_);
}
bool Lighting::brightness_key(uint8_t event, ULONGLONG now) {
    // The EC handles its own keyboard. A HID keyboard needs the host to act on the key.
    if (keyboard_on_ec() || !available(0) || !state_.keyboard) return false;
    Zone z = *state_.keyboard;
    bool lit = z.enabled && z.brightness > 0 && (z.r || z.g || z.b);
    // Each step looks about as large as the last. The OEM app stops at 50, but these keyboards get brighter up to 100.
    static constexpr int steps[]{0, 10, 25, 50, 100};
    int level = lit ? z.brightness : 0, next = 0;
    if (event == 0xB1) {
        for (int step : steps)
            if (step < level) next = step;
    } else if (auto up = std::ranges::upper_bound(steps, level); up != std::end(steps))
        next = *up;
    else if (event == 0xB2)
        next = 100;
    brightness_key_at_ = now;
    if (next == level) return false;
    z.enabled = next != 0;
    if (next) z.brightness = next; // Off keeps the slider value, as on the EC keyboard.
    if (!z.r && !z.g && !z.b) z.r = z.g = z.b = 255; // A new installation has no color yet.
    change(0, z, false, lit && !sleeping_);
    log_("Keyboard brightness key (" + hex_text(event) + "): " + std::to_string(next));
    return true;
}
void Lighting::apply(const LightingSettings& s) {
    for (auto [z, v] : {std::pair{3, s.logo}, {0, s.keyboard}, {2, s.light_bar}})
        if (available(z)) try {
                zone(z, v);
            } catch (const std::exception& e) {
                log_(std::string("Lighting apply failed: ") + e.what());
            }
    state_.logo = s.logo;
    state_.keyboard = s.keyboard;
    state_.light_bar = s.light_bar;
    idle(s.idle_seconds);
    store_.save_lighting(state_);
}
void Lighting::capture(LightingSettings& s) {
    if (!hardware_ && !output_) return;
    if (session_.validation.lighting()) try {
            s.logo = logo();
        } catch (const std::exception& e) {
            log_(std::string("Logo capture failed; target intent retained: ") + e.what());
        }
    sync();
    // Null intent is invalid, not an implicit off zone. Refuse capture rather than erase it.
    if (available(0)) {
        if (!state_.keyboard) throw std::runtime_error("Cannot capture explicit-null keyboard intent");
        s.keyboard = *state_.keyboard;
    }
    if (available(2)) {
        if (!state_.light_bar) throw std::runtime_error("Cannot capture explicit-null light-bar intent");
        s.light_bar = *state_.light_bar;
    }
    s.idle_seconds = state_.idle_seconds;
}
void Lighting::idle(int seconds) {
    state_.idle_seconds = seconds;
    if (seconds <= 0 && sleeping_) {
        sleeping_ = false;
        restore(false);
    }
}
// Restored after 4 s and again after 8, for a controller that is slow to reconnect to USB.
void Lighting::resume(ULONGLONG now) {
    resume_at_ = now + 4000;
    resume_again_ = true;
}
void Lighting::display_on(ULONGLONG now) {
    if (!keyboard_on_ec()) resume(now); // The EC keeps its own keyboard, whose level may have changed since sync().
}
void Lighting::restore(bool reopen) {
    if (reopen && hardware_) open();
    auto saved = reopen ? store_.load_lighting() : state_;
    for (auto [z, v] : {std::pair{0, saved.keyboard}, {2, saved.light_bar}})
        if (v && v->enabled && available(z)) try {
                zone(z, *v);
            } catch (const std::exception& e) {
                log_(std::string("Lighting restore failed: ") + e.what());
            }
}
void Lighting::tick(ULONGLONG now, std::optional<DWORD> idle_ms) {
    if (io_busy_) return; // The shared timer can sample safety while a HID operation is joined.
    if (resume_at_ && now >= resume_at_) {
        resume_at_ = std::exchange(resume_again_, false) ? now + 4000 : 0;
        if (!sleeping_) restore(true); // Otherwise the next input does.
    }
    if (state_.idle_seconds <= 0) return;
    if (!idle_ms) {
        LASTINPUTINFO input{sizeof(input)};
        idle_ms = GetLastInputInfo(&input) ? GetTickCount() - input.dwTime : 0;
    }
    // A WMI key need not appear in GetLastInputInfo.
    if (brightness_key_at_ && now - brightness_key_at_ < *idle_ms)
        idle_ms = static_cast<DWORD>(now - brightness_key_at_);
    if (!sleeping_ && *idle_ms >= static_cast<uint32_t>(state_.idle_seconds) * 1000u) {
        sync(); // What the keyboard returns to is what it shows now.
        sleeping_ = true;
        for (auto [z, v] : {std::pair{0, state_.keyboard}, {2, state_.light_bar}})
            if (v && v->enabled && available(z)) try {
                    zone(z, Zone{});
                } catch (const std::exception& e) {
                    log_(e.what());
                }
    } else if (sleeping_ && *idle_ms < 2000) {
        sleeping_ = false;
        restore(false);
    }
}
bool local_dimming_available() {
    try {
        Com com;
        auto service = connect();
        ComPtr<IWbemClassObject> object;
        return SUCCEEDED(service->GetObject(Bstr(L"AcpiTest_MULong.InstanceName='ACPI\\PNP0C14\\1_1'"), 0, nullptr,
                                            &object, nullptr));
    } catch (...) {
        return false;
    }
}
uint8_t bios_request(uint64_t data) {
    try {
        Com com;
        auto service = connect();
        return request(service.Get(), data);
    } catch (const winrt::hresult_error& e) {
        throw std::runtime_error(winrt::to_string(e.message()));
    }
}
void set_local_dimming(bool enabled) {
    if (bios_request(0x0000050000000000ULL + (enabled ? 0xE : 0xD)) != (enabled ? 0xE : 0xD))
        throw std::runtime_error("Local dimming GPIO WMI result mismatch");
}
namespace {
constexpr auto oemVariableGuid = L"{9f33f85c-13ca-4fd1-9c4a-96217722c593}";
// Windows hands out firmware variables only to a process holding this privilege.
bool uefi_privilege() {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &raw)) return false;
    Handle token(raw);
    TOKEN_PRIVILEGES privilege{};
    privilege.PrivilegeCount = 1;
    privilege.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!LookupPrivilegeValueW(nullptr, SE_SYSTEM_ENVIRONMENT_NAME, &privilege.Privileges[0].Luid)) return false;
    SetLastError(0);
    AdjustTokenPrivileges(token.get(), FALSE, &privilege, 0, nullptr, nullptr);
    return GetLastError() == 0;
}
constexpr auto oemMagicVariable = L"OemMagicVariable", uniwillVariable = L"UniWillVariable";
// An OEM variable's bytes; none where the firmware has no variable of that name.
std::vector<uint8_t> oem_variable(const wchar_t* name) {
    std::array<uint8_t, 4096> data{};
    auto size = GetFirmwareEnvironmentVariableW(name, oemVariableGuid, data.data(), static_cast<DWORD>(data.size()));
    return {data.begin(), data.begin() + size};
}
}
VoltageOffset voltage_offset(std::span<const uint8_t> variable) {
    auto word = [&](int at) { return variable[at] | variable[at + 1] << 8; };
    VoltageOffset v;
    if (variable.empty())
        v.unavailable = "no UniWillVariable could be read";
    else if (variable.size() != 180 || variable[0x5C] > 1 || variable[0x5D] > 1)
        v.unavailable = "the layout of this BIOS's UniWillVariable is unknown";
    else if (variable[0x66] != 1)
        v.unavailable =
            "this BIOS reports voltage offset range type " + std::to_string(variable[0x66]) + ", which is unverified";
    else if (!word(0x3C))
        v.unavailable = "this BIOS advertises no voltage offset range";
    // The BIOS copies 0x34 into the CPU settings together with the offset, and a request sets the flag for both.
    else if (word(0x34))
        v.unavailable = "this BIOS's UniWillVariable also holds a core voltage, which the BIOS applies with the offset";
    if (!v.unavailable.empty()) return v;
    v.max = std::min(word(0x3C), 100);
    if (word(0x64) > v.max)
        return {.unavailable = "this BIOS holds an offset of -" + std::to_string(word(0x64)) +
                               " mV, outside the 0 to -" + std::to_string(v.max) + " mV offered"};
    v.millivolts = word(0x64);
    v.recovery = variable[0x5C] == 1;
    return v;
}
std::vector<uint8_t> with_voltage_offset(std::span<const uint8_t> variable, int millivolts) {
    auto v = voltage_offset(variable);
    if (!v.unavailable.empty()) throw std::runtime_error("CPU core voltage offset unavailable: " + v.unavailable);
    if (millivolts < 0 || millivolts > v.max)
        throw std::out_of_range("CPU core voltage offset must be 0 to -" + std::to_string(v.max) + " mV");
    std::vector<uint8_t> data(variable.begin(), variable.end());
    // As the OEM app writes a negative offset: its size at 0x64 and ApExistFlag, without which the BIOS leaves the CPU
    // settings as they are. 0x5C is the recovery request. Range type 1 makes the BIOS ignore the positive offset at
    // 0x3A, where the OEM app sometimes leaves the same value; it is cleared anyway, because 0 can never raise it.
    data[0x64] = static_cast<uint8_t>(millivolts);
    data[0x65] = data[0x3A] = data[0x3B] = data[0x5C] = 0;
    data[0x5D] = 1;
    return data;
}
std::vector<uint8_t> read_uniwill_variable() {
    if (!uefi_privilege()) return {};
    return oem_variable(uniwillVariable);
}
VoltageOffset store_voltage_offset(std::span<const uint8_t> held, int millivolts) {
    auto wanted = with_voltage_offset(held, millivolts);
    if (!uefi_privilege()) throw std::runtime_error("UEFI privilege unavailable");
    if (!std::ranges::equal(wanted, held)) {
        if (!SetFirmwareEnvironmentVariableW(uniwillVariable, oemVariableGuid, wanted.data(),
                                             static_cast<DWORD>(wanted.size())))
            throw std::runtime_error("The BIOS refused the CPU core voltage offset: Windows error " +
                                     std::to_string(GetLastError()));
        if (oem_variable(uniwillVariable) != wanted)
            throw std::runtime_error("The BIOS did not keep the CPU core voltage offset: UniWillVariable reads back "
                                     "differently");
    }
    return voltage_offset(wanted);
}
Json uefi_diagnostic() {
    if (!uefi_privilege()) return {{"error", "UEFI privilege unavailable"}};
    for (auto name : {oemMagicVariable, uniwillVariable}) {
        auto data = oem_variable(name);
        if (data.empty()) continue;
        std::vector<std::string> rows;
        char text[8];
        for (size_t i = 0; i < data.size(); ++i) {
            if (i % 16 == 0) {
                snprintf(text, sizeof text, "%02X:", static_cast<unsigned>(i));
                rows.emplace_back(text);
            }
            snprintf(text, sizeof text, " %02X", data[i]);
            rows.back() += text;
        }
        return {{"name", utf8(name)}, {"size", data.size()}, {"bytes", rows}};
    }
    return {{"error", "No OEM variable; Windows error " + std::to_string(GetLastError())}};
}
void ensure_uefi_flags(const std::function<void(const std::string&)>& log) {
    if (!uefi_privilege()) {
        log("UEFI privilege unavailable");
        return;
    }
    auto data = oem_variable(oemMagicVariable);
    if (data.empty()) {
        log("UEFI OemMagicVariable unavailable; skipping");
        return;
    }
    if (data.size() != 180 || data[0x2F] > 3 || data[0x33] > 1 || data[0x5D] > 1 || data[0x61] > 1) {
        log("UEFI layout unrecognized; skipping");
        return;
    }
    if (data[0x2F] == 3 && data[0x33] == 1 && data[0x5D] == 1 && data[0x61] == 1) {
        log("UEFI flags already set");
        return;
    }
    data[0x2F] = 3;
    data[0x33] = data[0x5D] = data[0x61] = 1;
    if (!SetFirmwareEnvironmentVariableW(oemMagicVariable, oemVariableGuid, data.data(),
                                         static_cast<DWORD>(data.size()))) {
        log("UEFI flag write failed: " + std::to_string(GetLastError()));
        return;
    }
    log(oem_variable(oemMagicVariable) == data ? "UEFI flags updated and verified"
                                               : "UEFI flags written; readback not verified");
}
Json battery_telemetry(EcTransport& ec) {
    auto word = [&](int a) { return ec.read(a) | (ec.read(a + 1) << 8); };
    int design = word(0x402), full = word(0x404);
    Json j = {{"onAC", (ec.read(0x490) & 1) != 0},
              {"chargePercent", ec.read(0x4AB)},
              {"temperatureCelsius", word(0x4A2) / 10.0 - 273.15},
              {"cycleCount", word(0x4A6)},
              {"designCapacityMah", design},
              {"fullChargeCapacityMah", full},
              {"remainingCapacityMah", word(0x436)},
              {"designVoltageMv", word(0x408)},
              {"presentVoltageMv", word(0x438)},
              {"chargeRateMa", word(0x434)},
              {"healthPercent", design > 0 ? rounded(100.0 * full / design) : 0}};
    // The routine's own variables sit in firmware memory, not in the ACPI battery block, so they are shown only
    // where its arithmetic identifies it.
    if (auto v = charge_voltage(ec); v.recognized()) {
        // The routine takes off the largest of what the mode (0x7A6 bits 5:4), the pack's age, its cycle count and
        // an unreadable count of hours near full call for. agedMv is what the last three are known to come to: the
        // age and cycle rows, or the whole cut where it exceeds the mode's.
        auto rows = [](int n, std::array<int, 5> from) {
            return 50 * static_cast<int>(std::ranges::count_if(from, [&](int at) { return n >= at; }));
        };
        int age = ec.read(0x39D), mode = ec.read(0x7A6) >> 4 & 3, cut = (v.request_mv - v.target_mv) / v.cells;
        int aged = std::max({rows(age, {7, 10, 13, 19, 25}), rows(word(0x4A6), {150, 250, 350, 450, 550}),
                             cut > (mode == 1   ? 100
                                    : mode == 2 ? 200
                                                : 0)
                                 ? cut
                                 : 0});
        j["chargeVoltage"] = {
            {"requestMv", v.request_mv}, {"targetMv", v.target_mv}, {"cells", v.cells}, {"agedMv", aged}};
        // The age the EC derates by, and the pack's manufacture date (Smart Battery format) it counts from.
        j["ageMonths"] = age;
        int date = ec.read(0x314) << 8 | ec.read(0x315), month = date >> 5 & 15, day = date & 31;
        if (month >= 1 && month <= 12 && day >= 1) {
            char text[16];
            snprintf(text, sizeof text, "%04d-%02d-%02d", 1980 + (date >> 9), month, day);
            j["manufactured"] = text;
        }
    }
    return j;
}
ChargeVoltage charge_voltage(EcTransport& ec) {
    int code = ec.read(0x491) >> 6, cells = code == 3 ? 4 : code == 2 ? 3 : 2;
    return {ec.read(0x30E) << 8 | ec.read(0x30F), ec.read(0x522) | ec.read(0x523) << 8, cells};
}
std::string power_off_cause(EcTransport& ec) {
    int cause = ec.read(0x47E), reason = ec.read(0x47F);
    switch (cause) {
    case 0xCC: return "normal shutdown";
    case 0xCD: return "power button held";
    case 0xEC: return "not recorded: the EC has restarted since";
    case 0xFC:
        return "forced by the EC, " + (reason == 0x81   ? std::string("boot watchdog")
                                       : reason == 0x99 ? std::string("powered on with the lid closed")
                                                        : "reason " + hex_text(reason));
    }
    return {};
}
}
