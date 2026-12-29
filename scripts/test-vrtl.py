#!/usr/bin/env python3
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
"""Run guests with vrtl on an INTERACTIVE=1 krnl in QEMU: a DOS program, and with SVM or VT-x also Linux and krnl.
Bochs (--bochs) emulates VT-x if configured with --enable-x86-64 --enable-avx --enable-vmx=2; this needs GRUB's tools."""
import argparse
import json
from contextlib import contextmanager
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
from types import SimpleNamespace
import tempfile
import threading
import time

from rivr_console import RivrConsole

HELLO = b"Hello, DOS world!\r\n$"
# mov ah,9; mov dx,text; int 21h; mov ax,4C07h; int 21h
HELLO_COM = b"\xb4\x09\xba\x0c\x01\xcd\x21\xb8\x07\x4c\xcd\x21" + HELLO
# Exits with the length of its command line: mov al,[80h]; mov ah,4Ch; int 21h
TAIL_COM = b"\xa0\x80\x00\xb4\x4c\xcd\x21"
# Copies lines: mov ah,3Fh; xor bx,bx; mov cx,80; mov dx,200h; int 21h; or ax,ax; jz end; xchg cx,ax; mov bx,1; mov ah,40h; int 21h; jmp 100h; end: ret
ECHO_COM = b"\xb4\x3f\x31\xdb\xb9\x50\x00\xba\x00\x02\xcd\x21\x09\xc0\x74\x0a\x91\xbb\x01\x00\xb4\x40\xcd\x21\xeb\xe6\xc3"
# QEMU may hide that the TSC is invariant, and reading the HPET instead leaves the VM.
CMDLINE = "root=/dev/blk0 tsc"
DISK_TEXT = b"hello from the guest's disk"
PUBLISHED = 8080  # port of krnl that leads to the guest
PC = True  # the host is one: with a second disk
CYLINDER = 16 * 63 * 512  # Bochs wants whole ones


class Peer:
    """What the guests talk to: takes 1 MiB of numbers up to the end of the stream and answers with 4 MiB, or serves HTTP; echoes datagrams"""

    def __init__(self):
        self.tcp = socket.create_server(("127.0.0.1", 0))
        self.port = self.tcp.getsockname()[1]
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", self.port))
        with socket.create_server(("127.0.0.1", 0)) as free:
            self.forward = free.getsockname()[1]  # for QEMU
        self.error = None
        for serve in (self.serve_tcp, self.serve_udp):
            threading.Thread(target=serve, daemon=True).start()

    @staticmethod
    def numbers(count, factor):
        return struct.pack(f"<{count}I", *(i * factor & 0xFFFFFFFF for i in range(count)))

    def serve_tcp(self):
        expected, answer = self.numbers(1 << 18, 2654435761), self.numbers(1 << 20, 1664525)
        while True:
            peer = self.tcp.accept()[0]
            with peer:
                data = bytearray()
                while part := peer.recv(1 << 16):
                    data += part
                    if data.startswith(b"GET ") and data.endswith(b"\r\n\r\n"):
                        peer.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % len(DISK_TEXT) + DISK_TEXT)
                        break
                else:
                    if data != expected:
                        self.error = f"{len(data)} bytes of the guest are wrong"
                    peer.sendall(answer)

    def serve_udp(self):
        while True:
            data, sender = self.udp.recvfrom(1 << 16)
            self.udp.sendto(data, sender)


class Console(RivrConsole):
    def __init__(self, vm):
        super().__init__(vm)
        self.run("export PATH=/bin:/boot")

    def run(self, line, timeout=30):
        output = self.command(line, timeout)[0]
        print(f"$ {line}{output.decode(errors='replace')}", flush=True)
        return output

    def expect(self, marker, timeout=30):
        body = self.receive(timeout, marker)
        print((body + marker).decode(errors="replace"), flush=True)
        return body


def test_interface(console, _peer):
    if b" PASS" not in console.run("/boot/sh -c vmtest"):
        raise RuntimeError("vmtest failed")


