# Device Discovery & User-Space Driver Architecture

## Design Principle
In `krnl`, the kernel + HAL layer only **enumerates buses** and **enforces least-privilege hardware isolation**. Device matching, driver lifecycle management, and actual I/O protocol handling live in user-space services communicating over the planB namespace and `io_uring` IPC.

## 1. Bus Enumeration Layer (Kernel + HAL)
- **PCI / PCIe (`/dev/pci`):** Each HAL implements `hal::HalOps::pci_read32` / `pci_write32` with 12-bit offsets: ECAM on `riscv64` / `aarch64` (DT bus range) and on `x86_64` / `x86` (ACPI MCFG bus range); legacy `0xCF8`/`0xCFC` for offsets < 0x100 on x86; UniNorth on `ppc`; a stub on `mips64`.
- The kernel walks bus 0 and every bridge it finds, including multi-function devices. For each function it:
  - sizes all BARs, 64-bit ones included (`kern/pci.cc`);
  - reads the IRQ line, subsystem IDs, and the PCI and PCIe extended capabilities;
  - grows Resizable BARs inside their upstream bridge window.
  The device table is dynamic (`kern::Vec`). The kernel exposes a parseable text table at `/dev/pci`. A function that no longer responds, switched off by the firmware or unplugged, stays in it with `enabled=0` in place of its resources and driver; all others have `enabled=1`.
- `kDevMap` op 3 returns `abi::PciDevInfo` and maps every memory BAR into the caller's device VA window. Register BARs are uncached; prefetchable BARs can be write-combining on request. Each mapping is reported in `bar[n].{va,map_size,flags}`, so drivers pick their own BARs.
- Writing `bind <bus>:<slot>.<func> <driver>` to `/dev/pci` (requiring `kCapSuper` or `kCapServer`) enables I/O and memory decode in the device's Command register and records the bound driver name. Displays also get the Bus Master bit, all other devices wait for their driver to ask for it.
- The driver turns Bus Master on with `kDevMap` op `kDevMapPciDmaOn` (`usr::pci_dma_on()` in `user/common/pci_client.h`), after the last reset of the device in its start and before it starts a ring. An earlier driver that crashed, the firmware or a boot loader may have left the device running, with rings in memory that has a new owner by now. `bind` and mapping therefore turn the bit off until the driver has asked for it. USB controllers keep it, since the firmware may serve its keyboard until the driver takes over. If a reset clears the Command register (tg3), the driver asks again once its rings are set up. For devices that are not on a PCI bus the helper does nothing.
- A driver that claims the interrupt of its storage, network, sound, USB, FireWire or VirtIO device without having asked is reported in the kernel log ("has not asked for DMA"). `/dev/pci` shows the bit as `bm=`, also for drivers that poll (`pata`, `hda`).
- When the driver process of a function ends, the kernel clears the Bus Master bit. For devices that ignore it, the driver calls `kDevMap` op `kDevMapPciDmaKeep` with 1 once it has stopped what an earlier driver left running, and with 0 once it has stopped the device itself. If it ends in between, its DMA memory (`kDmaAlloc` buffers, pinned and contiguous SHM) stays allocated until the next driver of the function calls the op, so a series of crashes keeps the memory of one driver only. `/dev/pci` shows the amount as `kept_kib=`.
- **Platform / Non-PCI Buses (`/dev/bus`):** Exports non-PCI hardware (e.g., VirtIO-MMIO on `riscv64`/`aarch64`, console UARTs, SGI MACE/IOC3) using the same uniform discovery model.

## 2. User-Space Device Manager (`devmgr`)
- Spawned by `init` at boot with server capabilities.
- Reads `/dev/pci`, decodes each device's `vendor:device` and `class:subclass`, and matches it against a declarative driver table (exact `vendor:device` match first, then `class:subclass` fallback):
  - `1af4:1001` / `1af4:1042` (`virtio-blk`), `8086:7010` (`piix3-ide`), `8086:2922` (`ich9-ahci`), `1b36:0010` (`qemu-nvme`) → `blk-srv`
  - `1af4:1000` / `1af4:1041` (`virtio-net`), `8086:100e` (`intel-e1000`), `10ec:8139` (`rtl8139`), `106b:0021` (`apple-sungem`), `14e4:1682` (`tg3`) → `net-srv`
  - `1234:1111` (`qemu-vga`), `1af4:1050` (`virtio-gpu`) → `gpu-srv`
  - `106b:0022` (`keylargo-macio`) → `macio`
- Binds active drivers via `/dev/pci` (enabling BAR decode) and serves `/dev/drivers` for live inspection of every discovered device, its matched driver, and binding status (`bound`, `available`, `unmatched`).

### Boot devices and isolated driver tests

