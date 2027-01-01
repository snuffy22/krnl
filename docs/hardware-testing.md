# Building, QEMU and Real-Hardware Testing

Copyright (C) 2026 René Rebe <rene@exactco.de>

How to build krnl, run it in QEMU, and put a build on the lab test machine with its serial
console and remote reset.

For S3 tests, start with [Bringing up a device after suspend to RAM](suspend-resume.md).

See also [Diagnosing slow Ethernet, graphics and CPU scaling](device-performance.md).

## 1. Building

- **Toolchain:** `clang++`, `clang` (assembler) and `ld.lld` for every target; the `rivr`
  submodule builds its own compiler (`git submodule update --init rivr`).
- **Command:** `make ARCH=<arch> all`. `all` is the default goal; `ARCH` defaults to `riscv64`.
  Architectures: `x86_64`, `x86`, `aarch64`, `riscv64`, `mips64`, `mipsel`, `mips`, `ppc64`, `ppc`, `sparc64`.
  All of them build and the self-tests pass in QEMU, except on `mips64`: GXemul lacks the MIPS IV `MOVF`/`MOVT`
  instructions, which ends the `mips64` run at `cxxtest`.
- **32-bit x86:** built for `i586` (Pentium, K6): no `cmov`, MMX or SSE. QEMU shows uses of newer instructions with
  `-cpu pentium,vendor=AuthenticAMD,family=5,model=9,stepping=1,+mmx,+pge,+mce,+3dnow`.
- **Variables:**
  - `INTERACTIVE=1`: boot to the shell instead of running the built-in self-tests and powering off.
    Use it for every hardware build.
  - `GUI=1`: graphical session (`run-gui`).
  - `DISK_IMG=<file>`: disk image to build and boot.
- **Outputs:**
  - `build/<arch>-<platform>/`: kernel images, e.g. `build/x86-pc-bios/krnl.elf` (Multiboot),
    `krnl.bzImage`, `build/x86_64-efi/krnl64.elf` and `esp/EFI/BOOT/BOOTX64.EFI`.
  - `build/<arch>/user/*.elf`: servers, drivers and programs; most are also built into the kernel
    image as boot modules (`ls /boot` on the target).
  - `build/<arch>/disk.img`: ext2 disk image.
- **Rebuild check:** after a change, confirm the object was rebuilt (timestamps, or `strings` on
  the ELF for a new message) before trusting a test result.

### BIOS PXE graphics

For a local or KVM keyboard, build with `GUI=1` so init starts the HID
and GPU services and the graphical terminal. For example, run
`make ARCH=x86_64 INTERACTIVE=1 GUI=1 build/x86_64-efi/krnl.bzImage`.
With only `INTERACTIVE=1`, the shell uses the serial console.

For PXELINUX on x86 or x86_64, install the matching `krnl.bzImage` under
the TFTP root. A host-specific entry in `pxelinux.cfg` can select a resolution.

```
DEFAULT krnl
LABEL krnl
  KERNEL krnl.bzImage
  APPEND vbe=1920x1080
```

The real-mode loader looks up a 32-bit linear framebuffer by size in the
BIOS VBE mode list. If the requested size is unavailable it tries 1024×768,
which is also the default for `vbe=1`. Omit the option to leave the video
mode alone. Keep it within the first 127 bytes of the kernel command line.
On x86_64 check the VBE framebuffer line in `dmesg` and the active mode in
`cat /dev/fb0/ctl` after starting `gpu-srv`. UEFI uses its own graphics path.

On an Intel 5916 or 3ea0 laptop, firmware may scale a smaller framebuffer
to the panel's native timing. With `vbe=1920x1080` and a matching active
eDP timing, `gpu-srv` checks the display buffers and watermarks before
switching to an unscaled source. Check for `1920x1080@60 (preferred,current)`
in `/dev/fb0/modes` on a 60 Hz panel and a pitch of 7680 in `/dev/fb0/ctl`.
Stopping the driver restores the firmware source and scaler.

