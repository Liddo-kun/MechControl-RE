# Architecture and ownership

`src/ui.cpp` is the production Win32 application. The UI owns controls, tray state and
presentation. `fan_chart.*` draws the fan curves and Link Fans status with GDI+, which is
delay-loaded on the first draw. `theme.*` holds the light and dark palettes, chosen by
Windows' app mode (system colors under high contrast), and draws the native controls in
them: buttons, check boxes and trackbars through custom draw, the tabs, up-down arrows and
edit frames through small subclasses, and Windows' own dark theme classes for scroll bars,
drop-down lists and tooltips. Menus and message boxes stay as Windows draws them.
`page.*` is the page code of every tab, the V/F Curve tab included: a pass lays a page out as cards
with painted texts and native controls, moving only controls that are not already in place and
reusing the heights of wrapped texts the last pass measured; scrolling moves the painted bits and
the controls together, and a repaint of a few parts far apart paints each part alone.
`ControlWorker` (`worker.*`) owns a serialized command queue,
controller and monitor on one `std::jthread`. Besides its one-second timer it arms a second, one-shot
timer only while the About tab (system information) is shown, for the smoothed input power: it reads two EC bytes just after
each of the EC's 100 ms updates. `Delivery` posts owned results to
the UI; it is detached before destruction. Shutdown stops producers and joins
the worker. Synchronous driver, WMI, NVIDIA and HID calls must return before
shutdown finishes; there is no guaranteed cancellation timeout.

Blocking NVIDIA, HID and WMI calls run on a helper thread while the worker waits; EC access
never leaves the worker. During the wait the worker runs only `Controller::wait_tick` and the
lifecycle notifications. `wait_tick` watches the EC bypass and activation, samples the thermal
failsafe (a new trip, or an EC re-activation while tripped, writes the EC holds at once; the
driver half and its verification follow when the driver is free), runs the lighting idle timer
and reads telemetry. Everything else waits for the next ordinary tick: the resume settle, hold
re-verification, slot re-apply after EC recovery, the delayed GPU check and linked fans. Other
commands stay queued.

Controlling startup acquires `Global\MechControl` before log or hardware access.
The optional named-pipe server submits to the same worker. It is compiled out by
default. `--diagnose <file>` is a separate write-free, mutex-exempt EC path, not
a controller. Its report and log session carry the EC's RAM from `0x300` up. So does
the first session of a log, read before the first write, because retention keeps that
session and the log is what users send. With an NVIDIA adapter the report then gets an
`nvidia` section (`nv::diagnostic`): the GPU BIOS limits where the parser knows the
table, the driver's policy tables as returned, power and current limits, telemetry,
DLPPC, the temperature target and the V/F curve (`vf::diagnostic`: the VFE packets the
tuner's model reads, the driver's curve points and the tab's stored fit, so a GPU the
tuner does not fit can be studied away from it). Each reading stands alone, so a refused one is an
error entry beside the others.
The laptop power budget is left out, because that read calls driver internals found by
signature. The report is written before these driver calls and again after them.

`configuration` contains the pinned JSON parser, profile detection and stores.
Detection preserves baseboard-pattern precedence, CPU-vendor filtering, direct
then shifted project IDs, filename fallback and manual selection. Runtime models
live in the one `Profiles/MECHREVO` tree. Device capabilities, encodings and limits
come from that model and runtime validation, not assumptions about this host.
Limits the EC reports (ECSpec) replace the profile's, and startup validation disables
a feature whose registers read outside their sane range.
A `fanCurveLatch` bitfield selects read-modify-write of the `0x7C6` latch, and
`modePresets` limits which EC presets are exposed; the one at `0x7A7` is named Turbo where
support byte 6 reports RamFan1p5, as the OEM service reads it, and Battery Saver elsewhere.
X6FR5xxY uses both: firmware
`XxFR5xxx_Pro_14.810` shares other bits in `0x7C6`, and its `0x7A7` preset is 145 W,
not Battery Saver. IDY_7Y uses `fanCurveLatch` because Intel EC 77.0 treats `0x7C6`
bit 6 as a power-button request. Other profiles write the whole byte.

EC init is the same on every model except where a profile says the firmware differs.
`GMxZGxx.json` does: its EC never acknowledges activation (`activationAck` false), and it
has operating modes that the BIOS starts in Office (`operatingMode`), so init selects the
highest one and leaves performance and temperatures to the power limits and fan curves. Init
turns NVIDIA Whisper Mode off on every model (bits 6:5 of `0x7C5`); bit 6 is a request
some firmware clears, so the guard does not expect it to read back.

