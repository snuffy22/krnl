# Top-level multi-architecture build system and QEMU test harness for krnl
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

ARCH ?= riscv64
DISK_IMG ?= build/$(ARCH)/disk.img

CXX     := clang++
AS      := clang
AR      := llvm-ar
LD      := ld.lld
LLDLINK := lld-link

ifeq ($(ARCH),riscv64)
  PLATFORM    ?= qemu-virt
  TRIPLE      := riscv64-unknown-none-elf
  USER_TRIPLE := riscv64-unknown-none-elf
  ARCHFLAGS       := -march=rv64imac -mabi=lp64 -mcmodel=medany
  USER_AFLAGS     := -march=rv64imafdc -mabi=lp64d -mcmodel=medany
  USER_PIE_AFLAGS := -march=rv64imafdc -mabi=lp64d -mcmodel=medany
  USER_LD     := user/user64.ld
  RIVR_TARGET := rv64-krnl
  QEMU        := qemu-system-riscv64
  QEMUFLAGS   := -machine virt -smp 2 -nographic -bios default -m 128M \
                 -global virtio-mmio.force-legacy=false \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-device,drive=hd0 \
                 -netdev user,id=net0 \
                 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
else ifeq ($(ARCH),aarch64)
  PLATFORM    ?= qemu-virt
  TRIPLE      := aarch64-unknown-none-elf
  USER_TRIPLE := aarch64-unknown-none-elf
  ARCHFLAGS       := -mcpu=cortex-a57 -mgeneral-regs-only
  USER_AFLAGS     := -mcpu=cortex-a57
  USER_PIE_AFLAGS := -mcpu=cortex-a57
  USER_LD     := user/user64.ld
  RIVR_TARGET := arm64-krnl
  QEMU        := qemu-system-aarch64
  QEMUFLAGS   := -machine virt -cpu cortex-a57 -smp 2 -nographic -m 128M \
                 -global virtio-mmio.force-legacy=false \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-device,drive=hd0 \
                 -netdev user,id=net0 \
                 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
else ifeq ($(ARCH),x86)
  PLATFORM    ?= pc-bios
  TRIPLE      := i686-unknown-none-elf
  USER_TRIPLE := i686-unknown-none-elf
  ARCHFLAGS       := -march=i686 -mno-mmx -mno-sse -mno-sse2 -msoft-float
  USER_AFLAGS     := -march=i686 -mno-mmx -mno-sse -mno-sse2
  USER_PIE_AFLAGS := -march=i686 -mno-mmx -mno-sse -mno-sse2
  USER_LD     := user/user32.ld
  RIVR_TARGET := i386-krnl
  QEMU        := qemu-system-i386
  QEMUFLAGS   := -machine pc -nographic -no-reboot -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev user,id=net0 \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else ifeq ($(ARCH),ppc64)
  PLATFORM    ?= mac99
  TRIPLE      := powerpc64-unknown-none-elf
  USER_TRIPLE := powerpc64-unknown-none-elf
  ARCHFLAGS       := -mcpu=970 -mabi=elfv2 -msoft-float -mbig-endian
  USER_AFLAGS     := -mcpu=970 -mabi=elfv2 -mno-altivec -mbig-endian
  USER_PIE_AFLAGS := -mcpu=970 -mabi=elfv2 -mno-altivec -mbig-endian
  USER_LD     := user/user64.ld
  RIVR_TARGET := ppc64-krnl
  QEMU        := qemu-system-ppc64
  QEMUFLAGS   := -machine mac99 -cpu 970 -nographic -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev user,id=net0 \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else ifeq ($(ARCH),ppc)
  PLATFORM    ?= mac99
  TRIPLE      := powerpc-unknown-none-elf
  USER_TRIPLE := powerpc-unknown-none-elf
  ARCHFLAGS       := -mcpu=7400 -msoft-float -mbig-endian
  USER_AFLAGS     := -mcpu=7400 -mno-altivec -mbig-endian
  USER_PIE_AFLAGS := -mcpu=7400 -mno-altivec -mbig-endian
  USER_LD     := user/user32.ld
  RIVR_TARGET := ppc-krnl
  QEMU        := qemu-system-ppc
  QEMUFLAGS   := -machine mac99 -nographic -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev user,id=net0 \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else ifeq ($(ARCH),sparc64)
  PLATFORM    ?= sun4u
  TRIPLE      := sparc64-unknown-none-elf
  USER_TRIPLE := sparc64-unknown-none-elf
  ARCHFLAGS       := -mcpu=ultrasparc -msoft-float -mcmodel=medlow
  USER_AFLAGS     := -mcpu=ultrasparc -mcmodel=medlow
  USER_PIE_AFLAGS := -mcpu=ultrasparc -mcmodel=medlow
  USER_LD     := user/user32_8k.ld
  RIVR_TARGET := sparc64-krnl
  QEMU        := qemu-system-sparc64
  QEMUFLAGS   := -machine sun4u -nographic -m 128M
else ifeq ($(ARCH),mips64)
  PLATFORM    ?= sgi-ip32
  TRIPLE      := mips64-unknown-none-elf
  USER_TRIPLE := mips64-unknown-none-elf
  ARCHFLAGS       := -march=mips4 -mabi=64 -msoft-float -EB -mno-abicalls -G 0
  USER_AFLAGS     := -march=mips4 -mabi=64 -mhard-float -EB -mno-abicalls -G 0
  USER_PIE_AFLAGS := -march=mips4 -mabi=64 -mhard-float -EB -G 0
  USER_LD     := user/user64.ld
  RIVR_TARGET := mips64-krnl
  GXEMUL      := gxemul
  GXEMULFLAGS := -E sgi -e ip32 -M 64 -q
else ifeq ($(ARCH),x86_64)
  PLATFORM    ?= efi
  TRIPLE      := x86_64-unknown-windows
  USER_TRIPLE := x86_64-unknown-none-elf
  ARCHFLAGS       := -mno-red-zone -mno-stack-arg-probe -mno-mmx -mno-sse -mno-sse2 -msoft-float
  USER_AFLAGS     := -mno-red-zone -mcmodel=large
  USER_PIE_AFLAGS := -mno-red-zone -mcmodel=small
  USER_LD     := user/user64.ld
  RIVR_TARGET := x86-64-krnl
  OVMF        ?= /usr/share/qemu/edk2-x86_64-code.fd
  QEMU        := qemu-system-x86_64
  QEMUFLAGS   := -machine pc -smp 2 -nographic -no-reboot -m 128M -drive if=pflash,format=raw,readonly=on,file=$(OVMF) \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev user,id=net0 \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else
  $(error Unsupported ARCH=$(ARCH). Supported: riscv64, aarch64, x86, x86_64, ppc, ppc64, mips64, sparc64)
endif

KERN_DIR := build/$(ARCH)/kern
KERN_LIB := build/$(ARCH)/libkern.a
USER_DIR := build/$(ARCH)/user
USER_LIB := build/$(ARCH)/libusr.a
LIBC_LIB := build/$(ARCH)/libc.a
BUILD_DIR := build/$(ARCH)-$(PLATFORM)
HAL_DIR     := hal/$(ARCH)/$(PLATFORM)

COMMON_FLAGS := \
	--target=$(TRIPLE) \
	$(ARCHFLAGS) \
	-ffreestanding \
	-Iinclude \
	-Wall -Wextra -Werror

ifneq ($(ARCH),x86_64)
  COMMON_FLAGS += -fno-pic -fno-pie
endif

CXXFLAGS := \
	$(COMMON_FLAGS) \
	-std=c++20 \
	-O2 \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-nostdinc++ \
	-ffunction-sections \
	-fdata-sections

ASFLAGS := $(COMMON_FLAGS)

INTERACTIVE ?= 0
GUI ?= 0

