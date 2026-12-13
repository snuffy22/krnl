#!/usr/bin/env python3
"""Exercise the installed Rivr programs through krnl's serial shell."""

import os
import re
import selectors
import signal
import subprocess
import sys
import time


def test_guest(command):
    prompt = b"krnl$ "
    pending = bytearray()
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, start_new_session=True) as guest, \
            selectors.DefaultSelector() as selector:
        selector.register(guest.stdout, selectors.EVENT_READ)

        def receive(timeout, marker=prompt):
            deadline = time.monotonic() + timeout
            while (end := pending.find(marker)) < 0:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not selector.select(remaining):
                    raise RuntimeError(f"guest timed out waiting for {marker!r}: {pending[-1200:]!r}")
                chunk = os.read(guest.stdout.fileno(), 8192)
                if not chunk:
                    raise RuntimeError(f"guest exited: {pending[-1200:]!r}")
                pending.extend(chunk)
            output = bytes(pending[:end]).replace(b"\r", b"")
            del pending[:end + len(marker)]
            return output

        def send(keys):
            guest.stdin.write(keys)
            guest.stdin.flush()

        def check(line, *expected, codes=(0,)):
            send(line.encode() + b"\n")
            output = receive(15)
            # The shell echoes both the command and its arguments.
            _, sep, body = output.partition(b"[sh] $ " + line.encode() + b"\n")
            if not sep or b"user fault isolated!" in body or b"unknown command:" in body:
                raise RuntimeError(f"{line}: {output[-1200:]!r}")
            # A boot-time hello task may finish after the first prompt.
            tasks = set(re.findall(rb"spawned task #(\d+) \(elf-exec\)", body))
            exits = re.findall(rb"task #(\d+) exited \(code=(\d+)\)", body)
            status = [int(n) for task, n in exits if task in tasks]
            if sorted(status) != sorted(codes):
                raise RuntimeError(f"{line}: expected exits {codes}, got {body[-1200:]!r}")
            for pattern in expected:
                if not re.search(pattern, body):
                    raise RuntimeError(f"{line}: missing {pattern!r}\n{body[-1200:]!r}")
            return body

        def check_df(args, path, header):
            body = check("/ext2/bin/df" + args, header)
            name = re.escape(path)
            row = re.search(rb"\n" + name + rb" +(\d+) +(\d+) +(\d+) +\d+% " + name + rb"\n", body)
            if not row:
                raise RuntimeError(f"missing df row for {path!r}: {body!r}")
            total, used, available = map(int, row.groups())
            if not total or used + available != total:
                raise RuntimeError(f"inconsistent df counters: {row.group()!r}")

        def check_tabs(prefix, *lines):
            send(prefix)
            for line in lines:
                send(b"\t")
                redraw = receive(5, b"\x1b[K")
                if not redraw.endswith(prompt + line):
                    raise RuntimeError(f"Tab after {prefix!r}: expected {line!r}, got {redraw!r}")
            send(b"\x03")  # Cancel the displayed line.
            receive(5)

        fixture = b"hello from real Linux ext2!"
        try:
            receive(45)
            check("seq 1 3", rb"1\n2\n3\n")
            check("ls /", rb"\bext2/", codes=())
            listing = check("ls /ext2/bin", rb"\[sh\] .*\bawk\b", rb"\byes\b", codes=())
            if any(len(row) > 79 for row in listing.splitlines()):
                raise RuntimeError(f"ls exceeded the console width: {listing!r}")
            count = len(listing.partition(b"[sh] ")[2].split())
            check("ls /ext2/bin | wc -l", rb"pipeline_out=\s*%d\b" % count, codes=(0, 0))
            check("true && ls /fs/missing || echo failed", b"ENOENT", rb"\[sh\] failed\n", codes=())
            check("false || ls / && echo listed", rb"\[sh\] listed\n", codes=())
            check_tabs(b"ls /", b"ls /boot/", b"ls /dev/", b"ls /etc/", b"ls /ext2/")
            check_tabs(b"ls /b", b"ls /boot/", b"ls /boot/init")
            check_tabs(b"ls /ext2/bin/x", b"ls /ext2/bin/xargs", b"ls /ext2/bin/xxd", b"ls /ext2/bin/xargs")
            check_tabs(b"ls", b"ls", b"lspci", b"ls")
            # Typing into a selected directory starts a fresh completion.
            send(b"ls /\t")
            receive(5, b"\x1b[K")
            check_tabs(b"i", b"ls /boot/init")
            # /tmp only serves /tmp/note. The shell provides a writable TMPDIR on ext2.
            check('echo "blah blah" > /tmp/afile', b"/tmp/afile: no such file or directory", codes=())
            check("echo $?", rb"\[sh\] 1\n", codes=())
            check("printf x > /tmp/afile", b"/tmp/afile: no such file or directory", codes=())
            check("echo x > /proc/cwd", b"/proc/cwd: cannot write output", codes=())
            check("echo $?", rb"\[sh\] 1\n", codes=())
            check('echo "blah blah" > "$TMPDIR/afile"', codes=())
            check("echo $?", rb"\[sh\] 0\n", codes=())
            check('echo " > more" >> "$TMPDIR/afile"', codes=())
            check("cat /ext2/tmp/afile", rb"\[sh\] blah blah > more\n", codes=())
            check("echo new < /ext2/missing > /ext2/tmp/afile",
                  b"/ext2/missing: no such file or directory", codes=())
            check("echo $?", rb"\[sh\] 1\n", codes=())
            check("cat /ext2/tmp/afile", rb"\[sh\] blah blah > more\n", codes=())
            check("echo ok < /ext2/etc/hostname", rb"\[sh\] ok\n", codes=())
            check("awk 'BEGIN {print 42}'", rb"\n42\n")
            check("echo hello | base64", b"aGVsbG8=")
            check("basename /ext2/etc/hello.txt .txt", rb"\nhello\n")
            check("echo 6*7 | bc", rb"\b42\n")
            check("cal 2 2024", b"February 2024", b"28 29")
            check("cksum /ext2/etc/hello.txt", b"1474044972 27 ")
            check("clear", rb"\x1b\[2J")
            check(r"printf 'a b\nc d\n' | column -t", rb"a +b\nc +d", codes=(0, 0))
            check("comm /ext2/etc/hostname /ext2/etc/hostname", rb"\t\tkrnl\n")
            check("echo /ext2/etc/hello.txt | cpio -o -F /ext2/b.cpio")
            check("cpio -t -F /ext2/b.cpio", rb"/ext2/etc/hello\.txt\n")
            check("/ext2/bin/lspci > /ext2/pci.txt")
            check("/ext2/bin/cmp /dev/pci /ext2/pci.txt")
            check("/ext2/bin/lspci | /ext2/bin/cmp /dev/pci -", codes=(0, 0))
            check("/ext2/bin/date -d @86400 +%F", b"1970-01-02")
            check("/ext2/bin/date +%s", rb"\n[1-9]\d{9}\n")
            # Cross the runtime's SHM chunk boundary and preserve embedded NULs.
            check("dd if=/ext2/bin/true of=/ext2/block bs=4096", b"bytes copied")
            check("cmp /ext2/bin/true /ext2/block")
            check("dd if=/ext2/bin/awk of=/ext2/block bs=8192 count=1", b"8192 bytes copied")
            check("/ext2/bin/stat /ext2/block", rb"Size: 8192\b")
            check_df("", b"/", b"1K-blocks")
            check_df(" -i /fs", b"/fs", b"Inodes")
            check_df(" /ext2", b"/ext2", b"1K-blocks")
            check_df(" -i /ext2/etc/hostname", b"/ext2/etc/hostname", b"Inodes")
            check("/ext2/bin/df /ext2/missing", codes=(1,))
            check("/ext2/bin/df /ext2other", codes=(1,))
            check("/ext2/bin/ping invalid", b"ping: request failed", codes=(1,))
            check("/ext2/bin/ps -p 0 -o comm --no-headers", rb"\ninit\n")
            check("/ext2/bin/top -b -n 1", rb"top - up", rb"Tasks:")
            check("diff /ext2/etc/hello.txt /ext2/etc/hostname", b"1c1", codes=(1,))
            check("diff -u /ext2/etc/hostname /ext2/etc/hello.txt | diffstat",
                  b"1 file changed", codes=(1, 0))
            check("dirname /ext2/etc/hello.txt", rb"\n/ext2/etc\n")
            check(r"printf 'a\tb\n' | expand", b"a       b", codes=(0, 0))
            check(r"printf '123\000456\n' | /ext2/bin/wc -c", rb"\b8\n", codes=(0, 0))
            check("rev < /ext2/etc/hostname", rb"\blnrk\n", codes=(0, 0))
            check("expr 6 '*' 7", rb"\n42\n")
            check("file /ext2/etc/hello.txt", b"ASCII text")
            check("echo one two three | fmt -w 8", rb"one two\nthree")
            check("echo abcdef | fold -w 3", rb"abc\ndef")
            check("gzip -c /ext2/etc/hello.txt | gzip -dc", fixture, codes=(0, 0))
            check("install -m 700 /ext2/etc/hello.txt /ext2/ins")
            check("/ext2/bin/stat /ext2/ins", rb"Access: \(0700", rb"Size: 27\b")
            check("install -p /ext2/etc/hostname /ext2/unsupported", b"preserving timestamps is unsupported", codes=(1,))
            check("install -o 0 /ext2/etc/hostname /ext2/unsupported", b"setting ownership is unsupported", codes=(1,))
            check("join /ext2/etc/hostname /ext2/etc/hostname", rb"\nkrnl\n")
            check("mktemp", rb"/ext2/tmp/tmp\.[A-Za-z0-9]{10}\n")
            check("mktemp -d | /ext2/bin/xargs stat -c %a", rb"\b700\n", codes=(0, 0, 0))
            check("paste /ext2/etc/hostname /ext2/etc/hostname", rb"krnl\tkrnl")
            check(r"printf 'krnl\n' > /ext2/msg")
            check(r"printf '%s\n' '--- a' '+++ b' '@@ -1 +1 @@' '-krnl' '+rivr' | patch /ext2/msg",
                  b"patching file", codes=(0, 0))
            check("/ext2/bin/cat /ext2/msg", rb"\nrivr\n")
            check("printenv PATH TMPDIR", rb"/ext2/bin:/fs/bin:/boot\n/ext2/tmp\n")
            check(r"printf '%s|%s\n' 'two words' ''", rb"\ntwo words\|\n")
            check("cd /ext2/etc", codes=())
            check("/ext2/bin/pwd", rb"\n/ext2/etc\n")
            check("cd /", codes=())

            # Read the same boot module via direct and shared-memory I/O.
            check("ls /proc", rb"\brtc\b", codes=())
            check("ls /dev", rb"\burandom\b", rb"\bpower\b", codes=())
            check("cp /boot/hello /ext2/direct", b"cp OK", codes=())
            check("dd if=/boot/hello of=/ext2/chunks bs=4096", b"bytes copied")
            check("cmp /ext2/direct /ext2/chunks")
            check("dd if=/dev/klog of=/ext2/log bs=64 count=3", b"192 bytes copied")
            check("dd if=/dev/urandom of=/ext2/random bs=32 count=3", b"96 bytes copied")

            # Preserve operand boundaries and the status of each builtin.
            check('test -n "" || echo empty', rb"\[sh\] empty\n", codes=())
            check('[ "a b" = "a b" ] && echo equal', rb"\[sh\] equal\n", codes=())
            check("[ -n yes", codes=())
            check("echo $?", rb"\[sh\] 2\n", codes=())
            for op in ("stat", "cat", "rm"):
                check(f"true; {op} /ext2/missing || echo failed", rb"\[sh\] failed\n", codes=())
            check("echo keep > /ext2/dst", codes=())
            check("echo fresh > /ext2/src", codes=())
            check("true; mv /ext2/src /ext2/dst extra || echo failed", rb"\[sh\] failed\n", codes=())
            check("cat /ext2/dst", rb"\[sh\] keep\n", codes=())
            check('false; mv /ext2/src "/ext2/two words" && echo moved', rb"\[sh\] moved\n", codes=())
            check('cat "/ext2/two words"', rb"\[sh\] fresh\n", codes=())

            for root in ("/fs", "/ext2"):
                check(f"false; mkdir {root}/tree && echo made", rb"\[sh\] made\n", codes=())
                check(f"mkdir {root}/tree || echo exists", rb"\[sh\] exists\n", codes=())
                check(f"echo keep > {root}/file", codes=())
                check(f"mv {root}/file {root}/tree", b"mv FAIL", codes=())
                check(f"mv {root}/tree {root}/file", b"mv FAIL", codes=())
                check(f"cat {root}/file", rb"\[sh\] keep\n", codes=())
                check(f"mkdir {root}/tree/sub", codes=())
                check(f"echo data > {root}/tree/sub/note", codes=())
                check(f"true; rm {root}/tree || echo nonempty", rb"\[sh\] nonempty\n", codes=())
                check(f"mkdir {root}/new", codes=())
                check(f"mv {root}/new {root}/tree", b"mv FAIL", codes=())
                check(f"mv {root}/tree {root}/new", b"mv OK", codes=())
                check(f"stat {root}/tree/sub/note", b"ENOENT", codes=())
                check(f"cat {root}/new/sub/note", rb"\[sh\] data\n", codes=())

            check("flock ex /fs/file 10", rb"\[sh\] ok\n", codes=())
            check("rm /fs/file", codes=())
            check("echo new > /fs/reused", codes=())
            check("flock ex /fs/reused 20", rb"\[sh\] ok\n", codes=())
            check("/ext2/bin/ln -s etc/hostname /ext2/link")
            check("mv /ext2/link /ext2/renamed", b"mv OK", codes=())
            check("readlink /ext2/renamed", rb"\netc/hostname\n")

            check("readelf -h /ext2/bin/true", b"ELF Header", b"EXEC")
            check("/ext2/bin/ln -s hello.txt /ext2/etc/l")
            check("/ext2/bin/test -L /ext2/etc/l")
            check("readlink /ext2/etc/l", rb"\nhello\.txt\n")
            check("realpath /ext2/etc/l", rb"\n/ext2/etc/hello\.txt\n")
            # A create through a dangling link belongs at its resolved target.
            check("/ext2/bin/ln -s target /ext2/tmp/alias")
            check("echo value > /ext2/tmp/alias", codes=())
            check("cat /ext2/tmp/target", rb"\[sh\] value\n", codes=())
            check("readlink /ext2/tmp/alias", rb"\ntarget\n")
            check("/ext2/bin/ln -s absent/child /ext2/tmp/broken")
            check("echo x > /ext2/tmp/broken", b"no such file or directory", codes=())
            entries = check("ls /ext2/tmp", codes=()).split()
            if entries.count(b"alias") != 1 or entries.count(b"broken") != 1:
                raise RuntimeError(f"unexpected symlink entries: {entries!r}")
            check("echo abc | rev", b"cba")
            check("echo hello | sed 's/hello/rivr/'", rb"\brivr\n")
            check("shasum /ext2/etc/hello.txt", b"64e78521aaf93efdab58e838bf8b88a0d2af73ca")
            check("seq 1 4 | split -l 2 - /ext2/s", codes=(0, 0))
            check("/ext2/bin/cat /ext2/sab", rb"\n3\n4\n")
            check("strings /ext2/etc/hello.txt", fixture)
            check("seq 1 3 | tac", rb"3\n2\n1\n", codes=(0, 0))
            check("/ext2/bin/test -f /ext2/etc/hello.txt")
            check("/ext2/bin/test -f /ext2/missing", codes=(1,))
            check("echo 'a b' | tsort", rb"\ba\nb\n")
            check(r"printf '        b\n' | unexpand", rb"\tb\n", codes=(0, 0))
            check("echo 3 | xargs seq 1", rb"1\n2\n3\n", codes=(0, 0))
            check("seq 1 16 | xargs echo", rb"13 14\n15 16\n", codes=(0, 0, 0, 0))
            check("xxd -p /ext2/etc/hostname", b"6b726e6c0a")
            check("yes ok | head -n 2", rb"ok\nok\n", codes=(0, 0))

            # A failed launch must leave the last successful job waitable.
            job = check("hello &", rb"bg pid=[1-9]\d*", codes=())
            pid = re.search(rb"bg pid=(\d+)", job).group(1)
            check("nosuch &", b"bg FAIL", codes=())
            check("echo $?", rb"\[sh\] 1\n", codes=())
            check("wait", rb"wait pid=%s exit=0\n" % pid, codes=())
            if b"#" + pid + b" " in check("cat /proc/ps", codes=()):
                raise RuntimeError(f"reaped task {pid!r} still in /proc/ps")
            check("true; wait 99999 || echo failed", rb"\[sh\] failed\n", codes=())

            check("fstest", rb"kpfs_v3 OK .*hits=[1-9]\d* misses=\d+", codes=())
            check("mkdir /fs/parent", codes=())
            check("mkdir /fs/parent/sub", codes=())
            check("echo abc > /fs/parent/sub/note", codes=())
            check("ls /fs/parent", rb"\[sh\] sub/\n", codes=())
            check("ls /fs/parent/sub", rb"\[sh\] note\n", codes=())
            # Overwrite a file large enough to use indirect sectors.
            usage = check("cat /fs/statfs", rb"sectors=\d+/", codes=())
            sectors = re.search(rb"sectors=(\d+)/", usage).group(1)
            check("cp /ext2/block /fs/rew", rb"cp OK \(bytes=8192\)", codes=())
            check("cmp /ext2/block /fs/rew")
            check("echo x > /fs/rew", codes=())
            check("echo y >> /fs/rew", codes=())
            check("cat /fs/rew", rb"\[sh\] xy\n", codes=())
            check("printf '' > /fs/rew")
            check("stat /fs/rew", rb"size=0\b", codes=())
            check("cat /fs/statfs", rb"sectors=%s/" % sectors, codes=())

            check("export X=keep", codes=())
            check("read X < /ext2/missing || echo failed", rb"\[sh\] failed\n", codes=())
            check("read X < /fs/rew || echo empty", rb"\[sh\] empty\n", codes=())
            check("echo value=$X", rb"\[sh\] value=keep\n", codes=())
            check("read X < /ext2/etc/hostname", codes=())
            check("echo value=$X", rb"\[sh\] value=krnl\n", codes=())

            check("cp /ext2/missing /ext2/ghost", b"cp FAIL", codes=())
            check("echo $?", rb"\[sh\] 1\n", codes=())
            check("/ext2/bin/test -f /ext2/ghost", codes=(1,))
            check("cp /ext2/etc/hostname /ext2/block", rb"cp OK \(bytes=5\)", codes=())
            check("cmp /ext2/etc/hostname /ext2/block")
            check("cp /ext2/block /ext2/block", b"cp FAIL", codes=())
            check("cmp /ext2/etc/hostname /ext2/block")
            check("cp /fs/rew /ext2/block", rb"cp OK \(bytes=0\)", codes=())
            check("stat /ext2/block", rb"size=0\b", codes=())
            check("echo persist > /ext2/synccheck", codes=())
            check("sync", b"sync OK", codes=())
            check("cat /dev/blk0.ctl", rb"\bdirty=0\b", codes=())

            # Synchronize each keystroke with the serial terminal's screen redraw.
            send(b"vi /ext2/note\n")
            receive(15, b"[New File]")
            receive(5, b"\x1b[?25h")
            for key in b"irivr\x1b:wq":
                # Leave one guest timer tick between the redraw and the next UART byte.
                time.sleep(0.02)
                send(bytes([key]))
                receive(5, b"\x1b[?25h")
            time.sleep(0.02)
            send(b"\r")
            editor = receive(15)
            if b"exited (code=0)" not in editor or b"\x1b[2J" not in editor:
                raise RuntimeError(f"vi failed to exit cleanly: {editor[-1200:]!r}")
            check("/ext2/bin/cat /ext2/note", rb"\nrivr\n")
            # Exhaust the 64 SHM slots if servers keep pages from exited clients.
            for _ in range(65):
                check("cksum /ext2/etc/hello.txt", b"1474044972 27 ")
            print("All 47 additional Rivr commands passed in the guest")
        finally:
            if guest.poll() is None:
                os.killpg(guest.pid, signal.SIGTERM)


if __name__ == "__main__":
    test_guest(sys.argv[1:])