`ec.*` and `ec_session.*` own the OEM transport, activation and central WriteGuard.
The guard admits one fixed set of addresses on every model, plus the EC bypass
register of a profile that declares it. The CPU temperature limit reads back at another
address, 450 ms or more after the write. A slot load leaves that verification owed
(`WriteGuard::deferred`), runs its GPU step in that time and then verifies
(`settle`), on the same schedule and with the same recovery as a direct write.
`controller*` coordinates power, fans, presets and partial outcomes. Each command in
`ControlCommand` has one `run()` handler; `execute` adds the shared thermal check, failure
text and partial-application accounting. Its `traits()` entry beside the command structs
tells the worker whether it is a lifecycle notification (allowed during the wait for a
blocking device operation), whether its result reaches the UI, which tabs it makes stale
and whether it changes the slot catalogue. `controller_status.cpp` builds the UI
presentation and status JSON. `cli_commands.cpp` turns `mcctl` arguments into the same
typed commands and formats the replies; it is always built because the worker runs
`CliCommand`, while the pipe server and `mcctl` stay optional. Thermal
enforcement runs before linked fans and telemetry. Held actions constrain later
writes, and acquisitions during waits win. `thermal.*` persists existing Stage
2/Held obligations; startup combines committed and pending settings. An enabled
Reset requires a fresh valid below-trigger reading/mean. Hardware request readback
is not proof of physical watts or cooling. Recovery deliberately retains known
actions in damaged records that the C# app's reader can lose.

The activation check (the 30 s watchdog, resume, and 3 s after a power-source change) also
reads `0x727` bit 6 (`CUME`). The EC clears it on battery, sets it again on replug and
meanwhile ignores the fan table (`Controller::watch_custom`). EC init sets it only with the
adapter present (`0x490` bit 0), so a start or resume on battery leaves it to the EC; the
check sets it when the adapter is present and the bit is still clear. While it is clear, Link
Fans stops its temperature reads and periodic table writes, and the Fan Control tab and `mcctl
status` say so. Explicit applies, slot loads and defaults still write the table, which the EC
keeps. When the bit is set again, the slot is re-applied as after EC recovery.

The EC power-limit bypass (0x780=0xA2, benchmark mode) is offered only where the
profile declares it and the live EC version is one the image was checked against.
Controls withheld because a model or its firmware is unverified (this bypass, the
NVIDIA unlock, features disabled by startup validation) stay visible but greyed, with
the reason and a link that opens a GitHub issue prefilled with it and the model.
Controls that cannot work on the hardware are hidden instead. The NVIDIA unlock, DLPPC,
current limits, live table and driver readings are shown only with an NVIDIA GPU from
RTX 40 on, decided at startup from the adapter's PCI device ID without waking the driver.
The GPU temperature target is shown on any NVIDIA GPU whose driver reports an adjustable
client thermal policy.
The bypass is never saved, and the controller clears it on turn-off, sleep, display off,
AC loss, a thermal trip, EC reinitialization, exit and a leftover value at startup;
while a clear is pending, other EC writes are refused. The liquid cooler connection
flag (0x7C7 bit 1) is saved in profile slots like the other live settings, written
bit-only and reapplied after resume and EC recovery. `mcctl` changes neither
persistently.

The battery charge limit is an application setting in `settings.json`, not part of a
slot. The EC's own percentage limit works on few models, so `Controller::charge_limit`
uses its timed charge hold (0x7F4-0x7F6, target always 100): every 30 s it arms a
week-long hold once the charge reaches the limit on the adapter, and ends it five points
below. Losing the adapter ends it at once, so no hold is left armed on battery. The hold
stays in the EC while the app is not running. No profile enables this. Reads of the EC's
charge-voltage variables recognize the firmware family, and each run's first hold is a
two-minute one that the EC must count down before it is trusted. Firmware that predates the GPU
module ID (`0x7D2` = 0 with a GPU in `0x456` bit 7) is known to lack the hold: it is refused before
those checks and the Battery page has no Charge Limit section. Elsewhere an unavailable limit
is greyed with its reason. Where those variables are recognized, the Battery page
shows them and says what the battery modes do to the charge voltage. The About tab shows the
EC's record of the last power-off.