USER_CXXFLAGS := \
	--target=$(USER_TRIPLE) \
	$(USER_AFLAGS) \
	-ffreestanding \
	-fno-pic \
	-fno-pie \
	-Iinclude \
	-Iuser \
	-Wall -Wextra -Werror \
	-std=c++20 \
	-O2 \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-nostdinc++ \
	-ffunction-sections \
	-fdata-sections

USER_PIE_CXXFLAGS := \
	--target=$(USER_TRIPLE) \
	$(USER_PIE_AFLAGS) \
	-ffreestanding \
	-fPIE \
	-Iinclude \
	-Iuser \
	-Wall -Wextra -Werror \
	-std=c++20 \
	-O2 \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-nostdinc++ \
	-ffunction-sections \
	-fdata-sections

ifeq ($(INTERACTIVE),1)
USER_CXXFLAGS += -DKRNL_INTERACTIVE=1
endif
ifeq ($(GUI),1)
USER_CXXFLAGS += -DKRNL_GUI=1
endif

KERN_OBJS := \
	$(KERN_DIR)/mem.o \
	$(KERN_DIR)/pmm.o \
	$(KERN_DIR)/elf.o \
	$(KERN_DIR)/main.o

USER_ELFS := \
	$(USER_DIR)/init.elf \
	$(USER_DIR)/cons-srv.elf \
	$(USER_DIR)/blk-srv.elf \
	$(USER_DIR)/fs-srv.elf \
	$(USER_DIR)/net-srv.elf \
	$(USER_DIR)/tmpfs-srv.elf \
	$(USER_DIR)/hello.elf \
	$(USER_DIR)/sh.elf \
	$(USER_DIR)/wc.elf \
	$(USER_DIR)/grep.elf \
	$(USER_DIR)/head.elf \
	$(USER_DIR)/hexdump.elf \
	$(USER_DIR)/hello_rivr.elf \
	$(USER_DIR)/httpd.elf \
	$(USER_DIR)/rshd.elf \
	$(USER_DIR)/tail.elf \
	$(USER_DIR)/syslogd.elf \
	$(USER_DIR)/nc.elf \
	$(USER_DIR)/pietest.elf \
	$(USER_DIR)/libctest.elf \
	$(USER_DIR)/ext2-srv.elf \
	$(USER_DIR)/fat-srv.elf \
	$(USER_DIR)/iso9660-srv.elf \
	$(USER_DIR)/p9-srv.elf \
	$(USER_DIR)/nfs-srv.elf \
	$(USER_DIR)/wm-srv.elf \
	$(USER_DIR)/hfs-srv.elf \
	$(USER_DIR)/devmgr.elf \
	$(USER_DIR)/hid-srv.elf \
	$(USER_DIR)/snd-srv.elf \
	$(USER_DIR)/gpu-srv.elf \
	$(USER_DIR)/term.elf \
	$(USER_DIR)/tri3d.elf \
	$(USER_DIR)/gldemo.elf \
	$(USER_DIR)/vkdemo.elf

EXT2_DRV_ELFS := \
	$(USER_DIR)/e1000-drv.elf \
	$(USER_DIR)/virtio-net-drv.elf \
	$(USER_DIR)/virtio-blk-drv.elf \
	$(USER_DIR)/ahci-drv.elf \
	$(USER_DIR)/nvme-drv.elf \
	$(USER_DIR)/xhci-drv.elf \
	$(USER_DIR)/virtio-input-drv.elf \
	$(USER_DIR)/bochs-vbe-drv.elf \
	$(USER_DIR)/virtio-gpu-drv.elf

EXT2_BIN_ELFS := \
	$(USER_DIR)/ext2_cat.elf \
	$(USER_DIR)/ext2_ls.elf \
	$(USER_DIR)/ext2_lspci.elf \
	$(USER_DIR)/ext2_httpd.elf \
	$(USER_DIR)/ext2_nc.elf \
	$(USER_DIR)/ext2_ed.elf \
	$(USER_DIR)/ext2_fetch.elf \
	$(USER_DIR)/ext2_grep.elf \
	$(USER_DIR)/ext2_wc.elf \
	$(USER_DIR)/ext2_head.elf \
	$(USER_DIR)/ext2_tail.elf \
	$(USER_DIR)/ext2_cp.elf \
	$(USER_DIR)/ext2_mv.elf \
	$(USER_DIR)/ext2_rm.elf \
	$(USER_DIR)/ext2_mkdir.elf \
	$(USER_DIR)/ext2_ln.elf \
	$(USER_DIR)/ext2_chmod.elf \
	$(USER_DIR)/ext2_stat.elf \
	$(USER_DIR)/ext2_sync.elf \
	$(USER_DIR)/ext2_df.elf \
	$(USER_DIR)/ext2_ifconfig.elf \
	$(USER_DIR)/ext2_ping.elf \
	$(USER_DIR)/ext2_sort.elf \
	$(USER_DIR)/ext2_uniq.elf \
	$(USER_DIR)/ext2_ps.elf \
	$(USER_DIR)/ext2_kill.elf \
	$(USER_DIR)/ext2_touch.elf \
	$(USER_DIR)/ext2_date.elf \
	$(USER_DIR)/ext2_uname.elf \
	$(USER_DIR)/ext2_dmesg.elf \
	$(USER_DIR)/ext2_top.elf \
	$(USER_DIR)/ext2_free.elf \
	$(USER_DIR)/ext2_tar.elf \
	$(USER_DIR)/ext2_hexdump.elf \
	$(USER_DIR)/ext2_env.elf \
	$(USER_DIR)/ext2_find.elf \
	$(USER_DIR)/ext2_tree.elf \
	$(USER_DIR)/ext2_du.elf \
	$(USER_DIR)/ext2_cut.elf \
	$(USER_DIR)/ext2_tr.elf \
	$(USER_DIR)/ext2_tee.elf \
	$(USER_DIR)/ext2_sleep.elf \
	$(USER_DIR)/ext2_echo.elf \
	$(USER_DIR)/ext2_true.elf \
	$(USER_DIR)/ext2_false.elf \
	$(USER_DIR)/ext2_rmdir.elf \
	$(USER_DIR)/ext2_cryptotest.elf \
	$(USER_DIR)/ext2_httpget.elf \
	$(USER_DIR)/ext2_nslookup.elf \
	$(USER_DIR)/ext2_tftp.elf \
	$(USER_DIR)/ext2_vmmtest.elf \
	$(USER_DIR)/ext2_httpsget.elf \
	$(USER_DIR)/ext2_aplay.elf \
	$(USER_DIR)/ext2_mount.elf \
	$(USER_DIR)/ext2_umount.elf \
	$(USER_DIR)/ext2_ssh.elf \
	$(USER_DIR)/ext2_sshd.elf \
	$(USER_DIR)/ext2_scp.elf \
	$(USER_DIR)/ext2_rurl.elf \
	$(USER_DIR)/ext2_telnet.elf \
	$(USER_DIR)/ext2_vi.elf \
	$(USER_DIR)/ext2_sh.elf \
	$(USER_DIR)/ext2_gzip.elf \
	$(USER_DIR)/ext2_unzip.elf \
	$(USER_DIR)/ext2_diff.elf \
	$(USER_DIR)/ext2_sed.elf \
	$(USER_DIR)/ext2_awk.elf \
	$(USER_DIR)/hello_rivr.elf

.PHONY: all run test clean

ifeq ($(ARCH),x86_64)

ESP_DIR  := $(BUILD_DIR)/esp
TARGET   := $(ESP_DIR)/EFI/BOOT/BOOTX64.EFI

HAL_OBJS := \
	$(BUILD_DIR)/hal/trap.o \
	$(BUILD_DIR)/hal/boot_mods.o \
	$(BUILD_DIR)/hal/hal.o

all: $(TARGET) $(BUILD_DIR)/krnl.bzImage $(BUILD_DIR)/krnl64.elf $(EXT2_BIN_ELFS) $(EXT2_DRV_ELFS)

