#pragma once
#include "settings.h"
#include "win_handle.h"
#include <chrono>
#include <span>

namespace mech {
inline constexpr uint32_t ecReadIoctl = 0x9C40A488, ecWriteIoctl = 0x9C40A48C, ecSpecIoctl = 0x9C40A500;
// The Uniwill driver's byte access to physical memory (DSDT INOU.MMRB and MMWB). A read result above 0xFF is a failure.
inline constexpr uint32_t memReadIoctl = 0x9C40A490, memWriteIoctl = 0x9C40A498;
// The driver ABI is signed int32 addresses and uint32 output, not native long/pointers.
// Channel injection checks request words above the Windows wrapper without opening hardware.
class EcChannel {
public:
    virtual ~EcChannel() = default;
    virtual uint32_t ioctl(uint32_t code, std::span<const int32_t> input) = 0;
    virtual void reopen() = 0;
};
std::unique_ptr<EcChannel> open_ec_channel(const std::wstring& path, HANDLE stopping);
class WriteGuard;
class EcTransport {
public:
    EcTransport(std::unique_ptr<EcChannel> channel, std::function<void(const std::string&)> diagnostic = {});
    uint8_t read(int32_t address);
    uint32_t spec(int index);
    uint8_t read_memory(uint32_t address);

private:
    friend class WriteGuard;
    void write(int32_t address, uint8_t value);
    void write_memory(uint32_t address, uint8_t value);
    uint32_t retry(uint32_t code, std::span<const int32_t> input);
    std::unique_ptr<EcChannel> channel_;
    std::function<void(const std::string&)> diagnostic_;
};
class VerifyError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
struct EcWrite {
    int32_t address;
    uint8_t value;
    uint8_t mask = 255;
};
class WriteGuard {
public:
    WriteGuard(EcTransport&, const config::MachineProfile&, bool read_only, std::function<void(unsigned)> wait = {});
    void admit(int32_t address) const;
    bool verifies_same_address(int32_t address) const;
    void write(int32_t address, uint8_t value);
    void bitfield(int32_t address, uint8_t mask, uint8_t value);
    // Preflight every address before any write. A driver failure is still a partial apply.
    void apply(std::span<const EcWrite> writes);
    // A redirected write's readback follows the EC's polling cycle, 450 ms or more after the write. While this is
    // raised such a write returns unverified, so that the caller can use that time, and settle() then verifies it
    // on the same schedule, waiting only for what is left of it. A later write to the address replaces the
    // verification that is owed.
    bool deferred = false;
    void settle();
    // The only memory write the app makes: the BIOS's display-mode byte DPMF from 3 (hybrid) to 4 (Advanced Optimus,
    // optimus.h), only where the NVIDIA GPU's PCI device ID sits in the two bytes before it. Read back. Returns false,
    // writing nothing, when the byte already reads 4; throws on any other value.
    bool display_mode(uint32_t dpmf, uint16_t device);
    // Clears the EC's backlight source bit (ec_backlight) and reads it back: through bios, the BIOS's own method,
    // where given, else by writing that bit alone. Returns false, writing nothing, when the bit is already clear.
    bool backlight_to_gpu(const std::function<void()>& bios);
    // Sets or clears the EC's button light hold bit (button_light_hold) alone, and reads it back.
    void button_light_hold(bool on);
    std::function<bool()> recover;

private:
    void write_verify(int32_t address, uint8_t value);
    void recover_write(int32_t address, uint8_t value, const VerifyError& failure);
    bool redirected(const config::Redirect&, uint8_t value, unsigned elapsed);
    struct Unsettled {
        uint8_t value;
        std::chrono::steady_clock::time_point written;
    };
    std::map<int32_t, Unsettled> unsettled_;
    EcTransport& ec_;
    bool read_only_, recovering_ = false;
    std::set<int> allow_;
    std::map<int, config::Redirect> redirects_;
    std::function<void(unsigned)> wait_;
};
// Complete, model-range-checked EC groups. NVIDIA/thermal policy is the caller's responsibility.
// Raises a flag for the enclosing scope. A scope nested in another leaves the outer one raised.
struct Raised {
    bool& flag;
    bool outer;
    explicit Raised(bool& f) : flag(f), outer(f) { flag = true; }
    ~Raised() { flag = outer; }
};
config::Limit control_limit(const config::MachineProfile&, const std::string& key);
// Every control's limit, resolved once for the controller.
struct ControlLimits {
    config::Limit pl1, pl2, pl4, cpu_temperature, tgp, dynamic_boost;
};
ControlLimits control_limits(const config::MachineProfile&);
std::vector<EcWrite> cpu_writes(const config::MachineProfile&, const config::CpuSettings&);
std::vector<EcWrite> gpu_writes(const config::MachineProfile&, int tgp, bool dynamic_boost, int db,
                                std::optional<int> maximum = {});
EcWrite fan_boost_write(const config::MachineProfile&, bool enabled);
// The EC's timed charge hold (re/register_reference.md 11.6.1). While minutes are left the EC does not charge a
// battery at or below the target, and runs the machine from a battery above it. The only target written is 100,
// which no charge exceeds, so these writes can stop charging and never start a discharge.
namespace charge_hold {
inline constexpr int timer = 0x7F4, target = 0x7F6; // Minutes left: high byte, then low. The EC counts them down.
}
std::vector<EcWrite> charge_hold_writes(int minutes); // 0 ends the hold.
// AC auto boot (re/register_reference.md 11.6.2): with the bit set, the EC powers the machine on when a power source
// is attached. The rest of the byte is EC init's and the EC's own, so only this bit is ever written.
namespace ac_auto_boot {
inline constexpr int address = 0x726;
inline constexpr uint8_t bit = 8;
}
// The EC's backlight source, BLSC in the DSDT (re/notes/advanced_optimus.md): set, the EC drives the backlight from
// its own level instead of the GPU that has the panel. Only the display switch's ACPI table sets and clears it, and
// every board read that never used the switch has it clear. The app only clears it. The rest of the byte is the EC's.
namespace ec_backlight {
inline constexpr int address = 0x456;
inline constexpr uint8_t bit = 0x20;
}
// While set, a mode or fan boost change does not raise ACPI event 0x90, so the performance button's light stays as it
// is (button_light.h). The EC's own power-on reset sets it. The rest of the byte is the EC's.
namespace button_light_hold {
inline constexpr int address = 0x72B;
inline constexpr uint8_t bit = 4;
}
// The single-zone RGB keyboard the EC drives (re/register_reference.md 6.1). Where there is a logo instead, these
// same addresses are the profile's logo registers.
namespace ec_keyboard {
inline constexpr int support = 0x766, // Bit 2: the keyboard is there. Bit 5: China mode, the host may set its color.
    china_mode = 0x782,               // Bit 6: China mode too; the EC sets it with 0x766 bit 5.
    apply = 0x767,                    // Bit 5 applies the color; the EC clears it.
    color = 0x769,                    // Red, green and blue, 0-50 each.
    status = 0x78C;                   // Bits 7:5 level 0-4, bit 4 applies it, bit 1 backlight off.
}
// The light bar the EC drives where no HID controller does (re/register_reference.md 6.2).
namespace ec_light_bar {
inline constexpr int support = 0x765, // Bit 6: the machine has a light bar.
    control = 0x748,                  // Bit 2 off, bit 3 dark during sleep, bit 7 the EC's rainbow animation.
    color = 0x749;                    // Red, green and blue as PWM duty, 0-200 each.
}
// Curves contain active entries only, with raw 0..200 duty as in saved profiles.
// The caller qualifies latch_mask: 0x04 for shared-bit firmware, 0xFF for the
// reference whole-byte latch. There is deliberately no universal default.
std::vector<EcWrite> fan_curve_writes(const config::MachineProfile&, const config::Curve& cpu,
                                      const std::optional<config::Curve>& gpu, bool enabled, uint8_t latch_mask);
}