### USB stick for 32-bit PCs

```
make ARCH=x86 INTERACTIVE=1 GUI=1 NETWORK=<file> usb-image
sudo dd if=build/x86/usb.img of=/dev/sdX bs=4M conv=fsync
```

The image has GRUB for a PC BIOS, the kernel and an ext2 root volume with the programs, 256 MiB or `USB_MIB=`.
`NETWORK=` is optional: the file becomes `/etc/network` ([networking.md](networking.md)), only readable by root. Do not
pass on an image with a passphrase. The boot menu also has 1024×768 and VGA text, for a display that stays dark, and
"without graphics driver" (`gpu=boot`), which keeps the picture of the BIOS when the driver of the card does not work.
Kernel messages appear on the screen from the start, on machines without a serial port as well: `[hal] started` is the
first line. If nothing follows "Starting krnl" in the VGA text entry either, the kernel did not reach its C++ code.
Needs `grub-mkimage` with the modules for `i386-pc`, `sfdisk`, `mke2fs` and `debugfs`.

### Worktrees

Work on a topic in its own git worktree, not in the primary checkout, which other sessions may be
using:

```
git worktree add -b <topic> ../krnl-<topic> main
cd ../krnl-<topic> && git submodule update --init rivr
```

Verify there, rebase onto `main` (`git rebase main`), fast-forward `main` (`git merge --ff-only <topic>`) for a linear history without back-merges, then `git worktree remove ../krnl-<topic>` and `git branch -d <topic>`. A minor rebase without conflicts needs a build, not the whole suite again.

## 2. QEMU

| Target | What it does |
|---|---|
| `make ARCH=<a> run` | Headless boot with the self-tests (or the shell with `INTERACTIVE=1`) |
| `make ARCH=<a> run-sh` | Same as `run` with `INTERACTIVE=1` |
| `make ARCH=x86_64 run-gui` | Graphical boot, serial on stdio |
| `make ARCH=x86_64 run-kvm` | KVM with `-cpu host` |
| `make ARCH=<a> gdb` | Paused QEMU with a GDB stub on tcp::1234 |
| `make test` | All architectures and emulated devices through `scripts/test.sh` |
| `scripts/test.sh <arch>...` | Only these architectures; `--smp` adds the runs with 4 to 128 CPUs, for scheduler and boot changes |
| `scripts/test.sh --limits` | What QEMU cannot test and why; also shown after a failure. Add a limit there once its cause is known |
| `make ARCH=<a> test-rivr` | rivr tool tests on a snapshot disk |
| `make ARCH=x86_64 run-pxe` | UEFI PXE boot from `build/pxe` |

Self-test results print as `[sh] <name> OK` or `FAIL`. Several tests also fail on `main`; compare
against a `main` build before attributing a failure to a change.

`scripts/test.sh` builds a fresh disk image for every run; `make run` boots the one left by the last run. Tests that
wait for a server or for an idle CPU need bounds that hold on a loaded host, where QEMU runs several times slower:
poll with a limit of seconds, not a fixed sleep. A service that polls with a short timeout breaks the idle check of
`tasktest`, see `docs/power-management.md`. Reported on 2026-12-24 and not seen again in about ten runs with
`-vga std` and `-vga vmware` (load 35-45): net2_rng, ext2_rw, server_restart, watchdog and svc_mgr failing together.
The last three waited only 100-150 ms for the restarted tmpfs-srv then; send the full log if the set comes back.

Arches without a rivr target (riscv32) build no rivr tools: no `cat`, `test`, `sort`, `httpget` and no
`usr/include` on the image. `test.sh` expects there the core ext2 checks of ext2_rw and `bg FAIL: no such program`
instead. A test that starts a server for a client must stop it when the client did not run: until 2026-12-25 the
`httpd --once` of ext2test waited forever for the missing httpget on riscv32, with every task blocked and the CPUs idle.
A blocked task's `/proc/<pid>/status` names what it waits for (`wait=kind:id`, service and request of a call, child,
pipe, irq, futex). Only who may attach a debugger to it sees these fields (kCapSuper, or its parent of the same user
without more capabilities), also through a descriptor kept across a change of user; a root login shell has no kCapSuper.