On PCI systems, `net-srv` binds every NIC and `blk-srv` up to two disk controllers they successfully probe. Each binding names the PCI address, service and owner PID. `detach eth1` in `/net/ctl` and `detach blk1` in `/dev/blk0.ctl` hand a device back; a disk that is open stays, one that is not is written back first, its drive writes its own cache, and the controller is stopped before its DMA memory is freed. That works for AHCI, NVMe, IDE, VirtIO and SCSI adapters and for USB disks, not for FireWire disks and VirtIO disks that are not on a PCI bus. `scan` in either file looks again for everything that is not in use, also for what was detached; a disk gets the lowest free number.

`devmgr` selects an unbound PCI function for `autospawn`. The isolated driver runs with `kCapServer` and obtains access to that function through its PID binding. When the owner exits, the kernel clears both the PID and the driver name. `pcitest` detaches the second NIC and the second AHCI disk for the isolated drivers. On a machine with only the boot controller, it leaves it running and skips the corresponding standalone probe.

Run `bash scripts/test.sh --intel-pci` from the repository root to exercise e1000, Bochs VBE with VirtIO input, ICH9 AHCI and four-core Q35. Set `OVMF` to the x86_64 firmware image when it is installed outside the default QEMU directory. The isolated NIC has a different MAC address from the boot NIC. The isolated AHCI controller uses a copy of the disk image. This lets each driver program its own hardware queues while the boot services continue to serve clients.

### USB devices

`usb-srv` (`usb/usb-srv/`) owns all USB host controllers, PCI class `0c:03`. It enumerates root ports and hubs, notices devices that come and go, and lends interfaces to the class drivers in the other services. One controller can therefore serve a keyboard, a disk, an Ethernet adapter and a sound card at the same time. `init` starts it if `/dev/pci` lists a controller; `/dev/usb` appears once the devices present at boot are enumerated.

| File | Use |
|------|-----|
| `/dev/usb/devices` | one line per device: `<controller>-<port>[.<port>...] id= <vendor>:<product> <speed> cfg=<selected>/<number> if=<interface>:<service>,...` |
| `/dev/usb/ports` | live xHCI root port connection, link state and PORTSC register, including empty ports |
| `/dev/usb/ctl` | protocol of the class drivers (`include/abi/usb.h`), uid 0 only; every open file is a client |

On systems with an eligible PCIe root port, the running USB service checks for newly visible xHCI controllers once a second with `kDevMapPciUsbScan`. It supports a controller directly under a hotplug port and the internal USB branch of the Intel 15d3 Thunderbolt switch (15d4 xHCI). It uses the bus range and memory window reserved by firmware. The firmware must power the switch and bring up the PCIe link. External PCIe tunnels are outside the scope of the scan.

A newly detected controller requests one MSI or MSI-X vector after the kernel restores its BAR. The USB service falls back to polling if allocation or interrupt setup fails. Unbinding releases the vector for reuse. When it disappears, the server disconnects its devices and signals the clients with open pipes. PCI table entries keep their indices for reattachment. The kernel log records controller addition and removal. To check a USB-C Ethernet adapter, boot without it, connect it, and look for the new controller with `cat /dev/klog | grep hotplug`, then check `lsusb` and `ifconfig`.

A client claims the interfaces it uses. Pipes, class requests and requests that change a device need a claim, reading descriptors does not, and only the service selects addresses and configurations. Interfaces and pipes are given back when the file is closed, also by the end of the process.

Requests and control transfers are writes that wait for the reply. Bulk, interrupt and isochronous transfers go through a ring in shared memory, one per pipe, together with the buffers the controller reads and writes, so data is not copied between the processes:

1. The client queues transfers in the ring. It notifies the service only while `UsbEvents::idle` says that the service sleeps.
2. The service checks each entry once, against its own copy, and passes it to the controller. The controller's descriptors are not visible to the client.
3. On completion the service fills in length and status, changes the event word of the client and wakes it. `kIpcRecvWakeFutex` lets a service wait for that word and for its own clients at once.

`usb/core/usb_client.cc` presents a device of the service as a `UsbHcd`, the interface of the host controller drivers (`usb/hcd/`), so `usb_pipe_*()` works in both places. After a restart of `usb-srv` its clients have to be restarted, too.

| Device | Service | Controllers |
|--------|---------|-------------|
| HID keyboards, mice, tablets, touch screens, pens | `hid-srv` | UHCI, OHCI, EHCI, xHCI |
| Mass storage with 512-byte sectors: Bulk-Only (`usb-msc`), USB Attached SCSI (`usb-uas`) | `blk-srv` | UHCI, OHCI, EHCI, xHCI |
| Audio | `snd-srv`, started at boot when there is a PCI sound controller | UHCI, OHCI, xHCI |
| Ethernet: CDC NCM (`usb-ncm`), CDC ECM (`usb-ecm`), RNDIS (`usb-rndis`), ASIX AX88179 (`usb-ax88179`) | `net-srv` | UHCI, OHCI, EHCI, xHCI |

