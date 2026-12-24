#!/usr/bin/env bash
# Multi-architecture build and headless QEMU smoke-test runner
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

export OVMF="${OVMF:-/usr/share/qemu/edk2-x86_64-code.fd}"

# test.sh [--smp] [arch...]: the given architectures only, otherwise all of them and the emulated devices.
# --smp adds runs with more CPUs, --intel-pci runs only the PC device tests, --limits lists what cannot be tested.
# Known limits of the emulators, shown after a failure: these are no bugs of krnl. Add new ones with their cause.
limits() {
    cat <<'LIMITS'
Not testable in QEMU (known limits, no need to analyze them again):
  ppc64 mac99, USB       no controller works (pci-ohci, usb-ehci, qemu-xhci): OpenBIOS leaves bar0=0x00000000
  usb-ehci, speed        about 100 kB/s with any USB disk: QEMU polls an idle schedule ever more slowly (async_stepdown)
  usb-uas, Bulk-Only     the device has no Bulk-Only setting: with qemu-xhci.streams=off there is no disk
  usb-uas, full speed    the device has high and super speed descriptors only: no UHCI or OHCI
  usb-uas, reset         CLEAR_FEATURE(ENDPOINT_HALT) is refused ("unhandled control request (req 0x201"), so the driver
                         always goes on to its second step, which selects the interface setting again
  USB port reset         with a request held back by block_set_io_throttle QEMU stops altogether, monitor included: it waits
                         for that request with its lock held. Make the driver break a transfer instead
  aic7xxx, fw-sbp2       QEMU has no such adapter: real hardware only
Guest shell: dd skip= reads everything before the offset. Use a partition to reach far into a disk.
LIMITS
}
trap 'rc=$?; [[ $rc == 0 || $rc == 2 ]] || limits' EXIT

SMP=0 ONLY=0 INTEL_PCI=0
TARGETS=()
for arg in "$@"; do
    case $arg in
    --smp) SMP=1 ;;
    --intel-pci) INTEL_PCI=1 ;;
    --limits) limits; exit 0 ;;
    riscv64|riscv32|aarch64|x86|x86_64|ppc|ppc64|sparc64|mips64|mipsel|mips) TARGETS+=("$arg") ONLY=1 ;;
    *) echo "usage: $0 [--limits] [--intel-pci] [--smp] [riscv64|riscv32|aarch64|x86|x86_64|ppc|ppc64|sparc64|mips64|mipsel|mips]..." >&2; exit 2 ;;
    esac
done
if [[ $INTEL_PCI == 1 ]]; then
    ONLY=0 TARGETS=()
    for arch in x86 x86_64; do
        make --no-print-directory ARCH="$arch" DISK_IMG=build/test-disk.img all > /dev/null
    done
elif [[ $ONLY == 0 ]]; then
    TARGETS=(riscv64 riscv32 aarch64 x86 x86_64 ppc ppc64 sparc64 mips64)
fi