$(TARGET): $(HAL_OBJS) $(KERN_LIB)
	@mkdir -p $(dir $@)
	$(LLDLINK) /subsystem:efi_application /entry:efi_main /nodefaultlib /opt:ref /out:$@ $(HAL_OBJS) $(KERN_LIB)

$(BUILD_DIR)/hal/bzimage_setup.bin: hal/x86/pc-bios/bzimage_setup.S
	@mkdir -p $(dir $@)
	$(AS) --target=i686-unknown-none-elf -march=i686 -ffreestanding -c $< -o $(BUILD_DIR)/hal/bzimage_setup.o
	$(LD) -m elf_i386 --image-base=0x0 --oformat binary -Ttext 0x0 -o $@ $(BUILD_DIR)/hal/bzimage_setup.o

$(BUILD_DIR)/hal/bzimage_entry.o: $(HAL_DIR)/bzimage_entry.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/krnl_bz.pe: $(BUILD_DIR)/hal/bzimage_entry.o $(HAL_OBJS) $(KERN_LIB)
	@mkdir -p $(dir $@)
	$(LLDLINK) /subsystem:native /entry:bzimage_entry_32 /base:0x100000 /fixed /nodefaultlib /opt:ref /out:$@ $(BUILD_DIR)/hal/bzimage_entry.o $(HAL_OBJS) $(KERN_LIB)

$(BUILD_DIR)/krnl.bzImage $(BUILD_DIR)/krnl64.elf: $(BUILD_DIR)/hal/bzimage_setup.bin $(BUILD_DIR)/krnl_bz.pe scripts/mk_bzimage64.py
	python3 scripts/mk_bzimage64.py $(BUILD_DIR)/hal/bzimage_setup.bin $(BUILD_DIR)/krnl_bz.pe $(BUILD_DIR)/krnl.bzImage $(BUILD_DIR)/krnl64.elf

run: $(TARGET) $(DISK_IMG)
	@rm -f $(ESP_DIR)/NvVars
	$(QEMU) $(QEMUFLAGS) -drive format=raw,file=fat:rw:$(ESP_DIR)

run-kvm: $(TARGET) $(DISK_IMG)
	@rm -f $(ESP_DIR)/NvVars
	$(QEMU) -enable-kvm -cpu host $(QEMUFLAGS) -drive format=raw,file=fat:rw:$(ESP_DIR)

else

TARGET := $(BUILD_DIR)/krnl.elf

LDFLAGS := \
	-T $(HAL_DIR)/linker.ld \
	--gc-sections \
	-nostdlib

HAL_OBJS := \
	$(BUILD_DIR)/hal/start.o \
	$(BUILD_DIR)/hal/trap.o \
	$(BUILD_DIR)/hal/boot_mods.o \
	$(BUILD_DIR)/hal/hal.o

all: $(TARGET) $(EXT2_BIN_ELFS) $(EXT2_DRV_ELFS)

$(TARGET): $(HAL_OBJS) $(KERN_LIB) $(HAL_DIR)/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(HAL_OBJS) $(KERN_LIB)

ifeq ($(ARCH),x86)
all: $(BUILD_DIR)/krnl.bzImage

$(BUILD_DIR)/hal/bzimage_setup.bin: $(HAL_DIR)/bzimage_setup.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $(BUILD_DIR)/hal/bzimage_setup.o
	$(LD) -m elf_i386 --image-base=0x0 --oformat binary -Ttext 0x0 -o $@ $(BUILD_DIR)/hal/bzimage_setup.o

$(BUILD_DIR)/krnl.bzImage: $(BUILD_DIR)/hal/bzimage_setup.bin $(TARGET)
	llvm-objcopy -O binary $(TARGET) $(BUILD_DIR)/krnl.bin
	python3 -c 'import struct,sys; s=bytearray(open(sys.argv[1],"rb").read()); k=open(sys.argv[2],"rb").read(); e=open(sys.argv[3],"rb").read(); entry=struct.unpack_from("<I",e,24)[0]; struct.pack_into("<I",s,0x1F4,(len(k)+15)//16); struct.pack_into("<I",s,0x214,entry); open(sys.argv[4],"wb").write(s+k)' $(BUILD_DIR)/hal/bzimage_setup.bin $(BUILD_DIR)/krnl.bin $(TARGET) $@
endif

$(BUILD_DIR)/hal/start.o: $(HAL_DIR)/start.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

run: $(TARGET) $(DISK_IMG)
ifeq ($(ARCH),mips64)
	$(GXEMUL) $(GXEMULFLAGS) $(TARGET)
else
	$(QEMU) $(QEMUFLAGS) -kernel $(TARGET)
endif

endif