AC auto boot (`0x726` bit 3: the EC powers the machine on when a power source is attached) is
an application setting too. No EC byte announces it, so `EcSession` offers it only on
baseboards that `Profiles/boards.json` lists, which are the Linux drivers' board lists plus
firmware read for this project. Other boards get no section on the Battery page and no write.
The bit is written masked and read back. The check box shows the EC's bit; the saved setting
only sets a lost bit again at startup and after EC re-activation, and never clears one.

The CPU core voltage offset is neither an EC register nor a saved setting: the BIOS copies
it at boot from the OEM UEFI variable, which is its only record (`VoltageOffset` in
`peripherals.*`, which also describes the fields and what qualifies a BIOS).
The controller reads the variable at startup, writes it only on the control's own Apply,
and at startup answers a recovery request the BIOS left there by storing 0.

`nvidia_*` owns NVAPI, ROM parsing and verified override records. Originals are
shared at `%ProgramData%/MechControl/NvidiaOverrides/originals.txt`; they are not
per-release settings and must not be replaced by an old backup during rollback.
The unlock sets each current policy's default and maximum to its ceiling, because
621+ drivers load the default as both the maximum and the starting current. After
a GPU start, rails still at the ceiling go back to the slot's or stock values, and
the delayed GPU check reapplies currents a driver reload reset. Overrides staged
by older releases (maximum only) are replaced for the next GPU start. NVML is opened
and closed around each reading, because its handles crash when used after a GPU reset
(a driver reset on waking from Modern Standby, a GPU restart or a driver install).
The GPU temperature target is the driver's client thermal policy (`Api::temp_target`), the
interface the OEM app uses; the GPU BIOS sets its range and the EC is not involved. It is
saved per slot (`tempTargetC`; null leaves the driver's value) and restored by the delayed
GPU check after a driver reload. Power Apply and mcctl refuse a value outside the driver's
range before any write; a slot's is logged and skipped like a peripheral failure. DLPPC
and the target need only NVAPI, so without `nv::Power` (an older GPU or unsupported BIOS
limits) the controller uses a plain `nv::Api`; `nv::Power` replaces it when it opens.
Status reads the target only while it is unknown, and never from a sleeping GPU.
While the About tab is shown, each one-second sample on an RTX 50 GPU also reads the
temperatures the driver's thermal channels hide (`Api::hidden_temps`: hotspot, GPU average,
hottest and coolest memory site, GPU_CH0-3, SYS_TSENSE) in one NVAPI register-read request, as
mVolt+ does (`re/notes/nvidia_hidden_temps.md`). It skips a sleeping GPU and writes nothing.
`vf_curve.*` (in `ec`) applies a V/F curve: the VFE equation control records that differ from
stock, one client offset per graphics point and, where the curve has one, the memory offset on
every programmable memory point (in the same offsets write), with every check before the first write. The
stock records are kept per GPU, VBIOS, driver and equation list at
`%ProgramData%/MechControl/VfCurve`. A GPU restart puts the driver's equations back to stock and
every offset to 0 (measured), so a curve must be applied again after one. The tuner
(`vf_model.cpp`, `vf_tuner.*`, also in `ec`) is Jon's VFCURVE tool in C++: it finds the clock
equation, the lines of its fast and slow curves and its corrections on the running chip and turns
a tune into such a curve. The switch between the two curves is never written: the clock is the
slow curve below the switch voltage, and the GPU keeps the slow curve at every voltage as its
second curve, which its clock follows at low voltage (measured on an RTX 5090 Laptop GPU), so the
slow curve's lines have cards of their own and Floor and Ceiling are written to both curves'
equations. The worker runs it through two commands: `VfRead` reads the driver's equations and
curve (and with `open` builds the tuner), and `VfApply` writes a curve, or stock without one,
then reads back. Before any curve is written in a run, the first GPU status reads the offsets
once (the status bar's notice), and an opening `VfRead` keeps the curve it finds on the GPU
(`vf::current`, with a tune from its offsets) for a slot Save, which nothing writes. The V/F Curve tab is offered on any NVIDIA GPU and is created on its first
selection (`vf_tab.*` on the shared page code, with `vf_chart.*` drawing the curve in GDI+ and
`vf_numbers.*` painting the read-only tables of every equation number), so nothing of it runs before then.
Like the other tabs, it follows the window's size only while it is shown. A card under its buttons
says what the tab is for until its Hide link is clicked (`vfIntroShown` in `settings.json`; the
controller only stores it). It reads the driver
only when opened, on Read and after a write, and the timer that works out its slider bars stops
while the window is hidden. A slider step paints the chart and the changed texts before the next
mouse move is taken: Windows paints only when no input waits, and in a fast drag the next move
always does. The chart keeps its bitmap for half a second after its last repaint. Import and
Export use the VFCURVE `vfe-tune.json` file; the tuner
refuses a tune of another version or with other cards instead of converting it; a card the tune
does not name is at 0. After a write that
changed equations the driver serves a slower fallback curve for a few seconds, so the tab reads
once more 5 s later and compares that with the calculation. Where the calculation equals the
driver's curve at under 90% of its points (`Tuner::refusal`; such a stored fit is found again at
each opening, since one found on a warm or loaded GPU can be wrong), the tab writes only offsets, which
the driver adds to its own clock: Apply is off for a tune that changes equations, `Tuner::compile`
refuses one, and the chart adds the driver's curve from the last read.
A slot keeps a curve as `gpu.vfCurve`: the compiled curve (`vf::to_json`) and the tune it came
from (the tab's sliders, offsets, floor, ceiling and removed corrections; what the chart shows goes
only into an exported file). Null leaves the GPU's curve alone, like `tempTargetC`. The
controller remembers the curve it last wrote, from `VfApply` (stock as a curve without records) or
a slot, with its tune. Save stores that, or keeps the slot's own when this run wrote none. Slot
load, and the delayed GPU check after a GPU restart or driver reload, write it through
`vf::apply` alone, which writes nothing when the curve is already there; the tuner is never built
for them. A curve that cannot apply is logged and skipped like the temperature target. `VfRead`
returns the remembered tune, which the tab shows when it opens and after a slot load.
`gpu_keepawake.*` is the opt-in GPU keep-awake (`gpuKeepAwake` in `settings.json`; the controller
only stores it). It runs on the UI thread from the window's display, suspend, display-change and
timer messages, because it must not share the worker's waits. While the screen is off, the PC is
awake and the NVIDIA adapter drives the active internal panel (checked at screen-off through
`optimus::panel_adapter`, which also finds the panel after an Advanced Optimus live switch; not in
hybrid mode), it does a 1x1 Direct3D clear and read-back every 3 s for the first minute, so
that Windows does not power the GPU down while a quick return is likely; held longer, the wake fails
in another way. Before each tick it reads the GPU's power state from the PnP record and stops
for the rest of that screen-off period if the GPU is not in D0 or the app was frozen. While it holds
the GPU it also watches Kernel-Power event 566 (going to sleep) and stops on it, since Modern Standby
sends no suspend broadcast. The fault is waking a GPU that has just powered down, so it uses Direct3D
only, the path reported safe, and the NVIDIA reads elsewhere skip a GPU outside D0. Direct3D and the
event log API are delay-loaded.
`dgpu.*` and `controller_dgpu.cpp` are Fully disconnect dGPU on the Power tab (the OEM app's iGPU Power Saving
Mode), the BIOS's own eject of the NVIDIA GPU, offered on machines with an NVIDIA GPU whose BIOS reports support
(verified live only on X6AR55xY). A slot keeps the choice as `disconnectDgpu`; false reconnects. The
BIOS ejects only a sleeping GPU, so the one-second tick waits for D3 without a time limit, and refuses while
the GPU drives a display. The live NVIDIA readings go on: the GPU sleeps between them (measured with Advanced
Optimus on). While the GPU is gone its driver connections are parked and slots write only the EC limits; a manual
reconnect applies the active slot again. A slot that reconnects does so before its GPU plan. With Advanced Optimus
on, NVIDIA's display service is stopped for the reconnect, as for a GPU restart. The BIOS connects the GPU at every
Windows start.
`optimus.*` and `controller_optimus.cpp` are two independent opt-in settings on the Display tab for boards whose BIOS
lacks them (re/notes/advanced_optimus.md), checked at startup only where an NVIDIA GPU is present.
The profile's `advancedOptimus` only records known panel firmware words.
- The G-SYNC key (`gsyncKey`) needs readable host bridge, GPU and panel IDs and a panel EDID that
  declares adaptive sync, not the display switch. An EDID 1.4 variable refresh range (continuous
  frequency, "range limits only") also qualifies, with a warning (`edidRange`) under the box. It writes `RMemNBSItable` in the NVIDIA driver key
  (off deletes it). Its panel firmware word is read from the panel (DPCD `0x40A`, through NVIDIA's
  DisplayPort AUX call) once a run while the NVIDIA GPU drives it: at startup, at turn-on, or on the
  UI's `PanelOnNvidia` after a switch. A word that differs from the profile's is saved
  (`panelFirmware` in `settings.json`) and rewrites the key for the next Windows start. It removes the driver's "G-SYNC test mode" text only with `nv::display_entry`, one
  more `romOverride` record beside the unlock's (`nv::Power::display_entry`); `nv::Bios::parse` allows
  the byte sum that record breaks. Without NVIDIA overrides the key goes alone.