test_arch() {
    local arch=$1 cpus=${2:-2}
    local smp_pattern='\[smp\] online_cpus=2 mask=0x3 ipi_all=OK'
    if [[ $cpus == 4 ]]; then
        smp_pattern='\[smp\] online_cpus=4 mask=0xf ipi_all=OK'
    fi
    local route_pattern='10\.0\.2\.0/24 dev eth0 metric 100 origin dhcp'
    # No network device in the O2 emulation
    [[ $arch == mips64 ]] && route_pattern='127\.0\.0\.0/8 dev lo metric 0 origin kernel'
    local pie_pattern='\[sh\] pie OK \(reloc=OK dynamic_base=OK exit=0\)'
    local dl_pattern='\[dltest\] PASS \(needed=OK ctor=OK tls=OK pthread_tls=OK dlopen=OK fork=OK\)'
    # ld.lld creates no relocatable programs for it
    [[ $arch == sparc64 ]] && pie_pattern='\[sh\] pie SKIP' && dl_pattern='\[sh\] dltest SKIP'
    rm -f build/test-disk.img
    echo "=== Testing ARCH=${arch}${2:+ -smp $cpus} ==="
    if [[ "${arch}" == "mips64" ]]; then
        make --no-print-directory ARCH="${arch}" DISK_IMG=build/test-disk.img all > /dev/null
        out="$(timeout 60 script -qec "make --no-print-directory ARCH=${arch} DISK_IMG=build/test-disk.img run" /dev/null < /dev/null 2>&1 | tr -d '\r' || true)"
    else
        make --no-print-directory ARCH="${arch}" DISK_IMG=build/test-disk.img all build/test-disk.img > /dev/null
        out="$(timeout 60 make --no-print-directory ARCH="${arch}" VIRT_CPUS="$cpus" DISK_IMG=build/test-disk.img run < /dev/null 2>&1 || true)"
    fi
    echo "${out}" | grep -E "^\[(kern|user|cons-srv|sh|smp|ld\.so|dltest)" || true

    # De-interleave kernel [kern]/[smp] UART prints that preempt cons-srv mid-line.
    sh_out=$(printf '%s\n' "${out}" | tr -d '\r' | python3 -c "import sys,re; print(re.sub(r'\[(kern|smp)\][^\n]*\n', '', sys.stdin.read()))")
    local missing=""
    # The fault and the watchdog must refer to the server started by restarttest.
    tmpfs_pid=$(sed -nE 's/.*\[sh\] server_restart OK .*respawned=#([0-9]+), read=OK\).*/\1/p' <<<"$sh_out")
    for pattern in \
        "\[kern\] krnl booting on" \
        "\[kern\] spawned task #0 \(init\)" \
        "\[kern\] spawned task #1 \(cons-srv\)" \
        "\[kern\] spawned task #3 \(net-srv\)" \
        "\[kern\] spawned task #4 \(tmpfs-srv\)" \
        "\[kern\] spawned task #[78] \(sh\)" \
        "\[cons-srv\] driving UART directly from U-mode \(zero-copy SHM \+ IRQ delegated, /dev/ttyS0\.\.\)" \
        '\[sh\] \$ ls' \
        '\[sh\] lost\+found/ bin/ boot/ dev/ drv/ etc/ lib/ mnt/ proc/ srv/ tmp/ usr/ var/' \
        '\[sh\] \$ mounts' \
        'dev /dev devfs rw 0 0' \
        'proc /proc procfs ro 0 0' \
        '\[sh\] \$ cat /dev/bus' \
        '\[sh\] \$ cat /etc/motd' \
        '\[sh\] \$ cat /proc/version' \
        '\[sh\] \$ cat /tmp/note' \
        '\[sh\] hello from planB tmpfs!' \
        '\[sh\] \$ cat /dev/net/mac' \
        '\[sh\] \$ cat /dev/net/arp' \
        '\[sh\] \$ ping 10\.0\.2\.2' \
        '\[sh\] lo loopback mtu 65535 up link' \
        "$route_pattern" \
        '\[sh\] \$ cat /dev/net/dns' \
        '\[sh\] \$ nettest' \
        '\[sh\] net_clone OK \(tcp=200 udp=hello-udp-clone' \
        '\[sh\] ip=' \
        '\[sh\] tcp_listen OK \(accepted=[0-9]+ rx=ping-server reply=pong-client\)' \
        '\[sh\] tcp6_listen OK \(accepted=[0-9]+ rx=ping-server reply=pong-client\)' \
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
        '\[sh\] beta-block-data' \
        '\[sh\] vfs_unlink OK \(alpha=ENOENT\)' \
        '\[sh\] \$ exectest' \
        '\[sh\] elf_exec OK \(bytes=[0-9]+, exit=0\)' \
        '\[sh\] cp OK \(bytes=[0-9]+\)' \
        '\[sh\] disk_exec OK \(/var/tmp/bin/hello, bytes=[0-9]+, exit=0' \
        '^(\[sh\] pipeline_out=)?lines=1 words=[0-9]+ bytes=[0-9]+' \
        '\[sh\] \$ smptest' \
        '\[sh\] smp_spawn OK \(tid=[0-9]+, exit=0\)' \
        '\[sh\] smp_xcore_pipe OK \(rx=hello-from-core1! exit=0\)' \
        '\[sh\] vm_wx OK \(wx=EPERM ro_fault=[1-9][0-9]* unmap_fault=[1-9][0-9]*\)' \
        '\[sh\] vm_stress OK \(churn=[0-9]+MiB chunk=[0-9]+KiB maps=[0-9]+ shm=80 shm_auto=256 shm_hi=[0-9]+ cycles=16 leaked=[0-9]+ rc=0 ms=[0-9]+\)' \
        '\[sh\] many_tasks OK' \
        '\[sh\] many_files OK' \
        '\[sh\] pthreads OK' \
        '\[sh\] debug OK' \
        '\[sh\] poll_waits OK' \
        'thread [0-9]+: breakpoint at 0x[0-9a-f]+ main\+0x[08]' \
        'process [0-9]+ ended, code 0' \
        '\[sh\] thread_futex OK \(threads=2 counter=40 wake=2\)' \
        '\[sh\] srv_mount OK \(srv=ext2,tmpfs mount_read=OK umount=ENOENT\)' \
        '\[sh\] klog_syslog OK \(klog=OK syslog=/var/log/syslog exit=0\)' \
        '\[sh\] rtc_alarm OK \(date=20[0-9]{2}-[0-9]{2}-[0-9]{2} alarm_exit=142\)' \
        '\[sh\] fork_exec OK \(fork_pipe=OK exec_exit=0\)' \
        '\[sh\] cow_fork OK \(faults=[2-9][0-9]* exit=0\)' \
        '\[sh\] sig_handler OK \(usr1=OK alrm=OK ign=OK exit=0\)' \
        '\[sh\] sh_script OK \(var=hello-rc-ok chain=OK if=OK for=abc rc=/var/tmp/rc\)' \
        '\[sh\] multiuser_svc OK \(uid_perm=OK svc_start=OK svc_stop=OK\)' \
        '\[sh\] nc_stream OK \(rx=NC-OK:part1-part2-END exit=0\)' \
        '\[sh\] mmap_shared OK \(shared_fork=OK boot_elf=OK fs_mmap=OK\)' \
        '\[sh\] socketpair OK \(duplex=OK shm_pass=OK hup=OK exit=0\)' \
        "$pie_pattern" \
        "$dl_pattern" \
        '\[sh\] demand_paging OK \(lazy=OK stack_grow=OK guard=OK exit=0\)' \
        '\[sh\] lost_memory OK \(perf=OK init=OK blk=OK killed=OK\)' \
        '\[sh\] dyn_args OK \(argc=24 exit=0\)' \
        '\[sh\] sched_prio OK \(prio=OK aff=OK exit=0\)' \
        '\[sh\] ns_scale OK \(unshare=OK whiteout=OK shm16k=OK exit=0\)' \
        '\[sh\] net2_rng OK \(backlog=2 dhcp=OK urandom=OK\)' \
        '\[sh\] posix_libc OK \(fork_pipe=OK malloc=OK snprintf=OK urandom=OK exit=0\)' \
        '\[sh\] ext2_rw OK \(host_read=OK mkdir=OK write_read=OK unlink=OK rename=OK indirect_exec=0 mbr=OK bin_exec=OK\)' \
        '\[sh\] pci_bus OK \(devs=[0-9]+ bound=[0-9]+ blk=[01] net=[01] spawn=OK\)' \
        '\[sh\] hid_input OK \(drv=(ps2-i8042|usb-hid) kbd=A mouse=5,2,L\)' \
        '\[sh\] fb_gfx OK \([0-9]+x[0-9]+x32 pitch=[0-9]+ fmt=xrgb8888 depth=32 depths=[0-9,]+ drv=(boot-fb|bochs-vbe|mem-fb) hw=[01] hw_cursor=[01]( [a-z0-9_]+=[^ ]+)* px=0x112233 term=OK\)' \
        '\[sh\] ipc_bench OK \(fs500=[0-9]+us svc250=[0-9]+us batch512=[0-9]+us\)' \
        '^(\[sh\] pipeline_out=)?last-line-ok' \
        '\[sh\] \$ captest' \
        '\[sh\] cap_attenuate OK \(sandbox child: dev=EPERM spawn=EPERM bind=EPERM\)' \
        '\[sh\] stat /etc kind=2' \
        '\[sh\] reap_stress OK \(reaped=12, unmap=OK\)' \
        '^(\[sh\] pipeline_out=)?MULTI-PROC-PIPE!' \
        '\[sh\] PIPE-TO-FILE' \
        '\[sh\] bg pid=[0-9]+' \
        '\[sh\] wait pid=[0-9]+ exit=0' \
        '\[sh\] wait pid=[0-9]+ exit=1' \
        'PATH=/bin:/ext2/bin:/boot:/nfs/[a-z0-9_]+/bin:/nfs/bin' \
        '\[kern\] killed task #4 \(tmpfs-srv\)' \
        '\[sh\] server_descriptors OK' \
        '\[sh\] server_restart OK \(killed=#4, dead=ENOENT, respawned=#[0-9]+, read=OK\)' \
        "\[kern\] user fault isolated! killing task #$tmpfs_pid \(tmpfs-srv\)" \
        "\[sh\] watchdog OK \(crashed=#$tmpfs_pid exit=[12][0-9][0-9] respawned=#[0-9]+ io=OK\)" \
        '\[sh\] uptime_ms=[0-9]+ ticks=[0-9]+' \
        '\[sh\] sleep 20ms OK \(dt_ticks=[1-9][0-9]*\)' \
        '\[sh\] pid=[78] name=sh state=R core=[0-9]+ pages=[0-9]+ caps=0x[0-9a-f]+' \
        '\[sh\] 0:svc\(/dev/cons\) 1:svc\(/dev/cons\) 2:svc\(/dev/cons\)' \
        '#[78]:sh\(R,c=[0-9]+,t=[0-9]+,sw=[0-9]+,pg=[0-9]+,fds=[0-9]+\)' \
        '\[sh\] cap_audit OK \(init=0xff cons=0x3 blk=0x6 net=0xa sh=0x70\)' \
        '\[sh\] cons-srv:#1 blk-srv:#2 net-srv:#3 tmpfs-srv:#4 restarts=0' \
        '\[sh\] svc_mgr OK \(/proc/svc restarts=1\)' \
        '\[filetest\] POSIX tty OK' \
        '\[sh\] tty_sigint OK \(edit=ac raw=OK sigint_exit=130\)' \
        '^\[sh\] \$ env' '^PATH=/bin:/ext2/bin:/boot' '^TMPDIR=/tmp' '^USER=krnl' \
        '^(\[sh\] pipeline_out=)?hello-grep-ok' \
        '^(\[sh\] pipeline_out=)?first-line' \
        '^(\[sh\] pipeline_out=)?(00000000  )?6b 72 6e 6c' \
        '\[sh\] httpd OK \(meminfo=200 fs=200 exit=0\)' \
        '\[sh\] rshd_pty OK \(rx=pty-rsh-ok exit=0\)' \
        '\[sh\] ps mounts args argv env cwd meminfo swaps shm top uptime cmdline version perf loadavg limits taskstats (cpuidle )?svc 0/ ' \
        '\[sh\] .* bus/ .*cpu/ (dt/ )?null zero random urandom klog kcons power rtc ticks time ' \
        '\[sh\] cd: /nonexistent: no such directory' \
        '\[sh\] cd: /persist: not a directory' \
        '\[sh\] \$ cd /$' \
        '\[sh\] /$' \
        '\[sh\] \$ cat persist' \
        '\[sh\] free_pages=[0-9]+ total_pages=[0-9]+ shm_active=[0-9]+ c1_cache=[0-9]+ tasks=[0-9]+' \
        '\[sh\] shm_refcount OK \(id=[0-9]+ unmap=OK\)' \
        "\[sh\] ticks=" \
        "\[sh\] exit 0" \
        "\[user #[0-9]+\] Hello via zero-copy SHM! \(dev_map=EPERM" \
        "\[kern\] all client tasks exited"
    do
        if ! grep -Eq "${pattern}" <<<"${out}" && ! grep -Eq "${pattern}" <<<"${sh_out}"; then
            missing+="FAIL (${arch}): missing expected pattern: ${pattern}"$'\n'
        fi
    done
    if [[ -n $missing ]]; then
        echo "--- Full output ---"
        echo "${out}"
        echo -n "$missing"
        exit 1
    fi

    if [[ "${arch}" == "riscv64" || "${arch}" == "riscv32" || "${arch}" == "aarch64" || "${arch}" == "x86_64" ]]; then
        # Both CPUs now run the same scheduler. Check the boot-time IPI
        # test and actual user-mode activity on CPU 1 via /proc/perf.
        for pattern in \
            "$smp_pattern" \
            'cpu1 t=[0-9]+ sw=[1-9][0-9]* sys=[1-9][0-9]* ipi=[0-9]+ idle=[01]'
        do
            if ! grep -Eq "${pattern}" <<<"${sh_out}" && ! grep -Eq "${pattern}" <<<"${out}"; then
                echo "FAIL (${arch}): missing SMP evidence: ${pattern}"
                echo "${out}"
                exit 1
            fi
        done
    fi

    if [[ $arch == x86 ]] && ! grep -Fq '[vmtest] vm86 PASS' <<<"${out}"; then
        echo "FAIL (${arch}): the VM86 guest did not run"
        grep -F '[vmtest]' <<<"${out}" || true
        exit 1
    fi

    if [[ "${arch}" == "riscv64" || "${arch}" == "riscv32" || "${arch}" == "aarch64" || "${arch}" == "x86" || "${arch}" == "x86_64" ]]; then
        if ! grep -Eq "\[sh\] Welcome to krnl planB ext2!" <<<"${out}"; then
            echo "FAIL (${arch}): missing sh cat /etc/motd output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -Eq "\[sh\] krnl 0\.16 \([0-9a-f]{8}(-dirty)?, " <<<"${out}"; then
            echo "FAIL (${arch}): missing sh cat /proc/version output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -Eq "\[sh\] 52:54:00:12:34:56 \(tx=[0-9]+ rx=[0-9]+\)" <<<"${out}"; then
            echo "FAIL (${arch}): missing virtio-net MAC / TX DMA output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -Eq "\[sh\] gw=10\.0\.2\.2 mac=52:55:0a:00:02:02" <<<"${out}"; then
            echo "FAIL (${arch}): missing real ARP reply / UDP TX output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -Eq "\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 time=[0-9]+\.[0-9]+ ms ok" <<<"${out}"; then
            echo "FAIL (${arch}): missing real ICMP Echo Reply output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -Eq "\[sh\] 10\.0\.2\.3 dns_rx=1 rcode=[0-9]+.*rx_repost=[0-9]+ irq=[0-9]+" <<<"${out}"; then
            echo "FAIL (${arch}): missing real UDP DNS / RX replenishment output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -Eq "state=ESTABLISHED wire_tcp=1 tx=14( |\))" <<<"${out}" && ! grep -Eq "state=ESTABLISHED wire_tcp=1 tx=14( |\))" <<<"${sh_out}"; then
            echo "FAIL (${arch}): missing real wire IPv4/TCP segment output"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
        if ! grep -q "blk0: virtio-blk (" <<<"${out}" || ! grep -Eq "eth0 wired .* driver virtio-net " <<<"${out}"; then
            echo "FAIL (${arch}): the VirtIO disk or network card has no driver"
            echo "--- Full output ---"
            echo "${out}"
            exit 1
        fi
    fi
    if [[ "${arch}" == "ppc" || "${arch}" == "ppc64" || "${arch}" == "sparc64" ]]; then
        for netpat in \
            "\[sh\] 52:54:00:12:34:56 \(tx=[0-9]+ rx=[0-9]+\)" \
            "\[sh\] gw=10\.0\.2\.2 mac=52:55:0a:00:02:02" \
            "\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 time=[0-9]+\.[0-9]+ ms ok" \
            "\[sh\] 10\.0\.2\.3 dns_rx=1 rcode=0 a=127\.0\.0\.1 rx_repost=[0-9]+" \
            "state=ESTABLISHED wire_tcp=1 tx=14( |\))" \
            "blk0: virtio-blk \(" \
            "eth0 wired .* driver virtio-net "
        do
            if ! grep -Eq "${netpat}" <<<"${out}" && ! grep -Eq "${netpat}" <<<"${sh_out}"; then
                echo "FAIL (${arch}): missing real VirtIO-net-pci pattern: ${netpat}"
                exit 1
            fi
        done
    fi
    # Verify real PCI bus enumeration & devmgr driver binding on PCI-capable platforms.
    if [[ "${arch}" != "mips64" ]]; then
        if grep -q '\[libctest\] path_max skipped' <<<"${out}"; then
            echo "FAIL (${arch}): libctest found no /var/tmp"
            exit 1
        fi
        if ! grep -q '\[sh\] sync OK' <<<"${sh_out}"; then
            echo "FAIL (${arch}): sync reports an error"
            exit 1
        fi
        if ! grep -Eq '\[sh\] pci_bus OK \(devs=[1-9][0-9]* bound=[1-9][0-9]*' <<<"${out}"; then
            echo "FAIL (${arch}): expected >= 1 enumerated & bound PCI device via devmgr"
            exit 1
        fi
    fi
    if [[ "${arch}" == "x86" || "${arch}" == "x86_64" || "${arch}" == "ppc" || "${arch}" == "ppc64" || "${arch}" == "sparc64" ]]; then
        if ! grep -Eq '\[sh\] pci_bus OK \(devs=[1-9][0-9]* bound=[1-9][0-9]* blk=1 net=1 spawn=OK\)' <<<"${out}"; then
            echo "FAIL (${arch}): expected PCI blk + net devices bound by devmgr"
            exit 1
        fi
    fi

    # Verify the modified ext2 partition passes Linux e2fsck with zero errors on VirtIO-blk targets!
    if [[ "${arch}" == "riscv64" || "${arch}" == "riscv32" || "${arch}" == "aarch64" || "${arch}" == "x86" || "${arch}" == "x86_64" || "${arch}" == "ppc" || "${arch}" == "ppc64" || "${arch}" == "sparc64" ]]; then
        dd if=build/test-disk.img of=build/test-ext2.img bs=512 skip=2048 status=none
        if ! /sbin/e2fsck -fn build/test-ext2.img >/dev/null 2>&1; then
            echo "FAIL (${arch}): host e2fsck reported errors on modified ext2 partition!"
            /sbin/e2fsck -fn build/test-ext2.img || true
            exit 1
        fi
    fi

    echo "PASS (${arch}${2:+ -smp $cpus})"
}

