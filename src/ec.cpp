#include "ec.h"
#include "config_text.h"
#include <system_error>
#include <thread>
#include <algorithm>
#include <bit>

namespace mech {
namespace {
[[noreturn]] void io_error(const char* operation, DWORD error = GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}
class WindowsEcChannel final : public EcChannel {
public:
    WindowsEcChannel(std::wstring path, HANDLE stopping) : path_(std::move(path)), stopping_(stopping) { reopen(); }
    void reopen() override {
        device_.reset();
        if (stopped()) io_error("EC shutdown", ERROR_OPERATION_ABORTED);
        device_ = Handle(CreateFileW(path_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     nullptr, OPEN_EXISTING, 0, nullptr));
        if (!device_) io_error("Open EC driver");
    }
    uint32_t ioctl(uint32_t code, std::span<const int32_t> input) override {
        if (stopped()) io_error("EC shutdown", ERROR_OPERATION_ABORTED);
        uint32_t output = 0;
        DWORD returned = 0;
        BOOL ok = DeviceIoControl(device_.get(), code, const_cast<int32_t*>(input.data()),
                                  static_cast<DWORD>(input.size_bytes()), &output, sizeof output, &returned, nullptr);
        if (!ok) io_error("EC DeviceIoControl");
        // The serialized worker owns this synchronous call through completion.
        // Stop prevents subsequent calls; it does not cancel an in-flight driver call.
        return output; // Reference ignores bytesReturned, including the write acknowledgement.
    }

private:
    bool stopped() const { return stopping_ && WaitForSingleObject(stopping_, 0) == WAIT_OBJECT_0; }
    std::wstring path_;
    HANDLE stopping_;
    Handle device_;
};
void within(const config::MachineProfile& p, const char* name, int value) {
    const auto l = control_limit(p, name);
    if (value < l.min || value > l.max) throw std::out_of_range(std::string(name) + " exceeds model limits");
}
}
std::unique_ptr<EcChannel> open_ec_channel(const std::wstring& path, HANDLE stopping) {
    return std::make_unique<WindowsEcChannel>(path, stopping);
}
EcTransport::EcTransport(std::unique_ptr<EcChannel> channel, std::function<void(const std::string&)> diagnostic)
    : channel_(std::move(channel)), diagnostic_(std::move(diagnostic)) {}
uint32_t EcTransport::retry(uint32_t code, std::span<const int32_t> input) {
    try {
        return channel_->ioctl(code, input);
    } catch (const std::system_error& ex) {
        if (ex.code().value() == ERROR_OPERATION_ABORTED) throw;
        if (diagnostic_) diagnostic_(std::string("EC I/O failed; reopen and retry once: ") + ex.what());
        channel_->reopen();
        return channel_->ioctl(code, input);
    }
}
uint8_t EcTransport::read(int32_t address) { return static_cast<uint8_t>(retry(ecReadIoctl, {&address, 1})); }
void EcTransport::write(int32_t address, uint8_t value) {
    const int32_t input[]{address, value};
    retry(ecWriteIoctl, input);
}
uint8_t EcTransport::read_memory(uint32_t address) {
    const int32_t input = std::bit_cast<int32_t>(address);
    auto v = retry(memReadIoctl, {&input, 1});
    if (v > 0xFF)
        throw std::runtime_error("Memory read through the EC driver failed at " + config::hex_text(address, 8));
    return static_cast<uint8_t>(v);
}
void EcTransport::write_memory(uint32_t address, uint8_t value) {
    const int32_t input[]{std::bit_cast<int32_t>(address), value};
    retry(memWriteIoctl, input); // The driver reports success whatever happens; the caller reads back.
}
uint32_t EcTransport::spec(int index) {
    const int32_t input = std::bit_cast<int32_t>(0xBBu | (static_cast<uint32_t>(index) << 8));
    return channel_->ioctl(ecSpecIoctl, {&input, 1}); // Reference does not reconnect SMAPC calls.
}
// Every address the app may write, on any model: EC initialization, the feature registers, the fan tables and
// the charge hold. 0x766 and 0x782 only ever get the EC keyboard's China mode bit.
// A profile adds only the EC bypass register it declares.
static std::set<int> writable(const config::MachineProfile& p) {
    std::set<int> r = {0x706, 0x708, 0x709, 0x726, 0x727, 0x741, 0x748, 0x749, 0x74A, 0x74B, 0x7C5,
                       0x7C6, 0x7C7, 0x743, 0x744, 0x745, 0x746, 0x751, 0x766, 0x767, 0x769, 0x76A,
                       0x76B, 0x782, 0x783, 0x784, 0x785, 0x786, 0x787, 0x78C, 0x7A6, 0x7AB};
    r.insert({charge_hold::timer, charge_hold::timer + 1, charge_hold::target});
    for (int a = 0xF00; a <= 0xF5F; ++a) r.insert(a);
    if (p.ec_bypass && p.registers.contains("ecBypass")) r.insert(p.reg("ecBypass"));
    return r;
}
// The EC consumes or transforms what is written here, so reading the address back proves nothing.
static const std::set<int> unverifiable = {0x706, 0x708, 0x709, 0x726, 0x727, 0x741, 0x748, 0x767, 0x78C, 0x7C6, 0x7C7};
WriteGuard::WriteGuard(EcTransport& ec, const config::MachineProfile& profile, bool read_only,
                       std::function<void(unsigned)> wait)
    : ec_(ec), read_only_(read_only), allow_(writable(profile)), redirects_(profile.expanded_redirects()),
      wait_(std::move(wait)) {
    if (!wait_) wait_ = [](unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
}
void WriteGuard::admit(int32_t address) const {
    if (read_only_) throw std::runtime_error("EC diagnostic session is read-only");
    if (!allow_.contains(address)) throw std::runtime_error("EC write address is not in the allowlist");
}
bool WriteGuard::verifies_same_address(int32_t a) const { return !unverifiable.contains(a) && !redirects_.contains(a); }
// Whether a redirect's readback shows the value. The EC updates it on its own cycle, so it is read from 450 ms after
// the write, of which `elapsed` ms have passed, and then every 50 ms until 1500 ms after it.
bool WriteGuard::redirected(const config::Redirect& r, uint8_t value, unsigned elapsed) {
    uint8_t mask = (r.transform == "direct" || r.transform == "inverted_offset") ? 127 : 255;
    if (elapsed < 450) {
        wait_(450 - elapsed);
        elapsed = 450;
    }
    for (;; elapsed += 50) {
        if ((ec_.read(config::hex(r.read_addr)) & mask) == (value & mask)) return true;
        if (elapsed >= 1500) return false;
        wait_(50);
    }
}
static VerifyError unverified(int32_t address) {
    return VerifyError("EC write verification failed at " + std::to_string(address));
}
void WriteGuard::write_verify(int32_t address, uint8_t value) {
    ec_.write(address, value);
    unsettled_.erase(address);
    if (unverifiable.contains(address)) return;
    if (auto i = redirects_.find(address); i != redirects_.end()) {
        if (deferred && !recovering_) {
            unsettled_[address] = {value, std::chrono::steady_clock::now()};
            return;
        }
        if (redirected(i->second, value, 0)) return;
    } else {
        // 0x7C5 bit 6 is a request that some firmware clears once it has acted, so a readback cannot confirm it.
        uint8_t kept = address == 0x7C5 ? 0xBF : 0xFF;
        if (((ec_.read(address) ^ value) & kept) == 0) return;
        ec_.write(address, value);
        if (((ec_.read(address) ^ value) & kept) == 0) return;
    }
    throw unverified(address);
}
// A failed verification gets exactly one recovery and then the write again, with its own waits and no further catch.
void WriteGuard::recover_write(int32_t address, uint8_t value, const VerifyError& failure) {
    if (recovering_ || !recover) throw failure;
    Raised scope(recovering_);
    if (!recover()) throw failure;
    write_verify(address, value);
}
void WriteGuard::write(int32_t address, uint8_t value) {
    admit(address);
    try {
        write_verify(address, value);
    } catch (const VerifyError& failure) {
        recover_write(address, value, failure);
    }
}
void WriteGuard::settle() {
    while (!unsettled_.empty()) {
        auto [address, owed] = *unsettled_.begin();
        unsettled_.erase(unsettled_.begin());
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - owed.written);
        if (!redirected(redirects_.at(address), owed.value, unsigned(std::min<long long>(elapsed.count(), 1500))))
            recover_write(address, owed.value, unverified(address));
    }
}
void WriteGuard::bitfield(int32_t address, uint8_t mask, uint8_t value) {
    admit(address);
    auto current = ec_.read(address);
    write(address, static_cast<uint8_t>((current & ~mask) | (value & mask)));
}
void WriteGuard::apply(std::span<const EcWrite> writes) {
    for (const auto& w : writes) admit(w.address);
    for (const auto& w : writes) {
        if (w.mask == 255)
            write(w.address, w.value);
        else
            bitfield(w.address, w.mask, w.value);
    }
}
bool WriteGuard::display_mode(uint32_t dpmf, uint16_t device) {
    if (read_only_) throw std::runtime_error("EC diagnostic session is read-only");
    if (dpmf < 4) throw std::runtime_error("Display-mode byte address out of range");
    if (ec_.read_memory(dpmf - 2) != (device & 0xFF) || ec_.read_memory(dpmf - 1) != device >> 8)
        throw std::runtime_error("The GPU's device ID is not before the display-mode byte at " +
                                 config::hex_text(dpmf, 8) + "; nothing written");
    auto mode = ec_.read_memory(dpmf);
    if (mode == 4) return false;
    if (mode != 3)
        throw std::runtime_error("Display-mode byte reads " + std::to_string(mode) +
                                 ", not 3 (hybrid); nothing written");
    ec_.write_memory(dpmf, 4);
    if (auto now = ec_.read_memory(dpmf); now != 4)
        throw std::runtime_error("Display-mode byte reads " + std::to_string(now) + " after writing 4");
    return true;
}
bool WriteGuard::backlight_to_gpu(const std::function<void()>& bios) {
    if (read_only_) throw std::runtime_error("EC diagnostic session is read-only");
    using namespace ec_backlight;
    auto current = ec_.read(address);
    if (!(current & bit)) return false;
    if (bios)
        bios();
    else
        ec_.write(address, current & ~bit);
    if (ec_.read(address) & bit)
        throw std::runtime_error("The EC's backlight source bit (0x456 bit 5) is still set after clearing it");
    return true;
}
void WriteGuard::button_light_hold(bool on) {
    if (read_only_) throw std::runtime_error("EC diagnostic session is read-only");
    constexpr auto address = mech::button_light_hold::address;
    constexpr auto bit = mech::button_light_hold::bit;
    auto current = ec_.read(address);
    if (bool(current & bit) == on) return;
    ec_.write(address, on ? current | bit : current & ~bit);
    if (bool(ec_.read(address) & bit) != on)
        throw std::runtime_error("The EC did not keep the button light hold bit (0x72B bit 2)");
}
config::Limit control_limit(const config::MachineProfile& p, const std::string& key) {
    if (auto i = p.limits.find(key); i != p.limits.end()) return i->second;
    // Controller per-key fallbacks, not UniversalDefaults' whole-map semantics.
    if (key == "cpuTempLimit") return {80, p.cpu_direct() ? 120 : 95, p.cpu_encoding(), p.tj_max(), {}};
    static const auto defaults = [] {
        config::MachineProfile p;
        config::apply_universal_defaults(p);
        return p;
    }();
    return defaults.limits.at(key);
}
ControlLimits control_limits(const config::MachineProfile& p) {
    return {control_limit(p, "PL1"),          control_limit(p, "PL2"), control_limit(p, "PL4"),
            control_limit(p, "cpuTempLimit"), control_limit(p, "TGP"), control_limit(p, "dynamicBoost")};
}
std::vector<EcWrite> cpu_writes(const config::MachineProfile& p, const config::CpuSettings& c) {
    using namespace config::encoding;
    within(p, "PL1", c.pl1);
    within(p, "PL2", c.pl2);
    within(p, "PL4", c.pl4);
    within(p, "cpuTempLimit", c.temp_limit);
    if (control_limit(p, "PL1").encoding != "direct" || control_limit(p, "PL2").encoding != "direct" ||
        (control_limit(p, "PL4").encoding != "direct" && control_limit(p, "PL4").encoding != "double"))
        throw std::out_of_range("CPU request cannot be represented by model encoding");
    auto raw_pl4 = pl4(c.pl4, p.pl4_doubled());
    within(p, "PL4", decode_pl4(raw_pl4, p.pl4_doubled())); // A doubled register rounds an odd request down.
    return {{p.reg("PL1"), pl1(c.pl1)},
            {p.reg("PL2"), pl1(c.pl2)},
            {p.reg("PL4"), raw_pl4},
            {p.reg("cpuTempLimitWrite"), cpu_temperature(c.temp_limit, p.cpu_direct(), p.tj_max())}};
}
std::vector<EcWrite> gpu_writes(const config::MachineProfile& p, int tgp, bool dynamic_boost, int db,
                                std::optional<int> maximum) {
    auto l = control_limit(p, "TGP");
    if (tgp < l.min || tgp > maximum.value_or(l.max)) throw std::out_of_range("GPU TGP exceeds model range");
    if (l.encoding != "offset") throw std::out_of_range("GPU request cannot be encoded");
    uint8_t boost = 0;
    if (dynamic_boost) {
        within(p, "dynamicBoost", db);
        if (control_limit(p, "dynamicBoost").encoding != "direct")
            throw std::out_of_range("DB request cannot be encoded");
        boost = config::encoding::dynamic_boost(db);
    }
    return {
        {p.reg("tgpDbCtrl"), static_cast<uint8_t>(dynamic_boost ? 7 : 5), p.bitfields.at("dynamicBoostEn").get_mask()},
        {p.reg("tgp"), config::encoding::tgp(tgp, p.tgp_offset())},
        {p.reg("dbTotalPower"), static_cast<uint8_t>(dynamic_boost ? 255 : 0)},
        {p.reg("dbMaxTgp"), boost}};
}
EcWrite fan_boost_write(const config::MachineProfile& p, bool enabled) {
    auto mask = p.bitfields.at("fanBoost").get_mask();
    return {p.reg("fanControlMode"), static_cast<uint8_t>(enabled ? mask : 0), mask};
}
std::vector<EcWrite> charge_hold_writes(int minutes) {
    using namespace charge_hold;
    if (minutes < 0 || minutes > 0xFFFF) throw std::out_of_range("Charge hold minutes cannot be encoded");
    if (!minutes) return {{timer + 1, 0}, {timer, 0}};
    // The target goes first: with minutes left and no target the EC uses 30 %, and would discharge to it.
    return {{target, 100}, {timer, static_cast<uint8_t>(minutes >> 8)}, {timer + 1, static_cast<uint8_t>(minutes)}};
}
std::vector<EcWrite> fan_curve_writes(const config::MachineProfile& p, const config::Curve& cpu,
                                      const std::optional<config::Curve>& gpu, bool enabled, uint8_t latch_mask) {
    const auto& ft = p.fan_table;
    if (ft.format != "RamFan1") throw std::runtime_error("Fan table format is not RamFan1");
    if (latch_mask != 4 && latch_mask != 255)
        throw std::runtime_error("Fan latch requires a qualified shared-bit or whole-byte mask");
    // "fanCurveEnable" is the OEM's independent-fans bit. Without a GPU curve it stays clear: the XMG EVO's EC 2.16
    // then stops the second fan, where clear makes that fan copy the first.
    auto enable_mask = p.bitfields.at("fanCurveEnable").get_mask();
    std::vector<EcWrite> writes{
        {p.reg("fanCurveEnable"), static_cast<uint8_t>(enabled && ft.has_gpu ? enable_mask : 0), enable_mask},
        {0x7C6, 0, latch_mask}};
    auto curve = [&](const config::Curve& c, const std::string& up, const std::string& down, const std::string& duty) {
        auto n = c.temp_up.size();
        if (n == 0 || n > static_cast<size_t>(std::max(0, ft.entries)) || c.duty.size() != n)
            throw std::runtime_error("Invalid fan active-entry/duty count");
        for (size_t i = 0; i < n; ++i) {
            within(p, "fanTemp", c.temp_up[i]);
            within(p, "fanDuty", c.duty[i]);
            if (c.temp_up[i] < 0 || c.temp_up[i] > 253 || c.duty[i] < 0 || c.duty[i] > 200)
                throw std::out_of_range("Fan point cannot be represented");
        }
        if (ft.padding_temp < 0 || ft.padding_temp > 255) throw std::out_of_range("Fan padding must fit a byte");
        auto append = [&](const std::string& base, int index, int value) {
            writes.push_back({config::hex(base) + index, static_cast<uint8_t>(value)});
        };
        int active = static_cast<int>(n);
        for (int i = 0; i < ft.entries; ++i) append(up, i, i < active ? c.temp_up[i] : ft.padding_temp);
        // Recompute hysteresis; never trust saved/stale tempDown or write its index zero.
        for (int i = 1; i < active; ++i) append(down, i, std::max(0, c.temp_up[i - 1] - 4));
        if (active < ft.entries)
            append(down, active, std::min(255, (active > 1 ? std::max(0, c.temp_up[n - 2] - 4) : 0) + 4));
        for (int i = active + 1; i < ft.entries; ++i) append(down, i, ft.padding_temp);
        append(duty, 0, 0); // Required EC marker, regardless of supplied duty[0].
        int last = std::max(2, c.duty.back() / 2 * 2);
        for (int i = 1; i < ft.entries; ++i) append(duty, i, i < active ? std::max(2, c.duty[i] / 2 * 2) : last);
    };
    curve(cpu, ft.cpu_up, ft.cpu_down, ft.cpu_duty);
    // Without a GPU curve the GPU rows repeat the CPU's. Firmware still reads them (for the shared duty, and that
    // EC 2.16 for the second fan at the lowest level), so they must not keep another program's values or zeros.
    if (!ft.has_gpu)
        curve(cpu, ft.gpu_up, ft.gpu_down, ft.gpu_duty);
    else if (gpu)
        curve(*gpu, ft.gpu_up, ft.gpu_down, ft.gpu_duty);
    writes.push_back({0x7C6, 4, latch_mask});
    return writes;
}
}