$(DISK_IMG): Makefile $(EXT2_BIN_ELFS) $(EXT2_DRV_ELFS)
	@rm -rf build/$(ARCH)/rootfs build/$(ARCH)/ext2root build/$(ARCH)/ext2.img
	@mkdir -p $(dir $@) build/$(ARCH)/rootfs/etc build/$(ARCH)/ext2root/etc build/$(ARCH)/ext2root/bin build/$(ARCH)/ext2root/drv
	@printf 'Welcome to krnl planB USTAR FS!\n' > build/$(ARCH)/rootfs/etc/motd
	@printf 'krnl 0.16 (planB multi-server microkernel)\n' > build/$(ARCH)/rootfs/etc/version
	@tar --format=ustar -C build/$(ARCH)/rootfs -cf $@ etc/motd etc/version
	@truncate -s 5242880 $@
	@printf 'hello from real Linux ext2!' > build/$(ARCH)/ext2root/etc/hello.txt
	@printf 'krnl\n' > build/$(ARCH)/ext2root/etc/hostname
	@printf '# krnl ext2 rc (httpd_port=8082)\nexport HOSTNAME=krnl\nexport HTTPD_PORT=8082\n' > build/$(ARCH)/ext2root/etc/rc
	@cp $(USER_DIR)/ext2_cat.elf build/$(ARCH)/ext2root/bin/cat
	@cp $(USER_DIR)/ext2_ls.elf build/$(ARCH)/ext2root/bin/ls
	@cp $(USER_DIR)/ext2_lspci.elf build/$(ARCH)/ext2root/bin/lspci
	@cp $(USER_DIR)/ext2_httpd.elf build/$(ARCH)/ext2root/bin/httpd
	@cp $(USER_DIR)/ext2_nc.elf build/$(ARCH)/ext2root/bin/nc
	@cp $(USER_DIR)/ext2_ed.elf build/$(ARCH)/ext2root/bin/ed
	@cp $(USER_DIR)/ext2_fetch.elf build/$(ARCH)/ext2root/bin/fetch
	@cp $(USER_DIR)/ext2_grep.elf build/$(ARCH)/ext2root/bin/grep
	@cp $(USER_DIR)/ext2_wc.elf build/$(ARCH)/ext2root/bin/wc
	@cp $(USER_DIR)/ext2_head.elf build/$(ARCH)/ext2root/bin/head
	@cp $(USER_DIR)/ext2_tail.elf build/$(ARCH)/ext2root/bin/tail
	@cp $(USER_DIR)/ext2_cp.elf build/$(ARCH)/ext2root/bin/cp
	@cp $(USER_DIR)/ext2_mv.elf build/$(ARCH)/ext2root/bin/mv
	@cp $(USER_DIR)/ext2_rm.elf build/$(ARCH)/ext2root/bin/rm
	@cp $(USER_DIR)/ext2_mkdir.elf build/$(ARCH)/ext2root/bin/mkdir
	@cp $(USER_DIR)/ext2_ln.elf build/$(ARCH)/ext2root/bin/ln
	@cp $(USER_DIR)/ext2_chmod.elf build/$(ARCH)/ext2root/bin/chmod
	@cp $(USER_DIR)/ext2_stat.elf build/$(ARCH)/ext2root/bin/stat
	@cp $(USER_DIR)/ext2_sync.elf build/$(ARCH)/ext2root/bin/sync
	@cp $(USER_DIR)/ext2_df.elf build/$(ARCH)/ext2root/bin/df
	@cp $(USER_DIR)/ext2_ifconfig.elf build/$(ARCH)/ext2root/bin/ifconfig
	@cp $(USER_DIR)/ext2_ping.elf build/$(ARCH)/ext2root/bin/ping
	@cp $(USER_DIR)/ext2_sort.elf build/$(ARCH)/ext2root/bin/sort
	@cp $(USER_DIR)/ext2_uniq.elf build/$(ARCH)/ext2root/bin/uniq
	@cp $(USER_DIR)/ext2_ps.elf build/$(ARCH)/ext2root/bin/ps
	@cp $(USER_DIR)/ext2_kill.elf build/$(ARCH)/ext2root/bin/kill
	@cp $(USER_DIR)/ext2_touch.elf build/$(ARCH)/ext2root/bin/touch
	@cp $(USER_DIR)/ext2_date.elf build/$(ARCH)/ext2root/bin/date
	@cp $(USER_DIR)/ext2_uname.elf build/$(ARCH)/ext2root/bin/uname
	@cp $(USER_DIR)/ext2_dmesg.elf build/$(ARCH)/ext2root/bin/dmesg
	@cp $(USER_DIR)/ext2_top.elf build/$(ARCH)/ext2root/bin/top
	@cp $(USER_DIR)/ext2_free.elf build/$(ARCH)/ext2root/bin/free
	@cp $(USER_DIR)/ext2_tar.elf build/$(ARCH)/ext2root/bin/tar
	@cp $(USER_DIR)/ext2_hexdump.elf build/$(ARCH)/ext2root/bin/hexdump
	@cp $(USER_DIR)/ext2_env.elf build/$(ARCH)/ext2root/bin/env
	@cp $(USER_DIR)/ext2_find.elf build/$(ARCH)/ext2root/bin/find
	@cp $(USER_DIR)/ext2_tree.elf build/$(ARCH)/ext2root/bin/tree
	@cp $(USER_DIR)/ext2_du.elf build/$(ARCH)/ext2root/bin/du
	@cp $(USER_DIR)/ext2_cut.elf build/$(ARCH)/ext2root/bin/cut
	@cp $(USER_DIR)/ext2_tr.elf build/$(ARCH)/ext2root/bin/tr
	@cp $(USER_DIR)/ext2_tee.elf build/$(ARCH)/ext2root/bin/tee
	@cp $(USER_DIR)/ext2_sleep.elf build/$(ARCH)/ext2root/bin/sleep
	@cp $(USER_DIR)/ext2_echo.elf build/$(ARCH)/ext2root/bin/echo
	@cp $(USER_DIR)/ext2_true.elf build/$(ARCH)/ext2root/bin/true
	@cp $(USER_DIR)/ext2_false.elf build/$(ARCH)/ext2root/bin/false
	@cp $(USER_DIR)/ext2_rmdir.elf build/$(ARCH)/ext2root/bin/rmdir
	@cp $(USER_DIR)/ext2_cryptotest.elf build/$(ARCH)/ext2root/bin/cryptotest
	@cp $(USER_DIR)/ext2_httpget.elf build/$(ARCH)/ext2root/bin/httpget
	@cp $(USER_DIR)/ext2_nslookup.elf build/$(ARCH)/ext2root/bin/nslookup
	@cp $(USER_DIR)/ext2_tftp.elf build/$(ARCH)/ext2root/bin/tftp
	@cp $(USER_DIR)/ext2_vmmtest.elf build/$(ARCH)/ext2root/bin/vmmtest
	@cp $(USER_DIR)/ext2_httpsget.elf build/$(ARCH)/ext2root/bin/httpsget
	@cp $(USER_DIR)/ext2_aplay.elf build/$(ARCH)/ext2root/bin/aplay
	@cp $(USER_DIR)/ext2_mount.elf build/$(ARCH)/ext2root/bin/mount
	@cp $(USER_DIR)/ext2_umount.elf build/$(ARCH)/ext2root/bin/umount
	@cp $(USER_DIR)/ext2_ssh.elf build/$(ARCH)/ext2root/bin/ssh
	@cp $(USER_DIR)/ext2_sshd.elf build/$(ARCH)/ext2root/bin/sshd
	@cp $(USER_DIR)/ext2_scp.elf build/$(ARCH)/ext2root/bin/scp
	@cp $(USER_DIR)/ext2_rurl.elf build/$(ARCH)/ext2root/bin/rurl
	@cp $(USER_DIR)/ext2_telnet.elf build/$(ARCH)/ext2root/bin/telnet
	@cp $(USER_DIR)/ext2_vi.elf build/$(ARCH)/ext2root/bin/vi
	@cp $(USER_DIR)/ext2_sh.elf build/$(ARCH)/ext2root/bin/sh
	@cp $(USER_DIR)/ext2_gzip.elf build/$(ARCH)/ext2root/bin/gzip
	@cp $(USER_DIR)/ext2_unzip.elf build/$(ARCH)/ext2root/bin/unzip
	@cp $(USER_DIR)/ext2_diff.elf build/$(ARCH)/ext2root/bin/diff
	@cp $(USER_DIR)/ext2_sed.elf build/$(ARCH)/ext2root/bin/sed
	@cp $(USER_DIR)/ext2_awk.elf build/$(ARCH)/ext2root/bin/awk
	@cp $(USER_DIR)/hello_rivr.elf build/$(ARCH)/ext2root/bin/hello_rivr
	@cp $(USER_DIR)/e1000-drv.elf build/$(ARCH)/ext2root/drv/e1000-drv
	@cp $(USER_DIR)/virtio-net-drv.elf build/$(ARCH)/ext2root/drv/virtio-net-drv
	@cp $(USER_DIR)/virtio-blk-drv.elf build/$(ARCH)/ext2root/drv/virtio-blk-drv
	@cp $(USER_DIR)/ahci-drv.elf build/$(ARCH)/ext2root/drv/ahci-drv
	@cp $(USER_DIR)/nvme-drv.elf build/$(ARCH)/ext2root/drv/nvme-drv
	@cp $(USER_DIR)/xhci-drv.elf build/$(ARCH)/ext2root/drv/xhci-drv
	@cp $(USER_DIR)/virtio-input-drv.elf build/$(ARCH)/ext2root/drv/virtio-input-drv
	@cp $(USER_DIR)/bochs-vbe-drv.elf build/$(ARCH)/ext2root/drv/bochs-vbe-drv
	@cp $(USER_DIR)/virtio-gpu-drv.elf build/$(ARCH)/ext2root/drv/virtio-gpu-drv
	@cp assets/font8x16.psf build/$(ARCH)/ext2root/etc/font8x16.psf
	@cp assets/font8x8.psf build/$(ARCH)/ext2root/etc/font8x8.psf
	@/sbin/mke2fs -q -t ext2 -b 1024 -O none,filetype -F -d build/$(ARCH)/ext2root build/$(ARCH)/ext2.img 8192
	@dd if=build/$(ARCH)/ext2.img of=$@ bs=512 seek=2048 conv=notrunc status=none
	@python3 -c 'import struct; f=open("$@","r+b"); f.seek(446); p1=struct.pack("<BBBBBBBBII",0,0,0,0,0x7f,0,0,0,64,1984); p2=struct.pack("<BBBBBBBBII",0,0,0,0,0x83,0,0,0,2048,16384); f.write(p1+p2+bytes(32)+b"\x55\xaa"); f.close()'

LIBUSR_OBJS := \
	$(USER_DIR)/libusr_mem.o \
	$(USER_DIR)/libusr_alloc.o

$(USER_DIR)/libusr_mem.o: user/libusr/mem.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_DIR)/libusr_alloc.o: user/libusr/alloc.cc include/usr/usr.h user/common/ring_client.h include/abi/ring.h include/abi/syscall.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_LIB): $(LIBUSR_OBJS)
	$(AR) rcs $@ $(LIBUSR_OBJS)

