# Top-level multi-architecture build system and QEMU test harness for krnl
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

ARCH ?= riscv64
DISK_IMG ?= build/$(ARCH)/disk.img

INTERACTIVE ?= 0
GUI ?= 0

# Terminate the headless wire TCP test in QEMU without requiring a host web server.
QEMU_USER_NET := user,id=net0
ifeq ($(INTERACTIVE)$(GUI),00)
  QEMU_USER_NET := user,id=net0,guestfwd=tcp:10.0.2.100:80-null
endif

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
                 -netdev $(QEMU_USER_NET) \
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
                 -netdev $(QEMU_USER_NET) \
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
                 -netdev $(QEMU_USER_NET) \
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
                 -netdev $(QEMU_USER_NET) \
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
                 -netdev $(QEMU_USER_NET) \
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
  # RM5200 supports WAIT. A host timer keeps IP7 running while the guest sleeps.
  GXEMULFLAGS := -E sgi -e ip32 -C RM5200 -I 50000000 -M 64 -q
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
                 -netdev $(QEMU_USER_NET) \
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

RIVR_TOOLS := \
	awk base64 basename bc cal cat chmod cksum clear cmp column comm cp cpio cut \
	date dd df diff diffstat dirname du echo ed expand expr false file find fmt fold \
	free grep gzip head hexdump install join kill ln ls mkdir mktemp mount mv nc paste \
	patch printenv printf ps pwd readelf readlink realpath rev rm rmdir rurl scp sed \
	seq sh shasum sleep sort split ssh sshd stat strings sync tac tail tar tee telnet \
	test top touch tr tree true tsort umount uname unexpand uniq unzip vi wc xargs xxd yes
KRNL_RIVR_TOOLS := cryptotest httpget nslookup ping tftp vmmtest httpsget aplay
EXT2_CXX_TOOLS := dmesg env fetch httpd ifconfig lspci

EXT2_TOOLS := $(RIVR_TOOLS) $(KRNL_RIVR_TOOLS) $(EXT2_CXX_TOOLS)
EXT2_BIN_ELFS := $(EXT2_TOOLS:%=$(USER_DIR)/ext2_%.elf) $(USER_DIR)/hello_rivr.elf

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

IMAGE_DIR := build/$(ARCH)/image
$(DISK_IMG): Makefile $(EXT2_BIN_ELFS) $(EXT2_DRV_ELFS)
	@rm -rf $(IMAGE_DIR)/rootfs $(IMAGE_DIR)/ext2root $(IMAGE_DIR)/ext2.img
	@mkdir -p $(dir $@) $(IMAGE_DIR)/rootfs/etc $(IMAGE_DIR)/ext2root/etc $(IMAGE_DIR)/ext2root/tmp $(IMAGE_DIR)/ext2root/bin $(IMAGE_DIR)/ext2root/drv
	@printf 'Welcome to krnl planB USTAR FS!\n' > $(IMAGE_DIR)/rootfs/etc/motd
	@printf 'krnl 0.16 (planB multi-server microkernel)\n' > $(IMAGE_DIR)/rootfs/etc/version
	@tar --format=ustar -C $(IMAGE_DIR)/rootfs -cf $@ etc/motd etc/version
	@truncate -s 9437184 $@
	@printf 'hello from real Linux ext2!' > $(IMAGE_DIR)/ext2root/etc/hello.txt
	@printf 'krnl\n' > $(IMAGE_DIR)/ext2root/etc/hostname
	@printf '# krnl ext2 rc (httpd_port=8082)\nexport HOSTNAME=krnl\nexport HTTPD_PORT=8082\n' > $(IMAGE_DIR)/ext2root/etc/rc
	@set -e; for tool in $(EXT2_TOOLS); do \
		cp $(USER_DIR)/ext2_$$tool.elf $(IMAGE_DIR)/ext2root/bin/$$tool; \
		chmod 755 $(IMAGE_DIR)/ext2root/bin/$$tool; \
	done
	@cp $(USER_DIR)/hello_rivr.elf $(IMAGE_DIR)/ext2root/bin/hello_rivr
	@cp $(USER_DIR)/e1000-drv.elf $(IMAGE_DIR)/ext2root/drv/e1000-drv
	@cp $(USER_DIR)/virtio-net-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-net-drv
	@cp $(USER_DIR)/virtio-blk-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-blk-drv
	@cp $(USER_DIR)/ahci-drv.elf $(IMAGE_DIR)/ext2root/drv/ahci-drv
	@cp $(USER_DIR)/nvme-drv.elf $(IMAGE_DIR)/ext2root/drv/nvme-drv
	@cp $(USER_DIR)/xhci-drv.elf $(IMAGE_DIR)/ext2root/drv/xhci-drv
	@cp $(USER_DIR)/virtio-input-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-input-drv
	@cp $(USER_DIR)/bochs-vbe-drv.elf $(IMAGE_DIR)/ext2root/drv/bochs-vbe-drv
	@cp $(USER_DIR)/virtio-gpu-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-gpu-drv
	@cp assets/font8x16.psf $(IMAGE_DIR)/ext2root/etc/font8x16.psf
	@cp assets/font8x8.psf $(IMAGE_DIR)/ext2root/etc/font8x8.psf
	@/sbin/mke2fs -q -t ext2 -b 1024 -O none,filetype -F -d $(IMAGE_DIR)/ext2root $(IMAGE_DIR)/ext2.img 8192
	@dd if=$(IMAGE_DIR)/ext2.img of=$@ bs=512 seek=2048 conv=notrunc status=none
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