def test_dos(console, _peer):
    if HELLO[:-3] not in console.run("vrtl /hello.com"):
        raise RuntimeError("Missing output of the DOS program")
    for line, status in (("vrtl /hello.com > /dev/null", 7), ("vrtl /tail.com ab cde", 7)):
        console.run(line)
        if console.status() != status:
            raise RuntimeError(f"Wrong exit code: {line}")
    if b"abc" not in console.run("echo abc | vrtl /echo.com"):
        raise RuntimeError("The DOS program does not read a pipe")
    console.run("cd /dos")
    console.send(b"vrtl DOSTEST.EXE\r")
    console.expect(b"dos: x87 ok")
    console.send(b"atyped line\r")
    if b"typed line\ntyped line\ndos: keyboard ok" not in console.receive():
        raise RuntimeError("The DOS test failed")
    if console.status() != 42:
        raise RuntimeError("Wrong exit code of the DOS test")
    for name in ("VIDTEST", "EMSTEST", "XMSTEST", "NAMETEST", "MOUSETST"):
        console.run(f"vrtl {name}.COM")
        if step := console.status():
            raise RuntimeError(f"Step {step} of {name} failed")
    console.run("vrtl --software SMCTEST.COM")
    if console.status():
        raise RuntimeError("Self-modifying shift failed under the software JIT")
    check_terminal(console)
    console.run("vrtl --disk DISK.IMG DISKTEST.COM")
    if step := console.status():
        raise RuntimeError(f"Step {step} of DISKTEST failed")
    console.run("cd /")


def terminal_cells(output):
    """What a terminal shows after these bytes: {(row, column): (character, foreground, background)}"""
    cells, row, column, colors = {}, 0, 0, (None, None)
    text = output.decode("utf-8", "replace")
    at = 0
    while at < len(text):
        if m := re.compile(r"\x1b\[([?\d;]*)([A-Za-z])").match(text, at):
            numbers = [int(n) for n in m[1].split(";") if n.isdigit()]
            if m[2] == "H":
                row, column = (numbers + [1, 1])[0] - 1, (numbers + [1, 1])[1] - 1
            elif m[2] == "J":
                cells.clear()
            elif m[2] == "m":
                for n in numbers:
                    if n == 0:
                        colors = (None, None)
                    elif 30 <= n <= 37 or 90 <= n <= 97:
                        colors = (n, colors[1])
                    elif 40 <= n <= 47 or 100 <= n <= 107:
                        colors = (colors[0], n)
            at = m.end()
            continue
        if text[at] >= " ":
            cells[(row, column)] = (text[at], *colors)
            column += 1
        at += 1
    return cells


def check_terminal(console):
    console.send(b"vrtl --screen term TERMTEST.COM\r")
    shown = console.receive(15, b"Z")  # the last cell
    time.sleep(0.3)
    console.send(b"q")
    output = shown + b"Z" + console.receive()
    cells = terminal_cells(output)
    want = {(0, 0): ("\u2554", 93, 40), (2, 5): ("H", 97, 44), (2, 6): ("i", 97, 44), (24, 79): ("Z", 97, 41), (3, 7): ("o", 37, 40), (3, 8): ("k", 37, 40), (10, 10): (" ", 37, 40)}
    wrong = {at: (cells.get(at), cell) for at, cell in want.items() if cells.get(at) != cell}
    if wrong:
        raise RuntimeError(f"The text screen on the terminal is wrong (has, expected): {wrong} in {output!r}")


def check_inbound(peer):
    """What goes to the published port comes back from the guest."""
    data = Peer.numbers(1 << 19, 2654435761)
    with socket.create_connection(("127.0.0.1", peer.forward), 20) as s:
        def send():
            s.sendall(data)
            s.shutdown(socket.SHUT_WR)
        threading.Thread(target=send, daemon=True).start()
        back = bytearray()
        while part := s.recv(1 << 16):
            back += part
    if back != data:
        raise RuntimeError(f"{len(back)} of {len(data)} bytes came back from the guest")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.settimeout(20)
        s.sendto(b"datagram", ("127.0.0.1", peer.forward))
        if s.recv(100) != b"datagram":
            raise RuntimeError("wrong datagram")