for arch in "${TARGETS[@]}"; do
    test_arch "$arch"
    # A migrated boot service can fault even when the shell exits zero.
    # Repeat all checks on modern VirtIO in addition to the standalone SMP boot.
    if [[ $SMP == 1 && ( $arch == riscv64 || $arch == riscv32 || $arch == aarch64 ) ]]; then
        test_arch "$arch" 4
    fi
done
if [[ $ONLY == 1 ]]; then
    exit 0
fi

# Keep the boot NIC and disk live. Each isolated driver needs its own
# PCI function so it can program its hardware queues independently.
echo "=== Testing Intel e1000 PCI NIC (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
e1k_out="$(timeout 45 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0,guestfwd=tcp:10.0.2.100:80-null -device e1000,netdev=net0,mac=52:54:00:12:34:56 \
    -netdev user,id=net1 -device e1000,netdev=net1,mac=52:54:00:12:34:57 -device pci-testdev \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
for pat in \
    'eth0 wired mac 52:54:00:12:34:56 driver e1000 pci [0-9a-f]{2}:[0-9a-f]{2}\.[0-7] ' \
    'dma memory of a driver that did not stop its device ok' \
    'io ports of a driver are its I/O BARs ok' \
    'smbus ports of a driver are its SMBus base 0x[0-9a-f]+\+16, PM -1, IMC 0, stranger -4 ok' \
    'agp gart only for the driver of the device ok' \
    '\[kern\] runtime mmio: [0-9a-f]{2}:[0-9a-f]{2}\.[0-7] framebuffer seen from the first address space ok' \
    '\[sh\] 52:54:00:12:34:56 \(tx=[0-9]+ rx=[0-9]+\)' \
    '\[sh\] gw=10\.0\.2\.2 mac=52:55:0a:00:02:02' \
    '\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 time=[0-9]+\.[0-9]+ ms ok' \
    '\[sh\] 10\.0\.2\.3 dns_rx=1 rcode=0 a=127\.0\.0\.1' \
    'state=ESTABLISHED wire_tcp=1 tx=14( |\))' \
    '\[sh\] pci_bus OK .* blk=1 net=1 spawn=OK\)' \
    '\[sh\] ether_drv OK \(drv=e1000-drv pid=[0-9]+ caps=0x2 mac=52:54:00:12:34:57 tx=OK net=OK\)' \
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
fb_out="$(timeout 45 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -device bochs-display -device virtio-keyboard-pci \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] hid_input OK \(drv=virtio-input kbd=A mouse=5,2,L\)' \
    '\[sh\] fb_gfx OK \(320x200x32 pitch=1280 fmt=xrgb8888 depth=32 depths=[0-9,]+ drv=bochs-vbe hw=1 hw_cursor=[01]( [a-z0-9_]+=[^ ]+)* px=0x112233 term=OK\)' \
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
cp build/test-disk.img build/test-spare.img
ahci_out="$(timeout 45 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device ahci,id=ahci -device ide-hd,drive=hd0,bus=ahci.0 \
    -drive file=build/test-spare.img,format=raw,if=none,id=hd1 \
    -device ahci,id=spare -device ide-hd,drive=hd1,bus=spare.0 \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] persistent-disk-ok' \
    '\[sh\] ext2_rw OK \(host_read=OK mkdir=OK write_read=OK unlink=OK rename=OK indirect_exec=0 mbr=OK bin_exec=OK\)' \
    '\[sh\] blk_drv OK \(drv=ahci-drv pid=[0-9]+ caps=0x2 mbr=0x55aa\)' \
    '\[sh\] httpd OK \(meminfo=200 fs=200 exit=0\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${ahci_out}"; then
        echo "FAIL (ahci): missing expected pattern: ${pat}"
        echo "${ahci_out}"
        exit 1
    fi