ifneq ($(ARCH),mips64)
.PHONY: test-rivr
comma := ,
RIVR_TEST_DISK := build/$(ARCH)/test-rivr.img
test-rivr:
	$(MAKE) --no-print-directory INTERACTIVE=1 DISK_IMG=$(RIVR_TEST_DISK) $(TARGET) $(RIVR_TEST_DISK)
	+python3 scripts/test-rivr.py $(MAKE) --no-print-directory INTERACTIVE=1 DISK_IMG=$(RIVR_TEST_DISK) \
		'QEMUFLAGS=$(subst file=$(DISK_IMG),snapshot=on$(comma)file=$(RIVR_TEST_DISK),$(QEMUFLAGS))' run
endif

run-sh:
	$(MAKE) --no-print-directory ARCH=$(ARCH) INTERACTIVE=1 run

QEMU_GDB ?= 0
ifeq ($(QEMU_GDB),1)
QEMUFLAGS += -s -S
endif

.PHONY: gdb
gdb:
	@echo "Starting QEMU paused with GDB stub on tcp::1234 (ARCH=$(ARCH))"
	@echo "Attach with: gdb -ex 'target remote :1234' -ex 'symbol-file $(TARGET)'"
	$(MAKE) --no-print-directory ARCH=$(ARCH) INTERACTIVE=$(INTERACTIVE) QEMU_GDB=1 run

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

ifneq ($(wildcard rivr/Makefile),)
RIVR_SOURCES := $(shell find rivr/comp rivr/front rivr/codegen -type f)
RIVR_LIBS := $(shell find rivr/lib rivr/tests/tools/lib -name '*.rv')
endif
rivr/build/rivr: rivr/Makefile $(RIVR_SOURCES)
RIVR_RUNTIME_DEPS := rivr/build/rivr $(RIVR_LIBS)

$(KRNL_RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: user/rivr/%.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) -Os $< -o $@

$(RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: rivr/tests/tools/%.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) -Os $< -o $@

$(USER_DIR)/ext2_%.elf: user/ext2bin/%.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_$*.o $(LIBC_LIB)

rivr/build/rivr:
	$(MAKE) -C rivr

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

