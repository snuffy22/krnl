# Native x86-64 build. The seed installs this as /src/krnl/Makefile.
all: bootstrap userspace kernel rootfs

.PHONY: all bootstrap userspace kernel rootfs
bootstrap:
	/bin/sh bootstrap.sh
	build/krnl-build rivr.plan /bin/rivr
	/bin/mv build/x86_64/user/rivr_native.elf build/stage1
	build/krnl-build rivr.plan build/stage1
	/bin/mv build/x86_64/user/rivr_native.elf build/stage2
	/bin/cmp build/stage1 build/stage2
	build/stage2 --host-target

userspace:
	/bin/sh scripts/krnl-sh.sh rivr/tests/tools/sh.rv user/rivr/svc_builtin.rv build/x86_64/user/krnl-sh.rv
	build/krnl-build userspace.plan build/stage2
	/bin/cmp build/stage2 build/x86_64/user/rivr_native.elf

kernel:
	build/krnl-build kernel.plan build/stage2

rootfs:
	/bin/sh scripts/selfhost/rootfs.sh