$(USER_DIR)/libc.o: user/libc/libc.cc include/libc/unistd.h include/libc/fcntl.h include/libc/sys/wait.h include/libc/string.h include/libc/stdlib.h include/libc/stdio.h user/common/ring_client.h include/abi/ring.h include/abi/syscall.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_math.o: user/libc/math.cc include/libc/math.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_posix.o: user/libc/posix_ext.cc include/libc/stdlib.h include/libc/string.h include/libc/time.h include/libc/sys/time.h include/libc/sys/socket.h include/libc/netinet/in.h include/libc/arpa/inet.h include/libc/netdb.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(LIBC_LIB): $(USER_DIR)/libc.o $(USER_DIR)/libc_math.o $(USER_DIR)/libc_posix.o
	$(AR) rcs $@ $^

# Core system servers (srv/), block subsystem (blk/), and networking subsystem (net/).
$(USER_DIR)/cons-srv.elf: srv/cons-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c srv/cons-srv/main.cc -o $(USER_DIR)/cons-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/cons-srv.o $(USER_LIB)

BLK_DRV_OBJS := \
	$(USER_DIR)/blk_probe.o \
	$(USER_DIR)/blk_ipc.o \
	$(USER_DIR)/blk_virtio.o \
	$(USER_DIR)/blk_ahci.o \
	$(USER_DIR)/blk_nvme.o \
	$(USER_DIR)/blk_pata.o \
	$(USER_DIR)/scsi_core.o \
	$(USER_DIR)/scsi_virtio.o \
	$(USER_DIR)/scsi_esp.o \
	$(USER_DIR)/scsi_lsi.o \
	$(USER_DIR)/scsi_aic7xxx.o \
	$(USER_DIR)/blk_usb_msc.o \
	$(USER_DIR)/usb_core.o \
	$(USER_DIR)/usb_ohci.o \
	$(USER_DIR)/usb_uhci.o \
	$(USER_DIR)/usb_ehci.o \
	$(USER_DIR)/usb_xhci.o

$(USER_DIR)/blk_probe.o: blk/drivers/probe.cc blk/drivers/blk_drv.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ipc.o: blk/drivers/blk-ipc/driver.cc blk/drivers/blk_drv.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_virtio.o: blk/drivers/virtio-blk/driver.cc blk/drivers/blk_drv.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ahci.o: blk/drivers/ahci/driver.cc blk/drivers/blk_drv.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_nvme.o: blk/drivers/nvme/driver.cc blk/drivers/blk_drv.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_pata.o: blk/drivers/pata/driver.cc blk/drivers/blk_drv.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_usb_msc.o: blk/drivers/usb-msc/driver.cc blk/drivers/blk_drv.h usb/core/usb.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -Iusb -c $< -o $@

$(USER_DIR)/scsi_core.o: blk/scsi/scsi_core.cc blk/scsi/scsi.h blk/drivers/blk_drv.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_virtio.o: blk/scsi/virtio_scsi.cc blk/scsi/scsi.h blk/drivers/blk_drv.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_esp.o: blk/scsi/esp.cc blk/scsi/scsi.h blk/drivers/blk_drv.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_lsi.o: blk/scsi/lsi53c8xx.cc blk/scsi/scsi.h blk/drivers/blk_drv.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_aic7xxx.o: blk/scsi/aic7xxx.cc blk/scsi/scsi.h blk/drivers/blk_drv.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/nvme-drv.elf: blk/drivers/nvme/main.cc blk/drivers/rawblk_main.h $(USER_DIR)/blk_nvme.o blk/drivers/blk_drv.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/drivers/nvme/main.cc -o $(USER_DIR)/nvme-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/nvme-drv.o $(USER_DIR)/blk_nvme.o $(USER_LIB)

$(USER_DIR)/virtio-blk-drv.elf: blk/drivers/virtio-blk/main.cc blk/drivers/rawblk_main.h $(USER_DIR)/blk_virtio.o blk/drivers/blk_drv.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/drivers/virtio-blk/main.cc -o $(USER_DIR)/virtio-blk-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-blk-drv.o $(USER_DIR)/blk_virtio.o $(USER_LIB)

$(USER_DIR)/ahci-drv.elf: blk/drivers/ahci/main.cc blk/drivers/rawblk_main.h $(USER_DIR)/blk_ahci.o blk/drivers/blk_drv.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/drivers/ahci/main.cc -o $(USER_DIR)/ahci-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ahci-drv.o $(USER_DIR)/blk_ahci.o $(USER_LIB)

$(USER_DIR)/blk-srv.elf: blk/blk-srv/main.cc blk/drivers/blk_drv.h $(BLK_DRV_OBJS) user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/blk-srv/main.cc -o $(USER_DIR)/blk-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/blk-srv.o $(BLK_DRV_OBJS) $(USER_LIB)

$(USER_DIR)/fs-srv.elf: fs/fs-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/fs-srv/main.cc -o $(USER_DIR)/fs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/fs-srv.o $(USER_LIB)

NET_DRV_OBJS := \
	$(USER_DIR)/net_probe.o \
	$(USER_DIR)/net_ether_ipc.o \
	$(USER_DIR)/net_virtio.o \
	$(USER_DIR)/net_e1000.o \
	$(USER_DIR)/net_e100.o \
	$(USER_DIR)/net_pcnet32.o \
	$(USER_DIR)/net_rtl8111.o \
	$(USER_DIR)/net_rtl8139.o \
	$(USER_DIR)/net_3c90x.o \
	$(USER_DIR)/net_rhine.o \
	$(USER_DIR)/net_sungem.o

$(USER_DIR)/net_probe.o: net/drivers/probe.cc net/drivers/nic.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_ether_ipc.o: net/drivers/ether-ipc/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_virtio.o: net/drivers/virtio-net/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_e1000.o: net/drivers/e1000/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_e100.o: net/drivers/e100/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_pcnet32.o: net/drivers/pcnet32/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_rtl8111.o: net/drivers/rtl8111/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_rtl8139.o: net/drivers/rtl8139/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_3c90x.o: net/drivers/3c90x/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_rhine.o: net/drivers/via-rhine/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_sungem.o: net/drivers/sungem/driver.cc net/drivers/nic.h user/common/ring_client.h include/abi/endian.h include/abi/pci.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/e1000-drv.elf: net/drivers/e1000/main.cc $(USER_DIR)/net_e1000.o net/drivers/nic.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c net/drivers/e1000/main.cc -o $(USER_DIR)/e1000-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/e1000-drv.o $(USER_DIR)/net_e1000.o $(USER_LIB)

$(USER_DIR)/virtio-net-drv.elf: net/drivers/virtio-net/main.cc $(USER_DIR)/net_virtio.o net/drivers/nic.h user/common/ring_client.h include/abi/pci.h include/abi/ring.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c net/drivers/virtio-net/main.cc -o $(USER_DIR)/virtio-net-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-net-drv.o $(USER_DIR)/net_virtio.o $(USER_LIB)

$(USER_DIR)/net-srv.elf: net/net-srv/main.cc net/drivers/nic.h $(NET_DRV_OBJS) user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c net/net-srv/main.cc -o $(USER_DIR)/net-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/net-srv.o $(NET_DRV_OBJS) $(USER_LIB)

$(USER_DIR)/hello.elf: user/hello/main.cc user/common/ring_client.h include/abi/pci.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/hello/main.cc -o $(USER_DIR)/hello.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hello.o $(USER_LIB)

$(USER_DIR)/sh.elf: user/sh/main.cc user/common/ring_client.h include/usr/usr.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/sh/main.cc -o $(USER_DIR)/sh.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/sh.o $(USER_LIB)

.PHONY: FORCE run-sh run-gui run-pxe pxe-stage