def test_linux(console, peer, start=b"vrtl -m 64 --kernel /linux", net=b"--net bridge=eth0", cpus=0, spare=True):
    console.send(start + b" --disk /guest.img " + (net if peer else b"") + b" --append 'console=ttyS0 earlyprintk=serial,ttyS0,115200 reboot=k" + (b"" if PC else b" quiet") + (b" ip=dhcp" if peer else b"") + b"'\r")
    boot = console.expect(b"init: ready", 90)
    if b"init: slept 200 ms" not in boot:
        raise RuntimeError("The timer of the Linux guest is wrong: " + boot[-200:].decode(errors="replace"))
    console.send(b"typed\r")
    console.expect(b"init: echo typed")
    if cpus:
        console.send(b"cpus\r")
        if b"init: %d CPUs" % cpus not in console.expect(b"init: cpus OK"):
            raise RuntimeError("The Linux guest has the wrong number of CPUs")
    console.send(b"disk\r")
    if DISK_TEXT not in console.expect(b"init: disk OK"):
        raise RuntimeError("The Linux guest read the wrong file")
    if peer:
        console.send(b"net %d\r" % peer.port)
        console.expect(b"init: net OK")
        if peer.error:
            raise RuntimeError(peer.error)
    if peer and cpus:
        console.send(b"serve 80\r")
        console.expect(b"init: serving")
        check_inbound(peer)
        console.expect(b"init: serve OK")
    if peer and cpus and spare:
        console.send(b"clear\r")
        console.expect(b"init: clear OK")
    console.send(b"reset\r")
    console.expect(b"vrtl: guest reset")
    console.receive()


def test_share(console, _peer):
    console.run("mkdir /shared")
    console.run("cp /guest.txt /shared/hello.txt")
    console.send(b"vrtl --smp 2 -m 256 --kernel /linux64 --initrd /initrd --share fast=/shared --9p plain=/shared --vsock 7000:5000 "
                 b"--append 'console=ttyS0 earlyprintk=serial,ttyS0,115200 reboot=k'\r")
    console.expect(b"init: ready", 60)
    for kind, name in ((b"virtiofs", b"fast"), (b"9p", b"plain")):
        console.send(b"share %s %s\r" % (kind, name))
        if DISK_TEXT not in console.expect(b"init: share OK"):
            raise RuntimeError("The Linux guest read the wrong file")
    console.send(b"vsock 5000 7000\r")
    console.expect(b"init: vsock OK")
    console.send(b"reset\r")
    console.expect(b"vrtl: guest reset")
    console.receive()
    if b"written by the guest" not in console.run("cat /shared/from-guest"):
        raise RuntimeError("The file of the guest is missing")


BUNDLE = {"process": {"args": ["sh", "-c", "id -u; echo \u00e4$X; pwd; ls /v; touch /none"], "env": ["X=1"], "cwd": "/usr", "user": {"uid": 7, "gid": 7}},
          "root": {"path": "/image", "readonly": True}, "mounts": [{"type": "bind", "source": "/work", "destination": "/v", "options": ["rbind", "ro"]}]}


def check_memory(console):
    """A guest larger than the host takes memory as it uses it, and what it frees comes back."""
    def present():
        found = re.search(rb"present=(\d+)", console.run("cat /proc/shm"))
        return int(found[1]) >> 8 if found else None  # MiB

    def wait(what, reached):
        end = time.monotonic() + 20
        while (mib := present()) is None or not reached(mib):
            if time.monotonic() > end:
                raise RuntimeError(f"The guest {what}: {mib} MiB")
            time.sleep(0.2)

    script = "dd if=/dev/zero of=/x bs=1M count=150; while ! [ -e /v/seen ]; do sleep 0.1; done; rm /x; while ! [ -e /v/freed ]; do sleep 0.1; done"
    console.run(f"vrtl run -m 600 --no-tty --net none --volume /work:/v /image sh -c '{script}' < /dev/null &")
    wait("did not get its memory", lambda mib: mib > 150)
    console.run("echo > /work/seen")
    wait("keeps its memory", lambda mib: mib < 80)
    console.run("echo > /work/freed")


