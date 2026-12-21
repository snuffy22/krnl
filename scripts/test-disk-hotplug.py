#!/usr/bin/env python3
# Plugs and unplugs USB disks in QEMU, detaches disks of all controllers and finds them again; checks partitions and data
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
#
#   make ARCH=x86_64 INTERACTIVE=1 && make ARCH=x86_64 DISK_IMG=objs/disk.img objs/disk.img
#   scripts/test-disk-hotplug.py [xhci|ehci|uhci]-[uas|msc|hub]... [ahci|ahci-multi|nvme|virtio|virtio-scsi|lsi|esp|ide]...
#   Without arguments: all that QEMU can do

import os, select, socket, struct, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OVMF = os.environ.get('OVMF', '/usr/share/qemu/edk2-x86_64-code.fd')
DISK = f'{ROOT}/objs/disk.img'
CONTROLLERS = {'xhci': 'qemu-xhci', 'ehci': 'usb-ehci', 'uhci': 'piix3-usb-uhci'}
USB = ['xhci-uas', 'xhci-msc', 'xhci-hub', 'ehci-uas', 'ehci-msc', 'uhci-msc']
PCI = {
    'ahci': ['ahci,id=hba', 'ide-hd,bus=hba.0,drive=hd1'],
    'ahci-multi': ['ahci,id=hba', 'ide-hd,bus=hba.1,drive=hd1', 'ide-hd,bus=hba.4,drive=hd2'],
    'nvme': ['nvme,serial=1,drive=hd1'],
    'virtio': ['virtio-blk-pci,drive=hd1'],
    'virtio-scsi': ['virtio-scsi-pci,id=hba', 'scsi-hd,bus=hba.0,drive=hd1'],
    'lsi': ['lsi53c895a,id=hba', 'scsi-hd,bus=hba.0,drive=hd1'],
    'esp': ['am53c974,id=hba', 'scsi-hd,bus=hba.0,drive=hd1'],
    'ide': ['ide-hd,bus=ide.1,drive=hd1'],
}
PROMPT = b'krnl$ '


