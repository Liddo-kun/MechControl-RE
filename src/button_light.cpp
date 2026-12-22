#include "button_light.h"
#include "config_text.h"
#include <string_view>

namespace mech::button_light {
namespace {
using namespace std::chrono_literals;
struct Method {
    std::string_view name, body;
};
// Every MethodOp whose length fits the table. Opcode bytes inside data can match too; their names do not.
std::vector<Method> methods(std::string_view t) {
    std::vector<Method> found;
    for (size_t i = 36; i + 8 < t.size(); ++i) {
        if (t[i] != 0x14) continue;
        uint8_t lead = uint8_t(t[i + 1]);
        size_t extra = lead >> 6, length = extra ? lead & 0x0F : lead & 0x3F, name = i + 2 + extra;
        for (size_t k = 0; k < extra; ++k) length |= size_t(uint8_t(t[i + 2 + k])) << (4 + 8 * k);
        size_t end = i + 1 + length;
        if (end > t.size() || name + 5 > end) continue;
        found.push_back({t.substr(name, 4), t.substr(name + 5, end - name - 5)});
    }
    return found;
}
class Clock {
public:
    Clock() {
        if (!timer_) throw std::runtime_error("Windows has no high-resolution timer");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }
    ~Clock() { SetThreadPriority(GetCurrentThread(), priority_); }
    static std::chrono::steady_clock::time_point now() { return std::chrono::steady_clock::now(); }
    void nap() { // About a millisecond.
        LARGE_INTEGER due;
        due.QuadPart = -10000;
        if (SetWaitableTimer(timer_.get(), &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer_.get(), 100);
    }

private:
    // Windows ignores timeBeginPeriod for a process without a visible window, but not this timer.
    Handle timer_{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)};
    int priority_ = GetThreadPriority(GetCurrentThread());
};
constexpr int selector = 0x751, custom = 0x727;
constexpr uint8_t selector_bits = 0x90, custom_bit = 0x40, power_event = 0x88, light_event = 0x90;
// The EC's event queue, at the same addresses in the X6AR55xY and X6HP45xU images. It sends one event every 150 ms:
// the indexes of the last one queued and sent, the one the BIOS has not taken yet, the pause left, the last one sent.
constexpr int queued = 0xD8, sent = 0xD9, untaken = 0xDA, pause = 0xDD, latest = 0xDE;
}
bool supported(std::span<const uint8_t> dsdt, uint8_t customer_id) {
    auto all = methods({reinterpret_cast<const char*>(dsdt.data()), dsdt.size()});
    auto has = [](std::string_view s, std::string_view part) { return s.find(part) != s.npos; };
    for (auto& event : all) {
        if (event.name != "_Q90") continue;
        for (auto& m : all) {
            if (!has(event.body, m.name) || !has(m.body, "CUME") || !has(m.body, "TBME") || !has(m.body, "UFME"))
                continue;
            // LEqual (MOID, n) for each customer whose board has the light.
            constexpr std::string_view compare = "\x93MOID\x0A";
            size_t i = m.body.find(compare);
            if (i == m.body.npos) return true;
            for (; i != m.body.npos; i = m.body.find(compare, i + 1))
                if (i + compare.size() < m.body.size() &&
                    uint8_t(m.body[i + compare.size()]) == (customer_id & 0x3F))
                    return true;
        }
    }
    return false;
}
std::vector<uint8_t> read_dsdt() {
    constexpr DWORD acpi = 'ACPI', dsdt = 'TDSD'; // The table's name is in memory order.
    std::vector<uint8_t> table(GetSystemFirmwareTable(acpi, dsdt, nullptr, 0));
    if (!table.empty()) table.resize(GetSystemFirmwareTable(acpi, dsdt, table.data(), DWORD(table.size())));
    return table;
}
bool show(EcTransport& ec, WriteGuard& guard, Mode mode) {
    Clock clock;
    auto select = [&](int address, uint8_t mask, uint8_t value) {
        guard.bitfield(address, mask, value);
        if ((ec.read(address) & mask) != value)
            throw std::runtime_error("The EC did not keep " + config::hex_text(address, 3));
    };
    auto until = [&](std::chrono::steady_clock::time_point t) {
        while (clock.now() + 3ms < t) clock.nap();
        while (clock.now() < t) YieldProcessor();
    };
    if (!(ec.read(custom) & custom_bit)) throw std::runtime_error("Custom mode is not selected (0x727 bit 6)");
    // An event already waiting could be a power event, which must not come while the mode is selected.
    const uint8_t before = ec.read(sent), rest = ec.read(selector) & selector_bits;
    if (ec.read(queued) != before || ec.read(untaken) || ec.read(pause)) return false;
    try {
        guard.button_light_hold(false);
        select(selector, selector_bits, rest == 0x80 ? 0 : 0x80);
        auto start = clock.now(), looked = start;
        while (ec.read(sent) == before || ec.read(latest) != power_event) {
            looked = clock.now();
            if (looked - start > 600ms) throw std::runtime_error("The EC's events cannot be followed");
            clock.nap();
        }
        auto at = clock.now();
        // The light event is next. The hold keeps the changes from here on from raising another.
        if (mode != Mode::custom) guard.button_light_hold(true);
        select(selector, selector_bits, rest);
        if (mode == Mode::custom) return true;
        if (at - looked > 4ms) return false;
        until(at + 145ms);
        if (clock.now() > at + 147ms || ec.read(latest) != power_event) return false;
        select(selector, selector_bits, mode == Mode::office ? 0x80 : mode == Mode::turbo ? 0x10 : 0);
        select(custom, custom_bit, 0);
        bool shown = false;
        while (!shown && clock.now() < at + 158ms) shown = ec.read(latest) == light_event;
        if (shown) until(clock.now() + 3ms); // The BIOS reads the mode within a millisecond.
        select(custom, custom_bit, custom_bit);
        select(selector, selector_bits, rest);
        return shown;
    } catch (...) {
        // Custom first: without it the EC runs the other mode's power and fan policy.
        for (auto w : {EcWrite{custom, custom_bit, custom_bit}, EcWrite{selector, rest, selector_bits}})
            for (int i = 0; i < 3; ++i) try {
                    select(w.address, w.mask, w.value);
                    break;
                } catch (const std::exception&) {
                    // Tried again here; the controller's watch_custom also sets the first.
                }
        throw;
    }
}
}