pxe-stage: all $(EXT2_BIN_ELFS)
	@mkdir -p build/pxe
	@cp -f build/x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI build/pxe/BOOTX64.EFI 2>/dev/null || true
	@printf 'pxe-tftp-ok\n' > build/pxe/pxe.txt
	@rm -rf build/pxe-ext2 && mkdir -p build/pxe-ext2/etc build/pxe-ext2/bin
	@printf 'hello from real Linux ext2!' > build/pxe-ext2/etc/hello.txt
	@printf 'tftp-diskless-ok\n' > build/pxe-ext2/etc/pxe.txt
	@cp $(USER_DIR)/ext2_cat.elf build/pxe-ext2/bin/cat
	@cp $(USER_DIR)/ext2_ls.elf build/pxe-ext2/bin/ls
	@cp $(USER_DIR)/ext2_ps.elf build/pxe-ext2/bin/ps
	@cp assets/font8x16.psf build/pxe-ext2/etc/font8x16.psf
	@cp assets/font8x8.psf build/pxe-ext2/etc/font8x8.psf
	@/sbin/mke2fs -q -t ext2 -b 1024 -O none,filetype -F -d build/pxe-ext2 build/pxe/ext2-net.img 256

run-pxe: pxe-stage
	@rm -f build/x86_64-efi/esp/NvVars
	qemu-system-x86_64 -machine pc -smp 2 -nographic -no-reboot -m 128M \
		-drive if=pflash,format=raw,readonly=on,file=/usr/share/qemu/edk2-x86_64-code.fd \
		-drive format=raw,file=fat:rw:build/x86_64-efi/esp,if=ide \
		-netdev user,id=net0,tftp=$(CURDIR)/build/pxe,bootfile=BOOTX64.EFI \
		-device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
$(USER_DIR)/.interactive_mode: FORCE
	@mkdir -p $(dir $@)
	@prev=$$(cat $@ 2>/dev/null || true); \
	if [ "$$prev" != "$(INTERACTIVE):$(GUI)" ]; then echo "$(INTERACTIVE):$(GUI)" > $@; fi

run-sh:
	$(MAKE) --no-print-directory ARCH=$(ARCH) INTERACTIVE=1 run

run-gui:
ifeq ($(ARCH),x86_64)
	$(MAKE) --no-print-directory ARCH=x86_64 GUI=1 $(TARGET) $(DISK_IMG)
	@rm -f $(ESP_DIR)/NvVars
	$(QEMU) $(filter-out -nographic,$(QEMUFLAGS)) -serial stdio -drive format=raw,file=fat:rw:$(ESP_DIR)
else
	$(MAKE) --no-print-directory ARCH=$(ARCH) GUI=1 $(TARGET) $(DISK_IMG)
	$(QEMU) $(filter-out -nographic,$(QEMUFLAGS)) -serial stdio -device bochs-display -kernel $(TARGET)
endif

$(USER_DIR)/tmpfs-srv.elf: fs/tmpfs-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/tmpfs-srv/main.cc -o $(USER_DIR)/tmpfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tmpfs-srv.o $(USER_LIB)

$(USER_DIR)/wc.elf: user/wc/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/wc/main.cc -o $(USER_DIR)/wc.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/wc.o $(LIBC_LIB)

$(USER_DIR)/init.elf: user/init/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/init/main.cc -o $(USER_DIR)/init.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/init.o $(USER_LIB)

$(USER_DIR)/grep.elf: user/grep/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/grep/main.cc -o $(USER_DIR)/grep.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/grep.o $(LIBC_LIB)

$(USER_DIR)/head.elf: user/head/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/head/main.cc -o $(USER_DIR)/head.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/head.o $(LIBC_LIB)

$(USER_DIR)/hexdump.elf: user/hexdump/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/hexdump/main.cc -o $(USER_DIR)/hexdump.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hexdump.o $(LIBC_LIB)

$(USER_DIR)/httpd.elf: user/httpd/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/httpd/main.cc -o $(USER_DIR)/httpd.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/httpd.o $(LIBC_LIB)

$(USER_DIR)/rshd.elf: user/rshd/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/rshd/main.cc -o $(USER_DIR)/rshd.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/rshd.o $(LIBC_LIB)

$(USER_DIR)/tail.elf: user/tail/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/tail/main.cc -o $(USER_DIR)/tail.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tail.o $(LIBC_LIB)

$(USER_DIR)/syslogd.elf: user/syslogd/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/syslogd/main.cc -o $(USER_DIR)/syslogd.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/syslogd.o $(LIBC_LIB)

$(USER_DIR)/nc.elf: user/nc/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/nc/main.cc -o $(USER_DIR)/nc.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/nc.o $(LIBC_LIB)

$(USER_DIR)/pietest.elf: user/pietest/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h user/user_pie.ld $(USER_LD)
	@mkdir -p $(dir $@)
ifeq ($(ARCH),sparc64)
	$(CXX) $(USER_CXXFLAGS) -c user/pietest/main.cc -o $(USER_DIR)/pietest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/pietest.o
else
	$(CXX) $(USER_PIE_CXXFLAGS) -c user/pietest/main.cc -o $(USER_DIR)/pietest.o
	$(LD) -pie -T user/user_pie.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/pietest.o
endif

$(USER_DIR)/libctest.elf: user/libctest/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/libctest/main.cc -o $(USER_DIR)/libctest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/libctest.o $(LIBC_LIB)

$(USER_DIR)/ext2_lspci.elf: user/ext2bin/lspci.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/ext2bin/lspci.cc -o $(USER_DIR)/ext2_lspci.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_lspci.o $(LIBC_LIB)

$(USER_DIR)/ext2_httpd.elf: user/ext2bin/httpd.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/ext2bin/httpd.cc -o $(USER_DIR)/ext2_httpd.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_httpd.o $(LIBC_LIB)

$(USER_DIR)/ext2_fetch.elf: user/ext2bin/fetch.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/ext2bin/fetch.cc -o $(USER_DIR)/ext2_fetch.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_fetch.o $(LIBC_LIB)

RIVR_RUNTIME_DEPS := \
	rivr/build/rivr \
	rivr/lib/sys/krnl.rv \
	rivr/lib/krnl/std/io.rv \
	rivr/lib/krnl/std/sys.rv \
	rivr/lib/krnl/std/fs.rv \
	rivr/lib/krnl/std/net.rv \
	rivr/lib/krnl/std/termios.rv \
	rivr/lib/krnl/std/signal.rv \
	rivr/lib/krnl/std/proc.rv

KRNL_RIVR_TOOLS := cryptotest httpget nslookup ping tftp vmmtest httpsget aplay

$(KRNL_RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: user/rivr/%.rv $(RIVR_RUNTIME_DEPS) rivr/lib/std/crypto/chacha.rv rivr/lib/std/crypto/tls13.rv
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) -Os $< -o $@

RIVR_TOOLS := \
	awk cat chmod cp rurl cut date df diff du echo ed false find free grep \
	gzip head hexdump kill ln ls mkdir mount mv nc ps rm rmdir scp sed sh \
	sleep sort ssh sshd stat sync tail tar tee telnet top touch tr tree \
	true umount uname uniq unzip vi wc

$(RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: rivr/tests/tools/%.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) -Os $< -o $@

$(USER_DIR)/ext2_%.elf: user/ext2bin/%.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_$*.o $(LIBC_LIB)

rivr/build/rivr:
	$(MAKE) -C rivr -j8

$(USER_DIR)/hello_rivr.elf: user/rivr/hello.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) -O2 $< -o $@

$(USER_DIR)/ext2-srv.elf: fs/ext2-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/ext2-srv/main.cc -o $(USER_DIR)/ext2-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2-srv.o $(USER_LIB)

$(USER_DIR)/fat-srv.elf: fs/fat-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/fat-srv/main.cc -o $(USER_DIR)/fat-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/fat-srv.o $(USER_LIB)

$(USER_DIR)/iso9660-srv.elf: fs/iso9660-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/iso9660-srv/main.cc -o $(USER_DIR)/iso9660-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/iso9660-srv.o $(USER_LIB)

