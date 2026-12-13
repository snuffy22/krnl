#!/usr/bin/env bash
# Multi-architecture build and headless QEMU smoke-test runner
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

TARGETS=(riscv64 aarch64 x86 x86_64 ppc mips64)

for arch in "${TARGETS[@]}"; do
    rm -f build/test-disk.img
    echo "=== Testing ARCH=${arch} ==="
    if [[ "${arch}" == "mips64" ]]; then
        make --no-print-directory ARCH="${arch}" DISK_IMG=build/test-disk.img all > /dev/null
        out="$(timeout 25 script -qec "make --no-print-directory ARCH=${arch} DISK_IMG=build/test-disk.img run" /dev/null < /dev/null 2>&1 | tr -d '\r' || true)"
    else
        make --no-print-directory ARCH="${arch}" DISK_IMG=build/test-disk.img all build/test-disk.img > /dev/null
        out="$(timeout 15 make --no-print-directory ARCH="${arch}" DISK_IMG=build/test-disk.img run < /dev/null 2>&1 || true)"
    fi
    echo "${out}" | grep -E "^\[(kern|user|cons-srv|sh|smp)" || true

    # De-interleave kernel [kern]/[smp] UART prints that preempt cons-srv mid-line.
    sh_out=$(printf '%s\n' "${out}" | tr -d '\r' | python3 -c "import sys,re; print(re.sub(r'\[(kern|smp)\][^\n]*\n', '', sys.stdin.read()))")
    # The fault and the watchdog must refer to the server started by restarttest.
    tmpfs_pid=$(sed -nE 's/.*\[sh\] server_restart OK .*respawned=#([0-9]+), read=OK\).*/\1/p' <<<"$sh_out")
    for pattern in \
        "\[kern\] krnl booting on" \
        "\[kern\] spawned task #0 \(init\)" \
        "\[kern\] spawned task #1 \(cons-srv\)" \
        "\[kern\] spawned task #4 \(net-srv\)" \
        "\[kern\] spawned task #5 \(tmpfs-srv\)" \
        "\[kern\] spawned task #7 \(sh\)" \
        "\[cons-srv\] driving UART directly from U-mode \(zero-copy SHM \+ IRQ delegated, /dev/ttyS0\.\.\)" \
        '\[sh\] \$ ls' \
        '\[sh\] boot/ dev/ etc/ fs/ net/ proc/ srv/ tmp/' \
        '\[sh\] \$ mounts' \
        'cons-srv /dev/cons devfs rw 0 0' \
        'proc /proc procfs ro 0 0' \
        '\[sh\] \$ cat /dev/bus' \
        '\[sh\] cons\(kind=' \
        '\[sh\] \$ cat /etc/motd' \
        '\[sh\] \$ cat /etc/version' \
        '\[sh\] \$ cat /tmp/note' \
        '\[sh\] hello from planB tmpfs!' \
        '\[sh\] \$ cat /net/mac' \
        '\[sh\] \$ cat /net/arp' \
        '\[sh\] \$ ping 10\.0\.2\.2' \
        '\[sh\] tcp_handshake=OK http=200' \
        '\[sh\] \$ cat /net/dns' \
        '\[sh\] \$ nettest' \
        '\[sh\] net_clone OK \(tcp=200 udp=hello-udp-clone' \
        '\[sh\] ip=' \
        '\[sh\] tcp_listen OK \(accepted=2 rx=ping-server reply=pong-client\)' \
        '\[sh\] \$ ps' \
        '\[sh\] #0 init' \
        '\[sh\] \$ bind /my/note /tmp/note' \
        '\[sh\] kmap_heap OK \(libusr malloc/free/coalesce\)' \
        '\[kern\] user fault isolated! killing task #' \
        '\[sh\] fault_child reaped \(exit=[12][0-9][0-9]\)' \
        '\[sh\] pipe_rx=hello-via-kpipe!' \
        '\[sh\] poll OK \(out=1 in=1 hup=1\)' \
        '\[sh\] persistent-disk-ok' \
        '\[sh\] mv OK' \
        '\[sh\] line1\+line2' \
        '\[sh\] sectors=[0-9]+/1920 inodes=[0-9]+/128' \
        '\[sh\] beta-block-data' \
        '\[sh\] vfs_unlink OK \(alpha=ENOENT\)' \
        '\[sh\] \$ fstest' \
        '\[sh\] kpfs_v3 OK \(dir=2 big=1200B/3blk hits=[1-9]' \
        '\[sh\] \$ ls /fs' \
        'sub/' \
        '\[sh\] \$ ls /fs/sub' \
        '\[sh\] big' \
        '\[sh\] \$ exectest' \
        '\[sh\] elf_exec OK \(bytes=[0-9]+, exit=0\)' \
        '\[sh\] cp OK \(bytes=[0-9]+\)' \
        '\[sh\] disk_exec OK \(/fs/bin/hello, bytes=[0-9]+, exit=0' \
        '\[sh\] pipeline_out=lines=1 words=[0-9]+ bytes=[0-9]+' \
        '\[sh\] \$ smptest' \
        '\[sh\] smp_spawn OK \(tid=[0-9]+, exit=0\)' \
        '\[sh\] smp_xcore_pipe OK \(rx=hello-from-core1! exit=0\)' \
        '\[sh\] vm_wx OK \(wx=EPERM ro_fault=[1-9][0-9]* unmap_fault=[1-9][0-9]*\)' \
        '\[sh\] thread_futex OK \(threads=2 counter=40 wake=2\)' \
        '\[sh\] srv_mount OK \(srv=fs,tmpfs mount_read=OK umount=ENOENT\)' \
        '\[sh\] fs_stat OK \(mode=0755 size=18 lsl=-rwxr-xr-x\)' \
        '\[sh\] kpfs_v5 OK \(inodes=15/64\)' \
        '\[sh\] uid_perm OK \(uid=1000 secret=EPERM persist_ro=OK persist_wr=EPERM\)' \
        '\[sh\] klog_syslog OK \(klog=OK syslog=/fs/var/syslog exit=0\)' \
        '\[sh\] rtc_alarm OK \(date=20[0-9]{2}-[0-9]{2}-[0-9]{2} alarm_exit=142\)' \
        '\[sh\] fork_exec OK \(fork_pipe=OK exec_exit=0\)' \
        '\[sh\] cow_fork OK \(faults=[2-9][0-9]* exit=0\)' \
        '\[sh\] sig_handler OK \(usr1=OK alrm=OK ign=OK exit=0\)' \
        '\[sh\] sh_script OK \(var=hello-rc-ok chain=OK if=OK for=abc rc=/fs/etc/rc\)' \
        '\[sh\] fs_sym_lock OK \(symlink=OK rmdir=ENOTEMPTY/ok flock=EAGAIN/sh2\)' \
        '\[sh\] multiuser_svc OK \(login=guest/root svc_start=OK svc_stop=OK\)' \
        '\[sh\] nc_stream OK \(rx=NC-OK:part1-part2-END exit=0\)' \
        '\[sh\] mmap_shared OK \(shared_fork=OK boot_elf=OK fs_mmap=OK\)' \
        '\[sh\] socketpair OK \(duplex=OK shm_pass=OK hup=OK exit=0\)' \
        '\[sh\] pie OK \(reloc=OK dynamic_base=OK exit=0\)' \
        '\[sh\] demand_paging OK \(lazy=OK stack_grow=OK guard=OK exit=0\)' \
        '\[sh\] sched_prio OK \(prio=OK aff=OK exit=0\)' \
        '\[sh\] ns_scale OK \(unshare=OK whiteout=OK shm16k=OK exit=0\)' \
        '\[sh\] rootfs_kpfs6 OK \(sectors=1920 inodes=128 sync=OK pie_disk_exec=0\)' \
        '\[sh\] net2_rng OK \(backlog=2 dhcp=OK urandom=OK\)' \
        '\[sh\] posix_libc OK \(fork_pipe=OK malloc=OK snprintf=OK urandom=OK exit=0\)' \
        '\[sh\] ext2_rw OK \(host_read=OK mkdir=OK write_read=OK unlink=OK rename=OK indirect_exec=0 mbr=OK bin_exec=OK\)' \
        '\[sh\] pci_bus OK \(devs=[0-9]+ bound=[0-9]+ blk=[01] net=[01] spawn=OK\)' \
        '\[sh\] hid_input OK \(drv=ps2-i8042 kbd=A mouse=5,2,L\)' \
        '\[sh\] fb_gfx OK \([0-9]+x[0-9]+x32 pitch=[0-9]+ fmt=xrgb8888 drv=(boot-fb|bochs-vbe|mem-fb) hw=[01] hw_cursor=[01] px=0x112233 term=OK\)' \
        '\[sh\] ipc_bench OK \(fs500=[0-9]+us svc250=[0-9]+us batch512=[0-9]+us\)' \
        '\[sh\] pipeline_out=last-line-ok' \
        '\[sh\] \$ captest' \
        '\[sh\] cap_attenuate OK \(sandbox child: dev=EPERM spawn=EPERM bind=EPERM\)' \
        '\[sh\] stat /fs/sub kind=2 size=0' \
        '\[sh\] reap_stress OK \(reaped=12, unmap=OK\)' \
        '\[sh\] pipeline_out=MULTI-PROC-PIPE!' \
        '\[sh\] PIPE-TO-FILE' \
        '\[sh\] bg pid=[0-9]+' \
        '\[sh\] wait pid=[0-9]+ exit=0' \
        '\[kern\] killed task #5 \(tmpfs-srv\)' \
        '\[sh\] server_restart OK \(killed=#5, dead=ENOENT, respawned=#[0-9]+, read=OK\)' \
        "\[kern\] user fault isolated! killing task #$tmpfs_pid \(tmpfs-srv\)" \
        "\[sh\] watchdog OK \(crashed=#$tmpfs_pid exit=[12][0-9][0-9] respawned=#[0-9]+ io=OK\)" \
        '\[sh\] uptime_ms=[0-9]+ ticks=[0-9]+' \
        '\[sh\] sleep 20ms OK \(dt_ticks=[1-9][0-9]*\)' \
        '\[sh\] pid=7 name=sh state=R core=0 pages=[0-9]+ caps=0x[0-9a-f]+' \
        '\[sh\] 0:svc\(/dev/cons\) 1:ticks' \
        '#7:sh\(R,t=[0-9]+,sw=[0-9]+,pg=[0-9]+,fds=[0-9]+\)' \
        '\[sh\] cap_audit OK \(init=0x7f cons=0x3 blk=0x6 fs=0x2 net=0xa sh=0x70\)' \
        '\[sh\] cons-srv:#1 blk-srv:#2 fs-srv:#3 net-srv:#4 tmpfs-srv:#5 restarts=0' \
        '\[sh\] svc_mgr OK \(/proc/svc restarts=1\)' \
        '\[sh\] tty_sigint OK \(edit=ac raw=OK sigint_exit=130\)' \
        '\[sh\] PATH=/ext2/bin:/fs/bin:/boot TMPDIR=/ext2/tmp USER=krnl' \
        '\[sh\] pipeline_out=hello-grep-ok' \
        '\[sh\] pipeline_out=first-line' \
        '\[sh\] pipeline_out=(00000000  )?6b 72 6e 6c' \
        '\[sh\] httpd OK \(meminfo=200 fs=200 exit=0\)' \
        '\[sh\] rshd_pty OK \(rx=pty-rsh-ok exit=0\)' \
        '\[sh\] ps mounts args env cwd meminfo top uptime cpuinfo cmdline rtc svc 0/ ' \
        '\[sh\] .*ticks time bus klog rtc pci acpi null zero urandom power' \
        '\[sh\] cd: /nonexistent: no such directory' \
        '\[sh\] cd: /fs/persist: not a directory' \
        '\[sh\] \$ cd /fs' \
        '\[sh\] /fs$' \
        '\[sh\] \$ cat persist' \
        '\[sh\] free_pages=[0-9]+ total_pages=[0-9]+ shm_active=[0-9]+ c1_cache=[0-9]+ tasks=[0-9]+' \
        '\[sh\] shm_refcount OK \(id=[0-9]+ unmap=OK\)' \
        "\[sh\] ticks=" \
        "\[sh\] exit 0" \
        "\[user #6\] Hello via zero-copy SHM! \(dev_map=EPERM" \
        "\[kern\] all client tasks exited"
    do
        if ! echo "${out}" | grep -Eq "${pattern}" && ! echo "${sh_out}" | grep -Eq "${pattern}"; then
            echo "FAIL (${arch}): missing expected pattern: ${pattern}"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
    done

    if [[ "${arch}" == "riscv64" || "${arch}" == "aarch64" || "${arch}" == "x86_64" ]]; then
        if ! echo "${out}" | grep -Eq "\[smp\] core 1 executed U-mode task \(aspace=1, syscalls=4\) OK"; then
            echo "FAIL (${arch}): missing Core 1 U-mode execution"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[smp\] core 0 <-> core 1 inter-core IPI ping/pong OK \(reply=0x1235\)"; then
            echo "FAIL (${arch}): missing SMP inter-core ping/pong"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[smp\] core 1 multi-kernel scheduler running tmpfs-srv \(/tmp/note\)"; then
            echo "FAIL (${arch}): missing Core 1 multi-kernel tmpfs-srv"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "xcore_ipc=[1-9]"; then
            echo "FAIL (${arch}): missing cross-core IPC replies"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[smp\] core 1 dynamically executed & reaped task #[0-9]+ \(c1_pmm_free=16\)"; then
            echo "FAIL (${arch}): missing dynamic Core 1 kSpawn & reap"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${sh_out}" | grep -Eq "c1\(t=[0-9]+,ran=[2-9]"; then
            echo "FAIL (${arch}): missing Core 1 per-core /proc/top accounting"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
    fi

    if [[ "${arch}" == "riscv64" || "${arch}" == "aarch64" || "${arch}" == "x86" || "${arch}" == "x86_64" ]]; then
        if ! echo "${out}" | grep -Eq "\[sh\] Welcome to krnl planB USTAR FS!"; then
            echo "FAIL (${arch}): missing sh cat /etc/motd output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[sh\] etc/motd etc/version"; then
            echo "FAIL (${arch}): missing sh ls multi-file output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[sh\] krnl 0\.16 \(planB multi-server microkernel\)"; then
            echo "FAIL (${arch}): missing sh cat /etc/version output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[sh\] 52:54:00:12:34:56 \(tx=1\)"; then
            echo "FAIL (${arch}): missing virtio-net MAC / TX DMA output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[sh\] gw=10\.0\.2\.2 mac=52:55:0a:00:02:02 udp_tx=1"; then
            echo "FAIL (${arch}): missing real ARP reply / UDP TX output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 ok"; then
            echo "FAIL (${arch}): missing real ICMP Echo Reply output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "\[sh\] 10\.0\.2\.3 dns_rx=1 rcode=[0-9]+.*rx_repost=[2-9] irq=[1-9]"; then
            echo "FAIL (${arch}): missing real UDP DNS / RX replenishment output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "state=ESTABLISHED wire_tcp=1 tx=14\)" && ! echo "${sh_out}" | grep -Eq "state=ESTABLISHED wire_tcp=1 tx=14\)"; then
            echo "FAIL (${arch}): missing real wire IPv4/TCP segment output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! echo "${out}" | grep -Eq "virtio-blk\(.*virtio-net\("; then
            echo "FAIL (${arch}): missing /dev/bus VirtIO device registry entries"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
    fi
    if [[ "${arch}" == "ppc" ]]; then
        for netpat in \
            "\[sh\] 52:54:00:12:34:56 \(tx=1\)" \
            "\[sh\] gw=10\.0\.2\.2 mac=52:55:0a:00:02:02 udp_tx=1" \
            "\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 ok" \
            "\[sh\] 10\.0\.2\.3 dns_rx=1 rcode=0 a=127\.0\.0\.1 rx_repost=[2-9]" \
            "state=ESTABLISHED wire_tcp=1 tx=14\)" \
            "virtio-blk\(.*virtio-net\("
        do
            if ! grep -Eq "${netpat}" <<<"${out}" && ! grep -Eq "${netpat}" <<<"${sh_out}"; then
                echo "FAIL (ppc): missing real VirtIO-net-pci pattern: ${netpat}"
                exit 1
            fi
        done
    fi
    # Verify real PCI bus enumeration & devmgr driver binding on PCI-capable platforms.
    if [[ "${arch}" != "mips64" ]]; then
        if ! grep -Eq '\[sh\] pci_bus OK \(devs=[1-9][0-9]* bound=[1-9][0-9]*' <<<"${out}"; then
            echo "FAIL (${arch}): expected >= 1 enumerated & bound PCI device via devmgr"
            exit 1
        fi
    fi
    if [[ "${arch}" == "x86" || "${arch}" == "x86_64" || "${arch}" == "ppc" ]]; then
        if ! grep -Eq '\[sh\] pci_bus OK \(devs=[1-9][0-9]* bound=[1-9][0-9]* blk=1 net=1 spawn=OK\)' <<<"${out}"; then
            echo "FAIL (${arch}): expected PCI blk + net devices bound by devmgr"
            exit 1
        fi
    fi

    # Verify the modified ext2 partition passes Linux e2fsck with zero errors on VirtIO-blk targets!
    if [[ "${arch}" == "riscv64" || "${arch}" == "aarch64" || "${arch}" == "x86" || "${arch}" == "x86_64" || "${arch}" == "ppc" ]]; then
        dd if=build/test-disk.img of=build/test-ext2.img bs=512 skip=2048 status=none
        if ! /sbin/e2fsck -fn build/test-ext2.img >/dev/null 2>&1; then
            echo "FAIL (${arch}): host e2fsck reported errors on modified ext2 partition!"
            /sbin/e2fsck -fn build/test-ext2.img || true
            exit 1
        fi
    fi

    echo "PASS (${arch})"
done

echo "=== Testing Intel e1000 PCI NIC (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
e1k_out="$(timeout 15 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0,guestfwd=tcp:10.0.2.100:80-null -device e1000,netdev=net0,mac=52:54:00:12:34:56 \
    -kernel build/x86-pc-bios/krnl.elf < /dev/null 2>&1 || true)"
for pat in \
    'e1000-net\(pci=0x[0-9a-f]+,irq=[0-9]+\)' \
    '\[sh\] 52:54:00:12:34:56 \(tx=1\)' \
    '\[sh\] gw=10\.0\.2\.2 mac=52:55:0a:00:02:02 udp_tx=1' \
    '\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 ok' \
    '\[sh\] 10\.0\.2\.3 dns_rx=1 rcode=0 a=127\.0\.0\.1' \
    'state=ESTABLISHED wire_tcp=1 tx=14\)' \
    '\[sh\] ether_drv OK \(drv=e1000-drv pid=[0-9]+ caps=0x2 mac=52:54:00:12:34:56 tx=OK\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${e1k_out}"; then
        echo "FAIL (e1000): missing expected pattern: ${pat}"
        echo "${e1k_out}"
        exit 1
    fi
done
echo "PASS (e1000)"

echo "=== Testing Bochs VBE Framebuffer + VirtIO-Input PCI (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
fb_out="$(timeout 15 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -device bochs-display -device virtio-keyboard-pci \
    -kernel build/x86-pc-bios/krnl.elf < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] hid_input OK \(drv=virtio-input kbd=A mouse=5,2,L\)' \
    '\[sh\] fb_gfx OK \(320x200x32 pitch=1280 fmt=xrgb8888 drv=bochs-vbe hw=1 hw_cursor=[01] px=0x112233 term=OK\)' \
    '\[sh\] gpu_drv OK \(drv=bochs-vbe-drv 320x200x32 pitch=1280\)' \
    '\[sh\] hid_drv OK \(drv=virtio-input-drv hw=1\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${fb_out}"; then
        echo "FAIL (bochs-vbe+virtio-input): missing expected pattern: ${pat}"
        echo "${fb_out}"
        exit 1
    fi
done
echo "PASS (bochs-vbe+virtio-input)"

echo "=== Testing Intel ICH9 AHCI SATA + ext2 (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
ahci_out="$(timeout 15 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device ahci,id=ahci -device ide-hd,drive=hd0,bus=ahci.0 \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -kernel build/x86-pc-bios/krnl.elf < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] persistent-disk-ok' \
    '\[sh\] ext2_rw OK \(host_read=OK mkdir=OK write_read=OK unlink=OK rename=OK indirect_exec=0 mbr=OK bin_exec=OK\)' \
    '\[sh\] blk_drv OK \(drv=ahci-drv pid=[0-9]+ caps=0x2 mbr=0x55aa\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${ahci_out}"; then
        echo "FAIL (ahci): missing expected pattern: ${pat}"
        echo "${ahci_out}"
        exit 1
    fi
done
echo "PASS (ahci)"

echo "=== Testing 4-core SMP (riscv64 -smp 4) ==="
rm -f build/test-disk.img
make -s ARCH=riscv64 DISK_IMG=build/test-disk.img build/test-disk.img
smp4_out="$(timeout 15 qemu-system-riscv64 -machine virt -smp 4 -nographic -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-device,drive=hd0 \
    -netdev user,id=net0 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56 \
    -kernel build/riscv64-qemu-virt/krnl.elf < /dev/null 2>&1 || true)"
for pat in \
    '\[kern\] pmm: .*cpus=4' \
    '\[smp\] online_cpus=4 mask=0xf ipi_all=OK' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${smp4_out}"; then
        echo "FAIL (smp4): missing expected pattern: ${pat}"
        echo "${smp4_out}"
        exit 1
    fi
done
echo "PASS (smp4)"

echo "=== Testing x86_64 UEFI Q35 (ACPI MADT + IOAPIC + AHCI + GOP) ==="
rm -f build/test-disk.img build/x86_64-efi/esp/NvVars
make -s ARCH=x86_64 DISK_IMG=build/test-disk.img build/test-disk.img
q35_out="$(timeout 25 qemu-system-x86_64 -machine q35 -smp 4 -nographic -no-reboot -m 128M \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/qemu/edk2-x86_64-code.fd \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device ide-hd,drive=hd0,bus=ide.0 \
    -drive format=raw,file=fat:rw:build/x86_64-efi/esp,if=none,id=esp0 \
    -device ide-hd,drive=esp0,bus=ide.1,bootindex=1 \
    -device pcie-root-port,id=rp0,slot=1 \
    -netdev user,id=net0 -device e1000,netdev=net0,bus=rp0,mac=52:54:00:12:34:56 < /dev/null 2>&1 || true)"
for pat in \
    '\[acpi\] madt cpus=4 lapic=0xfee00000 ioapic=0xfec00000 iso0=2 ecam=0x[0-9a-f]+ buses=0\.\.[0-9]+' \
    '\[smp\] online_cpus=4 mask=0xf ipi_all=OK' \
    '\[sh\] persistent-disk-ok' \
    '\[sh\] acpi=ok cpus=4 lapic=0xfee00000 ioapic=0xfec00000 ecam=0x[0-9a-f]+ bus=0\.\.[0-9]+' \
    '\[sh\] ext2_rw OK' \
    '\[sh\] ether_drv OK \(drv=e1000-drv' \
    '\[sh\] blk_drv OK \(drv=ahci-drv' \
    '\[sh\] fb_gfx OK .*drv=boot-fb hw=1 hw_cursor=[01] px=0x112233 term=OK\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${q35_out}"; then
        echo "FAIL (x86_64-q35): missing expected pattern: ${pat}"
        echo "${q35_out}"
        exit 1
    fi
done
echo "PASS (x86_64-q35)"

echo "=== Testing NVMe PCIe Storage + ext2 (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
nvme_out="$(timeout 15 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device nvme,drive=hd0,serial=krnl-nvme \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -kernel build/x86-pc-bios/krnl.elf < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] persistent-disk-ok' \
    '\[sh\] ext2_rw OK \(host_read=OK mkdir=OK write_read=OK unlink=OK rename=OK indirect_exec=0 mbr=OK bin_exec=OK\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${nvme_out}"; then
        echo "FAIL (nvme): missing expected pattern: ${pat}"
        echo "${nvme_out}"
        exit 1
    fi
done
echo "PASS (nvme)"

echo "=== Testing xHCI USB 3.0 + USB HID Keyboard & Mouse (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
xhci_out="$(timeout 15 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
    -kernel build/x86-pc-bios/krnl.elf < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] hid_input OK \(drv=xhci-usb kbd=A mouse=5,2,L\)' \
    '\[sh\] usb_drv OK \(drv=xhci-drv kbd=[1-9] mouse=[1-9]\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${xhci_out}"; then
        echo "FAIL (xhci): missing expected pattern: ${pat}"
        echo "${xhci_out}"
        exit 1
    fi
done
echo "PASS (xhci)"

echo "=== Testing x86_64 Diskless UEFI TFTP Net-Boot (no local ext2 disk) ==="
rm -f build/x86_64-efi/esp/NvVars
make -s ARCH=x86_64 pxe-stage
pxe_out="$(timeout 25 qemu-system-x86_64 -machine pc -smp 2 -nographic -no-reboot -m 128M \
    -drive if=pflash,format=raw,readonly=on,file=/usr/share/qemu/edk2-x86_64-code.fd \
    -drive format=raw,file=fat:rw:build/x86_64-efi/esp,if=ide \
    -netdev user,id=net0,tftp=$(pwd)/build/pxe,bootfile=BOOTX64.EFI \
    -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] pxe_tftp OK \(diskless_ext2=OK\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${pxe_out}"; then
        echo "FAIL (x86_64-pxe): missing expected pattern: ${pat}"
        echo "${pxe_out}"
        exit 1
    fi
done
echo "PASS (x86_64-pxe)"

if [ -r /dev/dri/renderD128 ]; then
    echo "=== Testing x86_64 VirtIO-GPU VirGL 3D (OpenGL gldemo + Vulkan SPIR-V vkdemo) ==="
    make -s ARCH=x86_64 INTERACTIVE=1 GUI=0 -j8
    virgl_out="$(LIBGL_DRIVERS_PATH=/usr/lib64/dri LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
        python3 - <<'PYEOF'
import os, socket, struct, subprocess, sys, time
vnc_sock = "/tmp/krnl_test_virgl_vnc.sock"
mon_sock = "/tmp/krnl_test_virgl_mon.sock"
for p in (vnc_sock, mon_sock):
    if os.path.exists(p): os.unlink(p)
cmd = [
    "qemu-system-x86_64", "-machine", "pc", "-smp", "2", "-no-reboot", "-m", "256M",
    "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/qemu/edk2-x86_64-code.fd",
    "-drive", "format=raw,file=fat:rw:build/x86_64-efi/esp,if=ide",
    "-display", "egl-headless", "-vnc", f"unix:{vnc_sock}", "-vga", "none",
    "-device", "virtio-vga-gl,id=gpu0", "-serial", "stdio",
    "-monitor", f"unix:{mon_sock},server,nowait",
]
proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
for _ in range(50):
    if os.path.exists(vnc_sock): break
    time.sleep(0.1)
vnc = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
vnc.connect(vnc_sock)
ver = vnc.recv(12); vnc.sendall(ver); vnc.recv(16); vnc.sendall(b"\x01"); vnc.recv(4); vnc.sendall(b"\x01")
sinit = vnc.recv(64)
vw, vh = struct.unpack(">HH", sinit[:4])
vnc.sendall(struct.pack(">BBHii", 2, 0, 2, 0, -223))
time.sleep(4.5)
proc.stdin.write(b"echo start gpu-srv > /proc/svc\n"); proc.stdin.flush()
time.sleep(1.0)
proc.stdin.write(b"gldemo 2\n"); proc.stdin.flush()
time.sleep(2.0)
proc.stdin.write(b"vkdemo 2\n"); proc.stdin.flush()
time.sleep(2.0)
vnc.settimeout(1.5)
vnc.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, vw, vh))
raw = b""
try:
    while len(raw) < 1280 * 800 * 4 + 256:
        chunk = vnc.recv(65536)
        if not chunk: break
        raw += chunk