done
rm -f build/test-spare.img
echo "PASS (ahci)"

echo "=== Testing x86_64 UEFI Q35 (ACPI MADT + IOAPIC + AHCI + GOP) ==="
rm -f build/test-disk.img
make -s ARCH=x86_64 DISK_IMG=build/test-disk.img build/test-disk.img
cp build/test-disk.img build/test-spare.img
# PCI discovery sees the add-in controller first. The onboard ICH9
# carries both the spare disk and the FAT disk.
q35_out="$(timeout 60 qemu-system-x86_64 -machine q35 -smp 4 -nographic -no-reboot -m 128M \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -drive file=build/test-spare.img,format=raw,if=none,id=hd1 \
    -device ahci,id=bootahci -device ide-hd,drive=hd0,bus=bootahci.0 \
    -device ide-hd,drive=hd1,bus=ide.0 \
    -drive format=raw,file=fat:rw:build/x86_64-efi/esp,if=none,id=esp0 \
    -device ide-hd,drive=esp0,bus=ide.1 \
    -kernel build/x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI -append root=/dev/blk0p2 \
    -device pcie-root-port,id=rp0,slot=1 -device pci-testdev \
    -device pcie-root-port,id=rp1,slot=2 \
    -netdev user,id=net1 -device e1000,netdev=net1,bus=rp1,mac=52:54:00:12:34:57 \
    -netdev user,id=net0 -device e1000,netdev=net0,bus=rp0,mac=52:54:00:12:34:56 < /dev/null 2>&1 || true)"