def test_container(console, peer):
    def run(command, status, *texts, before="", options="--no-tty", image="/image"):
        output = console.run(f"{before}vrtl run -m 256 --smp 2 {options} {image} {command}")
        code = console.status()
        if code != status or not all(text in output for text in texts):
            raise RuntimeError(f"{command}: {code}")

    console.run("mkdir /work")
    run("sh -c 'cat /etc/alpine-release; hostname; ps; exit 7'", 7, b"\nbox\n", b" 1 root ", options="--no-tty --hostname box")
    run("nothing", 127, b"nothing: not found")
    run("tr a-z A-Z", 0, b"FROM OUTSIDE", before="echo from outside | ")
    run("sh -c 'id; echo $A $PWD; touch /none'", 1, b"nobody", b"b=c /tmp", options="--no-tty --user nobody --env A=b=c --dir /tmp")
    run("sh -c 'echo kept > /data/file; echo lost > /lost; wget -qO- http://10.0.2.2:%d/'" % peer.port, 0, DISK_TEXT, options="--no-tty --volume /work:/data")
    if b"kept" not in console.run("cat /work/file") or b"lost" in console.run("ls /image"):
        raise RuntimeError("Changes went to the wrong place")
    run("", 1, b"\n7\n", "\u00e41\n/usr\nfile".encode(), b"Read-only", options="--no-tty --allow-bundle-mounts", image="/bundle")
    run("sh -c 'tty; stty size'", 0, b"/dev/pts/0", b"24 80", options="--net none")
    check_memory(console)
    console.send(b"vrtl run -m 256 --smp 2 --net none /image\r")
    for keys, answer in ((b"echo $((6 * 7))\r", b"\n42"), (b"sleep 1000\r", b"sleep 1000\r"), (b"\x03", b"^C"), (b"exit 5\r", b"exit 5")):
        console.expect(b"/ # ")
        console.send(keys)
        console.expect(answer)
        if keys == b"sleep 1000\r":
            time.sleep(0.5)  # until it runs and the terminal is no longer the line editor's
            console.pending[:0] = b"/ # "
    console.receive()
    if console.status() != 5:
        raise RuntimeError("The terminal does not work")


def test_smp(console, peer):
    ports = b"%d:80" % PUBLISHED
    test_linux(console, peer, b"vrtl --smp 4 -m 256 --kernel /linux64 --initrd /initrd",
               (b"--disk /dev/blk1 " if PC else b"") + b"--net user --publish " + ports + b" --publish " + ports + b"/udp", 4, PC)


def test_undefined(console, _peer):
    """AArch64: a kernel that reads a register of the PMU, which guests do not have, gets the exception of an undefined instruction."""
    console.send(b"vrtl --kernel /bare\r")
    if b"guest: undefined instruction OK" not in console.expect(b"vrtl: guest powered off"):
        raise RuntimeError("The guest did not get the exception")
    console.receive()


def test_xsave(console, _peer):
    """Hardware guest on a host with AVX, or the fallback on a CPU without XSAVE."""
    flags = console.run("cat /dev/cpu/cpu0/info").split()
    output = console.run("vrtl --kernel /xsave")
    expected = b"XSAVE AVX OK" if b"avx" in flags and b"xsave" in flags else b"XSAVE hidden OK"
    if expected not in output or b"guest powered off" not in output:
        raise RuntimeError(f"Expected {expected!r} and a clean shutdown")