$(USER_DIR)/p9-srv.elf: fs/p9-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h include/abi/pci.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/p9-srv/main.cc -o $(USER_DIR)/p9-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/p9-srv.o $(USER_LIB)

$(USER_DIR)/nfs-srv.elf: fs/nfs-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h include/abi/endian.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/nfs-srv/main.cc -o $(USER_DIR)/nfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/nfs-srv.o $(USER_LIB)

$(USER_DIR)/wm-srv.elf: gpu/wm-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c gpu/wm-srv/main.cc -o $(USER_DIR)/wm-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/wm-srv.o $(USER_LIB)

$(USER_DIR)/hfs-srv.elf: fs/hfs-srv/main.cc user/common/ring_client.h include/abi/ring.h include/abi/syscall.h include/abi/endian.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/hfs-srv/main.cc -o $(USER_DIR)/hfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hfs-srv.o $(USER_LIB)

$(USER_DIR)/devmgr.elf: srv/devmgr/main.cc user/common/ring_client.h include/abi/pci.h include/abi/ring.h include/abi/syscall.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c srv/devmgr/main.cc -o $(USER_DIR)/devmgr.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/devmgr.o $(USER_LIB)

USB_CORE_OBJS := \
	$(USER_DIR)/usb_core.o \
	$(USER_DIR)/usb_hid.o \
	$(USER_DIR)/usb_ohci.o \
	$(USER_DIR)/usb_uhci.o \
	$(USER_DIR)/usb_ehci.o \
	$(USER_DIR)/usb_xhci.o

HID_DRV_OBJS := \
	$(USER_DIR)/hid_probe.o \
	$(USER_DIR)/hid_ipc.o \
	$(USER_DIR)/hid_ps2.o \
	$(USER_DIR)/hid_virtio.o \
	$(USER_DIR)/hid_xhci.o \
	$(USB_CORE_OBJS)

$(USER_DIR)/usb_core.o: usb/core/usb_core.cc usb/core/usb.h include/abi/pci.h include/abi/endian.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_hid.o: usb/core/usb_hid.cc usb/core/usb_hid.h usb/core/usb.h hid/drivers/hid_drv.h include/abi/input.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -Ihid -c $< -o $@

$(USER_DIR)/usb_ohci.o: usb/hcd/ohci.cc usb/core/usb.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_uhci.o: usb/hcd/uhci.cc usb/core/usb.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_ehci.o: usb/hcd/ehci.cc usb/core/usb.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_xhci.o: usb/hcd/xhci.cc usb/core/usb.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/hid_ipc.o: hid/drivers/hid-ipc/driver.cc hid/drivers/hid_drv.h include/abi/input.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_probe.o: hid/drivers/probe.cc hid/drivers/hid_drv.h usb/core/usb_hid.h usb/core/usb.h include/abi/input.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -Iusb -c $< -o $@

$(USER_DIR)/hid_ps2.o: hid/drivers/ps2/driver.cc hid/drivers/hid_drv.h include/abi/input.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_virtio.o: hid/drivers/virtio-input/driver.cc hid/drivers/hid_drv.h include/abi/input.h include/abi/pci.h include/abi/endian.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_xhci.o: hid/drivers/xhci/driver.cc hid/drivers/hid_drv.h include/abi/input.h include/abi/pci.h include/abi/endian.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/xhci-drv.elf: hid/drivers/xhci/main.cc $(USER_DIR)/hid_xhci.o $(USER_DIR)/hid_ps2.o hid/drivers/hid_drv.h include/abi/input.h include/abi/pci.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c hid/drivers/xhci/main.cc -o $(USER_DIR)/xhci-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/xhci-drv.o $(USER_DIR)/hid_xhci.o $(USER_DIR)/hid_ps2.o $(USER_LIB)

$(USER_DIR)/virtio-input-drv.elf: hid/drivers/virtio-input/main.cc $(USER_DIR)/hid_virtio.o $(USER_DIR)/hid_ps2.o hid/drivers/hid_drv.h include/abi/input.h include/abi/pci.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c hid/drivers/virtio-input/main.cc -o $(USER_DIR)/virtio-input-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-input-drv.o $(USER_DIR)/hid_virtio.o $(USER_DIR)/hid_ps2.o $(USER_LIB)

$(USER_DIR)/bochs-vbe-drv.elf: gpu/drivers/bochs-vbe/main.cc $(USER_DIR)/fb_bochs.o gpu/drivers/fb_drv.h include/abi/pci.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c gpu/drivers/bochs-vbe/main.cc -o $(USER_DIR)/bochs-vbe-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/bochs-vbe-drv.o $(USER_DIR)/fb_bochs.o $(USER_LIB)

$(USER_DIR)/virtio-gpu-drv.elf: gpu/drivers/virtio-gpu/main.cc include/abi/pci.h include/abi/endian.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c gpu/drivers/virtio-gpu/main.cc -o $(USER_DIR)/virtio-gpu-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-gpu-drv.o $(USER_LIB)

$(USER_DIR)/hid-srv.elf: hid/hid-srv/main.cc hid/drivers/hid_drv.h $(HID_DRV_OBJS) include/abi/input.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c hid/hid-srv/main.cc -o $(USER_DIR)/hid-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hid-srv.o $(HID_DRV_OBJS) $(USER_LIB)

SND_DRV_OBJS := \
	$(USER_DIR)/snd_probe.o \
	$(USER_DIR)/snd_hda.o \
	$(USER_DIR)/snd_ac97.o \
	$(USER_DIR)/snd_usb_audio.o \
	$(USER_DIR)/snd_sb16.o \
	$(USER_DIR)/usb_core.o \
	$(USER_DIR)/usb_ohci.o \
	$(USER_DIR)/usb_uhci.o \
	$(USER_DIR)/usb_ehci.o \
	$(USER_DIR)/usb_xhci.o

$(USER_DIR)/snd_probe.o: snd/drivers/probe.cc snd/drivers/snd_drv.h include/abi/audio.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_hda.o: snd/drivers/hda/driver.cc snd/drivers/snd_drv.h include/abi/audio.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_ac97.o: snd/drivers/ac97/driver.cc snd/drivers/snd_drv.h include/abi/audio.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_usb_audio.o: snd/drivers/usb-audio/driver.cc snd/drivers/snd_drv.h usb/core/usb.h include/abi/audio.h include/abi/pci.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -Iusb -c $< -o $@

$(USER_DIR)/snd_sb16.o: snd/drivers/sb16/driver.cc snd/drivers/snd_drv.h include/abi/audio.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd-srv.elf: snd/snd-srv/main.cc snd/drivers/snd_drv.h $(SND_DRV_OBJS) include/abi/audio.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c snd/snd-srv/main.cc -o $(USER_DIR)/snd-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/snd-srv.o $(SND_DRV_OBJS) $(USER_LIB)

GPU_CORE_OBJS := \
	$(USER_DIR)/gpu_ir_opt.o \
	$(USER_DIR)/gpu_ir_ff.o \
	$(USER_DIR)/gpu_ir_spirv.o \
	$(USER_DIR)/gpu_ir_tgsi.o \
	$(USER_DIR)/gpu_sw_tnl.o \
	$(USER_DIR)/gpu_sw_rast.o

FB_DRV_OBJS := \
	$(USER_DIR)/fb_probe.o \
	$(USER_DIR)/fb_boot.o \
	$(USER_DIR)/fb_matrox.o \
	$(USER_DIR)/fb_radeon.o \
	$(USER_DIR)/fb_r300.o \
	$(USER_DIR)/fb_r600.o \
	$(USER_DIR)/fb_gcn.o \
	$(USER_DIR)/fb_i915.o \
	$(USER_DIR)/fb_i965.o \
	$(USER_DIR)/fb_virgl.o \
	$(USER_DIR)/fb_bochs.o

