# MechControl for Windows x64

MechControl replaces the OEM Control Center on Uniwill-built MECHREVO, XMG and
Eluktronics laptops. Project page: https://github.com/Liddo-kun/MechControl-RE

## Requirements

- Windows 10 version 2004 (build 19041) or later, or Windows 11 (x64).
- The OEM `UWACPIDriver`, which comes with the Control Center. It is not included.
- No .NET or Visual C++ runtime is needed.

Do not run the OEM Control Center services (`GCUService`, `GCUBridge`) or another
hardware control tool at the same time.

## Install

Extract the whole archive into a folder you can write to, and keep the `Profiles`
folder next to `MechControl.exe`. Run `MechControl.exe` and approve elevation. It
starts hidden in the notification area. Use the tray icon to show it. Closing the
window hides it; choose **Exit** in the tray menu to stop it. The window follows the
light or dark app mode chosen in Windows' color settings. Settings, the five
profile slots, lighting and cooler state and `mechcontrol.log` are kept next to the
executable.

The laptop's performance key loads the next saved profile of slots 3, 4 and 5, and the tray
tells which one. Empty slots are skipped. Where the EC does not pass the
key to Windows, it does nothing.

On laptops that send their keyboard brightness keys to Windows, MechControl sets the ITE keyboard
backlight to 10, 25, 50 or 100%: one key (usually **Fn+Space**) cycles up through them and then off, or two keys
(**Fn+F6** and **Fn+F7** on some models) go down and up. If no
color is set, the first press lights it white.

**Link Perf Mode Button Color**, above the profile buttons, gives the performance button the
color of the laptop maker's Office, Gaming or Turbo mode while Profile 3, 4 or 5 is loaded. Other
profiles keep its normal color. Power and fans do not change. It is experimental, off by default and
appears only where the BIOS controls this light. The colors, read from the BIOS, are shown over
those profiles. After sleep the color returns a few seconds later. On battery, where
the EC turns custom control off, the other profiles show the color of the mode the EC runs instead.

To start MechControl at logon, create a Task Scheduler task for the full executable
path that runs with highest privileges, has no execution time limit and is allowed
on battery. The project page has a PowerShell command for this.

## Update notice

The **About** tab, the first one the window opens on, shows the version, the system information
(on an RTX 50 GPU also the hotspot, memory and other temperatures the NVIDIA driver hides)
and links to the project's GitHub page and Discord server. **Sponsor** (GitHub Sponsors) and
**Ko-fi** take donations if you want to support the project. Once a day, starting a minute after MechControl starts, it asks GitHub
for the latest release. This is the only connection it makes to the internet. When a newer
version exists, the tray shows a notice once, and the About tab links to the release page.
MechControl never downloads or installs anything itself. To update, exit it from the tray and
extract the new archive over this folder. **Check now** asks at once. Clear **Check for updates
daily** to stop the daily check.

## Upgrading from the C# version (v1.6.0)

This version reads the settings and profile files that v1.6.0 writes. Exit the old
version from the tray, then either extract this archive over the old folder, or copy
`settings.json`, `userprofile_*.json`, `lighting_state.json` and
`liquid_cooler_state.json` into the new folder. If a scheduled task starts
MechControl, make sure it points at the new `MechControl.exe`. The old version's
`.dll` files are no longer used and can be deleted.

Files last saved by a C# release older than v1.6.0 may not carry over. A profile slot
with a failsafe trigger below 50 C does not load and has to be saved again, and a
thermal trip recorded in the older format is not restored.

## Fans on battery

On battery the EC turns custom CPU and fan control off and runs the fans itself, so custom
fan curves and Link Fans have no effect. The **Fan Control** tab says so. When the adapter is
plugged in again, the EC turns custom control back on and MechControl applies the profile again.

## Battery charge limit

**Battery > Charge Limit** stops charging at the level you choose and resumes five points
below it. It is offered where the EC firmware is recognized as having a charge hold. The
EC keeps charging blocked for up to a week while MechControl is not running, so the limit
holds while the laptop is off and plugged in. Unplugging the adapter lifts the block. The limit
is software-controlled, so in rare cases the battery will not charge while MechControl is
not running, such as when the laptop is put into deep sleep while plugged in, then
unplugged, allowed to drain, and plugged in again without being woken. A
laptop that was running on battery and is plugged in while it is off charges to full,
because nothing is running to stop it. One plugged in while asleep may do the same. Set the limit to
**Off** before you remove MechControl; otherwise charging stays blocked until that week
runs out.

## AC auto boot