def test_krnl(console, peer):
    console.send(b"vrtl -m 128 --smp 2 --kernel /krnl --disk /guest.img,ro --9p host=/,ro " + (b"--net user" if peer else b"") + b" --append 'guest=1 root=/dev/blk0'\r")
    console.expect(b"\r$ \x1b[K", 60)
    console.send(b"/boot/sh -c 'echo inner; cat /proc/cmdline'\r")
    console.expect(b"guest=1")
    console.send(b"/boot/sh -c 'cat /hello.txt; ls -l /'\r")
    console.expect(DISK_TEXT)
    console.send(b"echo start p9-srv > /proc/svc\r")
    console.expect(b"(p9-srv)")
    console.expect(b"\r$ \x1b[K")
    console.send(b"/boot/sh -c 'cat /host/guest.txt; echo no > /host/new || ls /host'\r")
    console.expect(DISK_TEXT)
    console.expect(b"guest.img")
    if peer:
        console.send(b"cat /dev/net/dhcp; ping gateway; fetch http://10.0.2.2:%d/\r" % peer.port)
        for marker in (b"ip=10.0.3.15/24", b"icmp_echo_reply", DISK_TEXT):
            console.expect(marker)
    console.send(b"\x01x")
    console.expect(b"vrtl: guest ended")
    console.receive()


def test_bridge(console, peer):
    """A bridge of its own with the network card as its wire: the host and a guest are stations of the same network."""
    if not peer:
        return
    guest = b"vrtl -m 128 --kernel /krnl --disk /guest.img,ro --net bridge=br0 --append 'guest=1 root=/dev/blk0'\r"
    console.run("echo 'bridge add br0' > /dev/net/ctl; echo 'add 10.7.0.1/24' > /dev/net/br0/ctl")
    console.send(guest)  # without a wire: a network of the host and its guests
    console.expect(b"\r$ \x1b[K", 60)
    console.send(b"/boot/sh -c 'echo static > /dev/net/eth0/ctl; echo add 10.7.0.2/24 > /dev/net/eth0/ctl'; ping 10.7.0.1; echo alone\r")
    if b"10.7.0.1 icmp_echo_reply" not in console.expect(b"\nalone"):
        raise RuntimeError("The guest does not reach the host on a bridge without a wire")
    console.send(b"\x01x")
    console.expect(b"vrtl: guest ended")
    console.receive()
    console.run("echo 'master br0' > /dev/net/eth0/ctl; echo dhcp > /dev/net/br0/ctl")
    console.send(b"/guest/bin/sleep 3; cat /dev/net/br0/status; /guest/bin/fetch http://10.0.2.2:%d/\r" % peer.port)
    status = console.expect(DISK_TEXT)
    host = re.search(rb"inet (10\.0\.2\.\d+)/24 dhcp", status)
    if b"br0 bridge mac" not in status or b"wires eth0" not in status or not host:
        raise RuntimeError("The bridge has no address: " + status[-400:].decode(errors="replace"))
    console.send(guest)
    console.expect(b"\r$ \x1b[K", 60)
    console.send(b"cat /dev/net/dhcp; ping " + host.group(1) + b"; ping gateway; fetch http://10.0.2.2:%d/\r" % peer.port)
    guest = console.expect(DISK_TEXT)
    address = re.search(rb"ip=(10\.0\.2\.\d+)/24", guest)
    if not address or address.group(1) == host.group(1) or guest.count(b"icmp_echo_reply") != 2:
        raise RuntimeError("The guest does not reach the host and the network: " + guest[-400:].decode(errors="replace"))
    console.send(b"\x01x")
    console.expect(b"vrtl: guest ended")
    console.receive()
    status = console.run("cat /dev/net/br0/status; echo 'master none' > /dev/net/eth0/ctl; echo 'bridge del br0' > /dev/net/ctl; echo dhcp > /dev/net/eth0/ctl; ls /dev/net/br0")
    if b"bridge ports 0 stations" not in status or b"No such file" not in status:
        raise RuntimeError("The bridge stays: " + status[-400:].decode(errors="replace"))