The host-side unit tests (GPU compiler, NVIDIA and Intel display simulators, I2C, CPU temperature)
live untracked in the primary checkout's `tmp/`; `tmp/run_tests.sh` runs the GPU set.

### kexec on x86_64

Build both kernels with kexec support and use an interactive shell as root.
For example, after publishing the new build on an already mounted NFS export:

```sh
echo kexec /nfs/x86_64/krnl.bzImage > /proc/svc
```

Use an absolute path visible to init. It reads the entire image before stopping
networking. The target must be a krnl x86_64 bzImage with the kexec
header and checksum. The checksum detects damaged transfers. Use a trusted
source for the kernel. The new kernel inherits the current command line and
starts its own drivers and services. A remote session will disconnect.

Close open files on the disk-backed ext2 root and unmount extra volumes first.
Staging needs contiguous RAM below 4 GiB for the new kernel, plus a
temporary userspace copy. The loader applies the image's relocation table
so it can start in that RAM even when firmware reserves low addresses.
The handoff checks that device drivers have released DMA. Use plain `reboot` for a firmware reset.

After building with `ARCH=x86_64 INTERACTIVE=1`, run
`scripts/test-kexec.py` or add `--ovmf /path/to/OVMF_CODE.fd` for an
initial UEFI boot. Add `--q35` for four CPUs, AHCI and xHCI. The test
uses a temporary ext2 disk and QEMU with
`-no-reboot` so that a machine reset fails the test.

### kexec on 32-bit x86

Works the same with `build/x86-pc-bios/krnl.bzImage`. That kernel runs only at 1 MiB, so the handoff copies the
staged image over the old kernel and passes the memory map, command line and framebuffer of the first loader on as
Multiboot information below 32 KiB. Without a loader's memory map it is refused. A kernel for the other word size
is refused as well. Build with `ARCH=x86 INTERACTIVE=1` and without `GUI=1`, then run `scripts/test-kexec.py --x86`,
also with `--q35` (four CPUs, AHCI and xHCI) or `--old` (one CPU without APIC, ACPI and HPET).

### kexec from Linux on x86_64

Linux can start krnl with the `kexec_load` system call (`-c`):

```sh
kexec -c -l krnl.bzImage --append="..." && kexec -e
```

The bzImage relocates itself, so kexec-tools can place it around memory that UEFI
firmware reserves. `krnl64.elf` works as well, but only where RAM from 1 MiB to its
end is free. `kexec -s` (`kexec_file_load`) needs a 64-bit entry point, which the
image does not have. For the 32-bit x86 kernel use `krnl.elf`: its bzImage does not
take Linux boot parameters. krnl itself cannot kexec Linux.

`scripts/test-kexec.py --linux /boot/vmlinuz-<version>` boots Linux with the host's
kexec-tools, starts krnl from it and then runs the test above. It can be combined
with `--ovmf` and `--q35`.

### kexec on ARM64

Build the interactive kernel and run the QEMU virt test with two or four CPUs.

```sh
make ARCH=aarch64 INTERACTIVE=1 build/aarch64-qemu-virt/krnl.bin \
    build/aarch64/user/ext2_{kexec,cat,ping}.elf
python3 scripts/test-kexec.py --arm64 2
python3 scripts/test-kexec.py --arm64 4
python3 scripts/test-kexec.py --arm64 2 --el2
```

