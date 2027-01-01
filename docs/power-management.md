# Idle CPUs and CPU speed

## No tick on idle CPUs

A CPU that runs a task gets a timer interrupt every 10 ms. An idle one stops it and sets its timer for the
next deadline of a waiting task (`arm_idle_timer()` in `kern/main.cc`). If another sleeping CPU already
wakes for that deadline, it sleeps on, 20 s at most. `g_timer_ticks` follows the clock and no longer counts
interrupts, so any CPU that wakes catches up the ticks that have passed.

Anything that has to happen at a later time needs a deadline the idle timer knows: `note_task_deadline()`
for a task, `note_timer_deadline()` for the kernel itself. A value that only the tick handler compares is
noticed late on an idle machine.

A receive with `kIpcRecvLazy` has a timeout that sets no timer. Only the tick of a CPU that runs a task ends the
wait, so a service can look at the load periodically without waking an idle machine.

`BootInfo::idle_ticks` keeps the tick of the boot CPU on boards that sample their serial port from it.

## Idle states

| | Entered with | States come from |
|---|---|---|
| Intel | `MWAIT` | CPUID leaf 5 and a table per model (`hal/common/x86_idle.h`), otherwise `_CST` or `_LPI` |
| AMD and others | `MWAIT`, I/O port read | `_CST` or `_LPI`, through `cpu-power-drv` |
| Without `MONITOR` | `HLT` | |
| aarch64 | PSCI `CPU_SUSPEND` | `idle-states` in the device tree (`hal/common/psci.h`) |
| riscv64, ppc, ppc64, mips64 | `wfi`, or the power bit of the MSR on PowerPC, or `WAIT` | one state |
| sparc64 | Polls for the timer: UltraSPARC II has no instruction to wait | |

- **Choice:** the deepest state that pays off before the next timer, unless more than half of the recent sleeps
  on this CPU were shorter. A sleep in a shallower state than the timer allows is limited, and the CPU
  chooses again.
- **Waking without an interrupt:** `MWAIT` watches `PerCpu::need_resched`, so a CPU in such a state is woken
  by a write instead of an IPI.
- **Deep states on x86** need a local APIC timer that keeps running (ARAT) and an invariant cycle counter.
  Without them only `C1` or `HLT` is used by default.
- **aarch64:** states that every CPU lists. Those with `local-timer-stop` need an `always-on` timer. The HAL
  saves and restores the registers of a CPU that is powered down. A state the firmware refuses becomes `WFI`.

`/proc/cpuidle` lists the states and how often and how long each CPU used them:

```
state0 C1 latency_us=2 residency_us=2
state1 C2 latency_us=100 residency_us=300
cpu0 busy_us=48211 idle_us=18206144 brief_us=5120 wake=324 empty=12 C1=51/90ms C2=273/18116ms
```

`busy_us` and `idle_us` include the current sleep, so two reads give the load of each CPU. `brief_us` is the part of
`idle_us` from idle periods under 200 us that ended with a task to run. `empty` counts how often the CPU woke, looked
for a task and found none.

A driver adds a state by writing an `abi::IdleStateSpec` there (superuser).

Boot options on x86 (see `timekeeping.md` for the clock): `nomwait` uses `HLT` only, `mwait` uses `MWAIT` although CPUID does not list its states
(QEMU).

### Testing Atom C2 on x86_64

The experimental boot option `atom_c2` is for two logical CPUs on Intel family 6 model 0x1c.
It requires HPET timekeeping, a working LAPIC timer, an I/O APIC and two PIT interrupts
before CPU power setup. CPUID must advertise the MWAIT hint and interrupt break with
interrupts masked. Only the firmware C2 entry with hint 0x10 and 1 us latency qualifies.
The policy uses a 20 us exit latency and a 1 ms minimum residency to cover timer setup.

Channel 0 of the PIT backs up the earliest sleeping CPU deadline. IRQ0 wakes CPU 0 and
sends a wake IPI for a due CPU 1. Every return from C2 resets the local timer from
the current absolute deadline, including returns caused by other interrupts.