except socket.timeout:
    pass
def parse_rfb(buf):
    pos, rects = 0, []
    while pos + 4 <= len(buf) and buf[pos] == 0:
        nrects = struct.unpack(">H", buf[pos + 2:pos + 4])[0]; pos += 4
        for _ in range(nrects):
            if pos + 12 > len(buf): return rects
            rx, ry, rw, rh, enc = struct.unpack(">HHHHi", buf[pos:pos + 12]); pos += 12
            if enc == -223: rects.append(("resize", rw, rh, b""))
            elif enc == 0 and pos + rw * rh * 4 <= len(buf):
                rects.append(("raw", rw, rh, buf[pos:pos + rw * rh * 4])); pos += rw * rh * 4
    return rects
rects = parse_rfb(raw)
for kind, rw, rh, _ in rects:
    if kind == "resize":
        vnc.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, rw, rh))
        raw2 = b""
        try:
            while len(raw2) < rw * rh * 4 + 64:
                chunk = vnc.recv(65536)
                if not chunk: break
                raw2 += chunk
        except socket.timeout:
            pass
        rects = parse_rfb(raw2); break
uniq = set()
for kind, rw, rh, px in rects:
    if kind == "raw":
        for o in range(0, len(px), 4 * 16):
            uniq.add((px[o + 2], px[o + 1], px[o]))
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(mon_sock); time.sleep(0.1); s.sendall(b"quit\n"); s.close(); vnc.close()
out, _ = proc.communicate(timeout=5)
print(out.decode(errors="replace"))
print(f"VIRGL_UNIQUE_COLORS={len(uniq)}")
PYEOF
    )"
    for pat in \
        '\[gldemo\] drv=virtio-virgl [0-9]+x[0-9]+ hw3d=1 zbuf=1' \
        '\[gldemo\] done rendered=2' \
        '\[vkdemo\] drv=virtio-virgl [0-9]+x[0-9]+ hw3d=1 spirv=OK tgsi_len=[1-9][0-9]*' \
        '\[vkdemo\] done rendered=2' \
        'VIRGL_UNIQUE_COLORS=[1-9][0-9]{2,}'
    do
        if ! grep -Eq "${pat}" <<<"${virgl_out}"; then
            echo "FAIL (x86_64-virgl): missing expected pattern: ${pat}"
            echo "${virgl_out}"
            exit 1
        fi
    done
    if grep -Eq 'Illegal command buffer|failed to dispatch' <<<"${virgl_out}"; then
        echo "FAIL (x86_64-virgl): virglrenderer error detected"
        echo "${virgl_out}"
        exit 1
    fi
    echo "PASS (x86_64-virgl)"
fi

echo "=== ALL TARGETS PASSED ==="