The test starts the ELF through QEMU and loads the raw Image twice from ext2.
It checks image rejection, SMP, the command line, persistent writes and networking.
QEMU exits on a firmware reset. With `--el2` (and `build/aarch64/user/vmtest.elf`) the machine starts in EL2 and
a guest runs after each handoff, see [vm.md](vm.md#aarch64).

For a PINE A64+ already running a kexec-capable krnl, build with
`ARCH=aarch64 PLATFORM=pine-a64-plus INTERACTIVE=1` and target
`build/aarch64-pine-a64-plus/krnl.bin`. Publish that file on the NFS export
and run `echo kexec /nfs/aarch64/krnl.bin > /proc/svc` in the shell of root. Use a trusted image
built for the current board. The manifest checks the board and detects
transfer errors. The initial U-Boot boot still uses the FIT.

The new kernel reuses the device tree and command line. Staging requires
a contiguous copy of the file below 4 GiB plus the temporary copy in init.
The kernel rejects a replacement that would overwrite the device tree.
Unmount extra volumes first. The shell disconnects as services stop.
If PSCI cannot confirm that all secondary CPUs are off, the board resets.

## 3. The test machine

| | |
|---|---|
| Board | AMD K8 with NVIDIA nForce3 and ULi M1695 PCIe; krnl reports 1 CPU and 248 MiB usable |
| Devices | GeForce 8400 GS (G86, `10de:0422`) at `03:00.0`, RTL8111 at `02:00.0`, JMicron AHCI at `01:00.0` |
| Firmware | Legacy BIOS; boots krnl 32-bit (`ARCH=x86`, pc-bios) |
| Boot | PXE netboot of `TWO/krnl.elf` (Multiboot) from the server tree below |
| Console | COM1 on the host's `/dev/ttyUSB0`, 115200 8N1 |
| Reset/power | NanoKVM ATX control, `~/nanokvm.sh` |

### Deploying

The server exports `/srv/nfsroot/krnl`, mounted on the development host at `/mnt`. Builds for this
machine go to `/mnt/TWO`:

```
make -j16 ARCH=x86 INTERACTIVE=1 all
make ARCH=x86 INTERACTIVE=1 NFS_DIR=/mnt/TWO deploy-nfs
cmp /mnt/TWO/x86/krnl.elf build/x86-pc-bios/krnl.elf
```

`deploy-nfs` copies the kernel images to `/mnt/TWO/<arch>/` and the programs to
`/mnt/TWO/<arch>/bin/`. The boot loader reads `TWO/krnl.elf`, a link to `x86/krnl.elf`. The
`x86_64` images and the `TWO/BOOTX64.EFI` link are deployed the same way, but this machine does not
boot them.

### Console and reset

- `scripts/hw-serial.sh <seconds> <command>` types one shell command (or several, separated by
  newlines) in one burst and prints the reply. `HW_PACE=<ms>` spaces the characters instead.
- The scripts have no default console or reset: `HW_TTY` (serial) or `HW_HOST` (rshd), and for
  hw-cycle.sh `HW_RESET`, must be given. The serial cable moves between test machines, and a line typed
  into the wrong one starts services there; check which machine the console shows before using it.
- `~/nanokvm.sh status|reset|power|power-off [s]` drives the ATX reset and power buttons.
- `scripts/hw-cycle.sh <tag> [command...]` resets the machine, waits for the `krnl$` prompt and runs
  the commands. The boot and command logs go to `tmp/hw/boot-<tag>.log` and `run-<tag>.log`.
  A cold boot with PXE takes about 30-40 s.

Example, GPU bring-up after a deploy:

```
HW_TTY=/dev/ttyUSB0 HW_RESET="$HOME/nanokvm.sh reset" WAIT=45 scripts/hw-cycle.sh gpu "svc start gpu-srv" "cat /dev/fb0/ctl" fbtest
```

Drivers report bring-up progress and failures on the console (`[nv-tesla] ...`). `devmgr` and
`gpu-srv` are not started at boot: use `svc start devmgr` and `svc start gpu-srv`.

### Remote login

`rshd` gives a full shell over telnet when the kernel command line carries `rshd.password=`
(`docs/remote-login.md`). This machine's PXE entry passes `rshd.password=test`, and it is reached at
192.168.1.56:2323. With `HW_HOST=<host>[:port]` (port 2323, password `RSHD_PASSWORD` or `test`) the scripts
use rshd instead of the serial console:

```
HW_HOST=192.168.1.56 HW_RESET="$HOME/nanokvm.sh reset" scripts/hw-gpu-up.sh <tag>
HW_HOST=192.168.1.56 scripts/hw-serial.sh 30 "cat /dev/fb0/ctl"
```

- hw-cycle.sh waits for the rshd login after the reset and keeps `/dev/klog` as the boot log.
- hw-gpu-up.sh waits for `/dev/fb0` instead of gpu-srv's console line.
- Driver and server messages (`[nv-tesla] ...`, `[gpu-srv] ...`) go to the console only, not to telnet or
  `/dev/klog`: a lost GPU channel is not seen over telnet.
- The shell prompt is `$ ` instead of `krnl$ `; `HW_UNTIL` works as before.

### Hardware performance counters on Intel x86_64

With uid 0 or `kCapSuper`, select the logical CPU used by the workload. For example,
on the i5-2500K, run these commands around work pinned to CPU 2.

```sh
echo "pmu on 2" > /proc/perf
cat /proc/perf
# Run the pinned workload here.
cat /proc/perf
echo "pmu off 2" > /proc/perf
```

Check that both reads return a `pmu cpu=2` line. Reads leave counting active.
Subtract the first snapshot from the second **before** computing ratios.
Skip ratios with zero denominators.

| Field | User-mode event |
|---|---|
| `instructions` | Retired instructions |
| `cycles` | Unhalted core cycles at the actual clock rate |
| `ref_cycles` | Unhalted reference cycles at the TSC rate |
| `branches` | Retired branches |
| `branch_misses` | Retired mispredicted branches |
| `refs` | Last-level cache references |
| `misses` | Last-level cache misses |

IPC is instructions / cycles. On Sandy Bridge, average active MHz is TSC MHz
times cycles / ref_cycles. Divide branch_misses by branches for the branch
miss fraction, and multiply misses / instructions by 1000 for LLC misses per
thousand instructions. Divide cycles by the workload's operation count for
cycles per operation.

The default group needs four free programmable selectors, three free fixed
counters and the architectural events advertised by CPUID leaf 0xA.
For just the cache events, use `llc on 2` and `llc off 2` instead. This
requires only selectors 0 and 1 and produces the original `llc cpu=2` line.
The two groups are mutually exclusive on the same CPU. Stop with the same
command family that started the counters. Both modes include the cumulative
cache miss fraction in basis points (`miss_bp=1203` means 12.03%) when the
denominator is nonzero and scaling fits. Both work independently of PC sampling.

The counters include user-mode activity from every task running on that CPU.
On Sandy Bridge, [Intel's event table](https://github.com/intel/perfmon/blob/main/SNB/events/sandybridge_core.json)
describes `LONGEST_LAT_CACHE.REFERENCE` and `LONGEST_LAT_CACHE.MISS` as core demand
requests to the last-level cache. Hardware prefetching can affect both counts.
The HAL leaves counter values in place and measures deltas modulo each bank's
reported width. Stop and restart before a counter wraps over a full range.

#### Sandy Bridge groups

On Intel family 6 model 0x2A (including the i5-2500K), append a group name
to the start command. For example, `echo "pmu on 2 frontend" > /proc/perf`
produces a `pmu cpu=2 group=frontend` line. Use the same two reads and
`pmu off 2` as above. All groups retain `instructions`, `cycles` and
`ref_cycles`. The programmable events depend on the group.

| Group | Fields in counter order | Interpretation |
|---|---|---|
| `frontend` | `icache_misses`, `mite_uops`, `dsb_uops`, `undelivered_slots` | Instruction fetch misses, decoded and cached micro-ops delivered to the queue, and unused delivery slots when the backend could accept work |
| `memory` | `l1d_replacements`, `l2_fills`, `dtlb_load_walks`, `l2_stall_cycles` | L1 data line replacements, L2 lines filled, completed load page walks, and cycles without dispatch while an L2 demand load miss is pending |
| `execution` | `retired_uops`, `issued_uops`, `resource_stalls`, `divider_cycles` | Retired and issued micro-ops, cycles stalled for resources, and cycles with the divider active |
| `branch` | `cond_branches`, `cond_misses`, `indirect_misp_exec`, `return_misp_exec` | Retired conditional branches and mispredictions, speculative mispredictions of indirect jumps/calls and of taken near returns |
| `simd` | `fp32_128_issued`, `fp64_128_issued`, `fp32_256_issued`, `fp64_256_issued` | Packed FP computational micro-ops by precision and vector width |
| `fp32` | `fp32_scalar_issued`, `fp32_128_issued`, `fp32_256_issued`, `fp_assist_cycles` | Single-precision computational micro-ops and cycles with any FP assist |
| `fp64` | `fp64_scalar_issued`, `fp64_128_issued`, `fp64_256_issued`, `fp_assist_cycles` | Double-precision computational micro-ops and cycles with any FP assist |
| `alignment` | `split_loads`, `split_stores`, `store_forward_blocks`, `address_aliases` | Retired load and store micro-ops crossing cache lines, loads blocked by a prior store and partial address matches |
| `recovery` | `dsb_mite_penalty_cycles`, `recovery_cycles`, `memory_order_clears`, `ms_uops` | Decoder switch penalty cycles, recovery cycles, clears due to memory ordering and micro-ops delivered while the microcode sequencer is active |
| `transitions` | `avx_to_sse`, `sse_to_avx`, `fp_assist_cycles`, `avx_store_assists` | Penalized transitions between AVX-256 and legacy SSE, cycles with FP assists and AVX store assists |
| `ports` | `port0_cycles` through `port5_cycles` | Dispatch activity on each of the six execution ports in the same interval |
| `mlp` | `offcore_outstanding_raw`, `offcore_demand_reads`, `l1d_miss_cycles`, `fill_buffer_full_cycles` | Raw outstanding demand read event, demand read requests to the uncore, accumulated L1 data miss duration and cycles blocked by unavailable fill buffers |

`ports` uses six programmable counters and the three fixed counters. It fails
if CPUID reports fewer than six selectors or any required selector is busy.
Port activity includes speculative work and different ports can dispatch
in the same cycle. Partial address matches can recur for a single load.
They do not count page crossings.

For `mlp`, divide the change in `l1d_miss_cycles` by the change in `cycles`
to estimate the average number of outstanding L1 data misses. Overlapping
misses accumulate independently, so this ratio can exceed one. The L1
event must run on PMC2. Treat `offcore_outstanding_raw` (60H/01H) as
diagnostic only. It overstated concurrency on a dependent pointer chain
on the i5-2500K. Do not derive a parallelism ratio from it.

The `simd`, `fp32`, `fp64` and `transitions` groups require AVX.
Events 10H and 11H count issued FP micro-ops. Replays on a cache miss
and speculative work can inflate counts.
Use them to identify vectorization and estimate FP work in known arithmetic
loops. For packed arithmetic, multiply each count by the vector width
divided by its element width. Scalar arithmetic contributes one per count.
These groups exclude integer SIMD and x87. FP assist cycles cover all
precisions. The packed events overlap between groups, so never sum passes.

Divide `cond_misses` by `cond_branches` for the retired conditional miss rate.
The two execution-time branch events include speculative work and cannot be
added to the retired count. Cache line traffic can include prefetches. It is
only a proxy for demand misses. A delivery slot is one micro-op opportunity,
with up to four per cycle. The decoder and micro-op cache are two of several
delivery sources.

Only one group may run per logical CPU. Different CPUs can use different
groups concurrently. Other CPU models reject these model-specific groups
before programming any register.

### The DG1 machine

| | |
|---|---|
| Board | AMD Zen 2 (family 0x17 model 0x71), 32 GB RAM |
| Devices | Intel DG1 (`8086:4905`) at `07:00.0` with HDMI, RTL8168 at `03:00.0` |
| Firmware | UEFI; PXE boots `INT/x86_64/BOOTX64.EFI`; the programs come from `x86_64/` in the export root |
| Access | `rshd` on TCP port 2323 (`docs/remote-login.md`); `reboot` works from the shell |

```
make -j16 ARCH=x86_64 INTERACTIVE=1 all
make ARCH=x86_64 INTERACTIVE=1 deploy-nfs
```

`deploy-nfs` does not write to `INT/`: copy `BOOTX64.EFI` there and keep the previous one. The firmware does not initialize
the DG1 as a display, so nothing is on the screen before `gpu-srv` runs, and only someone at the machine can reset it.

The firmware leaves the 4 GiB BAR unassigned; the kernel places it and logs every register it changes
(`DESIGN.md`). An `INTERACTIVE=1` build starts neither `gpu-srv` nor `nfs-srv`: use `svc start`.

### Sound cards

See [Audio bring-up and troubleshooting](audio-bringup.md) for playback, capture, jack switching and QEMU checks.

### HP EliteBook 1040 G4 touchpad

Check `cat /dev/drivers` for `i2c-srv` on 00:15.0 and 00:15.1
(8086:9d60 and 8086:9d61). Both report PCI class 11:80 and can start
with memory decoding off. Check `cat /dev/i2c/ctl` for two DesignWare
adapters and `dmesg` for the ALPS 044e:120a Precision Touchpad at 0x2c.

Check `/dev/mouse` for relative X and Y motion, a left press and release
per physical click, and vertical wheel events during two-finger scrolling.
A two-finger tap should right-click. Scrolling should not. The touchpad
sends one contact per report, so losing the first packet of a scan can
leave a second packet with a live finger and a zero contact count.

### The Surface Pro 3

| | |
|---|---|
| CPU | Core i7-4650U, 2 cores with 4 threads |
| Devices | HD 5000 (`8086:0a26`) with a 2160x1440 panel, xHCI `8086:9c31`, AHCI |
| Network | USB Ethernet adapter, served by `net-srv` |
| Access | `rshd` on TCP port 2323. There is no serial port: a locked up machine needs its power button |

`docs/intel-gen6.md` shows how to replace `gpu-srv` without a reboot.

### Intel Macs

- The loader is 64-bit: `ioreg -l -p IODeviceTree | grep firmware-abi` on macOS has to say `EFI64`.
- Copy `BOOTX64.EFI` to `EFI/BOOT/` on a FAT32 USB stick, hold Option at power-on and choose "EFI Boot".
- Firmware without GOP offers the older UGA protocol, which does not tell where the framebuffer is. The loader paints a
  few pixels, finds them in the prefetchable BARs of the display devices and measures the pitch the same way
  (`hal/x86_64/efi/uga.h`). `fb=uga` on the command line skips GOP. The boot log names the source:
  `[hal] gop framebuffer at ...`. UGA detection has not run on a Mac yet.
- MacBook Air 2011 (Core i7-2677M, HD 3000 `8086:0116`): its firmware offers GOP. Netboot over the Thunderbolt adapter,
  `intel-gen6` 2D and the USB keyboard service work. Build with `GUI=1` for a terminal on the panel; `INTERACTIVE=1` alone
  starts neither `hid-srv` nor `term`. `2dsuite` needs the screen for itself: with `term` running its screen checks fail.

### Open checks on UEFI machines

- Boot-services memory is taken by default since 2026-12-24 (`efi=keep` leaves it). On each UEFI machine (Air, Surface,
  DG1 and AMD machines) look at `[efi] memory:` and `[efi] boot services memory taken` in the boot log, run the self
  tests or a GL demo, and reboot once. A crash or corrupted data early after boot that `efi=keep` cures points at
  firmware or a device still using that memory; note the machine in `docs/memory-management.md`.

### Wireless adapters

Use [Wi-Fi bring-up and performance troubleshooting](wifi-bringup.md) to
trace firmware startup, association and data delivery. Keep an independent
console available when testing reconnects or restarting the network service.

### Broadcom Ethernet (`tg3`)

- `net/drivers/tg3` drives the BCM57765 and BCM57766 chips: Apple's Thunderbolt to Gigabit Ethernet adapter (BCM57762,
  `14e4:1682`) and the Ethernet port of many Intel Macs (`14e4:16b4`, `14e4:1686`). QEMU has no model of them.
  The adapter runs at 1 GBit/s on a MacBook Air 2011.
- There is no Thunderbolt driver: the firmware has to set up the PCIe tunnel, so plug the adapter in before power-on.
  `lspci` then shows it behind several bridges.
- The stack polls the link twice a second; that poll also sets the MAC to the negotiated speed, duplex mode and flow
  control. Jumbo frames, checksum offload, Energy Efficient Ethernet and Wake-on-LAN are not implemented.

## 4. Console limitations

- The serial console takes pasted input at the full 115200 baud (tested with 15 lines of 100
  characters in one burst). `cons-srv` drains the UART on its interrupt (FIFO trigger 8 bytes) and
  while it transmits.
- Text files and reports are read to their end: the shell's `cat`, `dmesg` and `lspci` loop over the
  read offset, which the kernel and the servers honour.

## Kernel Faults on x86

A fault the kernel cannot continue from is printed on the console and stops that CPU:

```
[hal] KERNEL FAULT: page fault (14) cpu=0
  rip=0000007770000000 image=000000001c7ea000 error=0000000000000010 cr2=0000007770000000
  ...
  stack:
```

- This covers faults in the kernel, double faults, NMIs and machine checks (`hal/common/x86_fault.h`). On x86_64 the
  last three have a stack of their own, on x86 the double fault does.
- `rip` minus `image` is the offset in the kernel image of x86_64, which UEFI loads anywhere. The stack words are
  raw; those in the range of the image are mostly return addresses.
- Only the first fault is printed, another CPU that faults meanwhile just stops.
- `machine check left from before this boot` at the start is an error the CPU kept over the reset. Firmware may
  clear it, so a missing line proves nothing.
- A reset without any line came from outside the CPU: the chipset, a watchdog, the power supply, or an error on the
  PCI Express link.

In QEMU the faults can be raised from outside: `mce 0 2 0xbe00000000000135 5 0x1000 0x8c` and `nmi` in the monitor,
page and double faults by setting `$rip` and `$rsp` in gdb while a CPU is in the kernel.

## Correcting a board's RTC at boot

For a board with a known fixed clock error, add `rtc.offset=<seconds>` to
its kernel command line. The signed decimal value is added once to the RTC
reading at startup. For example, `rtc.offset=-3600` corrects a clock one
hour ahead of UTC. The kernel ignores malformed values and offsets outside
±86400 seconds. The option itself leaves the hardware clock unchanged; when
the time is set (`date -s`, `ntpdate`, `/dev/net/ntp`), a PC's clock and the PL031
get it less the offset. Remove the option when the RTC is corrected. This does
not compensate for drift.

## Clock chips on I2C

A board whose clock is a chip on an I2C bus names it on the kernel command
line: `i2c.clock=MODEL@BUS:ADDRESS`, with the bus as in `/dev/i2c/ctl` and the
address in hex, for example `i2c.clock=m41t81s@0:68`. Models: `ds1307` (also
DS1338), `m41t81s`, `mcp7940n`. `i2c-srv` sets the kernel's clock from the chip
when it starts, and the chip whenever the time is set.