First record `/proc/cpuidle` and `/proc/uptime` without the option. For one boot add
`atom_c2`, check for HPET, two online CPUs and C2 in `/proc/cpuidle`. Compare repeated
short sleeps and several seconds of idle with an external clock. Confirm both CPUs
keep waking and handling work after idle, then repeat under load. The counts record
requests to MWAIT, not measured hardware residency. Remove the option to restore
the default. Keep a recovery boot available in case the chipset loses IRQ0 in C2.

## CPU speed

See also [Diagnosing CPU scaling under load](device-performance.md#cpu-scaling).

`cpu-power-drv` takes the first method that works on the machine:

| | Control | Who chooses the speed |
|---|---|---|
| `HWP` | MSRs, Intel | CPU |
| `CPPC` | MSRs, AMD with CPUID 8000_0008 EBX bit 27 | CPU |
| `_CPC` | registers in memory, I/O ports, MSRs or PCC channels that the firmware describes | platform with autonomous selection, else the governor |
| `_PSS` | P-states through `_PCT`: an I/O port, `IA32_PERF_CTL`, the P-state MSRs of AMD family 10h and later, FID/VID on K8 | governor |

On AMD, the driver checks the CPPC maximum and efficient minimum before enabling control. If the maximum is zero
or below the requested minimum on any probed CPU, it tries the firmware methods instead. A ThinkPad with a Ryzen
5 4500U advertised CPPC with zero capabilities and ran at about 400 MHz when given a zero maximum. With the
firmware’s `_PSS` states the clock scaled under load.

It turns the control on with the full range and the balanced preference. For the first two it ends after that. For
the others it stays and serves `/dev/cpupower`, which `cpupower` uses then:

```sh
cpupower                 # range, preference and speed of each CPU
cpupower performance     # or balanced, powersave, 0..255
```

After that it measures for 0.2 s which clock the CPUs really had while they were awake (APERF and MPERF), and for how much
of the time that was: `cpu0 clock=4133MHz awake=100.0%`. The measurement itself wakes each CPU for a moment.

The boot log has one line with the method, and in brackets the reason when an object of the firmware was not used.

### Firmware objects

- `Processors` in `power/cpu/processor.cc` is the only place that tells the firmware what the OS can do: `_PDC` or `_OSC` of
  each processor, and `\_SB._OSC` for `_CPC`. It runs once, before `_CST`, `_PSS` and `_CPC` are read.
- CPUs that `_PSD` couples in software change together, and `SW_ANY` is treated like `SW_ALL`. On AMD before family 19h
  `_PSD` is ignored for the P-state MSRs, since the hardware coordinates them. Without `_PSD`, K8 cores of a package are one domain.
- `_PPC` limits the range. `Notify(cpu, 0x80)` makes the driver read it again and answer with `_OST`.
- PCC: subspace types 0 to 2, polled, within the turnaround time and command rate the PCCT asks for. The CPUs of a channel share
  the commands: turning 32 CPUs on takes as many as one CPU.

### Governor

Every 30 ms it takes the busy share of each CPU from `/proc/cpuidle` and asks for the lowest speed at which the work
would fill 75 % of the time (60 to 90 % by preference). A CPU that was busy for 95 % gets the highest speed, because nothing tells
how much it could use. The speed rises at once and falls gradually: from the highest speed to 0 it would take 200 ms, or
60 ms with a preference above 128. So work that comes in bursts finds the CPU fast.
A domain follows its busiest CPU. APERF and MPERF correct the load of a CPU above its nominal speed. They are only
read on CPUs that were busy for a quarter of the interval: a read is an IPI, which would wake an idle one.

Two CPUs that wait for each other in turns, such as a program and a service, are each idle a part of the time, although a
higher speed would shorten the whole exchange. So idle periods under 200 us (`brief_us`) count as busy, unless the
preference is above 128.

The decision comes up to 30 ms late, or 35 ms if the CPUs have just become idle. Work that is over before runs at the old speed, and so do
short benchmarks: compare them at preference 0.

An idle machine is not woken for it. Once all CPUs are at the lowest speed, only new load can change anything, so the
driver waits with a lazy timeout. The load until then is of an unknown length, so a short interval of 5 ms follows before
the next decision. At preference 0 the speed is fixed and the driver has no timeout at all.

The interval grows when the PCC command rate or the latency in `_PSS` ask for it. A change that fails is tried again;
after 10 failures in a row the CPUs of that domain are given up, with a line in the kernel log.

### Checks on values

A wrong voltage can damage a K8 or K10, so there are two checks:

- The driver only writes control values that `_PSS` lists and `_PPC` allows. The FID and VID of K8 must also agree with the frequency in
  `_PSS`, and their steps follow AMD's manuals 26094 and 32559 (`K8Transition` in `power/cpu/pstate.cc`).
- The kernel (`msr_writable()` in `hal/common/x86_cpu.h`, `msr_value_ok()` in `hal/common/x86_pstate.h`) accepts the few registers of these
  interfaces. `PStateCtl` takes numbers up to `PstateMaxVal`. `FIDVID_CTL` takes one step the hardware allows at a time: no change pending,
  either FID or VID, not beyond `MaxFID` and `MaxVID`. `IA32_PERF_CTL` keeps its upper bits. The kernel cannot know which ratio and
  voltage belong together on Intel.

### Limits

- `_CPC` with autonomous selection through a PCC channel has run on a Zen 2 (see Measurements). `_PSS`, K8 stepping and `_CPC` with
  the governor have not run on real hardware yet.
- Firmware may describe a CPU twice. The first object counts for the speed control.
- Processors with a string as `_UID` are not matched with their local APIC, so they have no speed control. Idle states still work.
- PCC subspace types 3 to 5 and functional fixed hardware other than the allowed MSRs are refused, also on ARM.
- 64-bit kernels without HPET use the cycle counter as the clock. `_PSS` is not used there on CPUs whose counter follows the speed.
- K8 with an I/O port in `_PCT`, and tables with more than one K8 state below 1600 MHz, are refused.
- `_PCT` of the first processor counts for all. `_CPC` has to work on all processors, or none of it is used.
- All CPUs have the same preference.

## Tests

- `tasktest` in the boot test: the quietest CPU may wake up 50 times a second at most. A tick would wake it 100 times.
  A service that polls with a short timeout breaks it now and then, depending on which CPU takes the alarm: until
  2026-12-24 cons-srv read `/dev/kbd` every 10 ms on any machine with a screen and rivr's `poll()` slept in 10 ms
  steps, which woke sshd 100 times a second. With both fixed the quietest CPU wakes once a second in QEMU.
- `tasktest`: a lazy timeout ends while a CPU has work.
- `scripts/test-acpi.cc`: which idle states are taken on different CPUs.
- `scripts/test-cpu-speed.cc`, a part of it: registers and PCC against a modelled platform, the K8 steps against a CPU model that checks
  the rules of the manual and the filter of the kernel, limits, domains, failures and the decisions of the governor.
- QEMU with extra SSDTs: `_PSS` on the scratch register of COM1, `_CPC` with and without autonomous selection on the HPET interrupt
  routes, `_PPC` changed with a `Notify`, and a PCC channel without a platform, after which `_PSS` is used. QEMU has no P-state MSRs.
- aarch64 in QEMU with `idle-states` added to its device tree (`-dtb`). QEMU does not power CPUs down, so the resume
  path was tested by turning CPUs off and on again at its entry.
- HWP and CPPC with a usable performance range still need hardware testing.

## Intel Gen9 firmware display watermarks

On Intel 5916 and 3ea0, the Gen9 driver checks the inherited display when it takes over.
If firmware enabled only watermark level 0, higher levels can let the package stay idle
longer between display fetches. The driver reads the memory latency table through PCODE,
checks the line time against frame timestamps, and calculates levels that fit the existing
display buffer. It keeps level 0, re-arms the same surface and checks the result after two
frame boundaries. A failed check triggers restoration if the mode is still unchanged.

This path supports a single progressive eDP panel on pipe A with one linear XRGB8888
plane, including pipe upscaling. It skips legacy VGA, downscaling, active cursor or
overlay planes and existing low power watermarks. It leaves the backlight, timings,
buffer allocation and memory frequency policy alone.

For the firmware framebuffer console, run the x86 tool from a privileged shell before
starting a graphics server. Use a separate session for each command because `exec`
replaces the shell.

```sh
exec /boot/intelwm         # inspect the proposed table without programming the plane
exec /boot/intelwm test    # enable for 12 seconds, then restore
exec /boot/intelwm apply   # leave enabled for this mode
```

Keep the console and mode unchanged during the test. Let the command finish so it can
restore the table. To measure the effect, start `powerstat 10` in another session one
second into the test, then compare with idle samples before and after it. A firmware
reboot normally resets the table. A kexec handoff can retain it.

## Power and idle states: `powerstat`

```sh
powerstat             # over 5 s
powerstat 30 4        # four times 30 s
powerstat -u          # the raw counters
```

It shows the power of the package, the cores and graphics in watts, the share of time in each idle state of the package and the cores, and the
deepest package state the firmware allows. "other" is the time in C0 and C1. The counters are read before and after and nothing runs in
between, so the measurement wakes no CPU. With a remote shell open, its own traffic counts.

`intel-power` (`hwmon/drivers/intel-power`) reads the registers. It supports Sandy Bridge, Ivy Bridge and Haswell client CPUs
and Kaby Lake mobile (family 6, model 0x8e). The counter lists and idle limits follow Linux's `turbostat` and `rapl`.
Haswell ULT and Kaby Lake mobile expose package C8 to C10 counters. On the HP EliteBook 1040 G4 (i7-7600U),
the DRAM energy counter stayed at zero during a memory workload, so the model 0x8e profile omits DRAM.
Package watts measure the processor package. They exclude the screen and other system loads.

The 32-bit energy counters wrap at an interval that depends on the energy unit and power draw. At 15 W this takes
about 73 minutes with `shift=16` or 4 hours 51 minutes with `shift=14`. Keep sample intervals shorter than one wrap. Only the superuser
may read them, because precise energy values tell what other programs compute.

`power limits` are those of the package (register 0x610): limit 1 for the average over seconds, limit 2 for a short time. They are what the
firmware set and can be above the TDP. `held back by` is read at the end of the interval and tells why a clock is below the one
asked for: `package` from 0x1B1 (thermal, prochot, critical, power), and on Haswell `cores`, `graphics` and `ring` from 0x690, 0x6B0 and 0x6B1
(`pl1`, `pl2`: the limits of the package; `power`: that of the cores or graphics; `current`: of the supply). `powerstat -u` also has the
`log_` fields, with every reason since the bits were last cleared. krnl writes none of these registers.

Surface Pro 3 (i7-4650U, TDP 15 W), `glgears --stress 4` from a cold start, a reading each second for 110 s: the package goes to 16.9 W in the
first two seconds and stays there, graphics at 650 to 850 MHz with 1100 requested. The CPU names `pl2` in 106 of 111 readings, the first at
57 °C, and `thermal` for graphics in the other 5, at almost 90 °C. Both limits in 0x610 are 25 W, also under load, and the copy of
that register in the memory controller (0x59A0) is switched off. Where the 17 W come from is not known.

`scripts/test-cpu-power.cc` checks the registers of each CPU against the filter of the kernel. QEMU has none of the counters.

## Measurements

x86_64 in QEMU, 4 CPUs, graphical terminal, USB keyboard and USB network adapter, idle: about 20 wakeups per
second in total. There were 1870 while services and programs looked for input at fixed intervals.

What still wakes an idle machine:

| Source | Interval |
|--------|----------|
| `net-srv`: link state and timers (`net/net-srv/iface.cc`) | 500 ms |
| `usb-srv`: root ports of UHCI, OHCI and EHCI controllers; xHCI reports changes itself | 250 ms |
| `cons-srv`: UART, until its first interrupts have arrived | 1 s |
| `usb-srv`: a USB controller without a working interrupt, while transfers wait on it | 10 ms |

`usb-srv` tests the interrupt of a controller with three transfers when it finds the first device there. Before that, a
keyboard nobody used or a controller without devices had it look every 10 ms: 87 wakeups per second, now 4 (QEMU q35,
EHCI with two UHCI companions).

A USB host controller with a running schedule reads memory every frame, which can keep the package out of its deeper idle states (the effect is not measured yet). EHCI
runs its periodic and its asynchronous schedule only while something is linked there: an open interrupt pipe or a control transfer and
open bulk pipes. A UHCI controller without a device is stopped and put into global suspend. A connection raises its resume interrupt,
and where that does not work the look at the ports finds it. A connected keyboard, mouse or hub still keeps a schedule running.

`/proc/cpuidle` counts the wakeups of each CPU (`wake=`), `/proc/perf` the switches to each task. A remote shell that
reads them adds wakeups of its own.

Before these changes, with 2 CPUs (KVM), idle at the text shell for 22 s: 893 wakeups with autonomous `_CPC`, where the
driver has no timeout, 1087 with `_PSS` and the governor, and 2622 with an ordinary timeout in its place.

Zen 2 with 32 CPUs (the DG1 machine), one boot, `_CPC` through PCC, autonomous. The clock comes from a chain of dependent additions
over about 0.2 s, in MHz:

| Preference | 1 busy task | 32 busy tasks (average) |
| --- | --- | --- |
| performance | 4541 to 4571 | 4174 |
| balanced | 4131 to 4136 | 4124 |
| powersave | 3864 to 3865 | 3854 |

Idle for 20 s it had 73 wakeups per second over all CPUs, which were busy for 0.21 % of the time of one CPU.

## Firmware console backlight

On Intel 5916 and 3ea0 laptops with an active eDP panel, the
backlight turns off after 10 minutes without keyboard, mouse or touch events.
The first input wakes the display and still reaches the application. Output,
status reads and traffic from a remote shell leave the timer alone. Input
explicitly injected through the HID interface counts as local input.
Use `panel.blank=300` on the kernel command line for a five-minute timeout.

Read the current timeout in seconds and backlight state with `cat /dev/hidctl`.
On a supported console, root can change the timeout or wake the panel.

```sh
echo blank 600 > /dev/hidctl
echo wake > /dev/hidctl
echo blank 0 > /dev/hidctl
```

The first command sets 10 minutes, the second restarts the timer, and the
last disables blanking. All three wake a blanked display. The range is
0 to 86400 seconds. The setting lasts until the input service restarts.

Only the backlight enable bit changes. The panel stays powered, the display
link keeps scanning, and the previous brightness and watermarks are preserved.
When the Intel driver takes over, the kernel restores the firmware backlight.
The input service then sends blank and wake requests to the graphics server,
which serializes them with display changes. Closing the input service's control
file wakes the panel. The kernel also restores the light if the server that
blanked it exits. This timer does not control a legacy VGA console.

## I²C pointer polling

With no application holding `/dev/mouse` open, the HID service reads each
pointer-only I²C device at most once per 100 ms. Opening the device restores
normal polling. A device with keyboard, consumer key or system key input
keeps its normal polling rate even when no pointer reader is present.

On an HP EliteBook 1040 with an i7-7600U, compare three five-second
`powerstat` samples per interval with the mouse closed, open, open and
closed on one boot. The median package power was 2.48 W with a reader
and 1.88 W without one. Median package C2 residency rose from 54.6% to
86.2%. Package C3 through C10 stayed at zero. These readings cover the
processor package only.

## Intel PCH idle diagnostics with pmcstat

Build with `make ARCH=x86_64 build/x86_64/user/ext2_pmcstat.elf`.
Use a separate privileged login shell. An ordinary child loses the supervisor
capability needed for PCI configuration reads and device mapping. The following
command replaces the shell and ends that session after the snapshot.

```sh
exec /ext2/bin/pmcstat -q
```

Omit `-q` for an immediate snapshot. With `-q` the tool waits two seconds
before sampling so that traffic from typing the command can subside. It
reads the PMC without writing registers, changing the LTR ignore mask or
arming the SLP_S0 debug latch.

The supported LPC IDs are 8086:9d4e (Sunrise Point family, also check the
8086:9d21 PMC PWRMBASE) and 8086:9d84 (Cannon Point, check the ACPI LPIT
system memory counter). Both must confirm a PWRM base of 0xfe000000.

- Each device's snoop and non-snoop latency tolerance reports are in
  nanoseconds. A smaller value is more restrictive. `none` means no request,
  zero is a valid request and `invalid` means a reserved scale.
- The platform and aggregate words are raw. Do not infer a device latency
  from them. A nonzero `ltr_ignore` mask means some requests may be ignored.
- `ppfear` shows power gate acknowledgements for selected PCH domains.
  An enabled domain alone does not identify a package C-state blocker.
- `slp_s0_ticks` counts low-power S0 residency. The additional Cannon Point
  debug bits may be stale or unlatched. Use `powerstat` for CPU package
  residency and compare repeated samples before attributing a limit.

On Intel family 6 model 0x8E, pmcstat also reads the package interrupt
response time limits (IRTL) through CPU 0. Each line gives the package
state, MSR number, raw value and limit in nanoseconds. Bit 15 enables
the limit. Bits 9:0 give the count and bits 12:10 select a unit of
1, 32, 1024, 32768, 1048576 or 33554432 ns. A disabled limit differs
from a valid zero. Reserved units print as invalid. An unavailable read
reports the kernel error, including -4 on older kernels that deny access.
These limits inform package idle decisions. They do not measure wake
latency or identify which device prevented a transition.

## Checking drivers after S3

For a timed test, failure symptoms and the driver source map, see
[Bringing up a device after suspend to RAM](suspend-resume.md).

Read `/dev/power` after a suspend-to-RAM cycle. The `last_pm` counts
describe hook completion. Each `resume_check` line describes a hook from
the suspended set, even if the service later disappears.

- `verified` means the driver's specific check passed.
- `recovered` means it passed after one driver-owned repair.
- `failed` includes an error code for a failed resume or check.
- `unverified` means there was no usable check. Legacy drivers remain
  unverified even when their resume callback returned success.

The USB check looks for the previous PCI host, port path and vendor/product
IDs after enumeration. It can flag an intentional unplug and cannot
distinguish identical replacements. It makes one normal hotplug pass if
devices are missing. The HID check compares fresh controller configuration
with the pre-sleep keyboard and auxiliary acknowledgements and any active
Synaptics pointer mode. It can
retry driver initialisation. Neither check proves end-to-end input delivery.
The scanout check samples the frame counter on supported unclaimed Gen9
panels. It may request a normal backlight wake. It cannot repair a lost
link on its own or establish that the panel is physically visible.

### Device checks after suspend to RAM

The following checks also run on S3 when the corresponding service is active.

| Hook | Evidence after wake | One permitted repair |
|---|---|---|
| Network | Previously up USB or PCI adapters by MAC, PCI location and config access, Wi-Fi driver status where available | Process USB hotplug again for a missing USB adapter |
| Sound | Driver resume result and PCI power state where available | Retry resume on affected cards |
| ACPI | SCI and expected button and GPE enable bits | Set missing event enables without clearing pending events |
| Block | USB disk number, presence, geometry, partition count and first partition ID | Process pending USB disk changes |
| ext2 | Read the mounted superblock and compare magic, geometry and UUID | Retry a read or reopen a clean stale mount by unique PARTUUID at the same path after checking the candidate superblock |

For S3 the block service suspends before USB so it can record the attached
disks before disconnect. S4 keeps its existing order. The ext2 check never
replays writes. Reopening requires a successful sync or read-only mount
and an empty write log. A different filesystem fails validation.

A check covers only the state listed above. For example, network validation
does not require carrier or association, sound validation does not test
playback, and matching disk geometry alone cannot identify replacement media.

### Adding a check

Use `usr::PmHook::handle_checked` with suspend, resume, check and repair
callbacks. Save the expected state in the driver before suspend. A successful
S3 resume opts into a separate validation pass after all resume callbacks.
The kernel checks the service generation again and uses the same IPC deadline.
S4 and legacy hooks retain their existing protocol.

Return zero for a passing check, `kErrNotImpl` for insufficient evidence,
or `kErrIo` for a condition the driver can try to repair. Other errors end
the check immediately. The check, optional repair and single recheck share
one deadline. A timeout stops the kernel waiting, but cannot cancel code
already running in the driver. Keep callbacks bounded and never reset
unrelated devices. Use a repair that returns `kErrNotImpl` when no safe
action exists. Validation is diagnostic and does not change the S3 hardware
return code.