def test_screen(console, _peer):
    """With a display on the host a krnl guest has a graphics card, which its driver sets a mode on."""
    console.run("echo start gpu-srv > /proc/svc; sleep 2")
    console.send(b"vrtl -m 128 --kernel /krnl --disk /guest.img,ro --append 'guest=1 root=/dev/blk0'\r")
    console.expect(b"\r$ \x1b[K", 60)
    console.send(b"echo start gpu-srv > /proc/svc; /boot/sh -c 'sleep 2; cat /dev/fb0/ctl'\r")
    console.expect(b"1024x768x32 pitch=4096 fmt=xrgb8888 depth=32 depths=32 drv=virtio-gpu")
    console.send(b"\x01x")
    console.expect(b"vrtl: guest ended")
    console.receive()


@contextmanager
def qemu(kernel, disk, options, forward):
    spare = disk.with_name("spare.img")
    with spare.open("wb") as image:
        image.truncate(4 << 20)
    net = f"user,id=net0,hostfwd=tcp:127.0.0.1:{forward}-:{PUBLISHED},hostfwd=udp:127.0.0.1:{forward}-:{PUBLISHED}"
    if options.arch == "riscv64":  # emulated, with the hypervisor extension
        args = ["qemu-system-riscv64", "-machine", "virt", "-cpu", "rv64,h=true", "-smp", "4", "-m", "1G", "-display", "none",
                "-serial", "stdio", "-monitor", "none", "-no-reboot", "-bios", "default", "-global", "virtio-mmio.force-legacy=false",
                "-drive", f"file={disk},format=raw,if=none,id=hd0", "-device", "virtio-blk-device,drive=hd0",
                "-netdev", net, "-device", "virtio-net-device,netdev=net0", "-kernel", kernel, "-append", "root=/dev/blk0"]
    elif options.arch == "aarch64":  # emulated, with EL2 and a GICv2 or GICv3
        args = ["qemu-system-aarch64", "-machine", f"virt,virtualization=on,gic-version={options.gic}", "-cpu", options.cpu, "-smp", "4", "-m", "1G", "-display", "none",
                "-serial", "stdio", "-monitor", "none", "-no-reboot", "-global", "virtio-mmio.force-legacy=false",
                "-drive", f"file={disk},format=raw,if=none,id=hd0", "-device", "virtio-blk-device,drive=hd0",
                "-netdev", net, "-device", "virtio-net-device,netdev=net0", "-kernel", kernel, "-append", "root=/dev/blk0"]
    else:
        args = ["qemu-system-x86_64", "-accel", options.accel, "-cpu", options.cpu, "-smp", "4", "-m", "512M", "-display", "none",
                "-serial", "stdio", "-monitor", "none", "-no-reboot",
                "-drive", f"file={disk},format=raw,if=none,id=hd0", "-device", "virtio-blk-pci,drive=hd0,disable-modern=on",
                "-drive", f"file={spare},format=raw,if=none,id=hd1,discard=unmap", "-device", "virtio-blk-pci,drive=hd1,disable-modern=on",
                "-netdev", net, "-device", "virtio-net-pci,netdev=net0,disable-modern=on", "-kernel", kernel, "-append", CMDLINE]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as vm:
        try:
            yield vm
        finally:
            vm.kill()