for pat in \
    '\[acpi\] madt cpus=4 lapic=0xfee00000 ioapic=0xfec00000 ioapics=1 lines=24 iso0=2 ecam=0x[0-9a-f]+ buses=0\.\.[0-9]+' \
    '\[smp\] online_cpus=4 mask=0xf ipi_all=OK' \
    'dma memory of a driver that did not stop its device ok' \
    'io ports of a driver are its I/O BARs ok' \
    'agp gart only for the driver of the device ok' \
    '\[sh\] persistent-disk-ok' \
    '\[sh\] acpi=ok cpus=4 lapic=0xfee00000 ioapic=0xfec00000 hpet=0x[0-9a-f]+( hpet_hz=[1-9][0-9]*)? ecam=0x[0-9a-f]+ bus=0\.\.[0-9]+' \
    '\[sh\] ext2_rw OK' \
    '\[sh\] thread_futex OK \(threads=2 counter=40 wake=2\)' \
    '\[sh\] sched_prio OK \(prio=OK aff=OK exit=0\)' \
    '\[sh\] 52:54:00:12:34:56 \(tx=[0-9]+ rx=[0-9]+\)' \
    '\[sh\] pci_bus OK .* blk=1 net=1 spawn=OK\)' \
    '\[sh\] ether_drv OK \(drv=e1000-drv pid=[0-9]+ caps=0x2 mac=52:54:00:12:34:57 tx=OK net=OK\)' \
    '\[sh\] blk_drv OK \(drv=ahci-drv pid=[0-9]+ caps=0x2 mbr=0x55aa\)' \
    '\[sh\] httpd OK \(meminfo=200 fs=200 exit=0\)' \
    '\[sh\] fb_gfx OK .*drv=boot-fb hw=1 hw_cursor=[01]( [a-z0-9_]+=[^ ]+)* px=0x112233 term=OK\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${q35_out}"; then
        echo "FAIL (x86_64-q35): missing expected pattern: ${pat}"
        echo "${q35_out}"
        exit 1
    fi
done
rm -f build/test-spare.img
echo "PASS (x86_64-q35)"

echo "=== Testing x86_64 with a second I/O APIC (microvm) ==="
microvm_out="$(timeout 20 qemu-system-x86_64 -machine microvm,ioapic2=on,acpi=on,pcie=on,rtc=on -smp 2 -nographic -no-reboot -m 128M \
    -kernel build/x86_64-efi/krnl.bzImage -append console=ttyS0 < /dev/null 2>&1 || true)"
for pat in \
    '\[acpi\] madt cpus=2 lapic=0xfee00000 ioapic=0xfec00000 ioapics=2 lines=48 ' \
    '\[smp\] online_cpus=2 mask=0x3 ipi_all=OK'
do
    if ! grep -Eq "${pat}" <<<"${microvm_out}"; then
        echo "FAIL (x86_64-microvm): missing expected pattern: ${pat}"
        echo "${microvm_out}"
        exit 1
    fi
done
echo "PASS (x86_64-microvm)"

if [[ $INTEL_PCI == 1 ]]; then
    exit 0
fi

if [[ $SMP == 1 ]]; then
# CPU data is sized at boot; with 8 GiB the firmware loads the kernel above 4 GiB.
# Each row: arch, CPUs, SMT cores (0 = no SMT), time limit, QEMU arguments.
ones() { printf 'f%.0s' $(seq $(($1 / 4))); }
while read -r arch cpus cores limit args; do
    echo "=== Testing ${cpus} CPUs (${arch}) ==="
    rm -f build/test-disk.img
    make -s ARCH="$arch" DISK_IMG=build/test-disk.img build/test-disk.img
    blk="virtio-blk-device" net="virtio-net-device" boot=()
    case $arch in
    x86) blk="virtio-blk-pci,disable-modern=on" net="virtio-net-pci,disable-modern=on" boot=(-kernel build/x86-pc-bios/krnl.elf) ;;
    x86_64)
        blk="virtio-blk-pci,disable-modern=on" net="virtio-net-pci,disable-modern=on"
        boot=(-drive if=pflash,format=raw,readonly=on,file="$OVMF" -kernel build/x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI) ;;
    *) boot=(-kernel "build/${arch}-qemu-virt/krnl.elf") ;;
    esac
    qemu=qemu-system-$arch
    [[ $arch == x86 ]] && qemu=qemu-system-i386
    # shellcheck disable=SC2086
    many_out="$(timeout "$limit" "$qemu" $args -nographic -no-reboot \
        -drive file=build/test-disk.img,format=raw,if=none,id=hd0 -device "$blk,drive=hd0" \
        -netdev user,id=net0 -device "$net,netdev=net0" "${boot[@]}" -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
    pats=("\[smp\] online_cpus=${cpus} mask=0x$(ones "$cpus") ipi_all=OK"
          '\[sh\] thread_futex OK' '\[sh\] sched_prio OK \(prio=OK aff=OK exit=0\)' '\[sh\] exit 0')
    if [[ $cores != 0 ]]; then
        pats+=("\[smp\] smt: cores=${cores} threads=${cpus}" '\[sh\] smt_place OK')
    fi
    if [[ $args == *"-cpu max"* && $arch == x86_64 ]]; then
        pats+=("\[acpi\] madt cpus=${cpus} .*x2apic=on")
    fi
    for pat in "${pats[@]}"; do
        if ! grep -Eq "${pat}" <<<"${many_out}"; then
            echo "FAIL (${arch} ${cpus} CPUs): missing expected pattern: ${pat}"
            echo "${many_out}"
            exit 1
        fi
    done
    echo "PASS (${arch} ${cpus} CPUs)"
done <<'ROWS'
x86_64 32 16 90 -machine pc -cpu max -smp 32,cores=16,threads=2 -m 8G
ROWS
fi

echo "=== Testing NVMe PCIe Storage + ext2 (x86, zero-BootInfo) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
nvme_out="$(timeout 45 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device nvme,drive=hd0,serial=krnl-nvme \
    -netdev user,id=net0 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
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

# One USB controller serves a keyboard, a mouse, a disk, an Ethernet adapter and a sound card at once
while read -r hc speed opts; do
echo "=== Testing USB devices of all kinds on one controller (x86, ${hc%%,*}) ==="
rm -f build/test-disk.img build/usb-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
truncate -s 4M build/usb-disk.img
# shellcheck disable=SC2086
usb_out="$(timeout 60 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0,guestfwd=tcp:10.0.2.100:80-cmd:cat -audiodev none,id=snd0 \
    -drive file=build/usb-disk.img,format=raw,if=none,id=hd1 \
    -device "$hc",id=usb $opts \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