A bulk pipe can have streams (`UsbPipe::streams`, xHCI only): every transfer names its stream, the device picks the stream it works on, and each has a transfer ring of its own. Transfers of different streams finish in any order and are reported in the order queued.

`usb-msc` sends up to 64 KiB in a single READ(10) or WRITE(10) command.
Its data stage uses the largest available pipe buffer (up to 16 KiB on
EHCI and xHCI, 8 KiB on OHCI and 4 KiB on UHCI). If the allocation fails,
the pipe retries with smaller buffers down to 4 KiB. A partial final
sector uses a full block on the wire, preserving unwritten bytes on writes.

`usb-uas` is preferred where a device offers both storage protocols. It splits a request into commands of up to 16 KiB and runs four of them at once through the SCSI core (`ScsiHba::exec_queue`). At SuperSpeed the tag of a command is its stream ID; UAS requires streams there, so without them the disk runs in Bulk-Only mode if it can. At high speed the device announces each data stage instead. Bridges that Linux reports to fail in UAS mode are listed in the driver and use Bulk-Only.

A command without an answer for 20 s, or a failed transfer, ends all commands: the pipes are stopped and the logical unit is reset. If that fails, the interface setting is selected again and the reset repeated, and at last the device is reset through its port. `usb-msc` goes from its Bulk-Only reset to the port directly. A disk that does not come back reports errors until it is plugged in again. Only LUN 0 is used.

`UsbOp::kReset` (`usb::client_reset()`) resets a device through its root or hub port. It needs a claim, and nobody else may have one. Pipes end, interface settings go back to 0; the device keeps its id, address, configuration and claims. If its descriptors have changed it is removed and shows up as a new device.

`blk-srv` takes every USB disk, also those plugged in later, as the lowest free `/dev/blk<n>` with its partitions `/dev/blk<n>p<m>` and their list `/dev/blk<n>.parts`. All disks share one cache; a disk is written back when its last descriptor is closed. When it is unplugged its paths end (`kUnserve`), open descriptors get errors, and the kernel log tells how much was not written. `echo detach blk2 > /dev/blk0.ctl` writes a disk back and gives it up before that; it returns when it is plugged in again or with `echo scan > /dev/blk0.ctl`. Bulk-Only disks are not told to write their own cache, since many sticks do not know that command. File systems are not mounted by themselves. `blk-srv` has one thread: while a new disk spins up, the others wait. A card reader without a card is looked at only once.

`hid-srv` serves every HID interface of every device. `hid/core/hid_report.cc` parses the report descriptor and `hid/core/hid_input.cc` turns reports into events; neither depends on USB. A device without a usable descriptor runs in the boot protocol, described by a built-in descriptor.

| Reports | Events |
|---------|--------|
| Keyboard, keypad, consumer and system control keys | `/dev/kbd`: Set-1 scancodes, Linux key codes for keys without one |
| Mouse: buttons, motion, wheel, tilt | `/dev/mouse`: `kBtn`, `kRel` |
| Tablet, touch screen, pen | `/dev/mouse`: `kAbs` on a scale of 0..65535; the first finger or the tip is the left button, the barrel switch the right one |
| Touchpad | works as a mouse, the mode it starts in; gestures are not implemented |

`scripts/test-hid-report.cc` tests the parser on the host and takes a file with further descriptors. `scripts/usb-hid-device.cc` emulates a composite input device for QEMU.

For Ethernet, enumeration reads every configuration of a device and selects a network function in this order: NCM, ECM, RNDIS, then AX88179. A function that fails to start leaves the choice to the next kind. Realtek RTL8152/RTL8153 adapters need this: their first configuration is vendor specific and a later one is ECM. The AX88179 driver matches the vendor interface on ASIX `0b95:1790`.

`net-srv` takes every supported USB adapter, also those plugged in later, and waits for `usb-srv` at boot only if it finds no other NIC. `net=usb` on the kernel command line puts USB adapters first, and a driver name such as `net=usb-ax88179` allows only that driver (`docs/networking.md`). Each driver can also run in isolation and serve an unused adapter as `/dev/etherN`: `echo detach eth1 > /net/ctl`, `echo spawn usb usb-ecm-drv > /dev/drivers`, `echo scan > /net/ctl`.

The drivers share the transfer queues, notifications and link handling in `net/drivers/usb-net.cc`:

| Driver | Transfer | Setup |
|--------|----------|-------|
| `usb-ecm` | one frame; a transfer that fills its last packet is followed by an empty one | packet filter |
| `usb-ncm` | NTB16 block with many frames, up to 16 KiB, aligned as the device asks | NTB parameters, input size, CRC and datagram size |
| `usb-rndis` | packet messages, several per transfer if the device allows it | initialize, query and set messages; later status messages and keepalives |
| `usb-ax88179` | a frame with an ASIX header on transmit; aligned frames with a packet table on receive | vendor requests for the MAC and PHY, link interrupts |