**Battery > AC Auto Boot** makes the laptop start when the adapter is connected, or mains
power returns, while it is shut down. The section appears only on boards known to have this
EC function, listed in `Profiles/boards.json`. A USB-C charger must supply enough power for
the EC to count it, and the function is reported not to work together with USB PowerShare
(USB charging while the laptop is off). The check box shows the EC's current state, so it is
ticked if the OEM Control Center or Linux turned the function on. While it is on,
MechControl sets it again at startup if the EC has lost it. It is a setting of the machine,
not of a profile.

## GPU temperature target

**Power > GPU Temp Target** sets the temperature at which the NVIDIA driver starts lowering
GPU clocks, as the OEM Control Center does. The GPU's own BIOS sets the range, and laptops
usually allow only lowering it. It is saved with the profile; profiles saved before this
setting existed leave it as it is. The slider is hidden on GPUs whose driver offers no
adjustable target. On a laptop in hybrid mode it appears once the Power page has been shown
while the GPU was awake.

## Fully disconnect dGPU

**Power > Fully disconnect dGPU**, on machines whose BIOS offers it, disconnects the NVIDIA GPU: it is
powered off and disappears from Device Manager until you untick the box. The box takes effect when you
click it; save the profile to keep the choice, and a profile saved with it off reconnects the GPU.
Unticking it loads the active profile again, so save other changes first.

The GPU can only be disconnected while it is asleep. Apps that use it (game streaming hosts, overlays,
monitoring tools) and monitors connected to it keep it awake; MechControl waits, says so under the box,
and does not close anything. Windows always starts with the GPU connected, so a profile with the box
ticked disconnects it again after each start. Exiting MechControl leaves it disconnected; restarting
Windows brings it back.

## Display-off wake crash workaround

**Power > Display-off wake crash workaround (dGPU mode)** works around an NVIDIA driver fault
where the display may not come back (driver reset, black screen, sometimes a bluescreen) if
the GPU wakes just after Windows powered it down with the screen off. For the first minute
after the screen goes off, MechControl gives the GPU a tiny piece of Direct3D work every 3
seconds, so the GPU is still awake if you come straight back. Then it lets the GPU power
down, because a GPU held awake for many minutes fails at the wake too. It acts only while
the NVIDIA GPU drives the laptop screen directly (hybrid mode off) and stops when the PC
sleeps. It is off by default.

## CPU core voltage offset

**Power > Advanced > CPU core voltage offset** lowers the CPU core voltage by
up to 100 mV. It appears only where the BIOS takes this setting from the OEM Control Center
(known on GM5TG0O, BIOS N.1.07A05). The BIOS keeps the value, not a profile, and applies it
from the second restart after you change it. MechControl cannot read what the CPU applies;
check it with HWiNFO or ThrottleStop.

Too low a voltage makes the laptop crash or fail to start. If it does not start, hold
**Ctrl+B** while pressing the power button: the BIOS starts without the offset, and
MechControl resets the stored value to 0 at its next start. The BIOS setup option
**GCU - OverClock Recovery** asks for the same reset. Set the offset to 0 before you remove
MechControl, because the BIOS keeps applying it. The Control Center writes its own
profile's offset over this one, so its services must not start with Windows either.

## G-SYNC and Advanced Optimus

Two settings on the **Display** tab, both off by default and not supported by the
laptop makers. Tested on the E25 and A25, with Intel and AMD CPUs; other systems are unknown.
Nothing is flashed; both take effect at the next Windows restart.

**Unlock G-SYNC on the laptop screen** generates a G-SYNC key for this laptop and loads it, with a
GPU firmware entry, into the NVIDIA driver, which then treats the screen as a certified G-SYNC
display. Both live in the driver's registry key and stay across restarts. It appears with an NVIDIA
GPU and a screen that declares adaptive sync, and works while the NVIDIA GPU drives the screen.

**Unlock Advanced Optimus** unlocks the display switch the BIOS hides (BIOS in its MSHybrid mode), so
NVIDIA Control Panel's **Manage Display Mode** can move the screen between the integrated and NVIDIA GPUs
without a restart. The BIOS resets it at every start, so MechControl sets it again and restarts the
GPU, pausing NVIDIA's display service for about 10 seconds, so NVIDIA Control Panel may not open right
after sign-in. The screen goes black briefly when it changes GPU. Apps that hook into the display or
other programs, such as Apollo, Sunshine or ransomware shields, can make the switch fail. With it on,
MechControl makes NVIDIA's driver set the screen brightness, so the brightness keys work on both GPUs, in
SDR and in HDR. Windows shows no brightness slider while the NVIDIA GPU has the screen.

## V/F curve