for pat in \
    '\[kern\] spawned task #5 \(usb-srv\)' \
    'eth0 wired mac 52:54:00:12:34:56 driver usb-ecm usb [0-9]+ .*up link' \
    '\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 time=[0-9]+\.[0-9]+ ms ok' \
    "\[sh\] usb [0-9.-]+ id=[0-9]+ 46f4:000[13] ${speed} cfg=1/1 if=0:blk-srv" \
    'usb-uas: disk with a queue of [0-9]+, streams' \
    '\[sh\] usb [0-9.-]+ id=[0-9]+ 0525:a4a2 full cfg=1/2 if=0:net-srv,1:net-srv' \
    '\[sh\] usb [0-9.-]+ id=[0-9]+ 46f4:0002 full ' \
    '\[sh\] hid_input OK \(drv=usb-hid kbd=A mouse=5,2,L\)' \
    '\[sh\] cap_audit OK' \
    '\[sh\] exit 0'
do
    [[ $opts != *usb-audio* && $pat == *46f4:0002* ]] && continue
    [[ $opts != *usb-uas* && $pat == usb-uas:* ]] && continue
    if ! grep -Eq "${pat}" <<<"${usb_out}"; then
        echo "FAIL (usb ${hc}): missing expected pattern: ${pat}"
        echo "${usb_out}"
        exit 1
    fi
done
echo "PASS (usb ${hc%%,*})"
done <<'ROWS'
qemu-xhci super -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0 -device usb-storage,drive=hd1,bus=usb.0 -device usb-net,netdev=net0,mac=52:54:00:12:34:56,bus=usb.0 -device usb-audio,audiodev=snd0,bus=usb.0
qemu-xhci super -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0 -device usb-uas,id=uas,bus=usb.0 -device scsi-hd,bus=uas.0,drive=hd1 -device usb-net,netdev=net0,mac=52:54:00:12:34:56,bus=usb.0
pci-ohci,num-ports=6 full -device usb-kbd,bus=usb.0 -device usb-mouse,bus=usb.0 -device usb-storage,drive=hd1,bus=usb.0 -device usb-net,netdev=net0,mac=52:54:00:12:34:56,bus=usb.0 -device usb-audio,audiodev=snd0,bus=usb.0
piix3-usb-uhci full -device usb-hub,bus=usb.0,port=1 -device usb-kbd,bus=usb.0,port=1.1 -device usb-storage,drive=hd1,bus=usb.0,port=1.2 -device usb-net,netdev=net0,mac=52:54:00:12:34:56,bus=usb.0,port=2 -device usb-audio,audiodev=snd0,bus=usb.0,port=1.3
usb-ehci high -device pci-ohci,id=slow -device usb-kbd,bus=usb.0 -device usb-storage,drive=hd1,bus=usb.0 -device usb-net,netdev=net0,mac=52:54:00:12:34:56,bus=slow.0 -device usb-audio,audiodev=snd0,bus=slow.0
ROWS
rm -f build/usb-disk.img

echo "=== Testing the HID report parser on the host ==="
g++ -std=c++20 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -Iinclude -Iuser -Ihid \
    -o build/test-hid-report scripts/test-hid-report.cc hid/core/hid_report.cc hid/core/hid_input.cc
build/test-hid-report | grep -v '^ok'
rm -f build/test-hid-report

echo "=== Energy and idle state counters of Intel CPUs (host) ==="
g++ -std=c++20 -g -O1 -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined \
    -fno-sanitize-recover=undefined -Iinclude -Iuser -Ihwmon -I. -o build/test-cpu-power scripts/test-cpu-power.cc hwmon/cpu/intel_power.cc
build/test-cpu-power
rm -f build/test-cpu-power

echo "=== Intel performance counters (host) ==="
g++ -std=c++20 -g -O1 -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined \
    -fno-sanitize-recover=undefined -Iinclude -I. -o build/test-pmu scripts/test-pmu.cc
build/test-pmu
rm -f build/test-pmu

echo "=== Kernel-only AMD K7 SYSCFG and IORR allow-list (host) ==="
g++ -std=c++20 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=undefined -Iinclude -I. \
    -o build/test-k7-regs scripts/test-k7-regs.cc
build/test-k7-regs
rm -f build/test-k7-regs

echo "=== x86 system clock from the cycle counters (host) ==="
g++ -std=c++20 -g -O2 -Wall -Wextra -fsanitize=undefined -fno-sanitize-recover=undefined -Iinclude -pthread -o build/test-clock scripts/test-clock.cc
build/test-clock
rm -f build/test-clock

echo "=== ACPI interpreter, events, idle states and speed control (host) ==="
if ! command -v iasl > /dev/null; then
    echo "SKIP: iasl not installed"