@contextmanager
def bochs(kernel, disk, options, _forward):
    work = disk.parent
    share = Path(options.bochs).resolve().parents[1] / "share/bochs"
    boot = work / "iso/boot"
    (boot / "grub").mkdir(parents=True)
    shutil.copyfile(kernel, boot / "krnl")
    (boot / "grub/grub.cfg").write_text(f"set timeout=0\nmenuentry krnl {{\n {"linux" if options.arch == "x86_64" else "multiboot"} /boot/krnl {CMDLINE}\n}}\n")
    subprocess.run(["grub-mkrescue", "-d", options.grub, "-o", work / "boot.iso", work / "iso"], check=True, capture_output=True)
    with socket.create_server(("127.0.0.1", 0)) as server:
        (work / "bochsrc").write_text(f"""cpu: model={options.bochs_cpu}, count=1, ips=200000000, reset_on_triple_fault=0, ignore_bad_msrs=0
memory: guest=512, host=512
romimage: file={share}/BIOS-bochs-latest
vgaromimage: file={share}/VGABIOS-lgpl-latest.bin
floppya: type=none
ata0-master: type=disk, path={disk}, mode=flat
ata1-master: type=cdrom, path={work}/boot.iso, status=inserted
boot: cdrom
display_library: {options.bochs_display}
com1: enabled=1, mode=socket-client, dev=127.0.0.1:{server.getsockname()[1]}
log: {work}/bochs.log
panic: action=fatal, floppy=report
clock: sync=none
""")
        with subprocess.Popen([options.bochs, "-q", "-f", work / "bochsrc"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as vm:
            try:
                server.settimeout(20)
                try:
                    serial = server.accept()[0]
                except TimeoutError:
                    vm.kill()
                    raise RuntimeError(vm.stdout.read().decode(errors="replace")) from None
                with serial, serial.makefile("rwb", buffering=0) as stream:
                    yield SimpleNamespace(stdin=stream, stdout=stream)
            except Exception:
                print((work / "bochs.log").read_text(errors="replace")[-3000:])
                raise
            finally:
                vm.kill()


def make_disk(path, contents, size):
    with path.open("wb") as image:
        image.truncate(size)
    subprocess.run([shutil.which("mke2fs") or "/sbin/mke2fs", "-q", "-t", "ext2", "-F", "-d", contents, path], check=True)


def test(options, directory):
    arch = options.arch
    global PC
    pc = PC = arch not in ("riscv64", "aarch64")
    protected = arch != "x86" or options.bochs
    build = Path("build") / {"x86_64": "x86_64-efi", "x86": "x86-pc-bios", "riscv64": "riscv64-qemu-virt", "aarch64": "aarch64-qemu-virt"}[arch]
    root = directory / "root"
    (root / "bin").mkdir(parents=True)
    for tool in ("vrtl", "cat", "cp", "mkdir", "sleep"):
        shutil.copy(Path("build") / arch / f"user/ext2_{tool}.elf", root / "bin" / tool)
    (root / "guest.txt").write_bytes(DISK_TEXT + b"\n")
    if pc:
        (root / "hello.com").write_bytes(HELLO_COM)
        (root / "tail.com").write_bytes(TAIL_COM)
        (root / "echo.com").write_bytes(ECHO_COM)
        (root / "dos").mkdir()
        for name, define in (("DOSTEST.EXE", []), ("child.com", ["-DCHILD"])):
            subprocess.run(["nasm", "-f", "bin", *define, "-o", root / "dos" / name, "tests/vrtl/dostest.asm"], check=True)
        (root / "dos/DISK.IMG").write_bytes(b"".join(struct.pack("<I", n).ljust(512, b"\0") for n in range(4096)))
        for name in ("vidtest", "emstest", "xmstest", "termtest", "nametest", "disktest"):
            subprocess.run(["nasm", "-f", "bin", "-o", root / f"dos/{name.upper()}.COM", f"tests/vrtl/{name}.asm"], check=True)
        subprocess.run(["nasm", "-f", "bin", "-o", root / "dos/MOUSETST.COM", "tests/vrtl/mousetest.asm"], check=True)
        subprocess.run(["nasm", "-f", "bin", "-o", root / "dos/SMCTEST.COM", "tests/vrtl/smctest.asm"], check=True)
    kernel = build / ("krnl.bzImage" if arch == "x86_64" else "krnl.elf")
    tests = [test_interface, test_dos] if pc else [test_interface]
    if arch == "x86_64" and not options.bochs and options.only in (None, "xsave"):
        obj = directory / "xsave.o"
        subprocess.run(["nasm", "-f", "elf32", "tests/vrtl/xsave.asm", "-o", obj], check=True)
        subprocess.run(["ld", "-m", "elf_i386", "-Ttext", "0x101000", "-o", root / "xsave", obj], check=True)
        tests.append(test_xsave)
    if arch == "aarch64":
        subprocess.run(["clang", "--target=aarch64-none-elf", "-nostdlib", "-static", "-fuse-ld=lld", "-Wl,--image-base=0x40000000", "-Wl,--build-id=none",
                        "-o", root / "bare", "tests/vrtl/arm64_guest.S"], check=True)
        tests.append(test_undefined)
    if protected:
        if options.linux:
            shutil.copyfile(options.linux, root / "linux")
            tests.append(test_linux)
        if options.linux64:
            shutil.copyfile(options.linux64, root / "linux64")
            shutil.copyfile(Path(options.linux64).parents[3] / "guest-initrd", root / "initrd")
            tests += [test_smp, test_share] if pc else [test_smp]
            if options.image:
                (root / "lib/vrtl").mkdir(parents=True)
                (root / "lib/vrtl/linux").hardlink_to(root / "linux64")
                shutil.copyfile(Path(options.linux64).parents[3] / "container-initrd", root / "lib/vrtl/initrd")
                shutil.copytree(options.image, root / "image", symlinks=True)
                (root / "bundle").mkdir()
                (root / "bundle/config.json").write_text(json.dumps(BUNDLE))
                tests.append(test_container)
        shutil.copyfile(kernel, root / "krnl")
        tests += [test_krnl, test_bridge, test_screen] if pc else [test_krnl, test_bridge]
        guest = directory / "guest"
        guest.mkdir()
        (guest / "bin").mkdir()
        for tool in ("fetch", "ping", "sleep"):
            shutil.copy(Path("build") / arch / f"user/ext2_{tool}.elf", guest / "bin" / tool)
        (guest / "hello.txt").write_bytes(DISK_TEXT + b"\n")
        make_disk(root / "guest.img", guest, 16 << 20)
        shutil.copytree(guest / "bin", root / "guest/bin")
    disk = directory / "disk.img"
    make_disk(disk, root, 200 * CYLINDER)
    peer = None if options.bochs else Peer()  # Bochs has no network here
    with (bochs if options.bochs else qemu)(kernel, disk, options, peer and peer.forward) as vm:
        console = Console(vm)
        for run in tests:
            if options.only and run.__name__ != f"test_{options.only}":
                continue
            start = time.monotonic()
            run(console, peer)
            print(f"PASS {run.__name__} {time.monotonic() - start:.1f} s", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=("x86", "x86_64", "riscv64", "aarch64"), default="x86_64",
                        help="x86 tests the VM86 backend, with --bochs also VT-x; riscv64 the H extension and aarch64 EL2 as QEMU emulates them")
    parser.add_argument("--linux", help="also start this 32-bit Linux bzImage, built with tests/vrtl/init.c as its /init")
    parser.add_argument("--linux64", help="also start this 64-bit one of the architecture with several CPUs")
    parser.add_argument("--image", help="also run programs of this container image, a directory with Alpine Linux")
    parser.add_argument("--only", choices=("interface", "xsave", "dos", "undefined", "linux", "smp", "share", "container", "krnl", "bridge", "screen"), help="run one of the tests")
    parser.add_argument("--accel", default="kvm")
    parser.add_argument("--cpu", help="QEMU's CPU model: host by default, for aarch64 cortex-a57")
    parser.add_argument("--gic", choices=("2", "3"), default="2", help="aarch64: the version of the host's GIC, and so of the guests'")
    parser.add_argument("--bochs", metavar="PROGRAM", help="run this Bochs instead of QEMU")
    parser.add_argument("--bochs-cpu", help="its CPU model: one with EPT, for x86 one without")
    parser.add_argument("--bochs-display", default="nogui", help="its display library")
    parser.add_argument("--grub", default="/usr/lib64/grub/i386-pc", help="GRUB's modules for --bochs")
    options = parser.parse_args()
    options.cpu = options.cpu or ("cortex-a57" if options.arch == "aarch64" else "host")
    options.bochs_cpu = options.bochs_cpu or ("corei7_sandy_bridge_2600k" if options.arch == "x86_64" else "core_duo_t2400_yonah")
    with tempfile.TemporaryDirectory(dir="tmp") as work:
        test(options, Path(work).resolve())
    print("PASS vrtl")