- Advanced Optimus (`advancedOptimus`) parses the DSDT and SSDTs under `HKLM\HARDWARE\ACPI` and needs
  the switch's SSDT, the Uniwill driver's memory methods, a DPMF byte in system memory and the GPU's PCI
  device ID in the two bytes before it. It sets DPMF 3 -> 4 (`WriteGuard::display_mode`, read back) at startup and after a
  resume that reset it. Without the switch's SSDT and with the NVIDIA GPU on the panel (a BIOS's
  dGPU-only mode) the box stays, unavailable, and asks for MSHybrid.
- The display entry is staged while either setting is on, because the driver's switch to the NVIDIA
  GPU has failed without it, and removed when both are off.

The driver reads all of this only when it starts. A GPU restart while Windows runs has left the screen
black, so the check boxes only write the registry for the next Windows start, after a change that
wrote something `configure_gpu` refuses the NVIDIA limits' GPU restart until then, and the resume
path only rewrites the byte. Startup restarts the GPU through `nv::restart_device` once when it changed the
key, entry or byte, and the delayed GPU check restores what that resets. NVIDIA's display service
(`NVDisplay.ContainerLocalSystem`), which carries out the driver's saved display mode, is stopped before
that restart and started again from `tick` 10 s later: running through the restart, it has broken the
switch that follows. After a live switch
the driver reports the panel as external DisplayPort, so the panel is found by its EDID IDs. After a
switch back to the integrated GPU the panel can keep showing the frame it stored in self-refresh, so the
UI, 2 s after the move, clears the panel's self-refresh enable bit (DPCD `0x170` bit 0) when the panel
reports that state (`optimus::release_self_refresh`, through Intel's IGCL or AMD's ADL, which reach the
panel only while that GPU has it), then changes the refresh rate and sets it back for a full mode set. While
DPMF reads 4, NVIDIA's display service sends Windows' brightness where the BIOS's `NvWmiBrightness`
method says, and these BIOSes say the EC, whose backlight the panel ignores in HDR. So
`backlight_start`, at startup after the byte, writes the service's override `brSource` = 3 (deleted
again in any other mode): the NVIDIA driver then sets the brightness itself, over the GPU's backlight
line in SDR and in the picture in HDR, and the brightness keys work on both GPUs. The service reads
the override only when it starts, so where no GPU restart follows it is stopped and started again
from `tick`. The GPU's backlight line reaches the panel only while the EC's source bit `BLSC` (`0x456`
bit 5) is clear; the driver's switch never touches that bit and the EC keeps it through restarts and
power-offs, so `backlight_start` clears it in every mode, through the BIOS's method (source 0) where
the switch's table is loaded and in dGPU-only mode with `WriteGuard::backlight_to_gpu`'s bit write.
With the NVIDIA GPU on the panel Windows has the brightness keys but no slider of its own.
`update.*` is the update notice on the About tab; it only reports a newer release and never downloads
anything. With the daily check on (`checkForUpdates` in `settings.json`, on by default; the controller
only stores it) a UI timer asks a minute after start, then a day after each check; a failed check is
only logged. Check now asks at once. Each check is one HTTPS GET of GitHub's latest-release API on a
detached thread through WinHTTP (delay-loaded, with 15 s timeouts). The thread posts the tag through
`Delivery`, which drops a reply that comes after shutdown, so nothing waits for it. The UI compares
the tag with `MECHCONTROL_VERSION` from CMake and, for an automatic check, shows a tray balloon once
per newer version. Clicking the balloon opens the About tab. Pre-release tags never match.
`perf_key.*` listens for four WMI events. With activation set, the performance key raises `0xB0`
(`AcpiTest_EventULong`) instead of changing a mode, as for the OEM service, which cycles its modes on it.
A detached thread waits without polling and posts each press through `Delivery`.
The UI loads the next saved slot of 3, 4 and 5 after the selected one, through the same preflight as a
click, and shows a tray balloon as it starts. A performance key press while an operation runs is dropped.
The keyboard brightness keys (`0xB1` down, `0xB2` up, `0xB9` cycle) instead queue a step on the worker.
`Lighting` steps a HID keyboard through 10, 25, 50 and 100, saves the new intent and counts the press as idle-timer activity.
It leaves keyboards driven by the EC alone.
`button_light.*` sets the performance button's color, which the BIOS derives from the EC's mode and no
register holds. It is offered where the DSDT's handler for ACPI event `0x90` reads the mode bits for
this customer ID; there is no model list. A mode change raises event `0x88` (power policy) and 150 ms
later `0x90` (light only). `show` starts a change with Custom selected, follows the EC's event queue
(`0xD8`-`0xDE`) until `0x88` has gone out, and selects the wanted mode for about 8 ms around `0x90`. It
then holds the color through `0x72B` bit 2, which stops `0x90` on fan boost and mode changes; exit
releases it. On battery the EC keeps Custom off, so `show` swaps only the mode bits around `0x90`, never
sets Custom, and gives the EC's own mode's color where Custom's is asked for. It runs on the worker for
about 0.2 s at raised priority with a high-resolution timer.
With `linkButtonColor` on (a setting, off by default), `refresh_button` gives slots 3, 4 and 5 the
Office, Gaming and Turbo colors and everything else Custom's. It runs from `tick`, which also repeats
it after resume, 3 s after the display comes back on (the BIOS resets the light then, and a short
Modern Standby sends no resume) and after the slot is re-applied, tries up to five times when Windows ran it late or
the EC was busy, and rewrites the CPU limits if the EC took the shown mode's. The box above the profile buttons is hidden
where the light is not offered. `button_light::colors` reads the colors painted over the
three profile buttons from the same DSDT method, which sets three pins for each mode: blue, green and red
on both boards seen. Where the method has another form, the light is offered without them.
`peripherals.*`, `cooler.*` and `ble.*` own HID lighting and BLE operations. The keyboard is the
first usage-1 ITE controller that is not one of the OEM app's light-bar products, some of which
also report usage 1. A single-zone RGB
keyboard has no HID controller; where EC support byte 2 reports one, its zone is written through
the EC instead. Before lighting it the app turns on China mode, which lets the host set the
color, if the EC has not yet done so on an Fn key. What the EC holds replaces the saved intent before that is shown, captured
into a slot, or restored after the idle timer or sleep. A HID keyboard and light bar are also restored after the
display comes back on, because a short Modern Standby sends no resume. A per-key ITE 8291 keyboard
(`048D:CE00` revision 0.03) is one zone too: every key gets the zone's color. So is a four-zone
keyboard (usage page `0xFF12`): each of its zones gets the color. A light bar
that EC support byte 1 reports and no HID controller has is written through the EC as well;
the EC forgets it at shutdown and EC init starts its rainbow animation, so the saved intent
is written again at startup and after a re-initialization. Local dimming is not offered, read
or written where the internal panel's EDID names it OLED (DisplayID 2.x Display Parameters
block); no other check tells a Mini-LED panel apart. It is the BIOS's panel-line command alone
(WMI `0x0E`/`0x0D`); the line cannot be read, so the box and a captured slot show what this run
last set. Queue
acceptance is not completed cooler Apply or saved state. Unlocked GPU power writes
qualify and maintain the live F7 laptop budget, which can fall below the VBIOS
maximum when Dynamic Boost is off. Independent usable GPU features survive
unsupported F7 data; unlocked power writes do not, except a thermal hold's minimum,
which is written without reading the budget.

Settings, five slots, peripheral state and logs live beside the executable.
Settings/slots use flushed temporary-file replacement; slot temporaries are not
authoritative. `settings.json.tmp` may contain thermal obligations. Lighting and
cooler saves retain direct, log-only failure behavior. UI outcomes distinguish
intent, applied, saved and partial results. There is no background migration.

`counters.*` publishes already observed RPM through PerfLib, without polling
hardware for consumers. Registration is explicit through `tools/counters.ps1`
in the source tree, or `counters.ps1` in the release package.
Static libraries are build boundaries, not independently deployed services.
See [build](build.md).