else
    iasl -oa -p build/test-acpi scripts/test-acpi.asl > build/test-acpi.log || { cat build/test-acpi.log; exit 1; }
    g++ -std=c++20 -g -O1 -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined -Iinclude -Iuser -I. -o build/test-acpi scripts/test-acpi.cc scripts/test-cpu-speed.cc \
        acpi/core/*.cc power/cpu/{registers,cpc,pstate,governor,firmware}.cc
    build/test-acpi build/test-acpi.aml
    rm -f build/test-acpi build/test-acpi.aml build/test-acpi.log
fi

echo "=== Battery values and the SMBus of the embedded controller (host) ==="
g++ -std=c++20 -g -O1 -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -Iinclude -Iuser -Ii2c -I. -o build/test-battery scripts/test-battery.cc i2c/busses/ec_smbus.cc i2c/core/core.cc \
    acpi/drivers/battery/battery.cc acpi/core/ec.cc
build/test-battery
rm -f build/test-battery
echo "PASS (hid-report)"

# The emulated adapters and input devices need a QEMU with usb-redir (QEMU_REDIR, i386 or x86_64)
QEMU_REDIR="${QEMU_REDIR:-qemu-system-i386}"
have_redir=1
grep -q '"usb-redir"' <<<"$("$QEMU_REDIR" -device help 2>/dev/null)" || have_redir=0

if [[ $have_redir == 0 ]] || ! g++ -std=c++20 -O2 -Wall -Wextra -o build/usb-hid-device scripts/usb-hid-device.cc -lusbredirparser; then
    echo "SKIP (usb-hid-device): needs libusbredirparser and a QEMU with usb-redir"
else
while read -r hc opts; do
echo "=== Testing emulated USB input device (x86, ${hc}) ==="
rm -f build/test-disk.img build/usb-hid.*
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
# shellcheck disable=SC2086
build/usb-hid-device build/usb-hid.usb $opts > build/usb-hid.log 2>&1 &
usb_dev=$!
hid_out="$(timeout 60 "$QEMU_REDIR" -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -chardev socket,id=usb0,path=build/usb-hid.usb,server=on,wait=off \
    -device "$hc",id=usb -device usb-redir,chardev=usb0,bus=usb.0 \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
if ! wait "$usb_dev"; then
    echo "FAIL (usb-hid-device ${hc}): the device objected"
    cat build/usb-hid.log
    exit 1
fi
hid_events="$(awk '{ sub(/\r$/, "") } $2 == "hid_events" { $1 = $2 = $3 = ""; printf "%s ", $0 }' <<<"$hid_out")"
want="key42=1 key37=1'K key42=0 key37=0'k key113=1 key113=0 key142=1 key142=0"
[[ $opts == *touchpad* ]] && want+=" rel0=7 rel1=-9 abs0=32768 abs1=65535 btn0=1 btn0=0"
for ev in $want; do
    if [[ " $hid_events " != *" $ev "* ]]; then
        echo "FAIL (usb-hid-device ${hc}): missing event ${ev} in: ${hid_events}"
        echo "${hid_out}"
        exit 1
    fi
done
echo "PASS (usb-hid-device ${hc} ${opts})"
done <<'ROWS'
qemu-xhci keyboard,keys,touchpad,touchscreen
usb-ehci keyboard,keys,touchpad,touchscreen speed=2
pci-ohci keyboard,keys,touchpad,touchscreen
piix3-usb-uhci keyboard,keys,touchpad,touchscreen
pci-ohci noreport,keys
ROWS
rm -f build/usb-hid.* build/usb-hid-device
fi

# usb_net_check <name> <driver> <output>
usb_net_check() {
    local pat
    for pat in \
        '\[sh\] 52:54:00:12:34:56 ' \
        '\[sh\] dhcp=OK\(lease\) ip=10\.0\.2\.15/24' \
        '\[sh\] 10\.0\.2\.2 icmp_echo_reply seq=1 time=[0-9]+\.[0-9]+ ms ok' \
        '\[sh\] net_clone OK \(tcp=200 udp=hello-udp-clone' \
        "eth0 wired mac 52:54:00:12:34:56 driver $2 .*up link" \
        '\[sh\] exit 0'
    do
        if ! grep -Eq "${pat}" <<<"$3"; then
            echo "FAIL ($1): missing expected pattern: ${pat}"
            echo "$3"
            exit 1
        fi
    done
}

# QEMU's adapter offers RNDIS and ECM
for row in "usb-ecm" "usb-ecm hub" "usb-rndis"; do
read -r drv hub <<<"$row"
echo "=== Testing USB Ethernet adapter (x86, xHCI, ${drv}${hub:+, behind a hub}) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
usb_out="$(timeout 60 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0,guestfwd=tcp:10.0.2.100:80-cmd:cat \
    -device qemu-xhci,id=xhci ${hub:+-device usb-hub,bus=xhci.0,port=1} \
    -device usb-net,bus=xhci.0,port=${hub:+1.}1,netdev=net0,mac=52:54:00:12:34:56 \
    -kernel build/x86-pc-bios/krnl.elf -append "root=/dev/blk0p2 net=${drv}" < /dev/null 2>&1 || true)"
usb_net_check "$drv" "$drv" "$usb_out"
echo "PASS (${drv}${hub:+ ${hub}})"
done

# The emulated adapter has NCM and checks every message
if [[ $have_redir == 0 ]]; then
    echo "SKIP (usb-ncm, usb-net-device): ${QEMU_REDIR} has no usb-redir device"
elif ! g++ -std=c++20 -O2 -Wall -Wextra -o build/usb-net-device scripts/usb-net-device.cc -lusbredirparser; then
    echo "SKIP (usb-ncm, usb-net-device): no usbredirparser library"
else
while read -r drv hc functions opts; do
echo "=== Testing emulated USB adapter (x86, ${hc}, ${functions}${opts:+, ${opts}}) ==="
rm -f build/test-disk.img build/usb-net.*
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
# shellcheck disable=SC2086
build/usb-net-device build/usb-net.usb build/usb-net.net "$functions" $opts > build/usb-net.log 2>&1 &
usb_dev=$!
usb_out="$(timeout 60 "$QEMU_REDIR" -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0,guestfwd=tcp:10.0.2.100:80-cmd:cat -netdev hubport,id=hub0,hubid=0,netdev=net0 \
    -netdev stream,id=net1,server=on,addr.type=unix,addr.path=build/usb-net.net -netdev hubport,id=hub1,hubid=0,netdev=net1 \
    -chardev socket,id=usb0,path=build/usb-net.usb,server=on,wait=off \
    -device "$hc",id=usb -device usb-redir,chardev=usb0,bus=usb.0 \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
if ! wait "$usb_dev"; then
    echo "FAIL (usb-net-device): the adapter objected"
    cat build/usb-net.log
    exit 1
fi
usb_net_check "usb-net-device ${functions}" "$drv" "$usb_out"
tail -1 build/usb-net.log
echo "PASS (usb-net-device ${functions})"
done <<'ROWS'
usb-ncm qemu-xhci vendor,ecm,ncm hold=2000
usb-ncm qemu-xhci ncm speed=3 ndps=3 blocklen=0 in=65536 out=65536 hold=2000
usb-ncm usb-ehci ncm div=32 rem=2 ndpalign=16 frames=3 hold=2000
usb-ncm usb-ehci ncm in=2048 out=2048 caps=0
usb-ecm qemu-xhci ncm,ecm fail=1
usb-ecm usb-ehci ecm,rndis
usb-rndis usb-ehci rndis out=8192 frames=4 rndisalign=3 hold=2000
usb-rndis qemu-xhci rndis speed=3 out=1558
ROWS
rm -f build/usb-net.* build/usb-net-device
fi

echo "=== Testing several Ethernet interfaces, each on its own network (x86) ==="
rm -f build/test-disk.img
make -s ARCH=x86 DISK_IMG=build/test-disk.img build/test-disk.img
multi_out="$(timeout 60 qemu-system-i386 -machine pc -nographic -no-reboot -m 128M \
    -drive file=build/test-disk.img,format=raw,if=none,id=hd0 \
    -device virtio-blk-pci,drive=hd0,disable-modern=on \
    -netdev user,id=net0,guestfwd=tcp:10.0.2.100:80-cmd:cat -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on \
    -netdev user,id=net1,net=10.0.3.0/24 -device e1000,netdev=net1,mac=52:54:00:12:34:57 \
    -netdev user,id=net2,net=10.0.4.0/24 -device rtl8139,netdev=net2,mac=52:54:00:12:34:58 \
    -kernel build/x86-pc-bios/krnl.elf -append root=/dev/blk0p2 < /dev/null 2>&1 || true)"
for pat in \
    'eth0 wired mac 52:54:00:12:34:56 driver virtio-net .*up link' \
    'eth1 wired mac 52:54:00:12:34:57 driver e1000 .*up link' \
    'eth2 wired mac 52:54:00:12:34:58 driver rtl8139 .*up link' \
    'inet 10\.0\.2\.15/24 dhcp' \
    'inet 10\.0\.3\.15/24 dhcp' \
    'inet 10\.0\.4\.15/24 dhcp' \
    '\[sh\] ext2_rw OK' \
    '\[sh\] ether_drv OK \(drv=e1000-drv pid=[0-9]+ caps=0x2 mac=52:54:00:12:34:57 tx=OK net=OK\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${multi_out}"; then
        echo "FAIL (multi-net): missing expected pattern: ${pat}"
        echo "${multi_out}"
        exit 1
    fi
done
echo "PASS (multi-net)"

echo "=== Testing x86_64 Diskless UEFI TFTP Net-Boot (no local ext2 disk) ==="
make -s ARCH=x86_64 pxe-stage
pxe_out="$(timeout 60 qemu-system-x86_64 -machine pc -smp 2 -nographic -no-reboot -m 128M \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF" \
    -kernel build/pxe/BOOTX64.EFI -append root=tftp \
    -netdev user,id=net0,tftp=$(pwd)/build/pxe \
    -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on < /dev/null 2>&1 || true)"
for pat in \
    '\[sh\] pxe_tftp OK \(diskless_ext2=OK\)' \
    '\[sh\] gpu_drv OK \(drv=bochs-vbe-drv 320x200x32 pitch=1280\)' \
    '\[sh\] exit 0'
do
    if ! grep -Eq "${pat}" <<<"${pxe_out}"; then
        echo "FAIL (x86_64-pxe): missing expected pattern: ${pat}"
        echo "${pxe_out}"
        exit 1
    fi
done
echo "PASS (x86_64-pxe)"

echo "=== Testing x86_64 with two displays (one gpu-srv each, GL on card 1) ==="
make -s ARCH=x86_64 INTERACTIVE=1 GUI=0 -j4
two_out="$(python3 - <<'PYEOF'
import os, re, subprocess, threading, time
cmd = ["qemu-system-x86_64", "-machine", "pc", "-smp", "2", "-no-reboot", "-m", "256M", "-nographic",
       "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF']}",
       "-drive", "format=raw,file=fat:rw:build/x86_64-efi/esp,if=ide", "-vga", "std", "-device", "bochs-display,addr=0x5"]
proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
out = bytearray()
def collect():
    while chunk := os.read(proc.stdout.fileno(), 8192):
        out.extend(chunk)
reader = threading.Thread(target=collect)
reader.start()
def command(line, done=b"$ ", limit=60):
    deadline, seen = time.monotonic() + limit, out.count(done)
    if line:
        proc.stdin.write(line + b"\n"); proc.stdin.flush()
    while out.count(done) <= seen and time.monotonic() < deadline and proc.poll() is None:
        time.sleep(0.05)
command(b"")
command(b"echo start gpu-srv > /proc/svc", b"serving /dev/fb1")
card1 = re.search(rb"\[init\] gpu-srv #(\d+) runs with pci=00:05\.0 bound", out)
for line in (b"GPU_CARD=1 gldemo 1", b"cat /dev/fb1/ctl", b"cat /dev/fb0/ctl") + ((b"cat /proc/" + card1[1] + b"/status",) if card1 else ()):
    command(line)
proc.kill()
reader.join()
# Kernel lines split the others
print(re.sub(r"\[kern\][^\n]*\n", "", out.decode(errors="replace")))
PYEOF
)"
for pat in \
    '\[init\] gpu-srv card0 pci=00:02\.0 console' \
    '\[init\] gpu-srv card1 pci=00:05\.0' \
    '\[gpu-srv\] serving /dev/fb0 /dev/dri/card0 pci=00:02\.0 console drv=boot-fb' \
    '\[gpu-srv\] serving /dev/fb1 /dev/dri/card1 pci=00:05\.0 drv=bochs-vbe' \
    '\[gldemo\] drv=bochs-vbe 320x200 ' \
    '\[gldemo\] done rendered=1 .* err=0' \
    '320x200x32 .*drv=bochs-vbe .* pipe_sw=[1-9]' \
    '1280x800x32 .*drv=boot-fb .* pipe_sw=0 ' \
    'pid=[0-9]+ name=gpu-srv .* caps=0x2 '
do
    if ! grep -Eq "${pat}" <<<"${two_out}"; then
        echo "FAIL (x86_64-two-displays): missing expected pattern: ${pat}"
        echo "${two_out}"
        exit 1
    fi
done
echo "PASS (x86_64-two-displays)"

if [ -r /dev/dri/renderD128 ]; then
    echo "=== Testing x86_64 VirtIO-GPU VirGL 3D (OpenGL gldemo/glgears + Vulkan SPIR-V vkdemo) ==="
    make -s ARCH=x86_64 INTERACTIVE=1 GUI=0 -j8
    virgl_out="$(LIBGL_DRIVERS_PATH=/usr/lib64/dri LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe \
        python3 - <<'PYEOF'
import os, socket, struct, subprocess, sys, threading, time
vnc_sock = "build/test-virgl-vnc.sock"
mon_sock = "build/test-virgl-mon.sock"
for p in (vnc_sock, mon_sock):
    if os.path.exists(p): os.unlink(p)
cmd = [
    "qemu-system-x86_64", "-machine", "pc", "-smp", "2", "-no-reboot", "-m", "256M",
    "-drive", f"if=pflash,format=raw,readonly=on,file={os.environ['OVMF']}",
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
out = bytearray()
def collect():
    while chunk := os.read(proc.stdout.fileno(), 8192):
        out.extend(chunk)
reader = threading.Thread(target=collect)
reader.start()
def command(line, done=b"krnl$ ", limit=60):
    # The prompt and the echoed command follow each other; the next prompt ends the command.
    deadline, seen = time.monotonic() + limit, out.count(done)
    if line:
        proc.stdin.write(line + b"\n"); proc.stdin.flush()
    while out.count(done) <= seen and time.monotonic() < deadline and proc.poll() is None:
        time.sleep(0.05)
command(b"")
command(b"echo start gpu-srv > /proc/svc", b"[gpu-srv] serving")
for line in (b"gldemo 2", b"glgears --verify", b"glgears 2 --stress 4", b"vkdemo 2"):
    command(line)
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
proc.wait(timeout=15)
reader.join()
print(out.decode(errors="replace"))
print(f"VIRGL_UNIQUE_COLORS={len(uniq)}")
PYEOF
    )"
    for pat in \
        '\[gldemo\] drv=virtio-virgl [0-9]+x[0-9]+ hw3d=1 zbuf=1' \
        '\[gldemo\] done rendered=2 ver=2\.1 krnl-gl .* err=0([[:space:]]|$)' \
        '\[glgears\] verify=PASS frames=3' \
        '\[glgears\] drv=virtio-virgl [0-9]+x[0-9]+ hw3d=1 zbuf=1 .*stress=4' \
        '\[glgears\] done rendered=2 .*submissions/frame=[1-9][0-9]*\.' \
        '\[vkdemo\] dev=krnl virtio-virgl [0-9]+x[0-9]+ hw3d=1 spirv=OK pipelines=3' \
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
