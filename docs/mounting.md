# Mounting File Systems

krnl mounts no disk on its own. At boot only the volume that `root=` names on the kernel command line is mounted, on `/ext2`. Without
`root=`, `/ext2` is an empty volume in memory, and its contents are gone at power-off. All other volumes are mounted on request.

## Naming a volume

| Name | Volume |
|------|--------|
| `/dev/blk0p2` | this partition (or a whole disk without a partition table, `/dev/blk1`) |
| `PARTUUID=...` | partition with this ID: the GUID of GPT, or disk signature and number of MBR (`1234abcd-02`), as in `/dev/blk0.parts` |
| `UUID=...`, `LABEL=...` | ext2, ext3 or ext4 file system with this ID or label, as `blkid` shows them |
| `bootfs` | Embedded ext2 image, writable in RAM for this boot |
| `tftp` | `root=` only: the image `ext2-net.img` of the TFTP server, loaded into memory |

`UUID=` and `LABEL=` do not find FAT, exFAT, ISO 9660 and HFS+ volumes: use `PARTUUID=` or the device path for them.

The order of the disks may change between boots, so prefer an ID to `/dev/blkN`. A name that fits several volumes is refused.

## root=

    root=/dev/blk0p2
    root=UUID=11111111-2222-3333-4444-555555555555

- krnl waits up to 15 s for the volume, since a USB disk appears late. After that it logs `[mount] ...: not found, or not unique`, and
  `/ext2` is in memory.
- The volume is mounted for writing under the rules below. Mounting alone writes nothing to it.
- The command line comes from the boot loader (see [remote-login.md](remote-login.md) for x86), and from `bootargs` in `/chosen` of the device
  tree or Open Firmware on aarch64, riscv64, ppc, ppc64 and sparc64. mips64 passes none.
- GRUB, EFI: `chainloader /BOOTX64.EFI root=UUID=...`
- `make run` passes `CMDLINE`, by default `root=/dev/blk0p2`: the partition of `build/<arch>/disk.img`.

## mount and umount

    mount LABEL=data /data
    mount /dev/blk1p1 /usb rw
    umount /usb

- Only uid 0 can do this. A volume is read only unless `rw` is given.
- init starts a server for the volume: `ext2-srv`, `fat-srv`, `iso9660-srv` or `hfs-srv`, the first one that knows the format. ISO 9660 and HFS+
  are always read only. ext2, ext3 and ext4 stay read only if writing is not safe; the kernel log has the reason
  (see [device-model.md](device-model.md)).
- `umount` stores all changes and ends the server. It fails while files of the volume are open. `/ext2` cannot be unmounted.
- A mount is given up after 30 s. init restarts no crashed service and answers no other request on `/proc/svc` while it lasts.
- The server opens the volume exclusively, so it cannot be mounted twice.
- The shell passes the command to init through `/proc/svc`: `echo "mount LABEL=data /data" > /proc/svc` does the same.

`mount <service> <directory>` with any other first argument binds the path of a service, as before.

## exFAT

The FAT service recognizes exFAT 1.x on a partition or a whole disk. Use
`mount /dev/blk0p1 /sd` and `umount /sd` with the actual volume name.
The default mount is read only. The service does not repair damaged volumes.
It checks the main boot region and file entry checksums. It follows FAT
chains and contiguous streams and returns zeros for uninitialized file data.

For regular file writes, use `mount /dev/blk0p1 /sd rw` on a clean
single-FAT volume with a contiguous allocation bitmap. The service supports
creation with printable ASCII names, overwrite, append, truncation and
removal of closed files. A new entry must fit in existing directory space.
Directory creation, directory removal and rename are unsupported. Use
`umount /sd` before disconnecting the device. The service sets the dirty
flag before the first change and clears it after flushing on unmount.

Volumes are limited to 32-bit counts of 512-byte blocks. Names are exposed
as UTF-8 with case folding for ASCII letters only. The 32-bit file size
in StatInfo saturates at 4 GiB minus one byte. The read path uses 64-bit
offsets. The generic service listing in `/proc/mounts` does not describe
a volume's effective write permissions.

To run the host tests for fragmented and contiguous files, partial reads,
UTF-16 names, allocation, truncation, failed flushes and checksums, build and run the test from the repository root.

```sh
c++ -std=c++20 -Iinclude fs/fat-srv/test/exfat.cc -o /tmp/krnl-exfat-test
/tmp/krnl-exfat-test
```

## Booting with an embedded ext2 image

For a standalone x86_64 kernel, pass the path to an existing ext2 image at build time.

    make ARCH=x86_64 INTERACTIVE=1 LIVE_ROOT_IMAGE=/path/to/root.ext2 build/x86_64-efi/krnl.bzImage

Boot with `root=bootfs`. The ext2 server maps `/boot/live-root.ext2` privately.
Changes disappear on reboot or kexec. No disk or network server is required.
Include only files suitable for distribution with the kernel. Omit
`LIVE_ROOT_IMAGE` on the next build to remove the payload.