GPU_CORE_HDRS := $(wildcard gpu/core/*.h gpu/core/shader/*.h gpu/core/util/*.h) include/abi/drm.h include/abi/endian.h
FB_DRV_H := gpu/drivers/fb_drv.h $(GPU_CORE_HDRS)
GPU_SHADER_OBJS := $(USER_DIR)/gpu_shader_ir.o $(USER_DIR)/gpu_shader_interp.o $(USER_DIR)/gpu_pipe.o \
	$(USER_DIR)/gpu_sw_pipe.o $(USER_DIR)/gpu_sw_tex.o
GPU_SRV_OBJS := $(USER_DIR)/gpu_srv_pipe.o $(USER_DIR)/gpu_srv_sw.o

$(USER_DIR)/gpu_shader_%.o: gpu/core/shader/%.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

GLSL_SRCS := builtins eval link lower opt parse pp util
GLSL_OBJS := $(patsubst %,$(USER_DIR)/gpu_glsl_%.o,$(GLSL_SRCS))

$(USER_DIR)/gpu_glsl_%.o: gpu/core/shader/glsl/%.cc gpu/core/shader/glsl/internal.h $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_sw_pipe.o $(USER_DIR)/gpu_sw_tex.o: $(USER_DIR)/gpu_sw_%.o: gpu/core/util/sw_%.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

# Keep the shader interpreter and rasterizer within the boot ELF page budget.
$(USER_DIR)/gpu_shader_interp.o $(USER_DIR)/gpu_sw_pipe.o: USER_CXXFLAGS += -Os
$(USER_DIR)/gpu_shader_interp.o $(USER_DIR)/gpu_sw_pipe.o: Makefile

$(USER_DIR)/gpu_pipe.o: gpu/core/pipe.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_srv_pipe.o: gpu/gpu-srv/pipe_srv.cc gpu/gpu-srv/pipe_srv.h $(FB_DRV_H) user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_srv_sw.o: gpu/gpu-srv/sw_backend.cc gpu/gpu-srv/pipe_srv.h $(FB_DRV_H) user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

GPU_CORE_OBJS := \
	$(GPU_SHADER_OBJS) \
	$(USER_DIR)/gpu_ir_opt.o \
	$(USER_DIR)/gpu_ir_ff.o \
	$(USER_DIR)/gpu_ir_spirv.o \
	$(USER_DIR)/gpu_ir_tgsi.o \
	$(USER_DIR)/gpu_sw_tnl.o \
	$(USER_DIR)/gpu_sw_rast.o

NVF_SRCS := driver vm fifo gr accel pipe prog sm20
NVF_CG_SRCS := isel ra emit
NVF_OBJS := $(patsubst %,$(USER_DIR)/fb_nvf_%.o,$(NVF_SRCS)) $(patsubst %,$(USER_DIR)/fb_nvf_cg_%.o,$(NVF_CG_SRCS))
NVF_HDRS := gpu/drivers/nv-fermi/cg/sm20_cg.h gpu/drivers/nv-fermi/cg/lir.h gpu/drivers/nv-fermi/nvf.h gpu/drivers/nv-fermi/accel.h gpu/drivers/nv-fermi/prog.h gpu/drivers/nv-fermi/sm20.h gpu/drivers/nv-fermi/gr_gf100_data.h \
	gpu/drivers/nv-common/nv_mmio.h gpu/core/util/range_heap.h $(FB_DRV_H) \
	include/abi/endian.h include/abi/pci.h user/common/ring_client.h

FB_DRV_OBJS := \
	$(USER_DIR)/fb_probe.o \
	$(USER_DIR)/fb_boot.o \
	$(USER_DIR)/fb_matrox.o \
	$(USER_DIR)/fb_radeon.o \
	$(USER_DIR)/fb_r300.o \
	$(USER_DIR)/fb_r600.o \
	$(USER_DIR)/fb_gcn.o \
	$(NVF_OBJS) \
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

$(USER_DIR)/fb_boot.o: gpu/drivers/boot-fb/driver.cc $(FB_DRV_H) user/common/ring_client.h include/abi/ring.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_probe.o: gpu/drivers/probe.cc $(FB_DRV_H) include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_matrox.o: gpu/drivers/matrox-mga/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_radeon.o: gpu/drivers/ati-radeon/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_r300.o: gpu/drivers/amd-r300/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_r600.o: gpu/drivers/amd-r600/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_gcn.o: gpu/drivers/amd-gcn/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_nvf_%.o: gpu/drivers/nv-fermi/%.cc $(NVF_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_nvf_cg_%.o: gpu/drivers/nv-fermi/cg/%.cc $(NVF_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_i915.o: gpu/drivers/intel-i915/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_i965.o: gpu/drivers/intel-i965/driver.cc $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/i2c.h gpu/drivers/common/edid.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl.o: gpu/drivers/virtio-gpu/driver.cc $(FB_DRV_H) gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_bochs.o: gpu/drivers/bochs-vbe/driver.cc $(FB_DRV_H) include/abi/endian.h include/abi/pci.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu-srv.elf: gpu/gpu-srv/main.cc gpu/gpu-srv/pipe_srv.h $(FB_DRV_H) $(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(GPU_SRV_OBJS) user/common/ring_client.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c gpu/gpu-srv/main.cc -o $(USER_DIR)/gpu-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gpu-srv.o $(GPU_SRV_OBJS) $(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(USER_LIB)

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

$(USER_GL_LIB): $(USER_DIR)/gl_ctx.o $(USER_DIR)/gpu_ir_ff.o $(USER_DIR)/gpu_ir_opt.o $(USER_DIR)/gpu_ir_tgsi.o $(USER_DIR)/gpu_sw_tnl.o $(GLSL_OBJS) $(USER_DIR)/gpu_shader_ir.o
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