class Guest:
    def __init__(self, devices, kind, image, directory):
        monitor = f'{directory}/monitor'
        self.kind = kind
        self.qemu = subprocess.Popen([
            'qemu-system-x86_64', '-machine', 'pc', '-smp', '2', '-no-reboot', '-m', '256M', '-display', 'none', '-serial', 'stdio',
            '-drive', f'if=pflash,format=raw,readonly=on,file={OVMF}',
            '-drive', f'file={DISK},format=raw,if=none,id=hd0,snapshot=on', '-device', 'virtio-blk-pci,drive=hd0,disable-modern=on',
            '-blockdev', f'driver=file,filename={image},node-name=file1', '-blockdev', 'driver=raw,file=file1,node-name=hd1',
            *(['-drive', f'file={image}.second,format=raw,if=none,id=hd2'] if devices == PCI['ahci-multi'] else []),
            *[word for d in devices for word in ('-device', d)], '-monitor', f'unix:{monitor},server=on,wait=off',
            '-drive', f'format=raw,file=fat:rw:{ROOT}/build/x86_64-efi/esp',
            '-kernel', f'{ROOT}/build/x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI', '-append', 'root=/dev/blk0p2'],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if PROMPT.decode() not in self.until_prompt(90):
            raise RuntimeError('no shell prompt')
        self.monitor = socket.socket(socket.AF_UNIX)
        self.monitor.connect(monitor)

    def until_prompt(self, seconds):
        out, end = b'', time.time() + seconds
        while PROMPT not in out and time.time() < end:
            if select.select([self.qemu.stdout], [], [], 0.2)[0]:
                data = os.read(self.qemu.stdout.fileno(), 65536)
                if not data:
                    break
                out += data
        return out.decode(errors='replace').replace('\r', '')

    def run(self, command):
        self.qemu.stdin.write(command.encode() + b'\r')
        self.qemu.stdin.flush()
        return self.until_prompt(60)

    def wait_for(self, command, text, there=True, seconds=20):
        end = time.time() + seconds
        while time.time() < end:
            if (text in self.run(command)) == there:
                return True
            time.sleep(0.3)
        return False

    def hmp(self, *commands):
        for c in commands:
            self.monitor.sendall(c.encode() + b'\n')
            time.sleep(0.3)

    def plug(self):
        if self.kind == 'uas':  # the unit has to be there before the device shows up
            self.hmp('device_add usb-uas,id=dev,bus=usb.0,attached=off', 'device_add scsi-hd,bus=dev.0,drive=hd1', 'qom-set dev attached true')
        else:
            self.hmp('device_add usb-storage,id=dev,bus=usb.0,drive=hd1' + (',port=1.2' if self.kind == 'hub' else ''))


def content(image, offset, size):
    with open(image, 'rb') as f:
        f.seek(offset)
        return f.read(size)


def partition(guest, disk, n):
    return int(guest.run(f'cat /dev/{disk}.parts').split(f'/dev/{disk}p{n} lba=')[1].split()[0]) * 512


# New data in the first partition of the image, through the guest and back into the second: written when the descriptor is closed
def copied(guest, disk, image, blocks, skip=0):
    noise = os.urandom(blocks * 4096)
    with open(image, 'r+b') as f:
        f.seek(partition(guest, disk, 1) + skip * 4096)
        f.write(noise)
    guest.run(f'dd if=/dev/{disk}p1 of=/ext2/copy bs=4096 skip={skip} count={blocks}')
    guest.run(f'dd if=/ext2/copy of=/dev/{disk}p2 bs=4096 count={blocks}')
    return content(image, partition(guest, disk, 2), len(noise)) == noise


def detached(guest, disk):
    guest.run(f'echo detach {disk} > /dev/blk0.ctl')
    return f'{disk}=' not in guest.run('cat /dev/blk0.ctl') and 'ENOENT' in guest.run(f'cat /dev/{disk}.parts')


def found(guest, disk):
    guest.run('echo scan > /dev/blk0.ctl')
    return f'{disk}=' in guest.run('cat /dev/blk0.ctl') and f'/dev/{disk}p1 lba=' in guest.run(f'cat /dev/{disk}.parts')


def free_pages(guest):
    return int(guest.run('cat /proc/meminfo').split('free_pages=')[1].split()[0])


def test_pci(name, guest, image, check):
    before = guest.run('cat /dev/blk0.ctl')
    check('at boot', 'blk1=' in before and copied(guest, 'blk1', image, 64))
    guest.run('echo detach blk0 > /dev/blk0.ctl')
    check('a disk in use stays', 'drv=virtio-blk' in guest.run('cat /dev/blk0.ctl'))
    free = 0
    for turn in range(6):
        check(f'detach {turn}', detached(guest, 'blk1'))
        bound = [row for row in guest.run('cat /dev/pci').splitlines() if 'cls=01:' in row and 'drv=blk-srv' in row and 'bm=1' in row]
        check(f'controller {turn}', len(bound) == 1)
        check(f'scan {turn}', found(guest, 'blk1') and copied(guest, 'blk1', image, 64))
        guest.run('echo scan > /dev/blk0.ctl')
        check(f'one disk {turn}', 'blk2=' not in guest.run('cat /dev/blk0.ctl'))
        if turn == 1:
            free = free_pages(guest)
    check('memory', free - free_pages(guest) < 4)


def test_multi(guest, image, check):
    def disks():
        return guest.run('cat /dev/blk0.ctl').count('=ahci-sata')

    check('two disks at boot', disks() == 2)
    for disk, path in [('blk1', image), ('blk2', image + '.second')]:
        check(f'{disk} data', copied(guest, disk, path, 64))
    check('detach first port', detached(guest, 'blk1'))
    check('controller stays bound', any('cls=01:06' in row and 'drv=blk-srv' in row
                                        for row in guest.run('cat /dev/pci').splitlines()))
    # Use a fresh range on the sibling. Its earlier reads should still be cached.
    check('sibling still usable', disks() == 1 and copied(guest, 'blk2', image + '.second', 64, skip=128))
    check('reattach first port', found(guest, 'blk1') and copied(guest, 'blk1', image, 64))
    check('detach second port', detached(guest, 'blk2'))
    check('first still usable', disks() == 1 and copied(guest, 'blk1', image, 64, skip=128))
    check('detach last port', detached(guest, 'blk1'))
    check('controller released', not any('cls=01:06' in row and 'drv=blk-srv' in row
                                         for row in guest.run('cat /dev/pci').splitlines()))
    check('rescan both', found(guest, 'blk1') and found(guest, 'blk2') and disks() == 2)
    check('rescan data', copied(guest, 'blk1', image, 64) and copied(guest, 'blk2', image + '.second', 64))


def test(name, directory):
    usb = name not in PCI
    controller, kind = name.split('-') if usb else (name, '')
    image = f'{directory}/disk.img'
    blocks = 64 if controller == 'xhci' else 8
    devices = PCI[name] if not usb else [f'{CONTROLLERS[controller]},id=usb'] + (['usb-hub,id=hub,bus=usb.0,port=1'] if kind == 'hub' else [])
    entries = b''.join(struct.pack('<B3xB3xII', 0, 0x83, 2048 + 8192 * i, 8192) for i in range(2))
    for path in ([image, image + '.second'] if name == 'ahci-multi' else [image]):
        with open(path, 'wb') as dst:
            dst.write((bytes(446) + entries).ljust(510, b'\0') + b'\x55\xaa')
            dst.truncate((2048 + 2 * 8192) * 512)
    failed = []

    def check(what, ok):
        if not ok:
            failed.append(what)

    guest = Guest(devices, kind, image, directory)
    try:
        if name == 'ahci-multi':
            test_multi(guest, image, check)
        elif not usb:
            test_pci(name, guest, image, check)
        for turn in ('unplug', 'detach') if usb else ():
            guest.plug()
            check(f'{turn}: partitions', guest.wait_for('cat /dev/blk0.ctl', 'blk2=') and guest.wait_for('cat /dev/blk2.parts', '/dev/blk2p1 lba='))
            check(f'{turn}: data', copied(guest, 'blk2', image, blocks))
            if turn == 'detach':
                check('detach', detached(guest, 'blk2'))
                check('scan', found(guest, 'blk2') and copied(guest, 'blk2', image, blocks))
                check('detach again', detached(guest, 'blk2'))
            guest.hmp('device_del dev')
            check(f'{turn}: removed', guest.wait_for('cat /dev/blk0.ctl', 'blk2=', False) and
                  guest.wait_for('dd if=/dev/blk2 of=/ext2/x bs=512 count=1', 'No such file'))
        check('other disks', 'drv=virtio-blk' in guest.run('cat /dev/blk0.ctl'))
    finally:
        guest.qemu.kill()
        guest.qemu.wait()
    print(f'{"FAIL" if failed else "PASS"} (disk hotplug {name})', *failed, sep=' ' if not failed else ': ')
    return not failed


ok = True
for name in sys.argv[1:] or USB + list(PCI):
    with tempfile.TemporaryDirectory(dir=f'{ROOT}/objs') as directory:
        ok &= test(name, directory)
sys.exit(not ok)