Frames leave at once while fewer than two transfers are under way. Behind those they are collected, and the next transfer takes all that fit.

`scripts/usb-net-device.cc` emulates such adapters for QEMU's `usb-redir` and reports every message of the host that breaks the protocol. `scripts/test.sh` uses it if `QEMU_REDIR` names a QEMU (i386 or x86_64) built with `--enable-usb-redir`, and otherwise reports these tests as skipped.

## Waits of the disk drivers

`wait_done()` in `blk/drivers/blk_drv.h` is the only wait for a disk. A driver passes what "done" and "acknowledge the interrupt" mean for its device.

- The limit is 20 s by the clock (`kIoTimeoutMs`), as a drive may take 10 to 15 s to spin up. Counts of looks or of interrupts say nothing
  about time: other devices on the line use them up. Resets have the limits of their specification, such as `CAP.TO` of NVMe.
- `kIrqWait` that blocks returns `kErrAgain`; only the repeated call tells whether the interrupt or the time ended it. After four requests in
  a row without their interrupt the driver polls every millisecond.
- While it waits, the driver says that it works (`usr::still_working()`), so clients go on waiting, for 30 s in all.
- A request ends only with its own completion: the command identifier of NVMe, the used index that reaches the available one of VirtIO, the tag of
  USB mass storage, the ORB address of SBP-2.
- After the limit the driver resets the device before it returns, since only that ends the DMA into the buffers. The request fails. A device
  that does not come back is off: its requests fail at once.

`blk-srv` keeps a page that the disk refuses in its cache and answers a sync (a read of length 0, or a write to `/dev/blk0.ctl`) with
`kErrIo`. `ext2-srv` does the same with its blocks, and `fsync()` returns `EIO`. No server writes to fixed raw sectors of a disk: file systems are found
through the partition table and mounted only on request ([mounting.md](mounting.md)), so disks of other systems keep their data.

`ext2-srv` mounts an ext2, ext3 or ext4 volume without writing to it. It stays read only, with the reason in the kernel log ("[ext2]
mounted read only: ..."), if its journal has to be replayed, if it was not unmounted cleanly, or if it has features that writes would
break (RO_COMPAT flags that the server does not keep up to date, such as `metadata_csum` and `uninit_bg`, so the usual ext4 of Linux).
A volume with unknown INCOMPAT flags is not mounted. Requests that would change a read only volume fail with `kErrPerm`.

`scripts/test-nvme.cc` and `scripts/test-virtio-blk.cc` run the drivers on the host against a device that answers late, out of order or never, with a
clock of their own (`scripts/fake-kernel.h`). `/ext2/bin/bench_disk` reads and writes a known pattern from several processes; to see late
answers, slow the disk of QEMU down once it is loaded (`block_set_io_throttle`).

## 3. Planned Next Step: Scoped Per-Device Hardware Capabilities
To move device register I/O completely out of the HAL into standalone user-space PCI drivers (`virtio-blk-drv`, `virtio-net-drv`, `e1000-drv`, `fb-drv`):
1. `kMapMmio` — map only a bound device's BAR physical range (uncached/device memory) into the driver's address space.
2. `kAllocDma` — allocate contiguous physical pages returning `(va, pa)` for descriptor rings / virtqueues.
3. `kIrqBind` / `kIrqAck` — forward the device's IRQ line as a pollable fd (`kPoll`).
4. Dynamic driver spawning by `devmgr` from `/boot` or `/ext2/sbin` with only that device's scoped handle.

## Descriptors of a server that ended

- A descriptor names its server by endpoint and epoch (`service_of()` in `kern/main.cc`). Once the server has ended it
  reaches no server of another path, even when one takes the endpoint.
- A descriptor without a fid (exact path without `kServeOpenNotify`, such as `/dev/cons`) goes on with the next server of
  the same path. While there are such descriptors, no server of another path takes the endpoint.
- A descriptor with a fid (`kServePrefix`, `kServeOpenNotify`) ends with its server, as fids mean nothing to the next one.
- A server can end one of its endpoints itself (`kUnserve`), for example that of an unplugged disk.
  Once there is one, reads and writes fail with `kErrReset`; closing it tells the new server nothing. Open the file again.
- `kIpcRecvAny` hands out the messages of all endpoints of a server in the order of arrival. A read of one file thus
  sees what the same program wrote to another file of the server before, also when it did not wait for the write.
- Test: `libctest serve`, part of the shell's `libctest` (`[sh] server_descriptors OK`). It needs the right to run servers.