The **V/F Curve** tab, shown with an NVIDIA GPU, edits the GPU's voltage-frequency curve
through the driver's own clock equations and per-point offsets.
**Apply to GPU** writes the curve and checks it against the driver's readback; **Restore
stock** puts NVIDIA's equations back and sets the tab's sliders to stock too. For a few seconds after each write the GPU runs a
slower fallback curve, so apply at idle, not in a game, and not while MSI Afterburner or
another tool changes the curve. **Import** and **Export** read and write the tune as a
`vfe-tune.json` file; a tune from an older version of the VFCURVE page, with numbers typed
into its tables, or made for other cards is refused. The tables at the bottom show every equation number and cannot be edited.
On a GPU whose curve the tab cannot calculate, only offsets can be applied: Afterburner Style
OC, point offsets and Memory OC work, Apply is off once a setting changes an equation, and the
chart adds the driver's curve as crosses.

The **Memory OC** slider, below Afterburner Style OC, sets the memory clock offset within the
driver's limits; Apply writes it with the point offsets, and Restore stock sets it to 0. It is
not shown when the driver lists no programmable memory point. A profile saved before Memory OC
leaves the GPU's memory offset as it is.

The profile bar's **Save** stores the curve last applied (or restored to stock) with the
tab's settings, but not what the chart shows; without one applied since MechControl started,
the profile keeps the curve it had. Loading the profile writes its curve without opening the
tab, and the tab then shows its settings. A GPU or driver restart returns the curve to stock; MechControl writes the
profile's curve again a few seconds after one it starts itself, after waking from sleep and
after a power-source change. A curve made for another GPU, VBIOS or driver is skipped with a
note in `mechcontrol.log` (make it again in the tab). Profiles saved without a curve leave
the GPU's as it is. **Remove from profile** takes the curve out of the loaded profile; it
writes nothing to the GPU. Beside the tab's status, "Profile has no V/F curve" or "Profile has
a different curve" says when the loaded profile does not hold the curve on the GPU, which is
what Save would store.

An overclock another tool left on the GPU (MSI Afterburner's offsets, for example) is
mentioned in amber in the status bar when MechControl first reads the GPU. Opened before any
curve was written, the tab shows those offsets and says so over the chart; **Save** then stores
that curve in the profile exactly as it is on the GPU, without Apply. A profile that has a
curve replaces another tool's offsets with its own and warns in the status bar: don't use
another overclocking tool with such a profile, because each writes over the other.

On a GPU whose clock is a slow curve below a switch voltage and a fast curve above it, each
curve's lines have their own cards, and **Native VF Curve**, Floor and Ceiling apply to both.
The GPU keeps the slow curve at every voltage as its second curve, drawn as small dots on the
chart. On an RTX 5090 Laptop GPU the clock at low voltage follows the second curve (measured),
so an overclock has to raise the slow curve too; the Afterburner Style OC offsets raise both
curves. Offsets that go
down are written before the equations and those that go up after them, so the curve never
runs above both the old and the new one during a write.

## Command line

The `-cli` archive includes `mcctl.exe`. From an elevated shell it reads and changes
CPU and GPU power, NVIDIA current limits and temperature target, fan boost, the EC power-limit bypass and
the liquid cooler flag on the running app. Run `mcctl help` for the commands. Changes apply immediately but
are not saved.

## Diagnostic report

`MechControl.exe --diagnose report.json` writes a read-only report of the model, EC
power limits, fan tables, sensors, the EC's memory and the settings the OEM software
keeps in the BIOS, then exits. With an NVIDIA GPU it
adds the driver's power and current limits, live readings and V/F curve data, which wakes the GPU if it
is asleep, and what the G-SYNC and Advanced Optimus checks see. It can run while MechControl is running. Attach it, or `mechcontrol.log`, when
reporting a problem with your model. The first session in the log records the EC's memory
too.

## Fan speed performance counters (optional)

MechControl can publish CPU and GPU fan RPM as Windows performance counters. This
needs a one-time registration from an elevated PowerShell in this folder. Exit
MechControl first, and use a new backup directory. Registration replaces the C#
version's counters if they were registered; the backup can restore them.

```powershell
./counters.ps1 -Action Install -Manifest ./MechControl-counters.man -BackupDirectory C:/Temp/counter-backup
# Start MechControl, then: Get-Counter '\MechControl\CPU Fan RPM','\MechControl\GPU Fan RPM'
# To remove the registration, exit MechControl and run:
./counters.ps1 -Action Remove -Manifest ./MechControl-counters.man -BackupDirectory C:/Temp/counter-backup
# Or, to restore the registration from before Install (including the C# version's counters):
./counters.ps1 -Action Rollback -Manifest ./MechControl-counters.man -BackupDirectory C:/Temp/counter-backup
```

Registration points at this folder. If you move the folder, remove the registration
first and register it again afterwards.