$(USER_DIR)/gpu_ir_opt.o: gpu/core/ir/opt.cc gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_ir_ff.o: gpu/core/ir/lower_ff.cc gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_ir_spirv.o: gpu/core/ir/parse_spirv.cc gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_ir_tgsi.o: gpu/core/ir/emit_tgsi.cc gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_sw_tnl.o: gpu/core/util/sw_tnl.cc gpu/core/util/sw_tnl.h gpu/core/state.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_sw_rast.o: gpu/core/util/sw_rast.cc gpu/core/util/sw_rast.h gpu/core/state.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_boot.o: gpu/drivers/boot-fb/driver.cc gpu/drivers/fb_drv.h user/common/ring_client.h include/abi/ring.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_probe.o: gpu/drivers/probe.cc gpu/drivers/fb_drv.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_matrox.o: gpu/drivers/matrox-mga/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_radeon.o: gpu/drivers/ati-radeon/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_r300.o: gpu/drivers/amd-r300/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_r600.o: gpu/drivers/amd-r600/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_gcn.o: gpu/drivers/amd-gcn/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_i915.o: gpu/drivers/intel-i915/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_i965.o: gpu/drivers/intel-i965/driver.cc gpu/drivers/fb_drv.h gpu/drivers/common/gpu_util.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl.o: gpu/drivers/virtio-gpu/driver.cc gpu/drivers/fb_drv.h gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_bochs.o: gpu/drivers/bochs-vbe/driver.cc gpu/drivers/fb_drv.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu-srv.elf: gpu/gpu-srv/main.cc gpu/drivers/fb_drv.h include/abi/drm.h $(FB_DRV_OBJS) $(GPU_CORE_OBJS) user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c gpu/gpu-srv/main.cc -o $(USER_DIR)/gpu-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gpu-srv.o $(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(USER_LIB)

$(USER_DIR)/term.elf: user/term/main.cc include/abi/drm.h include/abi/input.h include/abi/endian.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/term/main.cc -o $(USER_DIR)/term.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/term.o $(USER_LIB)

$(USER_DIR)/tri3d.elf: user/tri3d/main.cc include/abi/drm.h include/abi/input.h include/abi/endian.h user/common/math.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/tri3d/main.cc -o $(USER_DIR)/tri3d.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tri3d.o $(USER_LIB)

USER_GL_LIB  := build/$(ARCH)/libGL.a
USER_SDL_LIB := build/$(ARCH)/libSDL.a

$(USER_DIR)/gl_ctx.o: gpu/gl/gl_ctx.cc gpu/gl/gl.h gpu/core/ir/ir.h gpu/core/util/sw_tnl.h gpu/core/state.h include/abi/drm.h include/abi/endian.h user/common/math.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_GL_LIB): $(USER_DIR)/gl_ctx.o $(USER_DIR)/gpu_ir_ff.o $(USER_DIR)/gpu_ir_opt.o $(USER_DIR)/gpu_ir_tgsi.o $(USER_DIR)/gpu_sw_tnl.o
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(USER_DIR)/sdl.o: user/libsdl/sdl.cc include/SDL/SDL.h include/SDL/SDL_audio.h include/SDL/SDL_endian.h include/GL/gl.h include/abi/input.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_SDL_LIB): $(USER_DIR)/sdl.o
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(USER_DIR)/gldemo.elf: user/gldemo/main.cc gpu/gl/gl.h $(USER_GL_LIB) user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c user/gldemo/main.cc -o $(USER_DIR)/gldemo.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gldemo.o $(USER_GL_LIB) $(USER_LIB)

$(USER_DIR)/gltest.elf: user/gltest/main.cc include/GL/gl.h $(USER_GL_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/gltest/main.cc -o $(USER_DIR)/gltest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gltest.o $(USER_GL_LIB) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/vk_core.o: gpu/vk/vk_core.cc gpu/vk/vulkan.h gpu/core/ir/ir.h gpu/core/util/sw_tnl.h gpu/core/state.h include/abi/drm.h include/abi/endian.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/vkdemo.elf: user/vkdemo/main.cc gpu/vk/vulkan.h $(USER_DIR)/vk_core.o $(USER_DIR)/gpu_ir_spirv.o $(USER_DIR)/gpu_ir_opt.o $(USER_DIR)/gpu_ir_tgsi.o $(USER_DIR)/gpu_sw_tnl.o user/common/math.h user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c user/vkdemo/main.cc -o $(USER_DIR)/vkdemo.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/vkdemo.o $(USER_DIR)/vk_core.o $(USER_DIR)/gpu_ir_spirv.o $(USER_DIR)/gpu_ir_opt.o $(USER_DIR)/gpu_ir_tgsi.o $(USER_DIR)/gpu_sw_tnl.o $(USER_LIB)

$(BUILD_DIR)/hal/boot_mods.o: hal/common/boot_mods.S $(USER_ELFS) assets/font8x16.psf assets/font8x8.psf
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -I$(USER_DIR) -Iassets -c $< -o $@

$(BUILD_DIR)/hal/trap.o: $(HAL_DIR)/trap.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/hal/hal.o: $(HAL_DIR)/hal.cc include/hal/hal.h hal/common/boot_mods.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Platform-independent microkernel archive (built once per ISA).
$(KERN_DIR)/mem.o: kern/mem.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/pmm.o: kern/pmm.cc kern/pmm.h include/hal/hal.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/elf.o: kern/elf.cc kern/elf.h kern/pmm.h include/hal/hal.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/main.o: kern/main.cc kern/pmm.h kern/elf.h include/hal/hal.h include/abi/ring.h include/abi/syscall.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_LIB): $(KERN_OBJS)
	$(AR) rcs $@ $(KERN_OBJS)

NFS_DIR ?= /mnt

deploy-nfs: all
	@mkdir -p $(NFS_DIR)/$(ARCH)/bin
	@if [ -f $(BUILD_DIR)/krnl.elf ]; then cp $(BUILD_DIR)/krnl.elf $(NFS_DIR)/$(ARCH)/krnl.elf; fi
	@if [ -f $(BUILD_DIR)/krnl.bzImage ]; then cp $(BUILD_DIR)/krnl.bzImage $(NFS_DIR)/$(ARCH)/krnl.bzImage; fi
	@if [ -f $(BUILD_DIR)/krnl64.elf ]; then cp $(BUILD_DIR)/krnl64.elf $(NFS_DIR)/$(ARCH)/krnl64.elf; fi
	@if [ -f $(BUILD_DIR)/esp/EFI/BOOT/BOOTX64.EFI ]; then cp $(BUILD_DIR)/esp/EFI/BOOT/BOOTX64.EFI $(NFS_DIR)/$(ARCH)/BOOTX64.EFI; fi
	@for f in gpu-srv term gltest tri3d; do \
		if [ -f $(USER_DIR)/$$f.elf ]; then cp $(USER_DIR)/$$f.elf $(NFS_DIR)/$(ARCH)/bin/$$f; fi; \
	done
	@for f in $(EXT2_BIN_ELFS); do \
		if [ -f "$$f" ]; then \
			b=$$(basename "$$f" .elf); b=$${b#ext2_}; \
			cp "$$f" "$(NFS_DIR)/$(ARCH)/bin/$$b"; \
		fi; \
	done
	@if [ -f build/$(ARCH)/tyr-glquake.strip ]; then cp build/$(ARCH)/tyr-glquake.strip $(NFS_DIR)/$(ARCH)/bin/tyr-glquake; \
	elif [ -f build/$(ARCH)/tyr-glquake.elf ]; then cp build/$(ARCH)/tyr-glquake.elf $(NFS_DIR)/$(ARCH)/bin/tyr-glquake; \
	elif [ -f build/$(ARCH)/tyr-glquake ]; then cp build/$(ARCH)/tyr-glquake $(NFS_DIR)/$(ARCH)/bin/tyr-glquake; fi
	@echo "Deployed $(ARCH) to $(NFS_DIR)/$(ARCH)/"

test:
	@bash scripts/test.sh

clean:
	rm -rf build
