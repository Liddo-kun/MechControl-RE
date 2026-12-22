#include "optimus.h"
#include "nvidia.h"
#include "ec.h"
#include "config_text.h"
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include "wmi.h"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <variant>

namespace mech::optimus {
namespace {
// Just enough AML to find a named field, its region and the region's base: the parse find_dpmf.py does.
class Aml {
public:
    explicit Aml(std::span<const uint8_t> b) : b_(b) {}
    uint8_t at(size_t i) const {
        if (i >= b_.size()) throw std::out_of_range("AML read past the table");
        return b_[i];
    }
    size_t size() const { return b_.size(); }
    std::pair<size_t, size_t> length(size_t i) const { // PkgLength: the value and the index after it
        auto lead = at(i);
        int n = lead >> 6;
        if (!n) return {lead & 0x3Fu, i + 1};
        size_t v = lead & 0x0Fu;
        for (int j = 0; j < n; ++j) v |= size_t(at(i + 1 + j)) << (4 + 8 * j);
        return {v, i + 1 + n};
    }
    std::pair<std::string, size_t> name(size_t i) const { // NameString, segments joined with '.'
        std::string s;
        while (at(i) == 0x5C || at(i) == 0x5E) s += char(at(i++));
        if (at(i) == 0) return {s, i + 1};
        size_t segments = 1;
        if (at(i) == 0x2E) {
            segments = 2;
            ++i;
        } else if (at(i) == 0x2F) {
            segments = at(i + 1);
            i += 2;
        }
        for (size_t k = 0; k < segments; ++k) {
            if (k) s += '.';
            for (size_t c = 0; c < 4; ++c) s += char(at(i + 4 * k + c));
        }
        return {s, i + 4 * segments};
    }
    std::optional<std::pair<uint64_t, size_t>> integer(size_t i) const {
        auto op = at(i);
        if (op == 0x00 || op == 0x01) return std::pair<uint64_t, size_t>{op, i + 1};
        if (op == 0xFF) return std::pair<uint64_t, size_t>{~0ull, i + 1};
        int n = op == 0x0A ? 1 : op == 0x0B ? 2 : op == 0x0C ? 4 : op == 0x0E ? 8 : 0;
        if (!n) return {};
        uint64_t v = 0;
        for (int k = 0; k < n; ++k) v |= uint64_t(at(i + 1 + k)) << (8 * k);
        return std::pair<uint64_t, size_t>{v, i + 1 + n};
    }
    // Every offset at or after the table header where the bytes start.
    template <class F> void each(std::initializer_list<uint8_t> bytes, F f) const {
        for (size_t i = 36; i + bytes.size() <= b_.size(); ++i)
            if (std::equal(bytes.begin(), bytes.end(), b_.begin() + i)) try {
                    f(i);
                } catch (const std::exception&) {
                    // Opcode bytes inside data; keep looking.
                }
    }

private:
    std::span<const uint8_t> b_;
};
std::string segment(const std::string& path) {
    auto s = path.substr(path.rfind('.') == std::string::npos ? 0 : path.rfind('.') + 1);
    s.erase(0, s.find_first_not_of("\\^"));
    return s;
}
struct FieldUnit {
    std::string region;
    size_t bit, width;
};
std::vector<FieldUnit> fields(const Bytes& table, std::string_view want) {
    Aml a(table);
    std::vector<FieldUnit> found;
    a.each({0x5B, 0x81}, [&](size_t i) {
        auto [length, p] = a.length(i + 2);
        size_t end = i + 2 + length, bit = 0;
        auto [region, q] = a.name(p);
        p = q + 1; // field flags
        while (p < end) {
            auto c = a.at(p);
            if (c == 0x00) { // ReservedField
                auto [n, next] = a.length(p + 1);
                bit += n;
                p = next;
            } else if (c == 0x01) // AccessField
                p += 3;
            else if (c == 0x03) // ExtendedAccessField
                p += 4;
            else if (c == 0x02) // ConnectField
                throw std::runtime_error("ConnectField");
            else {
                std::string name;
                for (size_t k = 0; k < 4; ++k) name += char(a.at(p + k));
                auto [n, next] = a.length(p + 4);
                if (name == want) found.push_back({region, bit, n});
                bit += n;
                p = next;
            }
        }
    });
    return found;
}
struct Region {
    uint8_t space;
    std::variant<uint64_t, std::string> base, length;
};
std::optional<Region> region(const std::vector<const Bytes*>& tables, const std::string& name) {
    auto want = segment(name);
    for (auto* t : tables) {
        Aml a(*t);
        std::optional<Region> r;
        a.each({0x5B, 0x80}, [&](size_t i) {
            if (r) return;
            auto [n, p] = a.name(i + 2);
            if (segment(n) != want) return;
            Region found{a.at(p), uint64_t{}, uint64_t{}};
            ++p;
            for (auto* term : {&found.base, &found.length})
                if (auto v = a.integer(p)) {
                    *term = v->first;
                    p = v->second;
                } else {
                    auto [ref, next] = a.name(p);
                    *term = ref;
                    p = next;
                }
            r = found;
        });
        if (r) return r;
    }
    return {};
}
std::optional<uint64_t> resolve(const std::vector<const Bytes*>& tables, const std::variant<uint64_t, std::string>& v) {
    if (auto n = std::get_if<uint64_t>(&v)) return *n;
    auto want = segment(std::get<std::string>(v));
    if (want.size() != 4) return {};
    for (auto* t : tables) {
        Aml a(*t);
        std::optional<uint64_t> found;
        a.each({0x08, uint8_t(want[0]), uint8_t(want[1]), uint8_t(want[2]), uint8_t(want[3])}, [&](size_t i) {
            if (auto n = a.integer(i + 5); n && !found) found = n->first;
        });
        if (found) return found;
    }
    return {};
}
std::string table_id(const Bytes& t) {
    std::string s(t.begin() + 16, t.begin() + 24);
    s.erase(s.find_last_not_of(std::string(" \0", 2)) + 1);
    return s;
}
}
bool has_method(std::span<const uint8_t> table, std::string_view name) {
    Aml a(table);
    bool found = false;
    a.each({0x14}, [&](size_t i) {
        if (found) return;
        auto [length, p] = a.length(i + 1);
        (void)length;
        found = segment(a.name(p).first) == name;
    });
    return found;
}
Capability inspect(const Tables& t) {
    Capability c;
    for (auto& s : t.ssdts)
        if (s.size() >= 36 && has_method(s, "MXDM") && has_method(s, "MXDS") && has_method(s, "MXID")) {
            c.switching = table_id(s);
            break;
        }
    c.memory_calls = has_method(t.dsdt, "MMRB") && has_method(t.dsdt, "MMWB");
    std::vector<const Bytes*> all{&t.dsdt};
    for (auto& s : t.ssdts) all.push_back(&s);
    for (auto* table : all) {
        for (auto& f : fields(*table, "DPMF")) {
            auto r = region(all, f.region);
            if (!r || r->space != 0 || f.bit % 8 || f.width != 8) continue; // Not a byte in SystemMemory
            auto base = resolve(all, r->base), length = resolve(all, r->length);
            if (!base || !length || f.bit / 8 >= *length || *base + f.bit / 8 > 0xFFFFFFFFull || *base + f.bit / 8 < 4)
                continue;
            c.dpmf = uint32_t(*base + f.bit / 8);
            break;
        }
        if (c.dpmf) break;
    }
    c.reason = c.switching.empty() ? "the BIOS has not loaded its display switch table (methods MXDM, MXDS and MXID); "
                                     "it does in its hybrid display mode"
               : !c.memory_calls   ? "the BIOS has no memory methods (INOU.MMRB and MMWB) for the Uniwill driver"
               : !c.dpmf           ? "the ACPI tables have no display-mode byte (DPMF) in system memory"
                                   : "";
    return c;
}
std::optional<Ids> parse_pci(std::wstring_view id) {
    std::string s = config::utf8(id);
    for (char& ch : s) ch = char(toupper(static_cast<unsigned char>(ch)));
    auto field = [&](std::string_view key, size_t digits) -> std::optional<uint32_t> {
        auto i = s.find(key);
        if (i == std::string::npos || i + key.size() + digits > s.size()) return {};
        uint32_t v = 0;
        auto begin = s.data() + i + key.size();
        auto [end, error] = std::from_chars(begin, begin + digits, v, 16);
        if (error != std::errc{} || end != begin + digits) return {};
        return v;
    };
    if (!s.starts_with("PCI\\")) return {};
    auto vendor = field("VEN_", 4), device = field("DEV_", 4), subsys = field("SUBSYS_", 8);
    if (!vendor || !device || !subsys) return {};
    return Ids{uint16_t(*vendor), uint16_t(*device), uint16_t(*subsys & 0xFFFF), uint16_t(*subsys >> 16)};
}
std::string hex4(uint16_t v) {
    char text[8];
    snprintf(text, sizeof text, "%04X", unsigned(v));
    return text;
}
std::string payload(const Ids& host, const Ids& gpu, const Panel& panel, std::optional<uint16_t> firmware) {
    std::string s;
    for (auto* ids : {&host, &gpu})
        for (auto v : {ids->vendor, ids->device, ids->subsystem_vendor, ids->subsystem}) s += hex4(v);
    return s + hex4(panel.manufacturer) + hex4(panel.product) + (firmware ? hex4(*firmware) : "XXXX");
}
// The driver's 2022 "GSync Ready Platform" template (nvlddmkm.sys 621.24, status 0xA) and its payload cipher.
std::string key_text(std::string_view name, std::string_view plain) {
    auto text = "952468287716Genuine NVIDIA Certified GSync Ready Platform for " + std::string(name) + " - ";
    unsigned sum = 0;
    for (char c : name) sum += uint8_t(c);
    sum &= 0xFF;
    unsigned key = sum % 63, step = sum / unsigned(name.size());
    for (size_t i = 0, head = text.size(); i < plain.size(); ++i) {
        text += char((((uint8_t(plain[i]) - 0x20) ^ key) + 0x20) & 0xFF);
        key = (key + step) % 63;
        step = (step + unsigned(head + i)) & 0xFF;
    }
    return text + " - Copyright 2022 NVIDIA Corporation All Rights Reserved-529314921961(R)";
}
static void put_le(Bytes& b, uint64_t v, int n) {
    for (int i = 0; i < n; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
Bytes glob(std::string_view text) {
    Bytes body{'K', 'V'};
    put_le(body, 16 + text.size(), 4);
    put_le(body, 1, 2);
    body.insert(body.end(), text.begin(), text.end());
    uint64_t hash = 0xcbf29ce484222325ull;
    for (auto c : body) hash = (hash ^ c) * 0x100000001b3ull;
    Bytes g;
    put_le(g, hash, 8);
    g.insert(g.end(), body.begin(), body.end());
    return g;
}
Bytes nbsi_table(const Bytes& g) {
    Bytes t;
    put_le(t, 0x4E425349, 4); // "NBSI" as the driver compares it
    put_le(t, 12 + g.size(), 4);
    t.push_back(1); // one glob
    t.push_back(1); // directory version
    put_le(t, 0x564B, 2);
    t.insert(t.end(), g.begin(), g.end());
    return t;
}
bool adaptive_sync(std::span<const uint8_t> edid) {
    for (size_t at = 128; at + 128 <= edid.size(); at += 128) {
        auto x = edid.subspan(at, 128);
        if (x[0] == 0x70 && x[1] >= 0x20) { // DisplayID 2.x: data blocks from byte 5, x[2] bytes of them
            size_t end = std::min<size_t>(5 + x[2], 127);
            for (size_t i = 5; i + 3 <= end && x[i]; i += 3 + x[i + 2])
                if (x[i] == 0x2B && x[i + 2] >= 6 && i + 3 + x[i + 2] <= end) return true;
        } else if (x[0] == 0x02 && x[1] >= 3) { // CTA-861: data blocks from byte 4 up to the DTD offset x[2]
            size_t end = std::min<size_t>(x[2], 127);
            for (size_t i = 4; i < end; i += 1 + (x[i] & 0x1F)) {
                size_t length = x[i] & 0x1F;
                if (x[i] >> 5 == 3 && length >= 3 && i + 3 < end && x[i + 1] == 0x1A && x[i + 2] == 0 && x[i + 3] == 0)
                    return true;
            }
        }
    }
    return false;
}
std::optional<Refresh> variable_range(std::span<const uint8_t> edid) {
    if (edid.size() < 128 || edid[0x12] != 1 || edid[0x13] < 4 || !(edid[0x18] & 1)) return {};
    for (size_t at = 54; at < 126; at += 18) {
        auto d = edid.subspan(at, 18);
        if (d[0] || d[1] || d[2] || d[3] != 0xFD || d[10] != 0x01) continue;
        Refresh r{d[5] + (d[4] & 1 ? 255 : 0), d[6] + (d[4] & 2 ? 255 : 0)};
        if (r.min < r.max) return r;
    }
    return {};
}
bool oled(std::span<const uint8_t> edid) {
    for (size_t at = 128; at + 128 <= edid.size(); at += 128) {
        auto x = edid.subspan(at, 128);
        if (x[0] != 0x70 || x[1] < 0x20) continue;
        size_t end = std::min<size_t>(5 + x[2], 127);
        for (size_t i = 5; i + 3 <= end && x[i]; i += 3 + x[i + 2])
            if (x[i] == 0x21 && x[i + 2] >= 29 && i + 3 + x[i + 2] <= end) return (x[i + 3 + 27] >> 4 & 7) == 2;
    }
    return false;
}

namespace {
using namespace wmi;
bool internal(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY t) {
    return t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL || t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
           t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED || t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS;
}
std::vector<DISPLAYCONFIG_PATH_INFO> display_paths(UINT32 flags) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result;
    do {
        UINT32 path_count = 0, mode_count = 0;
        if (GetDisplayConfigBufferSizes(flags, &path_count, &mode_count) != ERROR_SUCCESS) return {};
        paths.resize(path_count);
        modes.resize(mode_count);
        result = QueryDisplayConfig(flags, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
        paths.resize(path_count);
    } while (result == ERROR_INSUFFICIENT_BUFFER);
    return result == ERROR_SUCCESS ? paths : std::vector<DISPLAYCONFIG_PATH_INFO>{};
}
std::optional<Panel> edid_ids(const DISPLAYCONFIG_PATH_INFO& path) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    name.header.size = sizeof name;
    name.header.adapterId = path.targetInfo.adapterId;
    name.header.id = path.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || !name.flags.edidIdsValid) return {};
    return Panel{name.edidManufactureId, name.edidProductCodeId};
}
std::optional<Panel> internal_panel() {
    for (auto& p : display_paths(QDC_ALL_PATHS))
        if (internal(p.targetInfo.outputTechnology))
            if (auto ids = edid_ids(p)) return ids;
    return {};
}
class Windows final : public Platform {
public:
    // Windows keeps the DSDT and every loaded SSDT under this key; GetSystemFirmwareTable returns only the first SSDT.
    Tables tables() override {
        Tables t;
        HKEY root = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\ACPI", 0, KEY_READ, &root) != ERROR_SUCCESS)
            throw std::runtime_error("Cannot open HKLM\\HARDWARE\\ACPI");
        walk(root, t);
        RegCloseKey(root);
        if (t.dsdt.empty()) throw std::runtime_error("No DSDT under HKLM\\HARDWARE\\ACPI");
        return t;
    }
    std::optional<Ids> host_bridge() override {
        HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"PCI", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (set == INVALID_HANDLE_VALUE) return {};
        std::optional<Ids> ids;
        SP_DEVINFO_DATA info{sizeof info};
        for (DWORD i = 0; !ids && SetupDiEnumDeviceInfo(set, i, &info); ++i) {
            DWORD bus = ~0u, address = ~0u;
            wchar_t hardware[2048]{};
            if (SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_BUSNUMBER, nullptr, reinterpret_cast<BYTE*>(&bus),
                                                  4, nullptr) &&
                SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_ADDRESS, nullptr, reinterpret_cast<BYTE*>(&address),
                                                  4, nullptr) &&
                bus == 0 && address == 0 &&
                SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_HARDWAREID, nullptr,
                                                  reinterpret_cast<BYTE*>(hardware), sizeof hardware - 4, nullptr))
                ids = parse_pci(hardware);
        }
        SetupDiDestroyDeviceInfoList(set);
        return ids;
    }
    std::optional<Ids> gpu() override {
        auto a = nv::Store::adapter();
        return a ? parse_pci(a->hardware) : std::nullopt;
    }
    std::optional<Panel> panel() override { return internal_panel(); }
    Bytes panel_edid() override { return read_panel_edid(); }
    std::optional<bool> panel_on_nvidia() override {
        auto a = panel_adapter();
        return a ? std::optional(a->nvidia()) : std::nullopt;
    }
    // Through the driver's private DisplayPort AUX call (request layout from cnbright/gpu_aux, MIT): version 0x10028,
    // display ID, command 1 (native read), address, 16 data bytes, length - 1, result. NVAPI counts initializations, so
    // this one leaves the library loaded for nv::Api.
    std::optional<uint16_t> panel_firmware() override {
        auto a = panel_adapter();
        if (!a || !a->nvidia()) return {};
        auto nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto query = nvapi ? reinterpret_cast<void*(__cdecl*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface"))
                           : nullptr;
        auto get = [&](uint32_t id) {
            auto f = query ? query(id) : nullptr;
            if (!f) throw std::runtime_error("NVAPI lacks the DisplayPort read");
            return f;
        };
        auto check = [](int status, const char* name) {
            if (status)
                throw std::runtime_error(std::string("NVAPI ") + name + " failed (" + std::to_string(status) + ")");
        };
        check(reinterpret_cast<int(__cdecl*)()>(get(0x0150e828))(), "Initialize");
        auto name = config::utf8(a->display);
        uint32_t id = 0;
        check(reinterpret_cast<int(__cdecl*)(const char*, uint32_t*)>(get(0xae457190))(name.c_str(), &id),
              "GetDisplayIdByDisplayName");
        Bytes r(0x68);
        auto put = [&](size_t at, uint32_t v) { std::memcpy(r.data() + at, &v, 4); };
        put(0, 0x10028);
        put(4, id);
        put(8, 1);
        put(12, 0x40a);
        put(32, 1);
        check(reinterpret_cast<int(__cdecl*)(uint32_t, void*, uint32_t)>(get(0x8eb56969))(id, r.data(),
                                                                                          uint32_t(r.size())),
              "DisplayPort read");
        if (r[36])
            throw std::runtime_error("The panel did not answer the DisplayPort read (" + std::to_string(r[36]) + ")");
        return uint16_t(r[16] << 8 | r[17]);
    }
    Bytes key() override { return nv::Store::nbsi_table(); }
    void set_key(const Bytes& table) override { nv::Store::set_nbsi_table(table); }
    void restart_gpu() override {
        auto a = nv::Store::adapter();
        if (!a) throw std::runtime_error("No NVIDIA display adapter to restart");
        nv::restart_device(a->instance);
    }
    std::optional<bool> stop_display_service() override {
        Service service(SERVICE_STOP | SERVICE_QUERY_STATUS);
        SERVICE_STATUS status{};
        if (!service.handle || !QueryServiceStatus(service.handle, &status) ||
            status.dwCurrentState != SERVICE_RUNNING || !ControlService(service.handle, SERVICE_CONTROL_STOP, &status))
            return {};
        for (int i = 0; i < 100 && status.dwCurrentState != SERVICE_STOPPED; ++i) {
            Sleep(100);
            if (!QueryServiceStatus(service.handle, &status)) break;
        }
        return status.dwCurrentState == SERVICE_STOPPED;
    }
    void start_display_service() override {
        Service service(SERVICE_START);
        if (!service.handle ||
            (!StartServiceW(service.handle, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING))
            throw std::runtime_error("NVIDIA's display service did not start again (error " +
                                     std::to_string(GetLastError()) + ")");
    }
    std::optional<int> brightness() override {
        try {
            Com com;
            auto [service, path] = brightness_object();
            if (!service) return {};
            return int(run(service.Get(), path, L"NvGetSetBrightnessLevel", L"inArg", 0, L"Level", 0));
        } catch (const winrt::hresult_error& e) {
            throw std::runtime_error("Backlight WMI: " + winrt::to_string(e.message()));
        }
    }
    bool driver_brightness(bool on) override {
        const wchar_t* path = L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Global\\NvHybrid\\Persistence\\ACE";
        const DWORD access = KEY_QUERY_VALUE | KEY_SET_VALUE;
        HKEY key = nullptr;
        // The service makes the key at its first start in the Dynamic mode, which may be the one that follows.
        auto status = on ? RegCreateKeyExW(HKEY_LOCAL_MACHINE, path, 0, nullptr, 0, access, nullptr, &key, nullptr)
                         : RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, access, &key);
        if (!on && status == ERROR_FILE_NOT_FOUND) return false;
        bool changed = false;
        if (status == ERROR_SUCCESS) {
            DWORD value = 0, size = sizeof value, type = 0;
            status = RegQueryValueExW(key, L"brSource", nullptr, &type, reinterpret_cast<BYTE*>(&value), &size);
            bool present = status != ERROR_FILE_NOT_FOUND;
            changed = on ? status != ERROR_SUCCESS || type != REG_DWORD || value != 3 : present;
            value = 3;
            status = !changed ? ERROR_SUCCESS
                     : on     ? RegSetValueExW(key, L"brSource", 0, REG_DWORD, reinterpret_cast<BYTE*>(&value), 4)
                              : RegDeleteValueW(key, L"brSource");
            RegCloseKey(key);
        }
        if (status != ERROR_SUCCESS)
            throw std::runtime_error("NVIDIA's brightness source (brSource) not " +
                                     std::string(on ? "written" : "removed") + " (error " + std::to_string(status) +
                                     ")");
        return changed;
    }
    void backlight_to_gpu() override {
        try {
            Com com;
            auto [service, path] = brightness_object();
            if (!service) throw std::runtime_error("The BIOS has no EC backlight method (NvWmiBrightness)");
            if (run(service.Get(), path, L"NvGetSetBrightnessSource", L"inArg0", 1, L"inArg1", 0))
                throw std::runtime_error("The BIOS refused to hand the backlight back to the GPU");
        } catch (const winrt::hresult_error& e) {
            throw std::runtime_error("Backlight WMI: " + winrt::to_string(e.message()));
        }
    }

private:
    struct Service {
        SC_HANDLE manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT), handle = nullptr;
        explicit Service(DWORD access) {
            if (manager) handle = OpenServiceW(manager, L"NVDisplay.ContainerLocalSystem", access);
        }
        ~Service() {
            if (handle) CloseServiceHandle(handle);
            if (manager) CloseServiceHandle(manager);
        }
    };
    static void walk(HKEY key, Tables& out) {
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD count = 256, type = 0, size = 0;
            auto s = RegEnumValueW(key, i, name, &count, nullptr, &type, nullptr, &size);
            if (s == ERROR_NO_MORE_ITEMS) break;
            if (s != ERROR_SUCCESS || type != REG_BINARY || size < 36) continue;
            Bytes b(size);
            count = 256;
            if (RegEnumValueW(key, i, name, &count, nullptr, &type, b.data(), &size) != ERROR_SUCCESS) continue;
            if (std::equal(b.begin(), b.begin() + 4, "SSDT"))
                out.ssdts.push_back(std::move(b));
            else if (std::equal(b.begin(), b.begin() + 4, "DSDT"))
                out.dsdt = std::move(b);
        }
        for (DWORD i = 0;; ++i) {
            wchar_t name[256];
            DWORD count = 256;
            if (RegEnumKeyExW(key, i, name, &count, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            HKEY sub = nullptr;
            if (RegOpenKeyExW(key, name, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;
            walk(sub, out);
            RegCloseKey(sub);
        }
    }
    static std::pair<ComPtr<IWbemServices>, std::wstring> brightness_object() {
        auto service = connect();
        ComPtr<IEnumWbemClassObject> rows;
        if (FAILED(service->ExecQuery(Bstr(L"WQL"), Bstr(L"SELECT InstanceName FROM NvWmiBrightness"),
                                      WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &rows)))
            return {};
        ComPtr<IWbemClassObject> row;
        ULONG returned = 0;
        if (rows->Next(5000, 1, &row, &returned) != WBEM_S_NO_ERROR || !returned) return {};
        VARIANT v;
        VariantInit(&v);
        std::wstring path;
        if (SUCCEEDED(row->Get(L"InstanceName", 0, &v, nullptr, nullptr)) && v.vt == VT_BSTR)
            path = L"NvWmiBrightness.InstanceName='" + std::wstring(v.bstrVal) + L"'";
        VariantClear(&v);
        if (path.empty()) return {};
        return {service, path};
    }
    static uint32_t run(IWbemServices* service, const std::wstring& path, const wchar_t* method, const wchar_t* first,
                        uint32_t a, const wchar_t* second, uint32_t b) {
        auto put = [&](IWbemClassObject* input) {
            for (auto [name, value] : {std::pair{first, a}, std::pair{second, b}}) {
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_I4;
                v.lVal = LONG(value);
                winrt::check_hresult(input->Put(name, 0, &v, 0));
            }
        };
        return call(service, L"NvWmiBrightness", method, path.c_str(), put, L"Result");
    }
};
}
std::unique_ptr<Platform> windows_platform() { return std::make_unique<Windows>(); }
// From the monitor device's registry key, which Windows fills from the panel; the display configuration names
// the device of each target. After a live switch the NVIDIA driver reports the panel as external DisplayPort, so
// targets with the panel's EDID IDs count too. The longest copy wins: Windows also keeps a base block alone (128
// bytes, without the extension blocks that declare adaptive sync) for the panel.
Bytes read_panel_edid() {
    auto ids = internal_panel();
    Bytes best;
    for (auto& p : display_paths(QDC_ALL_PATHS)) {
        if (!internal(p.targetInfo.outputTechnology) && (!ids || edid_ids(p) != ids)) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        name.header.size = sizeof name;
        name.header.adapterId = p.targetInfo.adapterId;
        name.header.id = p.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || !name.monitorDevicePath[0]) continue;
        wchar_t instance[MAX_DEVICE_ID_LEN]{};
        ULONG size = sizeof instance;
        DEVPROPTYPE type = 0;
        DEVINST node = 0;
        HKEY key = nullptr;
        if (CM_Get_Device_Interface_PropertyW(name.monitorDevicePath, &DEVPKEY_Device_InstanceId, &type,
                                              reinterpret_cast<BYTE*>(instance), &size, 0) != CR_SUCCESS ||
            CM_Locate_DevNodeW(&node, instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
            CM_Open_DevNode_Key(node, KEY_READ, 0, RegDisposition_OpenExisting, &key, CM_REGISTRY_HARDWARE) !=
                CR_SUCCESS)
            continue;
        Bytes edid(4096);
        DWORD length = DWORD(edid.size()), kind = 0;
        auto read = RegQueryValueExW(key, L"EDID", nullptr, &kind, edid.data(), &length);
        RegCloseKey(key);
        if (read == ERROR_SUCCESS && kind == REG_BINARY && length >= 128 && length > best.size()) {
            edid.resize(length);
            best = std::move(edid);
        }
    }
    return best;
}
// An adapter's PnP device instance; empty when unread.
static std::wstring adapter_instance(LUID adapter) {
    DISPLAYCONFIG_ADAPTER_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    name.header.size = sizeof name;
    name.header.adapterId = adapter;
    wchar_t instance[MAX_DEVICE_ID_LEN]{};
    ULONG size = sizeof instance;
    DEVPROPTYPE type = 0;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS ||
        CM_Get_Device_Interface_PropertyW(name.adapterDevicePath, &DEVPKEY_Device_InstanceId, &type,
                                          reinterpret_cast<BYTE*>(instance), &size, 0) != CR_SUCCESS)
        return {};
    return instance;
}
std::optional<bool> nvidia_drives_display() {
    std::optional<bool> result;
    for (auto& p : display_paths(QDC_ONLY_ACTIVE_PATHS)) {
        PanelAdapter a{p.targetInfo.adapterId, adapter_instance(p.targetInfo.adapterId), {}};
        if (a.instance.empty()) return {};
        if (a.nvidia()) return true;
        result = false;
    }
    return result;
}
// The NVIDIA driver reports the panel as external DisplayPort when it drives it after a live switch, so the active
// display is matched by the internal panel's EDID IDs, not by its connection type.
std::optional<PanelAdapter> panel_adapter() {
    auto ids = internal_panel();
    for (auto& p : display_paths(QDC_ONLY_ACTIVE_PATHS)) {
        if (!internal(p.targetInfo.outputTechnology) && (!ids || edid_ids(p) != ids)) continue;
        auto instance = adapter_instance(p.targetInfo.adapterId);
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof source;
        source.header.adapterId = p.sourceInfo.adapterId;
        source.header.id = p.sourceInfo.id;
        if (instance.empty() || DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) return {};
        return PanelAdapter{p.targetInfo.adapterId, instance, source.viewGdiDeviceName};
    }
    return {};
}
std::pair<DWORD, DWORD> refresh_rates(const std::wstring& display) {
    DEVMODEW now{}, m{};
    now.dmSize = m.dmSize = sizeof m;
    if (!EnumDisplaySettingsW(display.c_str(), ENUM_CURRENT_SETTINGS, &now)) return {};
    DWORD other = 0;
    for (DWORD i = 0; EnumDisplaySettingsW(display.c_str(), i, &m); ++i) // Rates 0 and 1 mean the hardware default
        if (m.dmPelsWidth == now.dmPelsWidth && m.dmPelsHeight == now.dmPelsHeight &&
            m.dmBitsPerPel == now.dmBitsPerPel && m.dmDisplayFrequency > 1 &&
            m.dmDisplayFrequency != now.dmDisplayFrequency && (!other || m.dmDisplayFrequency < other))
            other = m.dmDisplayFrequency;
    return {now.dmDisplayFrequency, other};
}
namespace {
// One DPCD byte through the integrated GPU's library. A panel can defer an AUX transaction, so each is tried a few
// times.
using DpcdRead = std::function<uint8_t(uint32_t)>;
using DpcdWrite = std::function<void(uint32_t, uint8_t)>;
template <class F> void aux_retry(F transaction, const char* what) {
    int status = 0;
    for (int i = 0; i < 5; ++i, Sleep(10))
        if (!(status = transaction())) return;
    throw std::runtime_error(std::string(what) + " failed (" + std::to_string(status) + ")");
}
std::string release(const DpcdRead& read, const DpcdWrite& write, const char* via) {
    constexpr uint32_t config_address = 0x170, status_address = 0x2008;
    uint8_t config = read(config_address), status = read(status_address);
    auto state = "0x170 " + hex4(config).substr(2) + ", 0x2008 " + hex4(status).substr(2);
    if (!(config & 1) || (status & 7) != 2) return "panel not held in self-refresh (" + state + ", " + via + ")";
    write(config_address, uint8_t(config & ~1));
    return "panel was showing its stored frame (" + state + "); self-refresh turned off through " + via +
           ", 0x2008 now " + hex4(read(status_address)).substr(2);
}
// Intel's Graphics Control Library, layouts from its igcl_api.h (as in cnbright/gpu_aux, MIT): the internal panel is
// the attached DisplayPort output whose encoder is flagged internal.
struct CtlInit {
    uint32_t size;
    uint8_t version;
    uint32_t app_version, flags, supported_version;
    uint8_t application_id[16];
};
struct CtlHandle {
    void* data;
    uint32_t size;
};
struct CtlDisplay {
    uint32_t size;
    uint8_t version;
    CtlHandle encoder;
    uint32_t type, mux_type, converter_output;
    uint8_t spec[3];
    uint32_t bpc, converter_type, config_flags;
    uint8_t rest[148];
};
struct CtlEncoder {
    uint32_t size;
    uint8_t version;
    CtlHandle encoder;
    uint32_t type;
    bool converter;
    uint8_t spec[3];
    uint32_t bpc, config_flags;
    uint8_t rest[72];
};
struct CtlAux {
    uint32_t size;
    uint8_t version;
    uint32_t operation, flags, address;
    uint64_t rad;
    uint32_t port, data_size;
    uint8_t data[132];
};
static_assert(sizeof(CtlInit) == 0x24 && sizeof(CtlDisplay) == 0xC8 && sizeof(CtlEncoder) == 0x70 &&
              sizeof(CtlAux) == 0xB0);
std::optional<std::string> release_intel() {
    auto lib = LoadLibraryExW(L"ControlLib.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return {};
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> hold(lib, FreeLibrary);
    auto get = [&](const char* name) {
        auto f = GetProcAddress(lib, name);
        if (!f) throw std::runtime_error(std::string("ControlLib.dll lacks ") + name);
        return f;
    };
    auto init = reinterpret_cast<uint32_t(__cdecl*)(CtlInit*, void**)>(get("ctlInit"));
    auto close = reinterpret_cast<uint32_t(__cdecl*)(void*)>(get("ctlClose"));
    using Enumerate = uint32_t(__cdecl*)(void*, uint32_t*, void**);
    auto devices = reinterpret_cast<Enumerate>(get("ctlEnumerateDevices"));
    auto outputs = reinterpret_cast<Enumerate>(get("ctlEnumerateDisplayOutputs"));
    auto display = reinterpret_cast<uint32_t(__cdecl*)(void*, CtlDisplay*)>(get("ctlGetDisplayProperties"));
    auto encoder = reinterpret_cast<uint32_t(__cdecl*)(void*, CtlEncoder*)>(get("ctlGetAdaperDisplayEncoderProperties"));
    auto aux = reinterpret_cast<uint32_t(__cdecl*)(void*, CtlAux*)>(get("ctlAUXAccess"));
    CtlInit args{sizeof(CtlInit), 0, 0x00010001};
    void* api = nullptr;
    if (auto status = init(&args, &api)) throw std::runtime_error("IGCL init failed (" + std::to_string(status) + ")");
    std::unique_ptr<void, decltype(close)> hold_api(api, close);
    auto list = [](Enumerate e, void* parent) {
        uint32_t n = 0;
        std::vector<void*> handles;
        if (!e(parent, &n, nullptr) && n) {
            handles.resize(n);
            if (e(parent, &n, handles.data())) n = 0;
            handles.resize(n);
        }
        return handles;
    };
    for (auto device : list(devices, api))
        for (auto output : list(outputs, device)) {
            CtlDisplay d{sizeof(CtlDisplay)};
            CtlEncoder e{sizeof(CtlEncoder)};
            // Attached (bit 1), DisplayPort (type 1), internal encoder (bit 0)
            if (display(output, &d) || !(d.config_flags & 2) || d.type != 1 || encoder(output, &e) ||
                !(e.config_flags & 1))
                continue;
            auto transfer = [&](uint32_t operation, uint32_t address, uint8_t value) {
                CtlAux a{sizeof(CtlAux), 0, operation, 1, address}; // Native AUX
                a.data_size = 1;
                a.data[0] = value;
                aux_retry([&] { return int(aux(output, &a)); }, operation == 1 ? "IGCL DPCD read" : "IGCL DPCD write");
                return a.data[0];
            };
            return release([&](uint32_t address) { return transfer(1, address, 0); },
                           [&](uint32_t address, uint8_t value) { transfer(2, address, value); }, "Intel IGCL");
        }
    return "no attached internal panel on the Intel GPU";
}
// AMD's Display Library, layouts from its adl_structures.h (as in cnbright/gpu_aux, MIT): the internal panel is the
// connected display on an eDP connector (16).
struct AdlAdapter {
    int size, index;
    char udid[256];
    int bus, device, function, vendor;
    char name[256], display_name[256];
    int present, exist;
    char driver_path[256], driver_path_ext[256], pnp[256];
    int os_display_index;
};
struct AdlDisplay {
    int logical_index, physical_index, logical_adapter, physical_adapter, controller;
    char name[256], manufacturer[256];
    int type, output_type, connector, info_mask, info_value;
};
struct AdlAux {
    int size, status, command, address, data_size;
    uint8_t data[16];
};
static_assert(sizeof(AdlAdapter) == 0x624 && sizeof(AdlDisplay) == 0x228 && sizeof(AdlAux) == 0x24);
void* __stdcall adl_alloc(int size) { return malloc(size_t(size)); }
std::optional<std::string> release_amd() {
    auto lib = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return {};
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> hold(lib, FreeLibrary);
    auto get = [&](const char* name) {
        auto f = GetProcAddress(lib, name);
        if (!f) throw std::runtime_error(std::string("atiadlxx.dll lacks ") + name);
        return f;
    };
    auto create = reinterpret_cast<int(__cdecl*)(void*(__stdcall*)(int), int)>(get("ADL_Main_Control_Create"));
    auto destroy = reinterpret_cast<int(__cdecl*)()>(get("ADL_Main_Control_Destroy"));
    auto count = reinterpret_cast<int(__cdecl*)(int*)>(get("ADL_Adapter_NumberOfAdapters_Get"));
    auto adapters = reinterpret_cast<int(__cdecl*)(AdlAdapter*, int)>(get("ADL_Adapter_AdapterInfo_Get"));
    auto displays = reinterpret_cast<int(__cdecl*)(int, int*, AdlDisplay**, int)>(get("ADL_Display_DisplayInfo_Get"));
    auto aux = reinterpret_cast<int(__cdecl*)(int, int, AdlAux*)>(get("ADL_Display_NativeAUXChannel_Access"));
    if (auto status = create(adl_alloc, 1)) throw std::runtime_error("ADL init failed (" + std::to_string(status) + ")");
    struct Destroy {
        int(__cdecl* f)();
        ~Destroy() { f(); }
    } hold_adl{destroy};
    int n = 0;
    if (count(&n) || n <= 0) return "no AMD adapter";
    std::vector<AdlAdapter> found(static_cast<size_t>(n));
    for (auto& a : found) a.size = sizeof a;
    if (adapters(found.data(), int(found.size() * sizeof(AdlAdapter)))) return "AMD adapters unreadable";
    for (auto& a : found) {
        if (a.present != 1 || (a.vendor != 1002 && a.vendor != 0x1002)) continue;
        int shown = 0;
        AdlDisplay* info = nullptr;
        if (displays(a.index, &shown, &info, 0) || !info) continue;
        std::unique_ptr<AdlDisplay, decltype(&free)> hold_info(info, free);
        for (int i = 0; i < shown; ++i) {
            if (info[i].connector != 16 || !(info[i].info_value & 1)) continue; // eDP, connected
            auto transfer = [&](int command, uint32_t address, uint8_t value) {
                AdlAux r{sizeof(AdlAux), 0, command, int(address), 1};
                r.data[0] = value;
                aux_retry([&] { return aux(a.index, info[i].logical_index, &r); },
                          command == 0 ? "ADL DPCD read" : "ADL DPCD write");
                return r.data[0];
            };
            return release([&](uint32_t address) { return transfer(0, address, 0); },
                           [&](uint32_t address, uint8_t value) { transfer(1, address, value); }, "AMD ADL");
        }
    }
    return "no connected eDP panel on an AMD adapter";
}
}
std::string release_self_refresh() {
    try {
        if (auto r = release_intel()) return *r;
        if (auto r = release_amd()) return *r;
        return "panel self-refresh not checked: neither Intel's nor AMD's display library is installed";
    } catch (const std::exception& e) {
        return std::string("panel self-refresh not checked: ") + e.what();
    }
}
std::string gsync_reason(Platform& p) {
    if (!p.gpu()) return "no NVIDIA GPU found";
    if (!p.host_bridge()) return "the chipset's (host bridge's) PCI IDs are unreadable";
    if (!p.panel()) return "no internal panel with EDID IDs found";
    auto edid = p.panel_edid();
    if (!adaptive_sync(edid) && !variable_range(edid))
        return "the internal panel's EDID declares neither adaptive sync nor a variable refresh range";
    return {};
}
config::Json diagnostic(EcTransport& ec, Platform& p) {
    using config::Json;
    Json j = Json::object();
    auto reading = [&](const char* name, const std::function<Json()>& read) {
        try {
            j[name] = read();
        } catch (const std::exception& e) {
            j[name] = {{"error", e.what()}};
        }
    };
    Capability c;
    reading("tables", [&] {
        c = inspect(p.tables());
        return Json{{"switchingTable", c.switching},
                    {"memoryCalls", c.memory_calls},
                    {"dpmf", c.dpmf ? Json(config::hex_text(*c.dpmf, 8)) : Json(nullptr)},
                    {"reason", c.reason}};
    });
    if (c.dpmf)
        reading("dpmfArea", [&] { // The five bytes before DPMF (the GPU's device ID last), DPMF and the two after
            std::string row;
            for (uint32_t a = *c.dpmf - 5; a < *c.dpmf + 3; ++a)
                row += (row.empty() ? "" : " ") + hex4(ec.read_memory(a)).substr(2);
            return Json(row);
        });
    auto ids = [](const std::optional<Ids>& i) {
        return i ? Json(hex4(i->vendor) + ":" + hex4(i->device) + " " + hex4(i->subsystem_vendor) + ":" +
                        hex4(i->subsystem))
                 : Json(nullptr);
    };
    reading("hostBridge", [&] { return ids(p.host_bridge()); });
    reading("gpu", [&] { return ids(p.gpu()); });
    reading("panel", [&] {
        auto panel = p.panel();
        return panel ? Json(hex4(panel->manufacturer) + ":" + hex4(panel->product)) : Json(nullptr);
    });
    reading("panelEdid", [&] {
        auto edid = p.panel_edid();
        auto range = variable_range(edid);
        return Json{{"bytes", edid.size()},
                    {"adaptiveSync", adaptive_sync(edid)},
                    {"variableRange", range ? Json(std::to_string(range->min) + "-" + std::to_string(range->max) + " Hz")
                                            : Json(nullptr)},
                    {"oled", oled(edid)}};
    });
    reading("gsyncReason", [&] { return Json(gsync_reason(p)); });
    reading("panelOnNvidia", [&] { return config::nullable(p.panel_on_nvidia()); });
    reading("key", [&] {
        auto key = p.key();
        return Json{{"bytes", key.size()}};
    });
    reading("backlightLevel", [&] { return config::nullable(p.brightness()); });
    return j;
}
}
