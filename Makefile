# Top-level multi-architecture build system and QEMU test harness for krnl
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

ARCH ?= riscv64
VIRT_CPUS ?= 2
DISK_IMG ?= build/$(ARCH)/disk.img
# Kernel command line of the run targets
CMDLINE ?= root=/dev/blk0p2
.DEFAULT_GOAL := all

INTERACTIVE ?= 0
GUI ?= 0
# Put the disk tools in /boot for interactive 32-bit x86 netboot.
FULL_BOOT_TOOLS ?= 0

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
  QEMUFLAGS   := -machine virt -smp $(VIRT_CPUS) -nographic -bios default -m 128M \
                 -global virtio-mmio.force-legacy=false \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-device,drive=hd0 \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
else ifeq ($(ARCH),riscv32)
  PLATFORM    ?= qemu-virt
  TRIPLE      := riscv32-unknown-none-elf
  USER_TRIPLE := riscv32-unknown-none-elf
  ARCHFLAGS       := -march=rv32imac -mabi=ilp32 -mcmodel=medany
  USER_AFLAGS     := -march=rv32imafdc -mabi=ilp32d -mcmodel=medany
  USER_PIE_AFLAGS := -march=rv32imafdc -mabi=ilp32d -mcmodel=medany
  USER_LD     := user/user32.ld
  QEMU        := qemu-system-riscv32
  QEMUFLAGS   := -machine virt -smp $(VIRT_CPUS) -nographic -bios default -m 128M \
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
  ifneq ($(filter raspi3b raspi4b raspi5,$(PLATFORM)),)
    # RASPI_MACHINE=raspi3ap: the 3A+. RASPI_DTB: another device tree, QEMU passes CMDLINE only in one
    RASPI_MACHINE ?= $(PLATFORM)
    RASPI_DTB ?= build/$(ARCH)-$(PLATFORM)/qemu.dtb
    PI_IMG    := kernel8.img
    SD_IMG    := build/$(ARCH)-$(PLATFORM)/sd.img
    QEMUFLAGS := -machine $(RASPI_MACHINE) -dtb $(RASPI_DTB) -nographic -drive file=$(SD_IMG),format=raw,if=sd
  else
    QEMUFLAGS := -machine virt -cpu cortex-a57 -smp $(VIRT_CPUS) -nographic -m 128M \
                 -global virtio-mmio.force-legacy=false \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-device,drive=hd0 \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-device,netdev=net0,mac=52:54:00:12:34:56
  endif
else ifeq ($(ARCH),x86)
  PLATFORM    ?= pc-bios
  TRIPLE      := i686-unknown-none-elf
  USER_TRIPLE := i686-unknown-none-elf
  ARCHFLAGS       := -march=i586 -mno-mmx -mno-sse -mno-sse2 -msoft-float
  USER_AFLAGS     := -march=i586 -mno-mmx -mno-sse -mno-sse2
  USER_PIE_AFLAGS := -march=i586 -mno-mmx -mno-sse -mno-sse2
  USER_LD     := user/user32.ld
  RIVR_TARGET := i386-krnl
  QEMU        := qemu-system-i386
  QEMUFLAGS   := -machine pc -nographic -no-reboot -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else ifeq ($(ARCH),arm)
  PLATFORM    ?= virt
  TRIPLE      := arm-unknown-none-eabi
  USER_TRIPLE := arm-unknown-none-eabi
  ARCHFLAGS       := -march=armv6k -marm -msoft-float -mno-unaligned-access
  USER_AFLAGS     := -march=armv6k -marm -mfpu=vfp -mfloat-abi=softfp -mtp=cp15
  USER_PIE_AFLAGS := -march=armv6k -marm -mfpu=vfp -mfloat-abi=softfp -mtp=cp15
  USER_LD     := user/user32.ld
  RIVR_TARGET := arm-krnl
  RIVR_CPU    := armv6
  QEMU        := qemu-system-arm
  # Reaches only start.o, hal.o and boot_mods.o: code built for all ARM platforms must stay ARMv6K-safe
  ifeq ($(PLATFORM),tegra)
    HAL_PLATFORM_FLAGS += -march=armv7-a -mtune=cortex-a9
  endif
  # One kernel for Raspberry Pi 0 to 3, the name is only that of the QEMU machine
  ifneq ($(filter raspi0 raspi1 raspi2,$(PLATFORM)),)
    HAL_PLATFORM_FLAGS += -DKRNL_KERN_VIRT_BASE=0x80000000
    PI_IMG    := kernel7.img kernel.img
    SD_IMG    := build/$(ARCH)-$(PLATFORM)/sd.img
    QEMUFLAGS := -machine $(patsubst raspi1,raspi1ap,$(patsubst raspi2,raspi2b,$(PLATFORM))) -nographic -drive file=$(SD_IMG),format=raw,if=sd
  else
    QEMUFLAGS := -machine virt -cpu cortex-a15 -nographic -m 256M
  endif
else ifeq ($(ARCH),ppc64)
  PLATFORM    ?= mac99
  TRIPLE      := powerpc64-unknown-none-elf
  USER_TRIPLE := powerpc64-unknown-none-elf
  ifeq ($(PLATFORM),pseries)
    PPC64_CPU := power8
    QEMUFLAGS := -machine pseries -cpu power8 -nographic -m 256M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
    # NESTED=1: a POWER10 whose hypervisor has the nested PAPR interface, for guests (docs/vm.md)
    ifeq ($(NESTED),1)
      QEMUFLAGS += -machine pseries,cap-nested-papr=on -cpu power10
    endif
  else ifeq ($(PLATFORM),ps3)
    # Cell PPE; clang has no cell CPU, the 970 subset runs on it. No QEMU model: real hardware only
    PPC64_CPU := 970
  else ifeq ($(PLATFORM),ppce500)
    PPC64_CPU ?= e5500
    QEMUFLAGS := -machine ppce500 -cpu $(PPC64_CPU) -nographic -m 256M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
  else
    PPC64_CPU := 970
    QEMUFLAGS := -machine mac99 -cpu 970 -nographic -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
  endif
  ARCHFLAGS       := -mcpu=$(PPC64_CPU) -mabi=elfv2 -msoft-float -mbig-endian
  USER_AFLAGS     := -mcpu=$(PPC64_CPU) -mlong-double-64 -mabi=elfv2 -mno-altivec -mbig-endian
  USER_PIE_AFLAGS := -mcpu=$(PPC64_CPU) -mlong-double-64 -mabi=elfv2 -mno-altivec -mbig-endian
  USER_LD     := user/user64.ld
  RIVR_TARGET := ppc64-krnl
  QEMU        := qemu-system-ppc64
else ifeq ($(ARCH),ppc64le)
  PLATFORM    ?= pseries
  TRIPLE      := powerpc64le-unknown-none-elf
  USER_TRIPLE := powerpc64le-unknown-none-elf
  ARCHFLAGS       := -mcpu=power8 -mabi=elfv2 -msoft-float -mlittle-endian
  USER_AFLAGS     := -mcpu=power8 -mlong-double-64 -mabi=elfv2 -mno-altivec -mlittle-endian
  USER_PIE_AFLAGS := -mcpu=power8 -mlong-double-64 -mabi=elfv2 -mno-altivec -mlittle-endian
  USER_LD     := user/user64.ld
  RIVR_TARGET := ppc64le-krnl
  QEMU        := qemu-system-ppc64
  QEMUFLAGS   := -machine pseries -cpu power8 -nographic -m 256M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else ifeq ($(ARCH),ppc)
  PLATFORM    ?= mac99
  TRIPLE      := powerpc-unknown-none-elf
  USER_TRIPLE := powerpc-unknown-none-elf
  ARCHFLAGS       := -mcpu=603 -msoft-float -mbig-endian
  USER_AFLAGS     := -mcpu=603 -mlong-double-64 -mno-altivec -mbig-endian
  USER_PIE_AFLAGS := -mcpu=603 -msecure-plt -mlong-double-64 -mno-altivec -mbig-endian
  USER_LD     := user/user32.ld
  RIVR_TARGET := ppc-krnl
  QEMU        := qemu-system-ppc
  ifeq ($(PLATFORM),chrp)
    QEMUFLAGS := -machine pegasos2 -nographic -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
  else ifeq ($(PLATFORM),prep)
    HAL_PLATFORM_FLAGS += -DKRNL_COMPACT_BOOT_MODS
    QEMUFLAGS := -machine 40p -nographic -no-reboot -m 128M
  else ifeq ($(PLATFORM),nubus)
    HAL_PLATFORM_FLAGS += -DKRNL_COMPACT_BOOT_MODS
    QEMUFLAGS := -machine g3beige -nographic -m 128M
  else
    QEMUFLAGS := -machine mac99 -nographic -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
  endif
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
  QEMUFLAGS   := -machine sun4u -nographic -m 128M -global virtio-device.iommu_platform=off \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,bus=pciB,drive=hd0,disable-legacy=off,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,bus=pciB,netdev=net0,mac=52:54:00:12:34:56,disable-legacy=off,disable-modern=on
else ifeq ($(ARCH),sparc)
  PLATFORM    ?= sun4m
  TRIPLE      := sparc-unknown-none-elf
  USER_TRIPLE := sparc-unknown-none-elf
  LD          := python3 scripts/ld_sparc32.py
  ARCHFLAGS       := -mcpu=v8 -msoft-float
  USER_AFLAGS     := -mcpu=v8
  USER_PIE_AFLAGS := -mcpu=v8
  USER_LD     := user/user32.ld
  RIVR_TARGET := sparc-krnl
  QEMU        := qemu-system-sparc
  QEMUFLAGS   := -machine SS-5 -nographic -m 128M \
                 -drive file=$(DISK_IMG),format=raw,if=scsi,unit=0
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
  ifeq ($(PLATFORM),sgi-ip30)
    # SGI Octane (IP30): R10000/R12000, XKPHYS kernel at 0xa800000020100000.
    GXEMULFLAGS := -E sgi -e ip30 -C R10000 -I 125000000 -M 256 -q
  else
    # RM5200 supports WAIT. A host timer keeps IP7 running while the guest sleeps.
    GXEMULFLAGS := -E sgi -e ip32 -C RM5200 -I 50000000 -M 64 -q
  endif
else ifneq ($(filter mipsel mips,$(ARCH)),)
  # 32-bit MIPS, o32: mipsel is little-endian, mips big-endian
  PLATFORM    ?= malta
  MIPS_ENDIAN := $(if $(filter mipsel,$(ARCH)),-EL,-EB)
  TRIPLE      := $(ARCH)-unknown-none-elf
  USER_TRIPLE := $(ARCH)-unknown-none-elf
  ARCHFLAGS       := -march=mips32r2 -mabi=32 -msoft-float $(MIPS_ENDIAN) -mno-abicalls -G 0
  USER_AFLAGS     := -march=mips32r2 -mabi=32 -mhard-float $(MIPS_ENDIAN) -mno-abicalls -G 0
  USER_PIE_AFLAGS := -march=mips32r2 -mabi=32 -mhard-float $(MIPS_ENDIAN) -G 0
  ifeq ($(PLATFORM)-$(ARCH),ci20-mips)
    $(error PLATFORM=ci20 needs ARCH=mipsel: the JZ4780 is little endian)
  endif
  USER_LD     := user/user32.ld
  RIVR_TARGET := $(ARCH)-krnl
  RIVR_CPU    ?= mips32r2
  QEMU        := qemu-system-$(ARCH)
  QEMUFLAGS   := -machine malta -cpu 34Kf -smp $(VIRT_CPUS) -nographic -no-reboot -m 512M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device pcnet,netdev=net0,mac=52:54:00:12:34:56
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
  QEMUFLAGS   := -machine pc -smp 2 -nographic -no-reboot -m 256M -drive if=pflash,format=raw,readonly=on,file=$(OVMF) \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
                 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev $(QEMU_USER_NET) \
                 -device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
else ifeq ($(ARCH),ia64)
  PLATFORM    ?= vpc
  IA64_PREFIX ?= /srv/t2/build/ia64-desktop-26.8-desktop-ia64-itanium2-linux/TOOLCHAIN/cross/bin/ia64-t2-linux-gnu-
  CC          := $(IA64_PREFIX)gcc
  CXX         := $(IA64_PREFIX)g++
  AS          := $(IA64_PREFIX)gcc
  LD          := $(IA64_PREFIX)ld
  AR          := $(IA64_PREFIX)ar
  OBJCOPY     := $(IA64_PREFIX)objcopy
  TRIPLE      := ia64-unknown-none-elf
  USER_TRIPLE := ia64-unknown-none-elf
  ARCHFLAGS       := -G 0 -mno-sdata -mfixed-range=f32-f127 -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_AFLAGS     := -G 0 -mno-sdata -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_PIE_AFLAGS := -G 0 -mno-sdata -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_LD     := user/user_ia64.ld
  RIVR_TARGET := ia64-krnl
  QEMU        ?= /tmp/qemu-ia64-build/qemu-system-ia64
  QEMUFLAGS   := -machine ia64-vpc -smp 2 -nographic -m 256M $(if $(wildcard /usr/share/qemu),-L /usr/share/qemu) \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 -device scsi-hd,drive=hd0 \
                 -nic user,model=e1000
  HAL_PLATFORM_FLAGS += -DKRNL_CMDLINE=\"$(CMDLINE)\"
else ifeq ($(ARCH),alpha)
  PLATFORM    ?= clipper
  ALPHA_CPU   ?= ev56
  ALPHA_PREFIX ?= /srv/t2/build/alpha-desktop-26.10-desktop-alpha-ev56-linux/TOOLCHAIN/cross/bin/alpha-t2-linux-gnu-
  CXX         := $(ALPHA_PREFIX)g++
  AS          := $(ALPHA_PREFIX)gcc
  LD          := $(ALPHA_PREFIX)ld
  AR          := $(ALPHA_PREFIX)ar
  OBJCOPY     := $(ALPHA_PREFIX)objcopy
  BOOT_STRIP  := $(ALPHA_PREFIX)strip
  TRIPLE      := alpha-unknown-none-elf
  USER_TRIPLE := alpha-unknown-none-elf
  ARCHFLAGS       := -mcpu=$(ALPHA_CPU) -mno-fp-regs -mlong-double-64 -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_AFLAGS     := -mcpu=$(ALPHA_CPU) -mlong-double-64 -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_PIE_AFLAGS := -mcpu=$(ALPHA_CPU) -mlong-double-64 -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_LD     := user/user_alpha.ld
  RIVR_TARGET := alpha-krnl
  QEMU        := qemu-system-alpha
  QEMUFLAGS   := -machine clipper -nographic -m 256M \
                 -drive file=$(DISK_IMG),format=raw,if=none,id=hd0 -device virtio-blk-pci,drive=hd0,disable-modern=on \
                 -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-modern=on
else ifeq ($(ARCH),hppa)
  PLATFORM    ?= b160l
  HPPA_PREFIX ?= /srv/t2/build/hppa-desktop-26.11-desktop-hppa-linux/TOOLCHAIN/cross/bin/hppa-t2-linux-gnu-
  HPPA_LIBGCC ?= $(dir $(HPPA_PREFIX))../lib/gcc/hppa-t2-linux-gnu/16.2.0/libgcc.a
  CXX         := $(HPPA_PREFIX)g++
  AS          := $(HPPA_PREFIX)gcc
  LD          := $(HPPA_PREFIX)ld
  AR          := $(HPPA_PREFIX)ar
  OBJCOPY     := $(HPPA_PREFIX)objcopy
  BOOT_STRIP  := $(HPPA_PREFIX)strip
  TRIPLE      := hppa-unknown-none-elf
  USER_TRIPLE := hppa-unknown-none-elf
  ARCHFLAGS       := -march=1.1 -mdisable-fpregs -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_AFLAGS     := -march=1.1 -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_PIE_AFLAGS := -march=1.1 -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_LD     := user/user_hppa.ld
  RIVR_TARGET := hppa-krnl
  QEMU        := qemu-system-hppa
  QEMUFLAGS   := -machine B160L -nographic -m 256M \
                 -drive file=$(DISK_IMG),if=scsi,format=raw
else ifeq ($(ARCH),m68k)
  PLATFORM    ?= next
  M68K_PREFIX ?= /home/ai/src/m68k/toolchain/bin/m68k-elf-
  M68K_LIBGCC ?= $(dir $(M68K_PREFIX))../lib/gcc/m68k-elf/16.2.0/libgcc.a
  CXX         := $(M68K_PREFIX)g++
  AS          := $(M68K_PREFIX)gcc
  LD          := $(M68K_PREFIX)ld
  AR          := $(M68K_PREFIX)ar
  OBJCOPY     := $(M68K_PREFIX)objcopy
  BOOT_STRIP  := $(M68K_PREFIX)strip
  TRIPLE      := m68k-unknown-none-elf
  USER_TRIPLE := m68k-unknown-none-elf
  ARCHFLAGS       := -mcpu=68030 -msoft-float -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_AFLAGS     := -mcpu=68030 -msoft-float -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_PIE_AFLAGS := -mcpu=68030 -msoft-float -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_LD     := user/user32.ld
  QEMU        := qemu-system-m68k
  QEMUFLAGS   := -machine next-cube -nographic -m 64M
else ifeq ($(ARCH),i860)
  PLATFORM    ?= magicst2
  # objs/build-gcc.sh builds the compiler with C++ from ~/src/i860/gcc
  I860_PREFIX ?= $(CURDIR)/objs/i860-tc/bin/i860-unknown-linux-gnu-
  # ld with the fix for branches to undefined weak symbols (scripts/binutils-i860-undefweak-branch.patch)
  I860_BINUTILS ?= $(I860_PREFIX)
  I860_LIBGCC ?= $(dir $(I860_PREFIX))../lib/gcc/i860-unknown-linux-gnu/17.0.0/libgcc.a
  I860_MAME   ?= /home/ai/src/i860/objs/mame-mame0289/magicst2
  # the boot block passes no arguments
  HAL_PLATFORM_FLAGS += -DKRNL_CMDLINE=\"$(CMDLINE)\"
  CXX         := $(I860_PREFIX)g++
  AS          := $(I860_PREFIX)gcc
  LD          := $(I860_BINUTILS)ld
  AR          := $(I860_BINUTILS)ar
  OBJCOPY     := $(I860_BINUTILS)objcopy
  BOOT_STRIP  := $(I860_BINUTILS)strip
  TRIPLE      := i860-unknown-none-elf
  USER_TRIPLE := i860-unknown-none-elf
  ARCHFLAGS       := -fno-stack-protector -fno-common -Wno-stringop-overflow -Wno-array-bounds -Wno-restrict -Wno-address-of-packed-member -Wno-error
  USER_AFLAGS     := $(ARCHFLAGS)
  USER_PIE_AFLAGS := $(ARCHFLAGS)
  USER_LD     := user/user_i860.ld
  KRNL_BASE   ?= 0xff800000
else
  $(error Unsupported ARCH=$(ARCH). Supported: riscv64, riscv32, aarch64, arm, x86, x86_64, ppc, ppc64, ppc64le, mips64, mipsel, mips, sparc, sparc64, ia64, alpha, hppa, m68k, i860)
endif

KERN_DIR := build/$(ARCH)/kern
KERN_LIB := build/$(ARCH)/libkern.a
USER_DIR := build/$(ARCH)/user
USER_LIB := build/$(ARCH)/libusr.a
LIBC_LIB := build/$(ARCH)/libc.a
LIBCXX_LIB := build/$(ARCH)/libcxx.a
BUILD_DIR := build/$(ARCH)-$(PLATFORM)
# SELFTEST=1: kernel and HAL with the test-only code (KRNL_SELFTEST) in their own directories; programs are shared
SELFTEST ?= 0
ifeq ($(SELFTEST),1)
KERN_DIR := build/$(ARCH)/kern-selftest
KERN_LIB := build/$(ARCH)/libkern-selftest.a
BUILD_DIR := build/$(ARCH)-$(PLATFORM)-selftest
endif
HAL_DIR     := hal/$(ARCH)/$(PLATFORM)
ifneq ($(filter arm:raspi1 arm:raspi2,$(ARCH):$(PLATFORM)),)
HAL_DIR     := hal/arm/raspi0
endif
ifeq ($(ARCH),ppc64le)
HAL_DIR     := hal/ppc64/$(PLATFORM)
endif
ifneq ($(filter mipsel mips,$(ARCH)),)
HAL_DIR     := hal/mips/$(PLATFORM)
endif
# ld.lld starts MIPS programs at __start unless told otherwise
DYN_ENTRY := $(if $(filter mipsel mips mips64,$(ARCH)),-e _start)
ifneq ($(filter alpha:164lx alpha:164sx alpha:eb164,$(ARCH):$(PLATFORM)),)
# Compaq AlphaPC 164LX / 164SX / EB164 (EV56 + 21174 Pyxis) share the Alpha HAL.
HAL_DIR := hal/alpha/clipper
HAL_PLATFORM_FLAGS := -DKRNL_ALPHA_164LX
endif
ifeq ($(ARCH):$(PLATFORM),aarch64:pine-a64-plus)
# The Pine A64+ uses the ARM64 HAL with an Allwinner board configuration.
HAL_DIR := hal/aarch64/qemu-virt
HAL_PLATFORM_FLAGS := -DKRNL_PINE_A64_PLUS
endif
ifneq ($(filter aarch64:raspi3b aarch64:raspi4b aarch64:raspi5,$(ARCH):$(PLATFORM)),)
# One image for the Raspberry Pi 3, 4 and 5: the platforms differ in the machine of "make run"
HAL_DIR := hal/aarch64/qemu-virt
HAL_PLATFORM_FLAGS := -DKRNL_RASPI
endif
ifeq ($(ARCH):$(PLATFORM),aarch64:rk3326-r36s)
# Rockchip RK3326 / R36S handheld uses the ARM64 HAL with RK3326/GIC-400 configuration.
HAL_DIR := hal/aarch64/qemu-virt
HAL_PLATFORM_FLAGS := -DKRNL_RK3326_R36S
endif
ifeq ($(ARCH):$(PLATFORM),aarch64:apple-silicon)
# Apple Silicon (M1/M2 t8103/t6000/t8112/t6020) uses the ARM64 HAL with AIC/DART/S5L/PCIe.
HAL_DIR := hal/aarch64/qemu-virt
HAL_PLATFORM_FLAGS := -DKRNL_APPLE_SILICON
endif
ifeq ($(ARCH),aarch64)
KRNL_BASE := $(if $(filter raspi3b raspi4b raspi5 rk3326-r36s,$(PLATFORM)),0x00080000,0x40200000)
endif
ifeq ($(ARCH),riscv32)
KRNL_BASE := 0x80400000
endif
ifneq ($(filter mipsel mips,$(ARCH)),)
KRNL_BASE := $(if $(filter ci20,$(PLATFORM)),0x80010000,0x80100000)
endif
ifeq ($(ARCH),riscv64)
# The boards share the HAL and add a board.cc
BOARD_DIR := $(HAL_DIR)
HAL_DIR   := hal/riscv64/common
KRNL_BASE := $(if $(filter spacemit-k3,$(PLATFORM)),0x102000000,$(if $(filter visionfive2 mangopi-mq-pro,$(PLATFORM)),0x48000000,$(if $(filter milkv-duos,$(PLATFORM)),0x80200000,0x80400000)))
endif

# VisionFive 2 I2C buses are enabled by default only for that board.
# Override VF2_I2C=0/1 to disable or enable them explicitly.
VF2_I2C ?= $(if $(filter visionfive2,$(PLATFORM)),1,0)
I2C_PLATFORM_FLAGS := -DKRNL_VF2_I2C=$(VF2_I2C)
I2C_PLATFORM_STAMP := build/$(ARCH)/i2c_platform
I2C_PLATFORM_SYNC := $(shell mkdir -p $(dir $(I2C_PLATFORM_STAMP)); [ "$$(cat $(I2C_PLATFORM_STAMP) 2>/dev/null)" = "$(VF2_I2C)" ] || printf '%s\n' "$(VF2_I2C)" > $(I2C_PLATFORM_STAMP))

# Real-time scheduling class and its scheduler tweaks. Real-time is disabled by
# default; each switch can be set to 0 or 1, with RT supplying the default for the
# others (RT=1 turns all on, RT=0 turns all off).
#   RT=0              no RT FIFO priority class, no CPU reservation, no local timers
#   RT_CLASS=0        nice scheduling only (kSetSched refuses RT priorities)
#   RT_RESERVE=0      no nice-task avoidance on CPUs reserved by pinned RT tasks
#                     (inactive when RT_CLASS=0)
#   RT_LOCAL_TIMER=0  no per-CPU next-deadline tracking for pinned RT tasks
RT ?= 0
RT_CLASS ?= $(RT)
RT_RESERVE ?= $(RT)
RT_LOCAL_TIMER ?= $(RT)

COMMON_FLAGS := \
	--target=$(TRIPLE) \
	$(ARCHFLAGS) \
	-ffreestanding \
	-Iinclude \
	-Wall -Wextra -Werror

ifneq ($(ARCH),x86_64)
  COMMON_FLAGS += -fno-pic -fno-pie
endif

KRNL_VERSION ?= 0.16
KRNL_GIT_REV := $(shell git rev-parse --short=8 HEAD 2>/dev/null || echo unknown)$(shell git diff --quiet 2>/dev/null || echo -dirty)

CXXFLAGS := \
	$(COMMON_FLAGS) \
	-std=c++20 \
	$(if $(filter hppa,$(ARCH)),-O1,-O2) \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-fno-c++-static-destructors \
	-nostdinc++ \
	-ffunction-sections \
	-fdata-sections \
	-DKRNL_VERSION=\"$(KRNL_VERSION)\" \
	-DKRNL_GIT_REV=\"$(KRNL_GIT_REV)\"

ASFLAGS := $(COMMON_FLAGS)

USER_CXXFLAGS := \
	--target=$(USER_TRIPLE) \
	$(USER_AFLAGS) \
	-ffreestanding \
	-fno-pic \
	-fno-pie \
	-ftls-model=local-exec \
	-Iinclude \
	-Iuser \
	-Wall -Wextra -Werror \
	-std=c++20 \
	$(if $(filter hppa,$(ARCH)),-O1,-O2) \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-fno-c++-static-destructors \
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
	$(if $(filter hppa,$(ARCH)),-O1,-O2) \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-fno-c++-static-destructors \
	-nostdinc++ \
	-ffunction-sections \
	-fdata-sections

USER_PIC_CXXFLAGS := \
	--target=$(USER_TRIPLE) \
	$(USER_PIE_AFLAGS) \
	-ffreestanding \
	-fPIC \
	-ftls-model=initial-exec \
	-Iinclude \
	-Iuser \
	-Wall -Wextra -Werror \
	-std=c++20 \
	$(if $(filter hppa,$(ARCH)),-O1,-O2) \
	-fno-exceptions \
	-fno-rtti \
	-fno-threadsafe-statics \
	-fno-use-cxa-atexit \
	-fno-c++-static-destructors \
	-nostdinc++ \
	-ffunction-sections \
	-fdata-sections

ifneq ($(filter ia64 alpha hppa m68k i860,$(ARCH)),)
# GCC cross-compiler does not accept Clang's --target or -fno-c++-static-destructors.
COMMON_FLAGS      := $(filter-out --target=%,$(COMMON_FLAGS))
CXXFLAGS          := $(filter-out --target=% -fno-c++-static-destructors,$(CXXFLAGS)) -Wno-error
ASFLAGS           := $(filter-out --target=%,$(ASFLAGS))
USER_CXXFLAGS     := $(filter-out --target=% -fno-c++-static-destructors,$(USER_CXXFLAGS)) -Wno-error
USER_PIE_CXXFLAGS := $(filter-out --target=% -fno-c++-static-destructors,$(USER_PIE_CXXFLAGS)) -Wno-error
USER_PIC_CXXFLAGS := $(filter-out --target=% -fno-c++-static-destructors,$(USER_PIC_CXXFLAGS)) -Wno-error
endif

# Header dependencies of the target objects, as .d files beside them
DEPFLAGS := -MMD -MP
CXXFLAGS += $(DEPFLAGS)
ifeq ($(SELFTEST),1)
CXXFLAGS += -DKRNL_SELFTEST=1
endif
USER_CXXFLAGS += $(DEPFLAGS)
USER_PIE_CXXFLAGS += $(DEPFLAGS)
USER_PIC_CXXFLAGS += $(DEPFLAGS)

ifeq ($(INTERACTIVE),1)
USER_CXXFLAGS += -DKRNL_INTERACTIVE=1
endif
ifeq ($(GUI),1)
USER_CXXFLAGS += -DKRNL_GUI=1
ifneq ($(filter x86 x86_64,$(ARCH)),)
HAL_PLATFORM_FLAGS += -DKRNL_GUI=1
endif
endif

# rivr programs for the CPU baseline of the C++ user code
RIVR_CPU_FLAG := $(if $(RIVR_CPU),--cpu $(RIVR_CPU))
RIVR_SHELL := $(if $(filter-out 00,$(INTERACTIVE)$(GUI)),$(RIVR_TARGET))
RIVR_SHELL_FLAGS := $(if $(RIVR_SHELL),-DKRNL_POSIX_SHELL=1)

KERN_OBJS := \
	$(KERN_DIR)/mem.o \
	$(KERN_DIR)/pmm.o \
	$(KERN_DIR)/elf.o \
	$(KERN_DIR)/pci.o \
	$(KERN_DIR)/agp.o \
	$(KERN_DIR)/gart.o \
	$(KERN_DIR)/bus.o \
	$(KERN_DIR)/irq.o \
	$(KERN_DIR)/debug.o \
	$(KERN_DIR)/random.o \
	$(KERN_DIR)/reboot.o \
	$(KERN_DIR)/mm.o \
	$(KERN_DIR)/swap.o \
	$(KERN_DIR)/ipc.o \
	$(KERN_DIR)/trace.o \
	$(KERN_DIR)/vfs.o \
	$(KERN_DIR)/kernfs.o \
	$(KERN_DIR)/sched.o \
	$(KERN_DIR)/main.o

ifneq ($(filter x86 ppc arm sparc ia64 hppa m68k riscv32 mipsel mips,$(ARCH)),)
KERN_OBJS += $(KERN_DIR)/div64.o
endif

# AGP chipsets as Linux builds them: 32-bit only rows only on x86
ifneq ($(filter x86 x86_64,$(ARCH)),)
KERN_OBJS += $(KERN_DIR)/agp/intel.o $(KERN_DIR)/agp/sis.o $(KERN_DIR)/agp/via.o $(KERN_DIR)/agp/amd64.o
endif
ifeq ($(ARCH),x86)
KERN_OBJS += $(KERN_DIR)/agp/ali.o $(KERN_DIR)/agp/amd_k7.o $(KERN_DIR)/agp/ati.o $(KERN_DIR)/agp/efficeon.o $(KERN_DIR)/agp/nvidia.o \
	$(KERN_DIR)/agp/sworks.o
endif
ifneq ($(filter ppc ppc64,$(ARCH)),)
KERN_OBJS += $(KERN_DIR)/agp/uninorth.o
endif

ifeq ($(ARCH),arm)
KERN_OBJS += $(KERN_DIR)/arm_aeabi.o
endif

ifeq ($(ARCH),sparc64)
KERN_OBJS += $(KERN_DIR)/sparc64_bits.o
endif

ifeq ($(ARCH),sparc)
KERN_OBJS += $(KERN_DIR)/sparc32_atomic.o
endif

USER_ELFS := \
	$(USER_DIR)/init.elf \
	$(USER_DIR)/cons-srv.elf \
	$(USER_DIR)/blk-srv.elf \
	$(USER_DIR)/net-srv.elf \
	$(USER_DIR)/tmpfs-srv.elf \
	$(USER_DIR)/usb-srv.elf \
	$(USER_DIR)/hello.elf \
	$(USER_DIR)/sh.elf \
	$(USER_DIR)/wc.elf \
	$(USER_DIR)/grep.elf \
	$(USER_DIR)/head.elf \
	$(USER_DIR)/hexdump.elf \
	$(USER_DIR)/hello_rivr.elf \
	$(USER_DIR)/httpd.elf \
	$(USER_DIR)/rshd.elf \
	$(USER_DIR)/$(if $(RIVR_SHELL),ext2_tail,tail).elf \
	$(USER_DIR)/syslogd.elf \
	$(USER_DIR)/nc.elf \
	$(USER_DIR)/pietest.elf \
	$(USER_DIR)/ld.so.elf \
	$(USER_DIR)/libctest.elf \
	$(USER_DIR)/cxxtest.elf \
	$(USER_DIR)/smttest.elf \
	$(USER_DIR)/tasktest.elf \
	$(USER_DIR)/filetest.elf \
	$(USER_DIR)/threadtest.elf \
	$(USER_DIR)/debugtest.elf \
	$(USER_DIR)/polltest.elf \
	$(USER_DIR)/vmtest.elf \
	$(USER_DIR)/dbg.elf \
	$(USER_DIR)/ext2-srv.elf \
	$(USER_DIR)/fat-srv.elf \
	$(USER_DIR)/iso9660-srv.elf \
	$(USER_DIR)/udf-srv.elf \
	$(USER_DIR)/squashfs-srv.elf \
	$(USER_DIR)/btrfs-srv.elf \
	$(USER_DIR)/smb-srv.elf \
	$(USER_DIR)/cdda-srv.elf \
	$(USER_DIR)/p9-srv.elf \
	$(USER_DIR)/nfs-srv.elf \
	$(USER_DIR)/wm-srv.elf \
	$(USER_DIR)/hfs-srv.elf \
	$(USER_DIR)/devmgr.elf \
	$(USER_DIR)/hid-srv.elf \
	$(USER_DIR)/snd-srv.elf \
	$(USER_DIR)/bt-srv.elf \
	$(USER_DIR)/uvc-srv.elf \
	$(USER_DIR)/i2c-srv.elf \
	$(USER_DIR)/gpu-srv.elf \
	$(USER_DIR)/term.elf \
	$(USER_DIR)/tri3d.elf \
	$(USER_DIR)/gldemo.elf \
	$(USER_DIR)/glgears.elf \
	$(USER_DIR)/vkdemo.elf

ifneq ($(RIVR_SHELL),)
USER_ELFS += $(USER_DIR)/ext2_ls.elf $(USER_DIR)/ext2_cat.elf
endif

ifneq ($(filter sparc m68k i860 ppc:nubus ppc:prep,$(ARCH) $(ARCH):$(PLATFORM)),)
# SPARC32 sun4m, m68k, NuBus PowerMac, and PReP omit PCI 3D GPU modules from the compact boot image.
USER_ELFS := $(filter-out $(USER_DIR)/gpu-srv.elf $(USER_DIR)/tri3d.elf $(USER_DIR)/gldemo.elf $(USER_DIR)/glgears.elf $(USER_DIR)/vkdemo.elf,$(USER_ELFS))
endif
ifeq ($(ARCH),i860)
# Too large for the boot image, which ends below the firmware at 0xfffae000: init starts it from /bin
EXT2_SRV_ELFS := $(USER_DIR)/gpu-srv.elf
$(USER_DIR)/fb_probe.o: private USER_CXXFLAGS += -DFB_BUS_DRIVERS=0
endif

# USB network functions: one shared engine (net/drivers/usb-net.cc), one framing each
USB_NET_DRVS := usb-ncm usb-ecm usb-rndis usb-ax88179 usb-smsc95xx usb-lan78xx

EXT2_DRV_ELFS := \
	$(USER_DIR)/e1000-drv.elf \
	$(USER_DIR)/virtio-net-drv.elf \
	$(USB_NET_DRVS:%=$(USER_DIR)/%-drv.elf) \
	$(USER_DIR)/virtio-blk-drv.elf \
	$(USER_DIR)/ahci-drv.elf \
	$(USER_DIR)/nvme-drv.elf \
	$(USER_DIR)/virtio-input-drv.elf \
	$(USER_DIR)/bochs-vbe-drv.elf \
	$(USER_DIR)/virtio-gpu-drv.elf

# x86 CPU temperature and power counter providers (spawned by devmgr from /ext2/drv or the boot image)
HWMON_CPU_DRVS :=
ifneq ($(filter x86 x86_64,$(ARCH)),)
HWMON_CPU_DRVS := intel-temp-drv amd-temp-drv intel-power-drv
EXT2_DRV_ELFS += $(HWMON_CPU_DRVS:%=$(USER_DIR)/%.elf)
USER_ELFS += $(HWMON_CPU_DRVS:%=$(USER_DIR)/%.elf) # in the boot image too, for boots without a disk
endif

# ACPI service and the drivers that use it
ACPI_DRVS :=
ifneq ($(filter x86 x86_64,$(ARCH)),)
ACPI_DRVS := acpi-srv acpi-button-drv acpi-battery-drv cpu-power-drv
EXT2_DRV_ELFS += $(ACPI_DRVS:%=$(USER_DIR)/%.elf)
USER_ELFS += $(ACPI_DRVS:%=$(USER_DIR)/%.elf) # as above
endif

# Optional ISA peripheral drivers (spawned by devmgr when matching HW is present)
ISA_DRVS :=
ifneq ($(filter x86 x86_64,$(ARCH)),)
ISA_DRVS := parport-drv
EXT2_DRV_ELFS += $(ISA_DRVS:%=$(USER_DIR)/%.elf)
USER_ELFS += $(ISA_DRVS:%=$(USER_DIR)/%.elf) # kCapSuper: devmgr starts it only from the boot image
endif

# Apple Silicon platform servers (MacSMC hwmon/power, CPUFreq DVFS, PMP/AOP hwmon)
APPLE_SMC_DRVS :=
ifeq ($(ARCH),aarch64)
APPLE_SMC_DRVS := apple-smc-hwmon-drv apple-smc-power-drv apple-cpufreq-drv apple-pmp-hwmon-drv
EXT2_DRV_ELFS += $(APPLE_SMC_DRVS:%=$(USER_DIR)/%.elf)
USER_ELFS += $(APPLE_SMC_DRVS:%=$(USER_DIR)/%.elf)
endif

# Raspberry Pi: temperature and clock of the ARM cores
BCM_DRVS :=
ifneq ($(filter raspi%,$(PLATFORM)),)
HAL_PLATFORM_FLAGS += -DKRNL_RASPI
BCM_DRVS := bcm-temp-drv
EXT2_DRV_ELFS += $(BCM_DRVS:%=$(USER_DIR)/%.elf)
USER_ELFS += $(BCM_DRVS:%=$(USER_DIR)/%.elf)
endif

SYSINFO_TOOLS := mounts svc lsdrv ticks id whoami

RIVR_TOOLS := \
	awk base64 basename bc cal cat chmod cksum clear cmp column comm cp cpio cut date dd \
	diff diffstat dirname du echo ed expand expr false file find fmt fold free grep gzip head \
	hexdump hostname install join jq kill killall less ln ls make mkdir mkswap mktemp more mount mv nc ntpdate \
	paste patch pgrep pkill printenv printf ps pwd readelf readlink realpath reset rev rm \
	rmdir rsync rurl scp sed seq sftp-server sh shasum shred shuf sleep sort split ssh sshd stat strings \
	strip sync tac tail tar tee telnet test time timeout touch tr tree true truncate tsort \
	umount uname unexpand uniq unzip uptime vi watch wc xargs xxd yes zip
KRNL_RIVR_TOOLS := httpget nslookup ping tftp httpsget aplay radplay poweroff reboot lsusb
ifneq ($(filter x86 x86_64 aarch64,$(ARCH)),)
KRNL_RIVR_TOOLS += kexec
endif
ALL_TESTS_RIVR_TOOLS := cryptotest vmmtest udptest
RIVR_TEST_DISK := build/$(ARCH)/test-rivr.img
TEST_DISK_IMGS := $(RIVR_TEST_DISK) build/test-disk.img build/$(ARCH)/test-disk.img
ifneq ($(filter $(TEST_DISK_IMGS),$(DISK_IMG)),)
TEST_IMAGE ?= 1
else
TEST_IMAGE ?= 0
endif
EXT2_CXX_TOOLS := h264enc $(SYSINFO_TOOLS) login su passwd chown chgrp arecord df top dmesg env fetch httpd fw ifconfig wg luks tcpdump lspci sensors i2cdetect i2cget i2cset i2cdump mkfs.ext2 mkfs.fat mkfs.exfat mkfs.btrfs fsck.fat fsck.exfat fsck.btrfs btrfs swapon swapoff mt nand

ifeq ($(TEST_IMAGE),1)
TESTS_RIVR_TOOLS := $(ALL_TESTS_RIVR_TOOLS)
# DOS programs for vrtl, which are not in the repository: to /dos of the test image
DOS_DIR ?= DOS
DOS_FILES := $(if $(filter x86 x86_64,$(ARCH)),$(wildcard $(DOS_DIR)/*))
$(DISK_IMG): $(DOS_FILES)
RIVR_POSIX_CASES := $(wildcard rivr/tests/posix/cases.sh)
$(DISK_IMG): $(RIVR_POSIX_CASES)
EXT2_CXX_TOOLS += capturetest swaptest oomtest nettest usertest blkload
else
TESTS_RIVR_TOOLS :=
endif

ifneq ($(filter x86 x86_64,$(ARCH)),)
EXT2_CXX_TOOLS += pmcstat intelwm
EXT2_CXX_TOOLS += pmusnap
EXT2_CXX_TOOLS += acpi cpupower powerstat vrtl
endif
ifneq ($(filter riscv64 aarch64 ppc64 ppc64le,$(ARCH)),)
EXT2_CXX_TOOLS += vrtl
endif
ifeq ($(ARCH),i860)
EXT2_CXX_TOOLS += fptest
endif

EXT2_CXX_TOOLS += trace perf midplay
EXT2_TOOLS := $(if $(RIVR_TARGET),$(RIVR_TOOLS) $(KRNL_RIVR_TOOLS) $(TESTS_RIVR_TOOLS)) $(EXT2_CXX_TOOLS)
ifneq ($(RIVR_SHELL),)
USER_ELFS += $(USER_DIR)/ext2_stat.elf
BOOT_TOOLS := ps top uptime dmesg reboot poweroff login
ifneq ($(filter x86 x86_64,$(ARCH)),)
BOOT_TOOLS += intelwm
endif
ifeq ($(ARCH):$(FULL_BOOT_TOOLS),x86:1)
# These names already have dedicated boot modules or login/sysinfo aliases.
BOOT_TOOLS := $(sort $(BOOT_TOOLS) $(filter-out $(SYSINFO_TOOLS) cat grep head hexdump httpd ls nc passwd sh stat su tail wc,$(EXT2_TOOLS)))
USER_ELFS += $(addprefix $(USER_DIR)/ext2_,$(addsuffix .elf,grep head hexdump nc wc))
BOOT_TOOL_FLAGS += -DKRNL_FULL_BOOT_TOOLS=1
endif
USER_ELFS += $(BOOT_TOOLS:%=$(USER_DIR)/ext2_%.elf) $(USER_DIR)/ext2_sysinfo.elf
BOOT_TOOL_FLAGS += '-DKRNL_BOOT_TOOLS(X)=$(foreach cmd,$(BOOT_TOOLS),X($(subst -,_,$(subst .,_,$(cmd))),$(cmd)))' \
                   '-DKRNL_SYSINFO_TOOLS(X)=$(foreach cmd,$(SYSINFO_TOOLS),X($(cmd)))'
endif

EXT2_BIN_ELFS := $(EXT2_TOOLS:%=$(USER_DIR)/ext2_%.elf) $(if $(filter 1,$(TEST_IMAGE)),$(USER_DIR)/hello_rivr.elf)

BENCH_NAMES := bench_ipc bench_timer bench_vm bench_smp bench_stress bench_fs bench_disk
ifeq ($(ARCH),riscv64)
BENCH_NAMES += bench_rt
USER_ELFS += $(USER_DIR)/bench_rt.elf # in the boot image too, for boards without a disk driver
endif
BENCH_ELFS := $(BENCH_NAMES:%=$(USER_DIR)/%.elf)

.PHONY: all run test test-gl-lists test-glgears clean bench
bench: $(BENCH_ELFS)

ifeq ($(ARCH),x86_64)

ESP_DIR  := $(BUILD_DIR)/esp
TARGET   := $(ESP_DIR)/EFI/BOOT/BOOTX64.EFI

HAL_OBJS := \
	$(BUILD_DIR)/hal/trap.o \
	$(BUILD_DIR)/hal/boot_mods.o \
	$(BUILD_DIR)/hal/hal.o

all: $(TARGET) $(BUILD_DIR)/krnl.bzImage $(BUILD_DIR)/krnl64.elf $(EXT2_BIN_ELFS) $(EXT2_DRV_ELFS)

# OVMF holds BOOTX64.EFI three times while it loads it: modules from 512 KiB on are zstd frames there, the HAL unpacks them
EFI_HAL_OBJS := $(filter-out $(BUILD_DIR)/hal/boot_mods.o,$(HAL_OBJS)) $(BUILD_DIR)/hal/boot_mods_zst.o
BOOT_ZST_DIR := $(BUILD_DIR)/boot-zst

$(TARGET): $(EFI_HAL_OBJS) $(KERN_LIB)
	@mkdir -p $(dir $@)
	$(LLDLINK) /subsystem:efi_application /entry:efi_main /nodefaultlib /opt:ref /out:$@ $(EFI_HAL_OBJS) $(KERN_LIB)

$(BUILD_DIR)/hal/boot_mods_zst.o: $(BUILD_DIR)/hal/boot_mods.o
	@rm -rf $(BOOT_ZST_DIR) && mkdir -p $(BOOT_ZST_DIR)
	@for f in $(USER_DIR)/boot/*.elf; do \
		if [ $$(stat -c %s $$f) -ge 524288 ]; then zstd -q -19 --content-size $$f -o $(BOOT_ZST_DIR)/$${f##*/} || exit 1; fi; \
	done
	$(AS) $(ASFLAGS) $(BOOT_TOOL_FLAGS) $(RIVR_SHELL_FLAGS) $(HAL_PLATFORM_FLAGS) -I$(BOOT_ZST_DIR) -I$(USER_DIR)/boot -I$(USER_DIR) -Iassets -Wa,-I$(BOOT_ZST_DIR) -Wa,-I$(USER_DIR)/boot -Wa,-I$(USER_DIR) -Wa,-Iassets -c hal/common/boot_mods.S -o $@

$(BUILD_DIR)/hal/bzimage_setup.bin: hal/x86/pc-bios/bzimage_setup.S
	@mkdir -p $(dir $@)
	$(AS) --target=i686-unknown-none-elf -march=i686 -ffreestanding -c $< -o $(BUILD_DIR)/hal/bzimage_setup.o
	$(LD) -m elf_i386 --image-base=0x0 --oformat binary -Ttext 0x0 -o $@ $(BUILD_DIR)/hal/bzimage_setup.o

$(BUILD_DIR)/hal/bzimage_entry.o: $(HAL_DIR)/bzimage_entry.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

$(BUILD_DIR)/krnl_bz.pe: $(BUILD_DIR)/hal/bzimage_entry.o $(HAL_OBJS) $(KERN_LIB)
	@mkdir -p $(dir $@)
	$(LLDLINK) /subsystem:native /entry:bzimage_entry_32 /base:0x100000 /fixed:no /nodefaultlib /opt:ref /out:$@ $(BUILD_DIR)/hal/bzimage_entry.o $(HAL_OBJS) $(KERN_LIB)

$(BUILD_DIR)/krnl.bzImage $(BUILD_DIR)/krnl64.elf: $(BUILD_DIR)/hal/bzimage_setup.bin $(BUILD_DIR)/krnl_bz.pe scripts/mk_bzimage64.py
	python3 scripts/mk_bzimage64.py $(BUILD_DIR)/hal/bzimage_setup.bin $(BUILD_DIR)/krnl_bz.pe $(BUILD_DIR)/krnl.bzImage $(BUILD_DIR)/krnl64.elf

run: $(TARGET) $(DISK_IMG)
	$(QEMU) $(QEMUFLAGS) -kernel $(TARGET) -append '$(CMDLINE)'

run-kvm: $(TARGET) $(DISK_IMG)
	$(QEMU) -enable-kvm -cpu host $(QEMUFLAGS) -kernel $(TARGET) -append '$(CMDLINE)'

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

ifneq ($(filter riscv32 mipsel mips,$(ARCH)),)
LDFLAGS  += --defsym=KRNL_BASE=$(KRNL_BASE)
endif
ifeq ($(ARCH),arm)
$(BUILD_DIR)/hal/trap.o: hal/arm/common/trap.S
endif
ifneq ($(filter mipsel mips,$(ARCH)),)
$(BUILD_DIR)/hal/start.o $(BUILD_DIR)/hal/trap.o: $(wildcard hal/mips/common/*.S hal/mips/common/*.h)
endif

ifeq ($(PLATFORM),ci20)
# Legacy U-Boot image for bootm: make ARCH=mipsel PLATFORM=ci20 INTERACTIVE=1 ci20-uimage
$(BUILD_DIR)/mkuimage: $(HAL_DIR)/mkuimage.cc
	@mkdir -p $(dir $@)
	c++ -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/krnl.bin: $(TARGET)
	llvm-objcopy -O binary $< $@

$(BUILD_DIR)/uImage: $(BUILD_DIR)/krnl.bin $(BUILD_DIR)/mkuimage
	$(BUILD_DIR)/mkuimage $< $@ $(KRNL_BASE) 0x$$(llvm-nm $(TARGET) | awk '$$3 == "_start" { print $$1 }')

.PHONY: ci20-uimage
ci20-uimage: $(BUILD_DIR)/uImage
endif

ifeq ($(ARCH),i860)
HAL_OBJS += $(BUILD_DIR)/hal/fpemu.o
endif

ifeq ($(ARCH),riscv64)
LDFLAGS  += --defsym=KRNL_BASE=$(KRNL_BASE)
HAL_OBJS += $(BUILD_DIR)/hal/board.o

$(BUILD_DIR)/hal/board.o: $(BOARD_DIR)/board.cc $(wildcard $(HAL_DIR)/*.h include/hal/*.h include/abi/*.h) $(I2C_PLATFORM_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(I2C_PLATFORM_FLAGS) -c $< -o $@
endif

ifeq ($(ARCH):$(PLATFORM),ppc:mac99)
HAL_OBJS += $(BUILD_DIR)/hal/prom_init.o

# Runs under Open Firmware at the load address: position independent, its GOT moved by start.S, no outside calls
$(BUILD_DIR)/hal/prom_init.o: $(HAL_DIR)/prom_init.cc hal/common/ofw_claim.h hal/common/ofw_fdt.h include/hal/fdt.h include/abi/endian.h
	@mkdir -p $(dir $@)
	$(CXX) $(filter-out -fno-pic -fno-pie,$(CXXFLAGS)) -fPIC -c $< -o $@
	@if llvm-nm -u $@ | grep -q .; then echo "$@ calls outside itself:"; llvm-nm -u $@; rm -f $@; exit 1; fi
	@if llvm-readelf -r $@ | sed -n "/'.rela.got2'/,/^$$/!p" | grep -q R_PPC_ADDR; then echo "$@ has absolute addresses outside .got2:"; llvm-readelf -r $@; rm -f $@; exit 1; fi
endif

ifeq ($(ARCH),ia64)
HAL_OBJS += $(BUILD_DIR)/hal/efi.o

$(BUILD_DIR)/hal/efi.o: $(HAL_DIR)/efi.cc $(wildcard $(HAL_DIR)/*.h include/hal/*.h include/abi/*.h)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@
endif

all: $(TARGET) $(EXT2_BIN_ELFS) $(EXT2_DRV_ELFS)

$(TARGET): $(HAL_OBJS) $(KERN_LIB) $(HAL_DIR)/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(HAL_OBJS) $(KERN_LIB)

ifeq ($(ARCH)-$(PLATFORM),ppc-prep)
$(BUILD_DIR)/mkprep: $(HAL_DIR)/mkprep.c
	@mkdir -p $(dir $@)
	cc -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/krnl.bin: $(TARGET)
	llvm-objcopy -O binary $< $@

$(BUILD_DIR)/krnl.prep: $(BUILD_DIR)/krnl.bin $(BUILD_DIR)/mkprep
	$(BUILD_DIR)/mkprep $< $@
endif

ifeq ($(ARCH),ia64)
$(BUILD_DIR)/krnl.bin: $(TARGET)
	$(OBJCOPY) -O binary $< $@

$(BUILD_DIR)/krnl_efi.elf: $(HAL_OBJS) $(KERN_LIB) $(HAL_DIR)/linker_efi.ld
	$(LD) -T $(HAL_DIR)/linker_efi.ld --gc-sections -nostdlib -o $@ $(HAL_OBJS) $(KERN_LIB)

$(BUILD_DIR)/krnl.efi: $(BUILD_DIR)/krnl_efi.elf scripts/mk_efi_ia64.py
	$(OBJCOPY) -O binary $< $(BUILD_DIR)/krnl_efi.bin
	python3 scripts/mk_efi_ia64.py $< $(BUILD_DIR)/krnl_efi.bin $@
	rm -f $(BUILD_DIR)/krnl_efi.bin
endif

ifeq ($(ARCH),aarch64)
LDFLAGS += --defsym=KRNL_BASE=$(KRNL_BASE)
$(BUILD_DIR)/krnl.bin: $(TARGET) scripts/mk-arm64-image.py
	llvm-objcopy -O binary $< $@.tmp
	python3 scripts/mk-arm64-image.py $@.tmp $@
	rm -f $@.tmp
endif

ifneq ($(SD_IMG),)
# What the firmware of the Raspberry Pi loads from the boot partition
all: $(addprefix $(BUILD_DIR)/,$(PI_IMG))
$(addprefix $(BUILD_DIR)/,$(PI_IMG)): $(BUILD_DIR)/krnl.bin
	cp $< $@

ifeq ($(ARCH),arm)
$(BUILD_DIR)/krnl.bin: $(TARGET)
	llvm-objcopy -O binary $< $@
endif

ifeq ($(ARCH),aarch64)
$(BUILD_DIR)/qemu.dtb: hal/aarch64/raspi/qemu.dts
	@mkdir -p $(dir $@)
	dtc -q -I dts -O dtb -o $@ $<
endif

# QEMU takes only SD cards whose size is a power of two
$(SD_IMG): $(DISK_IMG)
	@mkdir -p $(dir $@)
	cp $< $@
	@size=1048576; while [ $$size -lt $$(stat -c %s $@) ]; do size=$$((size * 2)); done; truncate -s $$size $@
endif

ifeq ($(ARCH)-$(PLATFORM),arm-tegra)
# zImage-compatible raw image (header in start.S); TEGRA_DTB appends a device tree as CONFIG_ARM_APPENDED_DTB does
TEGRA_DTB ?=
all: $(BUILD_DIR)/krnl.zImage $(if $(TEGRA_DTB),$(BUILD_DIR)/krnl-dtb.zImage)
$(BUILD_DIR)/krnl.zImage: $(TARGET)
	llvm-objcopy -O binary $< $@
$(BUILD_DIR)/krnl-dtb.zImage: $(BUILD_DIR)/krnl.zImage $(TEGRA_DTB)
	cat $^ > $@
endif

ifeq ($(ARCH):$(PLATFORM),aarch64:pine-a64-plus)
PINE_UBOOT ?= build/pine-firmware/u-boot
PINE_DTB ?= $(PINE_UBOOT)/arch/arm/dts/sun50i-a64-pine64-plus.dtb
PINE_MKIMAGE ?= $(PINE_UBOOT)/tools/mkimage
PINE_IMAGE := $(BUILD_DIR)/krnl-pine-a64-plus.img

.PHONY: pine-sd
pine-sd: $(PINE_IMAGE)

$(BUILD_DIR)/pine-a64-plus.itb: $(BUILD_DIR)/krnl.bin $(PINE_DTB) hal/aarch64/pine-a64-plus/krnl.its
	cp $(PINE_DTB) $(BUILD_DIR)/sun50i-a64-pine64-plus.dtb
	cp hal/aarch64/pine-a64-plus/krnl.its $(BUILD_DIR)/krnl.its
	$(PINE_MKIMAGE) -f $(BUILD_DIR)/krnl.its $@

$(BUILD_DIR)/boot.scr: hal/aarch64/pine-a64-plus/boot.cmd
	@mkdir -p $(dir $@)
	$(PINE_MKIMAGE) -A arm64 -T script -C none -n 'krnl PINE A64+' -d $< $@

$(PINE_IMAGE): $(BUILD_DIR)/pine-a64-plus.itb $(BUILD_DIR)/boot.scr $(PINE_UBOOT)/u-boot-sunxi-with-spl.bin scripts/mk-pine-sd.py
	python3 scripts/mk-pine-sd.py $(PINE_UBOOT)/u-boot-sunxi-with-spl.bin $(BUILD_DIR)/pine-a64-plus.itb $(BUILD_DIR)/boot.scr $@
endif

ifneq ($(filter mangopi-mq-pro spacemit-k3,$(PLATFORM)),)
all: $(BUILD_DIR)/krnl.bin

$(BUILD_DIR)/krnl.bin: $(TARGET)
	@mkdir -p $(dir $@)
	llvm-objcopy -O binary $< $@
endif

ifeq ($(PLATFORM),visionfive2)
FIT_FDT_LOAD_ADDR ?= 0x46000000
VF2_DTS_DIR := hal/riscv64/visionfive2/dts
VF2_DTS := $(VF2_DTS_DIR)/visionfive2.dts
VF2_DTB := $(BUILD_DIR)/visionfive2.dtb
VF2_DTS_DEPS := $(shell find $(VF2_DTS_DIR) -type f)

all: $(BUILD_DIR)/vf2.itb $(BUILD_DIR)/vf2go.bin

.PHONY: fit
fit: $(BUILD_DIR)/vf2.itb $(BUILD_DIR)/vf2go.bin

$(BUILD_DIR)/krnl.bin: $(TARGET)
	@mkdir -p $(dir $@)
	llvm-objcopy -O binary $< $@

$(VF2_DTB): $(VF2_DTS) $(VF2_DTS_DEPS)
	@mkdir -p $(dir $@)
	clang -E -nostdinc -undef -x assembler-with-cpp -I$(VF2_DTS_DIR) -I$(VF2_DTS_DIR)/include $(VF2_DTS) -o $(BUILD_DIR)/visionfive2.dts
	dtc -I dts -O dtb -o $@ $(BUILD_DIR)/visionfive2.dts

$(BUILD_DIR)/vf2.itb: $(BUILD_DIR)/krnl.bin $(VF2_DTB) scripts/mkfit.py scripts/vf2.its.in
	@mkdir -p $(dir $@)
	FIT_FDT_LOAD_ADDR=$(FIT_FDT_LOAD_ADDR) python3 scripts/mkfit.py $(BUILD_DIR)/krnl.bin $(KRNL_BASE) $(VF2_DTB) $@ $(BUILD_DIR)/vf2.its

# U-Boot `go` trampoline: keeps the DC8200/HDMI scanout alive, sets a0/a1 and
# jumps to the kernel (avoids bootm's device teardown).
GO_ADDR ?= 0x47000000
$(BUILD_DIR)/vf2go.elf: hal/riscv64/visionfive2/go.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $(BUILD_DIR)/vf2go.o
	$(LD) -Ttext=$(GO_ADDR) -e _start -nostdlib -o $@ $(BUILD_DIR)/vf2go.o

$(BUILD_DIR)/vf2go.bin: $(BUILD_DIR)/vf2go.elf
	llvm-objcopy -O binary $< $@
else ifeq ($(PLATFORM),milkv-duos)
FIT_LOAD_ADDR ?= 0x80200000
FIT_FDT_LOAD_ADDR ?= 0x81f00000
DUOS_DTS_DIR := hal/riscv64/milkv-duos/dts
DUOS_DTS := $(DUOS_DTS_DIR)/sg2000-milkv-duo-s.dts
DUOS_DTB := $(BUILD_DIR)/sg2000-milkv-duo-s.dtb
DUOS_DTS_DEPS := $(shell find $(DUOS_DTS_DIR) -type f)
DUOS_ITB := $(BUILD_DIR)/milkv-duos.itb

all: $(DUOS_ITB)

.PHONY: fit
fit: $(DUOS_ITB)

$(BUILD_DIR)/krnl.bin: $(TARGET)
	@mkdir -p $(dir $@)
	llvm-objcopy -O binary $< $@

$(DUOS_DTB): $(DUOS_DTS) $(DUOS_DTS_DEPS)
	@mkdir -p $(dir $@)
	clang -E -nostdinc -undef -x assembler-with-cpp -I$(DUOS_DTS_DIR) -I$(DUOS_DTS_DIR)/include $(DUOS_DTS) -o $(BUILD_DIR)/sg2000-milkv-duo-s.dts
	dtc -I dts -O dtb -o $@ $(BUILD_DIR)/sg2000-milkv-duo-s.dts

$(DUOS_ITB): $(BUILD_DIR)/krnl.bin $(DUOS_DTB) scripts/mkfit.py scripts/milkv-duos.its.in
	@mkdir -p $(dir $@)
	FIT_TEMPLATE=$(CURDIR)/scripts/milkv-duos.its.in FIT_FDT_LOAD_ADDR=$(FIT_FDT_LOAD_ADDR) python3 scripts/mkfit.py $(BUILD_DIR)/krnl.bin $(FIT_LOAD_ADDR) $(DUOS_DTB) $@ $(BUILD_DIR)/milkv-duos.its
endif

ifeq ($(ARCH),x86)
all: $(BUILD_DIR)/krnl.bzImage

$(BUILD_DIR)/hal/bzimage_setup.bin: $(HAL_DIR)/bzimage_setup.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $(BUILD_DIR)/hal/bzimage_setup.o
	$(LD) -m elf_i386 --image-base=0x0 --oformat binary -Ttext 0x0 -o $@ $(BUILD_DIR)/hal/bzimage_setup.o

$(BUILD_DIR)/krnl.bzImage: $(BUILD_DIR)/hal/bzimage_setup.bin $(TARGET) scripts/mk_bzimage32.py
	llvm-objcopy -O binary $(TARGET) $(BUILD_DIR)/krnl.bin
	python3 scripts/mk_bzimage32.py $(BUILD_DIR)/hal/bzimage_setup.bin $(BUILD_DIR)/krnl.bin $(TARGET) $@
endif

ifeq ($(ARCH),i860)
# The ROM monitor loads the boot block from LBA 0 of a SCSI disk. It shares the sector with the partition table
# of the disk image; the kernel follows the ext2 partition.
LDFLAGS += --defsym=KRNL_BASE=$(KRNL_BASE)
I860_KERNEL_LBA = $$((2048 + 2048 * $(EXT2_SIZE_MIB)))
all: $(BUILD_DIR)/bootdisk.img

$(BUILD_DIR)/krnl.bin: $(TARGET)
	$(OBJCOPY) -O binary $< $@

$(BUILD_DIR)/bootblock.bin: $(HAL_DIR)/boot/bootblock.S $(BUILD_DIR)/krnl.bin
	$(AS) $(ASFLAGS) -DKERNEL_LBA=$(I860_KERNEL_LBA) -DKERNEL_SECTORS=$$(( ($$(stat -c %s $(BUILD_DIR)/krnl.bin) + 511) / 512 )) \
		-DKERNEL_LOAD=$(KRNL_BASE) -DKERNEL_ENTRY=$(KRNL_BASE) -c $< -o $(BUILD_DIR)/bootblock.o
	$(LD) -N -Ttext 0xffff8000 -e _start -o $(BUILD_DIR)/bootblock.elf $(BUILD_DIR)/bootblock.o
	$(OBJCOPY) -O binary $(BUILD_DIR)/bootblock.elf $@
	@test $$(stat -c %s $@) -le 446 || { echo "$@ exceeds the 446 bytes in front of the partition table"; false; }

run: $(BUILD_DIR)/bootdisk.img

$(BUILD_DIR)/bootdisk.img: $(BUILD_DIR)/bootblock.bin $(BUILD_DIR)/krnl.bin $(DISK_IMG)
	cp $(DISK_IMG) $@
	dd if=$(BUILD_DIR)/bootblock.bin of=$@ bs=1 conv=notrunc status=none
	dd if=$(BUILD_DIR)/krnl.bin of=$@ bs=512 seek=$(I860_KERNEL_LBA) conv=sync,notrunc status=none
	truncate -s %1M $@
endif

ifeq ($(ARCH):$(PLATFORM),m68k:x68030)
$(BUILD_DIR)/krnl.bin: $(TARGET)
	$(OBJCOPY) -O binary $< $@
endif

ifeq ($(ARCH):$(PLATFORM),m68k:next)
all: $(BUILD_DIR)/nextboot $(BUILD_DIR)/next-disk.img

$(BUILD_DIR)/mkaout: hal/m68k/next/boot/mkaout.c
	@mkdir -p $(dir $@)
	cc -O2 -Wall -Wextra -o $@ $<

$(BUILD_DIR)/mkbootdisk: hal/m68k/next/boot/mkbootdisk.c
	@mkdir -p $(dir $@)
	cc -O2 -Wall -Wextra -o $@ $<

$(BUILD_DIR)/krnl.bin: $(TARGET)
	$(OBJCOPY) -O binary $< $@

$(BUILD_DIR)/nextboot: $(BUILD_DIR)/krnl.bin $(BUILD_DIR)/mkaout
	$(BUILD_DIR)/mkaout $(BUILD_DIR)/krnl.bin 0x04010000 $@

$(BUILD_DIR)/next-disk.img: $(BUILD_DIR)/nextboot $(BUILD_DIR)/mkbootdisk
	truncate -s 32M $@
	$(BUILD_DIR)/mkbootdisk $@ $(BUILD_DIR)/nextboot
endif

# The stub in EL2 and the kernel share the layout of what they switch
HAL_EL2_DEPS := $(if $(filter aarch64,$(ARCH)),hal/common/arm_el2.h include/hw/arm_el2.h)

$(BUILD_DIR)/hal/start.o: $(HAL_DIR)/start.S $(HAL_EL2_DEPS)
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $(HAL_PLATFORM_FLAGS) -c $< -o $@

run: $(TARGET) $(if $(filter ia64,$(ARCH)),$(BUILD_DIR)/krnl.bin) $(if $(SD_IMG),$(BUILD_DIR)/$(firstword $(PI_IMG)) $(SD_IMG) $(RASPI_DTB)) $(DISK_IMG)
ifeq ($(ARCH),i860)
	I860_MAME=$(I860_MAME) scripts/mame-i860.sh $(BUILD_DIR)/bootdisk.img $(BUILD_DIR)/console.log; cat $(BUILD_DIR)/console.log
else ifeq ($(ARCH),mips64)
	$(GXEMUL) $(GXEMULFLAGS) $(TARGET)
else ifeq ($(ARCH),ia64)
	$(QEMU) $(QEMUFLAGS) -bios $(BUILD_DIR)/krnl.bin
else ifeq ($(PLATFORM),mangopi-mq-pro)
	@echo "Allwinner D1 / MangoPi MQ-Pro image: $(BUILD_DIR)/krnl.bin (load at $(KRNL_BASE))"
	@echo "Boot from U-Boot via OpenSBI with the board's sun20i-d1-mangopi-mq-pro.dtb."
	@exit 1
else ifeq ($(PLATFORM),spacemit-k3)
	@echo "SpacemiT K3 image: $(BUILD_DIR)/krnl.bin (load at $(KRNL_BASE))"
	@echo "Boot from U-Boot via OpenSBI with k3-deepcomputing-fml13v05.dtb / k3-pico-itx.dtb."
	@exit 1
else ifeq ($(PLATFORM),visionfive2)
	@echo "VisionFive 2 FIT image: $(BUILD_DIR)/vf2.itb"
	@echo "Copy vf2.itb to the board boot medium and boot it from U-Boot (e.g. bootm)."
	@exit 1
else ifeq ($(ARCH):$(PLATFORM),aarch64:pine-a64-plus)
	@echo "Use make ARCH=aarch64 PLATFORM=pine-a64-plus INTERACTIVE=1 pine-sd"
	@exit 1
else ifeq ($(PLATFORM),milkv-duos)
	@echo "Milk-V Duo S FIT image: $(BUILD_DIR)/milkv-duos.itb"
	@echo "Copy milkv-duos.itb to the boot FAT partition and load it from U-Boot (bootm)."
	@exit 1
else ifeq ($(PLATFORM),raspi5)
	@echo "QEMU has no Raspberry Pi 5: copy $(BUILD_DIR)/kernel8.img to the boot partition of its SD card"; exit 1
else ifneq ($(SD_IMG),)
	$(QEMU) $(QEMUFLAGS) -kernel $(BUILD_DIR)/$(firstword $(PI_IMG)) -append '$(CMDLINE)'
else
	$(QEMU) $(QEMUFLAGS) -kernel $(TARGET) -append '$(CMDLINE)'
endif

endif

# Keep upstream tcpdump optional. Only this disk adds the external ports.
TCPDUMP_DISK := build/$(ARCH)/tcpdump.img
TCPDUMP_PORT := ports/build/$(ARCH)/tcpdump/tcpdump
.PHONY: tcpdump-image
tcpdump-image:
	$(MAKE) -C ports ARCH=$(ARCH) tcpdump
	$(MAKE) --no-print-directory ARCH=$(ARCH) DISK_IMG=$(TCPDUMP_DISK) $(TARGET) $(TCPDUMP_DISK) \
		$(if $(filter x86_64,$(ARCH)),$(BUILD_DIR)/krnl.bzImage)

ifeq ($(DISK_IMG),$(TCPDUMP_DISK))
$(DISK_IMG): $(TCPDUMP_PORT)
endif

IMAGE_DIR := build/$(ARCH)/image
EXT2_SIZE_MIB := 32
ifneq ($(ARCH),sparc64)
EXT2_SHARED_LIBS := build/$(ARCH)/libc.so build/$(ARCH)/libGL.so build/$(ARCH)/libSDL.so build/$(ARCH)/libsndsynth.so
ifeq ($(TEST_IMAGE),1)
EXT2_SHARED_LIBS += build/$(ARCH)/libfoo.so build/$(ARCH)/libbar.so
EXT2_DYN_BINS := $(USER_DIR)/dltest.elf
else
EXT2_DYN_BINS :=
endif
else
EXT2_SHARED_LIBS :=
EXT2_DYN_BINS :=
endif
# BCM5709 copper runtime firmware. Keep the notice beside the unmodified images.
BNX2_FILES := $(addprefix lib/firmware/bnx2/,LICENSE bnx2-mips-09-6.2.1b.fw bnx2-rv2p-09-6.0.17.fw bnx2-rv2p-09ax-6.0.17.fw)
$(DISK_IMG): Makefile $(BNX2_FILES) $(EXT2_BIN_ELFS) $(EXT2_SRV_ELFS) $(EXT2_DRV_ELFS) $(BENCH_ELFS) $(EXT2_SHARED_LIBS) $(EXT2_DYN_BINS) $(if $(RIVR_TARGET),$(USER_DIR)/rivr_native.elf)
	@rm -rf $@ $(IMAGE_DIR)/ext2root $(IMAGE_DIR)/ext2.img
	@mkdir -p $(dir $@) $(IMAGE_DIR)/ext2root/etc $(IMAGE_DIR)/ext2root/tmp $(IMAGE_DIR)/ext2root/bin $(IMAGE_DIR)/ext2root/drv $(IMAGE_DIR)/ext2root/lib $(IMAGE_DIR)/ext2root/var/log $(IMAGE_DIR)/ext2root/var/tmp $(IMAGE_DIR)/ext2root/dev $(IMAGE_DIR)/ext2root/proc $(IMAGE_DIR)/ext2root/boot $(IMAGE_DIR)/ext2root/srv $(IMAGE_DIR)/ext2root/mnt
	@truncate -s $$((1 + $(EXT2_SIZE_MIB)))M $@
	@printf 'Welcome to krnl planB ext2!\n' > $(IMAGE_DIR)/ext2root/etc/motd
	@printf 'krnl\n' > $(IMAGE_DIR)/ext2root/etc/hostname
ifeq ($(TEST_IMAGE),1)
	@printf 'hello from real Linux ext2!' > $(IMAGE_DIR)/ext2root/etc/hello.txt
	@seq 1 100000 > $(IMAGE_DIR)/ext2root/etc/seq.txt
ifneq ($(RIVR_POSIX_CASES),)
	@cp $(RIVR_POSIX_CASES) $(IMAGE_DIR)/ext2root/etc/posix.sh
endif
endif
	@printf '# krnl ext2 rc (httpd_port=8082)\nexport HOSTNAME=krnl\nexport HTTPD_PORT=8082\n' > $(IMAGE_DIR)/ext2root/etc/rc
	@set -e; for tool in $(EXT2_TOOLS); do \
		cp $(USER_DIR)/ext2_$$tool.elf $(IMAGE_DIR)/ext2root/bin/$$tool; \
		chmod 755 $(IMAGE_DIR)/ext2root/bin/$$tool; \
	done
ifeq ($(DISK_IMG),$(TCPDUMP_DISK))
	@mv $(IMAGE_DIR)/ext2root/bin/tcpdump $(IMAGE_DIR)/ext2root/bin/tcpdump-lite
	@cp $(TCPDUMP_PORT) $(IMAGE_DIR)/ext2root/bin/tcpdump
endif
ifeq ($(TEST_IMAGE),1)
	@cp $(USER_DIR)/hello_rivr.elf $(IMAGE_DIR)/ext2root/bin/hello_rivr
	@if [ -n "$(DOS_FILES)" ]; then mkdir -p $(IMAGE_DIR)/ext2root/dos; cp $(DOS_FILES) $(IMAGE_DIR)/ext2root/dos/; fi
endif
	@if [ -n "$(RIVR_TARGET)" ] && [ -f $(USER_DIR)/rivr_native.elf ]; then \
		$(BOOT_STRIP) -o $(IMAGE_DIR)/ext2root/bin/rivr $(USER_DIR)/rivr_native.elf; \
		chmod 755 $(IMAGE_DIR)/ext2root/bin/rivr; \
		mkdir -p $(IMAGE_DIR)/ext2root/lib/rivr $(IMAGE_DIR)/ext2root/usr/include; \
		cp rivr/lib/std.rv rivr/lib/math.rv rivr/lib/utf8.rv $(IMAGE_DIR)/ext2root/lib/rivr/; \
		cp -r rivr/lib/std rivr/lib/krnl rivr/lib/sys rivr/lib/c $(IMAGE_DIR)/ext2root/lib/rivr/; \
		cp -r include/libc/. $(IMAGE_DIR)/ext2root/usr/include/; \
	fi
	@set -e; for b in $(BENCH_NAMES); do \
		cp $(USER_DIR)/$$b.elf $(IMAGE_DIR)/ext2root/bin/$$b; \
		chmod 755 $(IMAGE_DIR)/ext2root/bin/$$b; \
	done
	@set -e; for lib in $(EXT2_SHARED_LIBS); do \
		$(BOOT_STRIP) -o $(IMAGE_DIR)/ext2root/lib/$$(basename $$lib) $$lib; \
		chmod 755 $(IMAGE_DIR)/ext2root/lib/$$(basename $$lib); \
	done
	@if [ -n "$(EXT2_DYN_BINS)" ]; then \
		$(BOOT_STRIP) -o $(IMAGE_DIR)/ext2root/bin/dltest $(USER_DIR)/dltest.elf; \
		chmod 755 $(IMAGE_DIR)/ext2root/bin/dltest; \
	fi
	@set -e; for srv in $(EXT2_SRV_ELFS); do \
		$(BOOT_STRIP) -o $(IMAGE_DIR)/ext2root/bin/$$(basename $$srv .elf) $$srv; \
		chmod 755 $(IMAGE_DIR)/ext2root/bin/$$(basename $$srv .elf); \
	done
	@cp $(USER_DIR)/e1000-drv.elf $(IMAGE_DIR)/ext2root/drv/e1000-drv
	@cp $(USER_DIR)/virtio-net-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-net-drv
	@set -e; for d in $(USB_NET_DRVS); do cp $(USER_DIR)/$$d-drv.elf $(IMAGE_DIR)/ext2root/drv/$$d-drv; done
	@cp $(USER_DIR)/virtio-blk-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-blk-drv
	@cp $(USER_DIR)/ahci-drv.elf $(IMAGE_DIR)/ext2root/drv/ahci-drv
	@cp $(USER_DIR)/nvme-drv.elf $(IMAGE_DIR)/ext2root/drv/nvme-drv
	@cp $(USER_DIR)/virtio-input-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-input-drv
	@cp $(USER_DIR)/bochs-vbe-drv.elf $(IMAGE_DIR)/ext2root/drv/bochs-vbe-drv
	@cp $(USER_DIR)/virtio-gpu-drv.elf $(IMAGE_DIR)/ext2root/drv/virtio-gpu-drv
	@set -e; for d in $(HWMON_CPU_DRVS) $(ACPI_DRVS) $(ISA_DRVS) $(APPLE_SMC_DRVS) $(BCM_DRVS); do cp $(USER_DIR)/$$d.elf $(IMAGE_DIR)/ext2root/drv/$$d; done
	@cp assets/console8x16.psf $(IMAGE_DIR)/ext2root/etc/console8x16.psf
	@mkdir -p $(IMAGE_DIR)/ext2root/lib/firmware/bnx2
	@cp $(BNX2_FILES) $(IMAGE_DIR)/ext2root/lib/firmware/bnx2/
	@/sbin/mke2fs -q -t ext2 -b 4096 -O none,filetype -F -d $(IMAGE_DIR)/ext2root $(IMAGE_DIR)/ext2.img $(EXT2_SIZE_MIB)M
	@dd if=$(IMAGE_DIR)/ext2.img of=$@ bs=512 seek=2048 conv=notrunc status=none
	@python3 -c 'import struct; f=open("$@","r+b"); f.seek(446); p2=struct.pack("<BBBBBBBBII",0,0,0,0,0x83,0,0,0,2048,2048 * $(EXT2_SIZE_MIB)); f.write(bytes(16)+p2+bytes(32)+b"\x55\xaa"); f.close()'

# USB stick for a PC BIOS with GRUB, kernel and programs: make ARCH=x86 INTERACTIVE=1 GUI=1 usb-image [NETWORK=file] [USB_MIB=n] [DOS_DIRS="dir ..."]
USB_MIB ?= 256
ifeq ($(ARCH),x86)
.PHONY: usb-image
usb-image: build/x86/usb.img
build/x86/usb.img: $(TARGET) $(DISK_IMG) scripts/mk-usb-image.sh $(NETWORK) FORCE
	@llvm-strip --strip-debug -o build/x86/krnl-usb.elf $(TARGET)
	@scripts/mk-usb-image.sh build/x86/krnl-usb.elf $(IMAGE_DIR)/ext2root $@ $(USB_MIB) "$(NETWORK)" $(DOS_DIRS)
endif

LIBUSR_OBJS := \
	$(USER_DIR)/libusr_mem.o \
	$(USER_DIR)/libusr_alloc.o \
	$(USER_DIR)/libusr_context.o

$(LIBC_LIB): $(USER_DIR)/libusr_context.o

$(USER_DIR)/libusr_context.o: user/libusr/context.S
	@mkdir -p $(dir $@)
	$(CXX) $(if $(filter ia64 alpha hppa m68k i860,$(ARCH)),,--target=$(USER_TRIPLE)) $(USER_AFLAGS) -c $< -o $@

ifeq ($(ARCH),alpha)
LIBUSR_OBJS += $(USER_DIR)/libusr_div_alpha.o
$(LIBC_LIB): $(USER_DIR)/libusr_div_alpha.o
KERN_OBJS += $(KERN_DIR)/div_alpha.o

$(USER_DIR)/libusr_div_alpha.o: user/libusr/div_alpha.S
	@mkdir -p $(dir $@)
	$(AS) $(USER_AFLAGS) -c $< -o $@

$(KERN_DIR)/div_alpha.o: user/libusr/div_alpha.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),hppa)
LIBUSR_OBJS += $(USER_DIR)/libusr_milli_hppa.o $(USER_DIR)/libusr_hppa_atomic.o
$(LIBC_LIB): $(USER_DIR)/libusr_milli_hppa.o $(USER_DIR)/libusr_hppa_atomic.o
KERN_OBJS += $(KERN_DIR)/milli_hppa.o $(KERN_DIR)/hppa_atomic.o

$(USER_DIR)/libusr_milli_hppa.o:
	@mkdir -p $(dir $@) $(USER_DIR)/milli_tmp
	cd $(USER_DIR)/milli_tmp && $(AR) x $(HPPA_LIBGCC) _divI.o _divU.o _remI.o _remU.o _div_const.o _mulI.o _dyncall.o && $(LD) -r -o ../libusr_milli_hppa.o _divI.o _divU.o _remI.o _remU.o _div_const.o _mulI.o _dyncall.o

$(KERN_DIR)/milli_hppa.o: $(USER_DIR)/libusr_milli_hppa.o
	@mkdir -p $(dir $@)
	cp $< $@

$(USER_DIR)/libusr_hppa_atomic.o: user/libusr/hppa_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(KERN_DIR)/hppa_atomic.o: user/libusr/hppa_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),m68k)
LIBUSR_OBJS += $(USER_DIR)/libusr_m68k_atomic.o $(USER_DIR)/libusr_m68k_fp.o
$(LIBC_LIB): $(USER_DIR)/libusr_m68k_atomic.o $(USER_DIR)/libusr_m68k_fp.o
KERN_OBJS += $(KERN_DIR)/m68k_atomic.o

$(USER_DIR)/libusr_m68k_fp.o:
	@mkdir -p $(dir $@) $(USER_DIR)/m68k_fp_tmp
	cd $(USER_DIR)/m68k_fp_tmp && $(AR) x $(M68K_LIBGCC) _double.o _float.o _floatex.o fpgnulib.o xfgnulib.o _eqdf2.o _nedf2.o _gtdf2.o _gedf2.o _ltdf2.o _ledf2.o _eqsf2.o _nesf2.o _gtsf2.o _gesf2.o _ltsf2.o _lesf2.o _fixunssfsi.o _fixunsdfsi.o _fixsfdi.o _fixdfdi.o _fixunssfdi.o _fixunsdfdi.o _floatdisf.o _floatdidf.o _floatundisf.o _floatundidf.o _powisf2.o _powidf2.o && $(LD) -r -o ../libusr_m68k_fp.o *.o

$(USER_DIR)/libusr_m68k_atomic.o: user/libusr/m68k_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(KERN_DIR)/m68k_atomic.o: user/libusr/m68k_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),i860)
# What the compiler calls for: the i860 has no integer divide, and 64 bit arithmetic runs in the FP unit.
# Not the unwinder and the other parts of libgcc that need a hosted libc.
I860_GCC_OBJS := $(addprefix $(USER_DIR)/i860_gcc/,$(filter-out unwind-% emutls.o _eprintf.o enable-execute-stack.o hardcfr.o strub.o __main.o _ctors.o _trampoline.o _clear_cache.o,$(shell $(AR) t $(I860_LIBGCC))))
LIBUSR_OBJS += $(USER_DIR)/libusr_i860_atomic.o $(I860_GCC_OBJS)
$(LIBC_LIB): $(USER_DIR)/libusr_i860_atomic.o $(I860_GCC_OBJS)
KERN_OBJS += $(KERN_DIR)/i860_atomic.o $(I860_GCC_OBJS)
$(BUILD_DIR)/hal/fpemu.o: $(HAL_DIR)/fpemu.cc $(HAL_DIR)/frame.h $(HAL_DIR)/i860.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(I860_GCC_OBJS) &: $(I860_LIBGCC)
	@mkdir -p $(USER_DIR)/i860_gcc
	cd $(USER_DIR)/i860_gcc && $(AR) x $(I860_LIBGCC) $(notdir $(I860_GCC_OBJS)) && touch $(notdir $(I860_GCC_OBJS))

$(USER_DIR)/libusr_i860_atomic.o: user/libusr/i860_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(KERN_DIR)/i860_atomic.o: user/libusr/i860_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@
endif

ifneq ($(filter x86 ppc arm sparc ia64 hppa m68k riscv32 mipsel mips,$(ARCH)),)
LIBUSR_OBJS += $(USER_DIR)/libusr_div64.o
$(LIBC_LIB): $(USER_DIR)/libusr_div64.o

$(USER_DIR)/libusr_div64.o: user/libusr/div64.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),arm)
LIBUSR_OBJS += $(USER_DIR)/libusr_arm_aeabi.o
$(LIBC_LIB): $(USER_DIR)/libusr_arm_aeabi.o

$(USER_DIR)/libusr_arm_aeabi.o: user/libusr/arm_aeabi.S
	@mkdir -p $(dir $@)
	$(CXX) $(if $(filter ia64,$(ARCH)),,--target=$(USER_TRIPLE)) $(USER_AFLAGS) -c $< -o $@
endif

ifneq ($(filter ppc arm sparc riscv32 mipsel mips,$(ARCH)),)
LIBUSR_OBJS += $(USER_DIR)/libusr_ppc_float.o
$(LIBC_LIB): $(USER_DIR)/libusr_ppc_float.o

$(USER_DIR)/libusr_ppc_float.o: user/libusr/ppc_float.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),alpha)
LIBC_PIC_OBJS += $(USER_DIR)/libusr_div_alpha.o
endif
ifeq ($(ARCH),hppa)
LIBC_PIC_OBJS += $(USER_DIR)/libusr_milli_hppa.o $(PIC_DIR)/libusr_hppa_atomic.o
$(PIC_DIR)/libusr_hppa_atomic.o: user/libusr/hppa_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@
endif
ifeq ($(ARCH),m68k)
LIBC_PIC_OBJS += $(USER_DIR)/libusr_m68k_fp.o $(PIC_DIR)/libusr_m68k_atomic.o
$(PIC_DIR)/libusr_m68k_atomic.o: user/libusr/m68k_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@
endif
ifeq ($(ARCH),sparc64)
LIBUSR_OBJS += $(USER_DIR)/libusr_sparc64_bits.o
$(LIBC_LIB): $(USER_DIR)/libusr_sparc64_bits.o

$(USER_DIR)/libusr_sparc64_bits.o: user/libusr/sparc64_bits.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),ia64)
LIBUSR_OBJS += $(USER_DIR)/crt0_ia64.o
$(LIBC_LIB): $(USER_DIR)/crt0_ia64.o

$(USER_DIR)/crt0_ia64.o: user/libusr/crt0_ia64.S
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@
endif

ifeq ($(ARCH),sparc)
LIBUSR_OBJS += $(USER_DIR)/libusr_sparc32_atomic.o
$(LIBC_LIB): $(USER_DIR)/libusr_sparc32_atomic.o

$(USER_DIR)/libusr_sparc32_atomic.o: user/libusr/sparc32_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@
endif

$(USER_DIR)/libusr_mem.o: user/libusr/mem.cc user/common/memops.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

HW_HDRS := $(wildcard include/hw/*.h)
ABI_HDRS := $(wildcard include/abi/*.h include/usr/*.h) user/common/read_all.h user/common/cmdline.h
LIBC_HDRS := $(wildcard include/libc/*.h include/libc/*/*.h)

$(USER_DIR)/libusr_alloc.o: user/libusr/alloc.cc user/common/tlsf.h user/common/session.h include/libc/setjmp.h include/usr/usr.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_LIB): $(LIBUSR_OBJS)
	rm -f $@ && $(AR) rcs $@ $(LIBUSR_OBJS)

DBG_LIB := build/$(ARCH)/libdbg.a

$(USER_DIR)/libdbg.o: user/libdbg/dbg.cc user/libdbg/dbg.h user/libdbg/insn.h user/common/vec.h user/common/ring_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_DIR)/libdbg_symbols.o: user/libdbg/symbols.cc user/libdbg/symbols.h user/common/vec.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(DBG_LIB): $(USER_DIR)/libdbg.o $(USER_DIR)/libdbg_symbols.o
	rm -f $@ && $(AR) rcs $@ $^

$(USER_DIR)/libc.o: user/libc/libc.cc include/libc/sys/uio.h include/libc/sys/types.h include/libc/limits.h user/common/session.h include/libc/setjmp.h user/common/env_text.h user/common/file_position.h user/common/memops.h user/common/tlsf.h user/libc/fltconv.h user/libc/internal.h user/libc/lock.h include/libc/unistd.h include/libc/fcntl.h include/libc/sys/wait.h include/libc/string.h include/libc/stdlib.h include/libc/stdio.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_fltconv.o: user/libc/fltconv.cc user/libc/fltconv.h include/libc/stdlib.h include/libc/string.h include/libc/math.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_stdlib_ext.o: user/libc/stdlib_ext.cc user/libc/fltconv.h user/libc/internal.h user/libc/lock.h include/libc/stdlib.h include/libc/inttypes.h include/libc/stdio.h include/libc/errno.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_wchar.o: user/libc/wchar.cc include/abi/utf8.h include/abi/utf8_width.h include/libc/wchar.h include/libc/stdlib.h include/libc/errno.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_math.o: user/libc/math.cc include/libc/math.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_math_c99.o: user/libc/math_c99.cc include/libc/math.h include/libc/fenv.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_fenv.o: user/libc/fenv.cc include/libc/fenv.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_softquad.o: user/libc/softquad.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_scanf.o: user/libc/scanf.cc user/libc/fltconv.h include/libc/stdio.h include/libc/stdlib.h include/libc/inttypes.h include/libc/ctype.h include/libc/string.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_posix.o: user/libc/posix_ext.cc user/common/ipv6.h user/libc/internal.h user/libc/lock.h include/libc/errno.h include/libc/stdlib.h include/libc/string.h include/libc/time.h include/libc/sys/time.h include/libc/sys/socket.h include/libc/netinet/in.h include/libc/arpa/inet.h include/libc/netdb.h include/libc/termios.h include/libc/sys/ioctl.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_calendar.o: user/libc/calendar.cc include/libc/time.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_socket.o: user/libc/socket.cc user/libc/internal.h user/libc/lock.h include/libc/sys/socket.h include/libc/netinet/in.h include/libc/net/if.h include/libc/ifaddrs.h include/libc/poll.h user/common/ring_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_pthread.o: user/libc/pthread.cc user/libc/internal.h user/libc/lock.h include/libc/pthread.h include/libc/semaphore.h include/libc/sched.h include/libc/time.h include/libc/errno.h user/common/ring_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_posix_std.o: user/libc/posix_std.cc include/libc/stdio.h include/libc/stdlib.h include/libc/string.h include/libc/strings.h include/libc/unistd.h include/libc/time.h include/libc/getopt.h include/libc/libgen.h include/libc/dlfcn.h include/libc/sys/wait.h include/libc/sys/resource.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/libc_crt1.o: user/libc/crt1.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(LIBC_LIB): $(USER_DIR)/libc_crt1.o $(USER_DIR)/libc.o $(USER_DIR)/libc_fltconv.o $(USER_DIR)/libc_stdlib_ext.o $(USER_DIR)/libc_wchar.o $(USER_DIR)/libc_math.o $(USER_DIR)/libc_math_c99.o $(USER_DIR)/libc_fenv.o $(USER_DIR)/libc_softquad.o $(USER_DIR)/libc_scanf.o $(USER_DIR)/libc_posix.o $(USER_DIR)/libc_calendar.o $(USER_DIR)/libc_socket.o $(USER_DIR)/libc_posix_std.o $(USER_DIR)/libc_pthread.o
	rm -f $@ && $(AR) rcs $@ $^

LIBCXX_HEADERS := $(wildcard include/c++/*)
LIBCXX_CXXFLAGS := $(USER_CXXFLAGS) -Iinclude/c++ -Iinclude/libc

$(USER_DIR)/libcxx_new.o: user/libcxx/new.cc $(LIBCXX_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(LIBCXX_CXXFLAGS) -c $< -o $@

$(USER_DIR)/libcxx_cxa_abi.o: user/libcxx/cxa_abi.cc user/libc/lock.h $(LIBCXX_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(LIBCXX_CXXFLAGS) -c $< -o $@

$(USER_DIR)/libcxx_stdexcept.o: user/libcxx/stdexcept.cc $(LIBCXX_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(LIBCXX_CXXFLAGS) -c $< -o $@

$(USER_DIR)/libcxx_iostream.o: user/libcxx/iostream.cc $(LIBCXX_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(LIBCXX_CXXFLAGS) -c $< -o $@

$(LIBCXX_LIB): $(USER_DIR)/libcxx_new.o $(USER_DIR)/libcxx_cxa_abi.o $(USER_DIR)/libcxx_stdexcept.o $(USER_DIR)/libcxx_iostream.o
	rm -f $@ && $(AR) rcs $@ $^

# Core system servers (srv/), block subsystem (blk/), and networking subsystem (net/).
SERIAL_DRVS := ns-16550 arm-pl011 zilog-z8530 apple-s5l
SERIAL_DRV_H := serial/drivers/serial_drv.h user/common/mem.h user/common/vec.h
SERIAL_DRV_OBJS := $(USER_DIR)/serial_probe.o $(SERIAL_DRVS:%=$(USER_DIR)/serial_%.o)

$(SERIAL_DRVS:%=$(USER_DIR)/serial_%.o): $(USER_DIR)/serial_%.o: serial/drivers/%/driver.cc $(SERIAL_DRV_H) $(HW_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iserial -c $< -o $@

$(USER_DIR)/serial_probe.o: serial/drivers/probe.cc $(SERIAL_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iserial -c $< -o $@

$(USER_DIR)/cons-srv.elf: srv/cons-srv/main.cc $(SERIAL_DRV_OBJS) $(SERIAL_DRV_H) user/common/open_files.h include/abi/tty.h user/common/memops.h user/common/ring_client.h user/common/ready_files.h user/common/shm_map.h user/common/terminal_input.h $(ABI_HDRS) gpu/core/vec.h user/common/vec.h gpu/core/mem.h user/common/mem.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iserial -c srv/cons-srv/main.cc -o $(USER_DIR)/cons-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/cons-srv.o $(SERIAL_DRV_OBJS) $(USER_LIB)

$(USER_DIR)/parport-drv.elf: srv/parport-drv/main.cc srv/parport-drv/parport.h include/abi/modinfo.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c srv/parport-drv/main.cc -o $(USER_DIR)/parport-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/parport-drv.o $(USER_LIB)

# Class drivers reach their devices through the USB service
USB_CLIENT_OBJS := $(USER_DIR)/usb_client.o $(USER_DIR)/usb_desc.o $(USER_DIR)/usb_pipe.o
USB_SRV_OBJS := $(USER_DIR)/usb_srv.o $(USER_DIR)/usb_bus.o $(USER_DIR)/usb_pipe.o \
	$(USER_DIR)/usb_ohci.o $(USER_DIR)/usb_uhci.o $(USER_DIR)/usb_ehci.o $(USER_DIR)/usb_xhci.o $(USER_DIR)/usb_dwc2.o $(USER_DIR)/usb_dwc3.o
USB_HDRS := user/common/klog.h user/common/usb_boards.h usb/core/usb.h usb/core/usb_client.h usb/usb-srv/bus.h $(ABI_HDRS) \
	user/common/vec.h user/common/mem.h user/common/pci_client.h user/common/ring_client.h user/common/shm_map.h
PCI_CLIENT_H := user/common/pci_client.h user/common/klog.h user/common/ring_client.h
BLK_DRV_H := blk/drivers/blk_drv.h $(PCI_CLIENT_H)
NAND_H := blk/nand/nand.h user/common/vec.h $(ABI_HDRS)
HID_DRV_H := $(HW_HDRS) hid/drivers/hid_drv.h $(PCI_CLIENT_H)
SND_DRV_H := snd/drivers/snd_drv.h user/common/pcm_convert.h user/common/pcm_position.h $(PCI_CLIENT_H)
FW_OHCI_H := firewire/ohci/ohci.h $(PCI_CLIENT_H)

BLK_DRV_OBJS := \
	$(USER_DIR)/blk_probe.o \
	$(USER_DIR)/blk_ipc.o \
	$(USER_DIR)/blk_virtio.o \
	$(USER_DIR)/blk_ahci.o \
	$(USER_DIR)/blk_nvme.o \
	$(USER_DIR)/blk_apple_ans.o \
	$(USER_DIR)/blk_sunxi_mmc.o \
	$(USER_DIR)/blk_sdhci.o \
	$(USER_DIR)/blk_dw_mmc.o \
	$(USER_DIR)/blk_ingenic_mmc.o \
	$(USER_DIR)/blk_bcm_sdhost.o \
	$(USER_DIR)/blk_ingenic_nand.o \
	$(USER_DIR)/blk_nand.o \
	$(USER_DIR)/blk_nand_id.o \
	$(USER_DIR)/blk_nand_disk.o \
	$(USER_DIR)/blk_ciss.o \
	$(USER_DIR)/blk_pata.o \
	$(USER_DIR)/blk_f108_ata.o \
	$(USER_DIR)/blk_floppy.o \
	$(USER_DIR)/blk_floppy_isa.o \
	$(USER_DIR)/blk_floppy_magicst2.o \
	$(USER_DIR)/scsi_core.o \
	$(USER_DIR)/scsi_virtio.o \
	$(USER_DIR)/scsi_esp.o \
	$(USER_DIR)/scsi_nubus_esp.o \
	$(USER_DIR)/scsi_ncr5380.o \
	$(USER_DIR)/scsi_x68k_spc.o \
	$(USER_DIR)/scsi_magicst2_wd33c93.o \
	$(USER_DIR)/scsi_lsi.o \
	$(USER_DIR)/scsi_mptsas.o \
	$(USER_DIR)/scsi_aic7xxx.o \
	$(USER_DIR)/scsi_qla1040.o \
	$(USER_DIR)/scsi_qla2xxx.o \
	$(USER_DIR)/blk_usb_msc.o \
	$(USER_DIR)/blk_usb_uas.o \
	$(USB_CLIENT_OBJS) \
	$(USER_DIR)/firewire_core.o \
	$(USER_DIR)/firewire_ohci.o \
	$(USER_DIR)/blk_sbp2.o

$(USER_DIR)/blk_partitions.o: blk/blk-srv/partitions.cc blk/blk-srv/partitions.h $(BLK_DRV_H) user/common/vec.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_crypt.o: blk/blk-srv/crypt.cc blk/blk-srv/crypt.h blk/blk-srv/lvm2.h include/crypto/xts.h include/crypto/aes.h include/crypto/block_hash.h include/crypto/wipe.h $(BLK_DRV_H) user/common/vec.h user/common/mem.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_raid.o: blk/blk-srv/raid.cc blk/blk-srv/raid.h user/common/crc32c.h user/common/vec.h user/common/klog.h user/common/mem.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_lvm2.o: blk/blk-srv/lvm2.cc blk/blk-srv/lvm2.h blk/blk-srv/raid.h $(BLK_DRV_H) user/common/vec.h user/common/klog.h user/common/mem.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_probe.o: blk/drivers/probe.cc $(BLK_DRV_H) user/common/pci_client.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ipc.o: blk/drivers/blk-ipc/driver.cc $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_virtio.o: blk/drivers/virtio-blk/driver.cc $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ahci.o: blk/drivers/ahci/driver.cc $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_nvme.o: blk/drivers/nvme/driver.cc $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_apple_ans.o: blk/drivers/apple-ans/driver.cc user/common/apple_rtkit.h user/common/apple_sart.h $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_sunxi_mmc.o: blk/drivers/sunxi-mmc/driver.cc blk/drivers/sunxi-mmc/host.h blk/drivers/sunxi-mmc/dma.h blk/drivers/sunxi-mmc/speed.h $(BLK_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_sdhci.o: blk/drivers/sdhci/driver.cc user/common/sdhci.h user/common/hwio.h $(BLK_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_dw_mmc.o: blk/drivers/dw-mmc/driver.cc $(BLK_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_bcm_sdhost.o: blk/drivers/bcm-sdhost/driver.cc user/common/hwio.h blk/drivers/sd_common.h $(BLK_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ingenic_mmc.o: blk/drivers/ingenic-mmc/driver.cc user/common/ingenic_msc.h user/common/hwio.h blk/drivers/sd_common.h $(BLK_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ingenic_nand.o: blk/drivers/ingenic-nand/driver.cc blk/drivers/ingenic-nand/ingenic_nand.h blk/nand/nand_disk.h $(NAND_H) $(BLK_DRV_H) user/common/fdt_prop.h user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_nand.o $(USER_DIR)/blk_nand_id.o $(USER_DIR)/blk_nand_disk.o: $(USER_DIR)/blk_%.o: blk/nand/%.cc blk/nand/nand_disk.h $(NAND_H) $(BLK_DRV_H) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_ciss.o: blk/drivers/ciss/driver.cc blk/drivers/ciss/protocol.h user/common/read_all.h $(BLK_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_pata.o: blk/drivers/pata/driver.cc blk/scsi/scsi.h $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_f108_ata.o: blk/drivers/f108-ata/driver.cc blk/scsi/scsi.h $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_floppy.o: blk/drivers/floppy/driver.cc blk/drivers/floppy/fdc.h $(BLK_DRV_H) user/common/mem.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_floppy_isa.o: blk/drivers/floppy/isa.cc blk/drivers/floppy/fdc.h $(BLK_DRV_H) user/common/hwio.h user/common/mem.h user/common/read_all.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_floppy_magicst2.o: blk/drivers/floppy/magicst2.cc blk/drivers/floppy/fdc.h blk/drivers/magicst2_dma.h $(BLK_DRV_H) user/common/mem.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/blk_usb_msc.o: blk/drivers/usb-msc/driver.cc $(BLK_DRV_H) blk/drivers/usb-uas/uas.h blk/scsi/scsi.h $(USB_HDRS) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -Iusb -c $< -o $@

$(USER_DIR)/blk_usb_uas.o: blk/drivers/usb-uas/driver.cc $(BLK_DRV_H) blk/drivers/usb-uas/uas.h blk/scsi/scsi.h $(USB_HDRS) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -Iusb -c $< -o $@

$(USER_DIR)/firewire_core.o: firewire/core/firewire_core.cc firewire/core/firewire.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ifirewire -c $< -o $@

$(USER_DIR)/firewire_ohci.o: firewire/ohci/ohci.cc $(FW_OHCI_H) firewire/core/firewire.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ifirewire -c $< -o $@

$(USER_DIR)/blk_sbp2.o: blk/drivers/sbp2/sbp2.cc blk/drivers/sbp2/sbp2.h blk/scsi/scsi.h $(BLK_DRV_H) firewire/core/firewire.h $(FW_OHCI_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -Ifirewire -c $< -o $@

$(USER_DIR)/scsi_core.o: blk/scsi/scsi_core.cc blk/scsi/scsi.h blk/scsi/ssc.h $(BLK_DRV_H)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_virtio.o: blk/scsi/virtio_scsi.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_esp.o: blk/scsi/esp.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_nubus_esp.o: blk/scsi/nubus_esp.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_ncr5380.o: blk/scsi/ncr5380.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_magicst2_wd33c93.o: blk/scsi/magicst2_wd33c93.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_x68k_spc.o: blk/scsi/x68k_spc.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_lsi.o: blk/scsi/lsi53c8xx.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_mptsas.o: blk/scsi/mptsas.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_aic7xxx.o: blk/scsi/aic7xxx.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_qla1040.o: blk/scsi/qla1040.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/scsi_qla2xxx.o: blk/scsi/qla2xxx.cc blk/scsi/scsi.h $(BLK_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c $< -o $@

$(USER_DIR)/nvme-drv.elf: blk/drivers/nvme/main.cc blk/drivers/rawblk_main.h $(USER_DIR)/blk_nvme.o $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/drivers/nvme/main.cc -o $(USER_DIR)/nvme-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/nvme-drv.o $(USER_DIR)/blk_nvme.o $(USER_LIB)

$(USER_DIR)/virtio-blk-drv.elf: blk/drivers/virtio-blk/main.cc blk/drivers/rawblk_main.h $(USER_DIR)/blk_virtio.o $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/drivers/virtio-blk/main.cc -o $(USER_DIR)/virtio-blk-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-blk-drv.o $(USER_DIR)/blk_virtio.o $(USER_LIB)

$(USER_DIR)/ahci-drv.elf: blk/drivers/ahci/main.cc blk/drivers/rawblk_main.h $(USER_DIR)/blk_ahci.o $(USER_DIR)/scsi_core.o $(BLK_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/drivers/ahci/main.cc -o $(USER_DIR)/ahci-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ahci-drv.o $(USER_DIR)/blk_ahci.o $(USER_DIR)/scsi_core.o $(USER_LIB)

$(USER_DIR)/blk-srv.elf: blk/blk-srv/main.cc user/common/stop.h user/common/mem.h blk/blk-srv/partitions.h blk/blk-srv/lvm2.h blk/blk-srv/crypt.h blk/blk-srv/tape_stream.h $(USER_DIR)/blk_partitions.o $(USER_DIR)/blk_lvm2.o $(USER_DIR)/blk_raid.o $(USER_DIR)/blk_crypt.o user/common/lru_cache.h $(BLK_DRV_H) $(BLK_DRV_OBJS) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iblk -c blk/blk-srv/main.cc -o $(USER_DIR)/blk-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/blk-srv.o $(USER_DIR)/blk_partitions.o $(USER_DIR)/blk_lvm2.o $(USER_DIR)/blk_raid.o $(USER_DIR)/blk_crypt.o $(BLK_DRV_OBJS) $(USER_LIB)

# Network drivers: net/drivers/<name>/driver.cc
NET_DRVS := ether-ipc virtio-net e1000 e100 pcnet32 rtl8111 rtl8139 ne2k 3c90x via-rhine sungem sunhme tulip amic-mace next-mb8795 x68k-neptune intel-82596 davicom-dm9000 ioc3-eth tg3 bnx2 sky2 atl1c ath9k orinoco sun8i-emac bcmgenet cadence-gem brcmfmac dwmac-starfive $(USB_NET_DRVS)
NET_WIFI_HDRS := net/wifi/crypto.h net/wifi/ieee80211.h net/wifi/wifi.h
NET_WIFI_OBJS := $(USER_DIR)/net_wifi_crypto.o $(USER_DIR)/net_wifi.o
INTEL_WIFI_SRCS := driver chips fw trans_pcie ipw2x00 legacy_dvm mvm_mld
ATH9K_OBJS := $(USER_DIR)/net_ath9k_hw.o $(USER_DIR)/net_ath9k_eeprom.o
INTEL_WIFI_OBJS := $(INTEL_WIFI_SRCS:%=$(USER_DIR)/net_intel_wifi_%.o)
BRCM_SDIO_OBJS := $(patsubst %,$(USER_DIR)/net_brcmfmac_%.o,sdio sdio_chip sdio_bus fullmac)
NET_DRV_OBJS := $(USER_DIR)/net_nic.o $(USER_DIR)/net_probe.o $(USER_DIR)/net_usb-net.o $(USER_DIR)/net_usb-lan.o $(NET_WIFI_OBJS) $(ATH9K_OBJS) $(INTEL_WIFI_OBJS) $(BRCM_SDIO_OBJS) $(NET_DRVS:%=$(USER_DIR)/net_%.o) $(USB_CLIENT_OBJS)
NET_HDRS := user/common/random.h net/drivers/nic.h net/drivers/usb-net.h net/drivers/usb-lan.h $(NET_WIFI_HDRS) $(USB_HDRS) user/common/pci_client.h user/common/ring_client.h user/common/ready_files.h user/common/shm_map.h \
	user/common/klog.h \
	user/common/mem.h user/common/vec.h include/usr/usr.h $(ABI_HDRS) $(wildcard include/crypto/*.h)

$(USER_DIR)/net_wifi_crypto.o: net/wifi/crypto.cc net/wifi/crypto.h $(ABI_HDRS) $(wildcard include/crypto/*.h)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_wifi.o: net/wifi/wifi.cc $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

# Keep the default kernel free of embedded firmware. Regenerate when switching directories,
# replacing a blob or turning embedding off in an incremental build.
$(USER_DIR)/bnx2_firmware.h: net/drivers/bnx2/embed.py FORCE
	@mkdir -p $(dir $@)
	@python3 $< "$(BNX2_FIRMWARE_DIR)" > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

$(USER_DIR)/net_bnx2.o: private USER_CXXFLAGS += -I$(USER_DIR)
$(USER_DIR)/net_bnx2.o: $(USER_DIR)/bnx2_firmware.h net/drivers/bnx2/boot.h net/drivers/bnx2/regs.h net/drivers/bnx2/queue.h user/common/read_all.h
$(USER_DIR)/net_ath9k.o $(ATH9K_OBJS): $(wildcard net/drivers/ath9k/*.h)
$(ATH9K_OBJS): $(USER_DIR)/net_ath9k_%.o: net/drivers/ath9k/%.cc $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_orinoco.o: net/drivers/orinoco/hermes.h include/pcmcia/cis.h user/common/yenta.h

$(INTEL_WIFI_OBJS): $(USER_DIR)/net_intel_wifi_%.o: net/drivers/intel-wifi/%.cc net/drivers/intel-wifi/common.h $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net_brcmfmac.o $(BRCM_SDIO_OBJS): $(wildcard net/drivers/brcmfmac/*.h) user/common/read_all.h user/common/hwio.h
$(BRCM_SDIO_OBJS): $(USER_DIR)/net_brcmfmac_%.o: net/drivers/brcmfmac/%.cc user/common/sdio.h user/common/sdio_msc.h user/common/sdio_sdhci.h \
		user/common/sdhci.h user/common/ingenic_msc.h $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(NET_DRVS:%=$(USER_DIR)/net_%.o): $(USER_DIR)/net_%.o: net/drivers/%/driver.cc $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -Iusb -c $< -o $@

$(USER_DIR)/net_%.o: net/drivers/%.cc net/drivers/nic_server.h $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -Iusb -c $< -o $@

# NIC drivers that also run in a process of their own: net/drivers/<name>/main.cc
$(USB_NET_DRVS:%=$(USER_DIR)/%-drv.elf): $(USER_DIR)/net_usb-net.o $(USER_DIR)/net_usb-lan.o $(USER_DIR)/net_usb-net-server.o $(USB_CLIENT_OBJS)
$(USER_DIR)/e1000-drv.elf $(USER_DIR)/virtio-net-drv.elf $(USB_NET_DRVS:%=$(USER_DIR)/%-drv.elf): $(USER_DIR)/%-drv.elf: \
		net/drivers/%/main.cc $(USER_DIR)/net_%.o $(USER_DIR)/net_nic.o $(USER_DIR)/net_nic_server.o \
		net/drivers/nic_server.h $(NET_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -Iusb -c $< -o $(USER_DIR)/$*-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/$*-drv.o $(filter %.o,$^) $(USER_LIB)

NET_SRV_OBJS := $(patsubst net/net-srv/%.cc,$(USER_DIR)/net-srv/%.o,$(wildcard net/net-srv/*.cc))

$(USER_DIR)/net-srv/addr.o: user/common/ipv6.h
$(USER_DIR)/net-srv/main.o: user/common/stop.h user/common/lru_cache.h
$(USER_DIR)/net-srv/%.o: net/net-srv/%.cc $(wildcard net/net-srv/*.h) $(NET_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Inet -c $< -o $@

$(USER_DIR)/net-srv.elf: $(NET_SRV_OBJS) $(NET_DRV_OBJS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(NET_SRV_OBJS) $(NET_DRV_OBJS) $(USER_LIB)

$(USER_DIR)/hello.elf: user/hello/main.cc user/common/file_position.h user/common/ring_client.h include/usr/usr.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/hello/main.cc -o $(USER_DIR)/hello.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hello.o $(USER_LIB)

SH_HDRS := user/sh/sh_internal.h user/common/pci_client.h user/common/file_position.h user/common/ring_client.h user/common/shm_map.h include/usr/usr.h $(ABI_HDRS) $(USER_DIR)/.interactive_mode
SH_OBJS := $(USER_DIR)/sh.o $(USER_DIR)/sh_line.o $(USER_DIR)/sh_tests.o

$(USER_DIR)/sh.o: user/sh/main.cc $(SH_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_DIR)/sh_line.o: user/sh/sh_line.cc $(SH_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_DIR)/sh_tests.o: tests/selftest/sh_tests.cc $(SH_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iuser/sh -c $< -o $@

$(USER_DIR)/shtest.elf: $(SH_OBJS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(SH_OBJS) $(USER_LIB)

.PHONY: FORCE run-sh run-gui run-pxe pxe-stage

pxe-stage: all $(EXT2_BIN_ELFS)
	@mkdir -p build/pxe
	@cp -f build/x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI build/pxe/BOOTX64.EFI 2>/dev/null || true
	@printf 'pxe-tftp-ok\n' > build/pxe/pxe.txt
	@rm -rf build/pxe-ext2 && mkdir -p build/pxe-ext2/etc build/pxe-ext2/bin build/pxe-ext2/drv build/pxe-ext2/tmp build/pxe-ext2/var/log build/pxe-ext2/dev build/pxe-ext2/proc build/pxe-ext2/boot build/pxe-ext2/srv build/pxe-ext2/mnt
	@printf 'hello from real Linux ext2!' > build/pxe-ext2/etc/hello.txt
	@printf 'tftp-diskless-ok\n' > build/pxe-ext2/etc/pxe.txt
	@printf 'Welcome to krnl planB ext2!\n' > build/pxe-ext2/etc/motd
	@cp $(USER_DIR)/ext2_cat.elf build/pxe-ext2/bin/cat
	@cp $(USER_DIR)/ext2_ls.elf build/pxe-ext2/bin/ls
	@cp $(USER_DIR)/ext2_ps.elf build/pxe-ext2/bin/ps
	@cp $(USER_DIR)/bochs-vbe-drv.elf build/pxe-ext2/drv/bochs-vbe-drv
	@cp assets/console8x16.psf build/pxe-ext2/etc/console8x16.psf
	@/sbin/mke2fs -q -t ext2 -b 1024 -O none,filetype -F -d build/pxe-ext2 build/pxe/ext2-net.img 2048

run-pxe: pxe-stage
	qemu-system-x86_64 -machine pc -smp 2 -nographic -no-reboot -m 128M \
		-drive if=pflash,format=raw,readonly=on,file=/usr/share/qemu/edk2-x86_64-code.fd \
		-kernel build/pxe/BOOTX64.EFI -append root=tftp \
		-netdev user,id=net0,tftp=$(CURDIR)/build/pxe \
		-device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-modern=on
$(USER_DIR)/.interactive_mode: FORCE
	@mkdir -p $(dir $@)
	@mode='$(INTERACTIVE):$(GUI):$(RIVR_SHELL):$(BOOT_TOOLS)'; \
	if [ "$$(cat $@ 2>/dev/null)" != "$$mode" ]; then printf '%s\n' "$$mode" > $@; fi

.PHONY: test-disk
test-disk:
	$(MAKE) --no-print-directory ARCH=$(ARCH) TEST_IMAGE=1 DISK_IMG=build/$(ARCH)/test-disk.img build/$(ARCH)/test-disk.img

ifneq ($(ARCH),mips64)
.PHONY: test-rivr
comma := ,
test-rivr:
	$(MAKE) --no-print-directory INTERACTIVE=1 DISK_IMG=$(RIVR_TEST_DISK) $(TARGET) $(RIVR_TEST_DISK)
	+python3 scripts/test-rivr.py $(MAKE) --no-print-directory INTERACTIVE=1 CMDLINE= DISK_IMG=$(RIVR_TEST_DISK) \
		'QEMUFLAGS=$(subst file=$(DISK_IMG),snapshot=on$(comma)file=$(RIVR_TEST_DISK),$(QEMUFLAGS))' run
endif

run-sh:
	$(MAKE) --no-print-directory ARCH=$(ARCH) INTERACTIVE=1 run

QEMU_GDB ?= 0
ifeq ($(QEMU_GDB),1)
QEMUFLAGS += -s -S
endif
QEMUFLAGS += $(QEMU_EXTRA)

.PHONY: gdb
gdb:
	@echo "Starting QEMU paused with GDB stub on tcp::1234 (ARCH=$(ARCH))"
	@echo "Attach with: gdb -ex 'target remote :1234' -ex 'symbol-file $(TARGET)'"
	$(MAKE) --no-print-directory ARCH=$(ARCH) INTERACTIVE=$(INTERACTIVE) QEMU_GDB=1 run

run-gui:
ifeq ($(ARCH),x86_64)
	$(MAKE) --no-print-directory ARCH=x86_64 GUI=1 $(TARGET) $(DISK_IMG)
	$(QEMU) $(filter-out -nographic,$(QEMUFLAGS)) -serial stdio -kernel $(TARGET) -append '$(CMDLINE)'
else
	$(MAKE) --no-print-directory ARCH=$(ARCH) GUI=1 $(TARGET) $(DISK_IMG)
	$(QEMU) $(filter-out -nographic,$(QEMUFLAGS)) -serial stdio -device bochs-display -kernel $(TARGET) -append '$(CMDLINE)'
endif

$(USER_DIR)/tmpfs-srv.elf: fs/tmpfs-srv/main.cc user/common/access.h user/common/path_walk.h user/common/vec.h user/common/fs_space.h user/common/open_files.h user/common/read_all.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/tmpfs-srv/main.cc -o $(USER_DIR)/tmpfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tmpfs-srv.o $(USER_LIB)

$(USER_DIR)/wc.elf: user/wc/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/wc/main.cc -o $(USER_DIR)/wc.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/wc.o $(LIBC_LIB)

$(USER_DIR)/vmtest.elf: tests/vmtest/main.cc $(wildcard tests/vmtest/*.h include/abi/vm_*.h) user/common/ring_client.h user/common/shm_map.h include/abi/vm.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c tests/vmtest/main.cc -o $(USER_DIR)/vmtest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/vmtest.o $(LIBC_LIB)

$(USER_DIR)/init.elf: user/init/main.cc user/init/gpu_plan.h user/init/net_conf.h user/common/accounts.h user/common/klog.h user/common/pci_client.h user/common/volume.h user/common/read_all.h user/common/usb_boards.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(RIVR_SHELL_FLAGS) -DKRNL_USER_ARCH=\"$(ARCH)\" -c user/init/main.cc -o $(USER_DIR)/init.o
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

$(USER_DIR)/rshd.elf: user/rshd/main.cc user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) gpu/core/vec.h user/common/vec.h gpu/core/mem.h user/common/mem.h $(USER_LIB) $(USER_LD) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(RIVR_SHELL_FLAGS) -c user/rshd/main.cc -o $(USER_DIR)/rshd.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/rshd.o $(USER_LIB)

$(USER_DIR)/tail.elf: user/tail/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/tail/main.cc -o $(USER_DIR)/tail.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tail.o $(LIBC_LIB)

$(USER_DIR)/cdburn.elf: user/cdburn/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/cdburn/main.cc -o $(USER_DIR)/cdburn.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/cdburn.o $(LIBC_LIB)

$(USER_DIR)/syslogd.elf: user/syslogd/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/syslogd/main.cc -o $(USER_DIR)/syslogd.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/syslogd.o $(LIBC_LIB)

$(USER_DIR)/smttest.elf: tests/smttest/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c tests/smttest/main.cc -o $(USER_DIR)/smttest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/smttest.o $(LIBC_LIB)

$(USER_DIR)/tasktest.elf: tests/tasktest/main.cc include/abi/pci.h user/common/pci_client.h user/common/stop.h user/common/ring_client.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c tests/tasktest/main.cc -o $(USER_DIR)/tasktest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tasktest.o $(LIBC_LIB)

$(USER_DIR)/filetest.elf: tests/filetest/main.cc user/common/file_position.h user/common/ring_client.h include/libc/termios.h include/libc/sys/ioctl.h include/libc/signal.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c tests/filetest/main.cc -o $(USER_DIR)/filetest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/filetest.o $(LIBC_LIB)
$(USER_DIR)/filetest.elf: include/libc/sys/select.h include/libc/sys/uio.h

$(USER_DIR)/threadtest.elf: tests/threadtest/main.cc user/common/session.h user/common/tlsf.h include/libc/pthread.h include/libc/semaphore.h user/common/ring_client.h $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/threadtest/main.cc -o $(USER_DIR)/threadtest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/threadtest.o $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_vlanprobe.elf: tests/vlanprobe.cc $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $(USER_DIR)/ext2_vlanprobe.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_vlanprobe.o $(LIBC_LIB)

$(USER_DIR)/debugtest.elf: tests/debugtest/main.cc user/libdbg/dbg.h user/common/vec.h $(DBG_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c tests/debugtest/main.cc -o $(USER_DIR)/debugtest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/debugtest.o $(DBG_LIB) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_sockettest.elf: tests/sockettest.cc $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $(USER_DIR)/ext2_sockettest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_sockettest.o $(LIBC_LIB)

$(USER_DIR)/polltest.elf: tests/polltest/main.cc include/libc/pthread.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/polltest/main.cc -o $(USER_DIR)/polltest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/polltest.o $(LIBC_LIB)

$(USER_DIR)/dbg.elf: user/dbg/main.cc user/libdbg/dbg.h user/libdbg/symbols.h user/common/ring_client.h user/common/shm_map.h user/common/vec.h $(DBG_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/dbg/main.cc -o $(USER_DIR)/dbg.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/dbg.o $(DBG_LIB) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/nc.elf: user/nc/main.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c user/nc/main.cc -o $(USER_DIR)/nc.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/nc.o $(LIBC_LIB)

$(USER_DIR)/pietest.elf: tests/pietest/main.cc user/common/file_position.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) user/user_pie.ld user/user_pie_ia64.ld user/user_pie_i860.ld $(USER_LD) $(USER_LIB) $(if $(filter i860,$(ARCH)),$(USER_DIR)/pic/libusr_mem.o)
	@mkdir -p $(dir $@)
ifneq ($(filter sparc sparc64 alpha hppa m68k,$(ARCH)),)
	$(CXX) $(USER_CXXFLAGS) -c tests/pietest/main.cc -o $(USER_DIR)/pietest.o
	$(LD) -T $(USER_LD) -z max-page-size=$(if $(filter sparc64 alpha,$(ARCH)),8192,4096) --gc-sections -nostdlib -o $@ $(USER_DIR)/pietest.o $(if $(filter sparc alpha hppa m68k,$(ARCH)),$(USER_LIB))
else ifeq ($(ARCH),ia64)
	$(CXX) $(USER_PIE_CXXFLAGS) -c tests/pietest/main.cc -o $(USER_DIR)/pietest.o
	$(LD) -pie -T user/user_pie_ia64.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/pietest.o $(USER_LIB)
else ifeq ($(ARCH),i860)
	$(CXX) $(USER_PIE_CXXFLAGS) -c tests/pietest/main.cc -o $(USER_DIR)/pietest.o
	$(LD) -pie --no-dynamic-linker -T user/user_pie_i860.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/pietest.o $(PIC_DIR)/libusr_mem.o $(I860_GCC_OBJS)
else
	$(CXX) $(USER_PIE_CXXFLAGS) -c tests/pietest/main.cc -o $(USER_DIR)/pietest.o
	$(LD) -pie -T user/user_pie.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/pietest.o
endif

LDSO_EXTRA :=
ifeq ($(ARCH),arm)
LDSO_EXTRA := $(USER_DIR)/pic/libusr_arm_aeabi.o $(USER_DIR)/pic/libusr_div64.o
endif
ifeq ($(ARCH),alpha)
LDSO_EXTRA := $(USER_DIR)/libusr_div_alpha.o
endif
ifeq ($(ARCH),hppa)
LDSO_EXTRA := $(USER_DIR)/libusr_milli_hppa.o $(USER_DIR)/libusr_hppa_atomic.o
endif
ifeq ($(ARCH),m68k)
LDSO_EXTRA := $(USER_DIR)/libusr_m68k_atomic.o $(USER_DIR)/libusr_m68k_fp.o
endif
ifeq ($(ARCH),i860)
LDSO_EXTRA := $(I860_GCC_OBJS)
endif

$(USER_DIR)/ld.so.elf: user/ldso/main.cc include/abi/dyn.h user/common/ring_client.h $(ABI_HDRS) user/user_pie.ld user/user_pie_ia64.ld user/user_pie_i860.ld $(USER_LD) $(LDSO_EXTRA) $(USER_LIB)
	@mkdir -p $(dir $@)
ifneq ($(filter sparc sparc64 alpha hppa m68k,$(ARCH)),)
	$(CXX) $(USER_CXXFLAGS) -c user/ldso/main.cc -o $(USER_DIR)/ldso.o
	$(LD) -T $(USER_LD) -z max-page-size=$(if $(filter sparc64 alpha,$(ARCH)),8192,4096) --gc-sections -nostdlib -o $@ $(USER_DIR)/ldso.o $(if $(filter sparc alpha hppa m68k,$(ARCH)),$(USER_LIB))
else ifeq ($(ARCH),ia64)
	$(CXX) $(USER_PIE_CXXFLAGS) -c user/ldso/main.cc -o $(USER_DIR)/ldso.o
	$(LD) -pie -T user/user_pie_ia64.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ldso.o $(USER_LIB)
else ifeq ($(ARCH),i860)
	$(CXX) $(USER_PIE_CXXFLAGS) -c user/ldso/main.cc -o $(USER_DIR)/ldso.o
	$(LD) -pie --no-dynamic-linker -T user/user_pie_i860.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ldso.o $(LDSO_EXTRA)
else
	$(CXX) $(USER_PIE_CXXFLAGS) -c user/ldso/main.cc -o $(USER_DIR)/ldso.o
	$(LD) -pie -T user/user_pie.ld -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ldso.o $(LDSO_EXTRA)
endif

# Shared objects (Phase 1): PIC builds of libc.so, libGL.so, libSDL.so, and dynamic linker tests
PIC_DIR := $(USER_DIR)/pic
LIBC_PIC_SRCS := libc fltconv stdlib_ext math math_c99 fenv softquad scanf posix_ext calendar socket posix_std pthread
LIBC_PIC_OBJS := $(patsubst %,$(PIC_DIR)/libc_%.o,$(LIBC_PIC_SRCS)) $(PIC_DIR)/libusr_alloc.o $(PIC_DIR)/libusr_context.o
ifneq ($(filter x86 ppc arm sparc ia64 hppa m68k riscv32 mipsel mips,$(ARCH)),)
LIBC_PIC_OBJS += $(PIC_DIR)/libusr_div64.o
endif
ifeq ($(ARCH),arm)
LIBC_PIC_OBJS += $(PIC_DIR)/libusr_arm_aeabi.o
endif
ifneq ($(filter ppc arm sparc riscv32 mipsel mips,$(ARCH)),)
LIBC_PIC_OBJS += $(PIC_DIR)/libusr_ppc_float.o
endif
ifeq ($(ARCH),alpha)
LIBC_PIC_OBJS += $(USER_DIR)/libusr_div_alpha.o
endif
ifeq ($(ARCH),hppa)
LIBC_PIC_OBJS += $(USER_DIR)/libusr_milli_hppa.o $(PIC_DIR)/libusr_hppa_atomic.o
$(PIC_DIR)/libusr_hppa_atomic.o: user/libusr/hppa_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@
endif
ifeq ($(ARCH),m68k)
LIBC_PIC_OBJS += $(USER_DIR)/libusr_m68k_fp.o $(PIC_DIR)/libusr_m68k_atomic.o
$(PIC_DIR)/libusr_m68k_atomic.o: user/libusr/m68k_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@
endif
ifeq ($(ARCH),i860)
LIBC_PIC_OBJS += $(PIC_DIR)/libusr_i860_atomic.o $(I860_GCC_OBJS)
$(PIC_DIR)/libusr_i860_atomic.o: user/libusr/i860_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@
endif
ifeq ($(ARCH),sparc64)
LIBC_PIC_OBJS += $(PIC_DIR)/libusr_sparc64_bits.o
endif

$(PIC_DIR)/crt1.o: user/libc/crt1.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(PIC_DIR)/libc_%.o: user/libc/%.cc $(LIBC_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(PIC_DIR)/libusr_mem.o: user/libusr/mem.cc user/common/memops.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@

$(PIC_DIR)/libusr_alloc.o: user/libusr/alloc.cc user/common/tlsf.h user/common/session.h include/libc/setjmp.h include/usr/usr.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@

$(PIC_DIR)/libusr_context.o: user/libusr/context.S
	@mkdir -p $(dir $@)
	$(CXX) $(if $(filter ia64 alpha hppa m68k i860,$(ARCH)),,--target=$(USER_TRIPLE)) $(USER_PIE_AFLAGS) -fPIC -c $< -o $@

$(PIC_DIR)/libusr_div64.o: user/libusr/div64.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@

$(PIC_DIR)/libusr_arm_aeabi.o: user/libusr/arm_aeabi.S
	@mkdir -p $(dir $@)
	$(CXX) $(if $(filter ia64 alpha hppa,$(ARCH)),,--target=$(USER_TRIPLE)) $(USER_PIE_AFLAGS) -fPIC -c $< -o $@

$(PIC_DIR)/libusr_ppc_float.o: user/libusr/ppc_float.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@

$(PIC_DIR)/libusr_sparc64_bits.o: user/libusr/sparc64_bits.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $@

build/$(ARCH)/libc.so: $(LIBC_PIC_OBJS)
	@mkdir -p $(dir $@)
	$(LD) -shared -z now -z max-page-size=4096 --soname=libc.so -nostdlib -o $@ $^

$(USER_DIR)/gl_krnl_vp.o $(PIC_DIR)/gl_krnl_vp.o: include/GL/krnl_vp.h
GL_PIC_NAMES := ctx state tex draw drm fbo glsl glsl_pipe glsl_draw glsl_api variants pixels eval select compress vao ext sampler multisample integer xfb ubo storage tess subroutine debug robust texbuf core sync blend arb ifmt sso bind dsa viewport resource image fixed glut krnl_vp
GLSL_PIC_SRCS := binary builtins decimal eval join link lower lower_ops lower_expr opt parse parse_expr parse_type pp spirv util
GLSL_PIC_OBJS := $(patsubst %,$(PIC_DIR)/gpu_glsl_%.o,$(GLSL_PIC_SRCS))
GL_PIC_OBJS := $(patsubst %,$(PIC_DIR)/gl_%.o,$(GL_PIC_NAMES)) \
	$(PIC_DIR)/gpu_bc.o $(PIC_DIR)/gpu_pipe.o $(PIC_DIR)/gpu_sw_tnl.o \
	$(PIC_DIR)/gpu_shader_spirv.o $(PIC_DIR)/gpu_shader_ir.o $(PIC_DIR)/gl_shader_interp.o $(PIC_DIR)/gpu_shader_arb.o \
	$(GLSL_PIC_OBJS)

$(patsubst %,$(PIC_DIR)/gl_%.o,$(GL_PIC_NAMES)): $(PIC_DIR)/gl_%.o: gpu/gl/gl_%.cc gpu/gl/gl.h gpu/gl/gl_int.h gpu/gl/gl_ctx_int.h gpu/gl/gl_glsl_int.h gpu/gl/gl_pipe.h $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(PIC_DIR)/gpu_bc.o: gpu/core/util/bc.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(PIC_DIR)/gpu_pipe.o: gpu/core/pipe.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(PIC_DIR)/gpu_sw_tnl.o: gpu/core/util/sw_tnl.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(PIC_DIR)/gpu_shader_spirv.o: gpu/core/shader/spirv.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(PIC_DIR)/gpu_shader_ir.o: gpu/core/shader/ir.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(PIC_DIR)/gl_shader_interp.o: gpu/core/shader/interp.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Os -Igpu -c $< -o $@

$(PIC_DIR)/gpu_shader_arb.o: gpu/core/shader/arb.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

$(GLSL_PIC_OBJS): $(PIC_DIR)/gpu_glsl_%.o: gpu/core/shader/glsl/%.cc gpu/core/shader/glsl/internal.h gpu/core/shader/glsl/parse_internal.h gpu/core/shader/glsl/lower_internal.h $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Igpu -c $< -o $@

build/$(ARCH)/libGL.so: $(GL_PIC_OBJS) build/$(ARCH)/libc.so
	@mkdir -p $(dir $@)
	$(LD) -shared -z now -z max-page-size=4096 --soname=libGL.so -nostdlib -o $@ $(GL_PIC_OBJS) build/$(ARCH)/libc.so

$(PIC_DIR)/sdl.o: user/libsdl/sdl.cc user/common/pcm_stream.h user/common/pcm_position.h include/SDL/SDL.h $(ABI_HDRS) $(LIBC_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(PIC_DIR)/sdl_render.o: user/libsdl/sdl_render.cc user/common/drm2d.h include/SDL/SDL.h $(ABI_HDRS) $(LIBC_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Iinclude/libc -c $< -o $@

build/$(ARCH)/libSDL.so: $(PIC_DIR)/sdl.o $(PIC_DIR)/sdl_render.o build/$(ARCH)/libGL.so build/$(ARCH)/libc.so
	@mkdir -p $(dir $@)
	$(LD) -shared -z now -z max-page-size=4096 --soname=libSDL.so -nostdlib -o $@ $(PIC_DIR)/sdl.o $(PIC_DIR)/sdl_render.o build/$(ARCH)/libGL.so build/$(ARCH)/libc.so

SNDSYNTH_SRCS := opl3 midi_synth sf2_synth plugin
SNDSYNTH_HDRS := include/snd/synth_plugin.h $(wildcard snd/synth/*.h) user/common/vec.h user/common/mem.h $(ABI_HDRS) $(LIBC_HDRS)
SNDSYNTH_PIC_OBJS := $(patsubst %,$(PIC_DIR)/sndsynth_%.o,$(SNDSYNTH_SRCS))
SNDSYNTH_OBJS := $(patsubst %,$(USER_DIR)/sndsynth_%.o,$(SNDSYNTH_SRCS))
SNDSYNTH_LIB := build/$(ARCH)/libsndsynth.a

$(SNDSYNTH_PIC_OBJS): $(PIC_DIR)/sndsynth_%.o: snd/synth/%.cc $(SNDSYNTH_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIC_CXXFLAGS) -Isnd -c $< -o $@

build/$(ARCH)/libsndsynth.so: $(SNDSYNTH_PIC_OBJS) build/$(ARCH)/libc.so
	@mkdir -p $(dir $@)
	$(LD) -shared -z now -z max-page-size=4096 --soname=libsndsynth.so -nostdlib -o $@ $(SNDSYNTH_PIC_OBJS) build/$(ARCH)/libc.so

$(SNDSYNTH_OBJS): $(USER_DIR)/sndsynth_%.o: snd/synth/%.cc $(SNDSYNTH_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(SNDSYNTH_LIB): $(SNDSYNTH_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $(SNDSYNTH_OBJS)

LIBFOO_GD :=
ifeq ($(ARCH),i860)
LIBFOO_GD := $(PIC_DIR)/libfoo_gd.o
$(LIBFOO_GD): tests/dltest/libfoo_gd.cc
	@mkdir -p $(dir $@)
	$(CXX) $(filter-out -ftls-model=%,$(USER_PIC_CXXFLAGS)) -c $< -o $@
endif

build/$(ARCH)/libfoo.so: tests/dltest/libfoo.cc $(LIBFOO_GD)
	@mkdir -p $(dir $@) $(PIC_DIR)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $(PIC_DIR)/libfoo.o
	$(LD) -shared -z now -z max-page-size=4096 --soname=libfoo.so -nostdlib -o $@ $(PIC_DIR)/libfoo.o $(LIBFOO_GD)

build/$(ARCH)/libbar.so: tests/dltest/libbar.cc
	@mkdir -p $(dir $@) $(PIC_DIR)
	$(CXX) $(USER_PIC_CXXFLAGS) -c $< -o $(PIC_DIR)/libbar.o
	$(LD) -shared -z now -z max-page-size=4096 --soname=libbar.so -nostdlib -o $@ $(PIC_DIR)/libbar.o

$(USER_DIR)/dltest.elf: tests/dltest/main.cc $(PIC_DIR)/crt1.o build/$(ARCH)/libfoo.so build/$(ARCH)/libc.so
	@mkdir -p $(dir $@)
	$(CXX) $(USER_PIE_CXXFLAGS) -Iinclude/libc -c tests/dltest/main.cc -o $(PIC_DIR)/dltest.o
	$(LD) -pie $(DYN_ENTRY) -z now -z max-page-size=4096 --dynamic-linker=/boot/ld.so -nostdlib -o $@ $(PIC_DIR)/crt1.o $(PIC_DIR)/dltest.o $(if $(filter hppa,$(ARCH)),$(USER_DIR)/libusr_milli_hppa.o) build/$(ARCH)/libfoo.so build/$(ARCH)/libc.so

$(USER_DIR)/libctest.elf: tests/libctest/main.cc tests/libctest/jump.cc tests/libctest/serve.cc tests/libctest/wide.cc user/common/ring_client.h user/common/shm_map.h include/libc/math.h include/libc/setjmp.h include/libc/time.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c tests/libctest/main.cc -o $(USER_DIR)/libctest.o
	$(CXX) $(USER_CXXFLAGS) -c tests/libctest/jump.cc -o $(USER_DIR)/libctest_jump.o
	$(CXX) $(USER_CXXFLAGS) -c tests/libctest/serve.cc -o $(USER_DIR)/libctest_serve.o
	$(CXX) $(USER_CXXFLAGS) -c tests/libctest/wide.cc -o $(USER_DIR)/libctest_wide.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/libctest.o $(USER_DIR)/libctest_jump.o $(USER_DIR)/libctest_serve.o $(USER_DIR)/libctest_wide.o $(LIBC_LIB)

$(USER_DIR)/cxxtest.elf: tests/cxxtest/main.cc $(LIBCXX_HEADERS) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(LIBCXX_CXXFLAGS) -fthreadsafe-statics -c tests/cxxtest/main.cc -o $(USER_DIR)/cxxtest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/cxxtest.o $(LIBCXX_LIB) $(LIBC_LIB)

$(BENCH_ELFS): $(USER_DIR)/%.elf: user/bench/%.cc user/bench/bench_util.h user/common/proc_value.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/$*.o $(LIBC_LIB)

$(USER_DIR)/ext2_powerstat.elf $(USER_DIR)/ext2_pmcstat.elf: $(USER_DIR)/ext2_%.elf: user/ext2bin/%.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_$*.o $(LIBC_LIB)

$(USER_DIR)/ext2_intelwm.elf: user/ext2bin/intelwm.cc gpu/drivers/intel-gen8/watermarks.h gpu/drivers/intel-gen8/regs.h $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_intelwm.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_intelwm.o $(LIBC_LIB)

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

# Ship Rivr POSIX sh as default /boot/sh for interactive/GUI boots; keep C++ user/sh (shtest.elf) for headless self-tests.
ifneq ($(RIVR_SHELL),)
$(USER_DIR)/sh.elf: rivr/tests/tools/sh.rv $(RIVR_RUNTIME_DEPS) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_SHELL) $(RIVR_CPU_FLAG) -Os $< -o $@
else
$(USER_DIR)/sh.elf: $(USER_DIR)/shtest.elf $(USER_DIR)/.interactive_mode
	cp -f $< $@
endif

$(KRNL_RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: user/rivr/%.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) $(RIVR_CPU_FLAG) -Os $< -o $@

$(ALL_TESTS_RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: tests/rivr/%.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) $(RIVR_CPU_FLAG) -Os $< -o $@

$(RIVR_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_%.elf: rivr/tests/tools/%.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	rivr/build/rivr --target $(RIVR_TARGET) $(RIVR_CPU_FLAG) -Os $< $(if $(filter awk bc,$*),rivr/lib/math.rv) -o $@

# Bus-neutral hardware-monitoring core (provider registry, /dev/hwmon text format)
HWMON_OBJS := $(USER_DIR)/hwmon_core.o

$(USER_DIR)/hwmon_core.o: hwmon/core/hwmon.cc hwmon/core/hwmon.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $@

$(USER_DIR)/ext2_sensors.elf: user/ext2bin/sensors.cc hwmon/core/hwmon.h $(HWMON_OBJS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $(USER_DIR)/ext2_sensors.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_sensors.o $(HWMON_OBJS) $(LIBC_LIB)

# Generic I2C/SMBus core (also linked by gpu-srv for DDC) and the i2c-srv host-controller server
I2C_CORE_OBJS := $(USER_DIR)/i2c_core.o $(USER_DIR)/i2c_algo_bit.o $(USER_DIR)/i2c_clock.o
I2C_CORE_HDRS := i2c/core/i2c.h i2c/core/algo_bit.h $(ABI_HDRS)
I2C_SRV_OBJS := \
	$(USER_DIR)/i2c_smbus_host.o \
	$(USER_DIR)/i2c_i801.o \
	$(USER_DIR)/i2c_piix4.o \
	$(USER_DIR)/i2c_ali15x3.o \
	$(USER_DIR)/i2c_probe.o \
	$(USER_DIR)/i2c_bcm_bsc.o \
	$(USER_DIR)/i2c_sunxi_twi.o \
	$(USER_DIR)/i2c_apple_i2c.o \
	$(USER_DIR)/i2c_ec_smbus.o \
	$(USER_DIR)/i2c_acpi_ec.o \
	$(USER_DIR)/acpi_client_client.o \
	$(USER_DIR)/i2c_chips.o \
	$(USER_DIR)/i2c_spd.o \
	$(USER_DIR)/i2c_dw_i2c.o
I2C_BUS_HDRS := i2c/busses/busses.h i2c/busses/smbus_host.h i2c/busses/ec_smbus.h i2c/busses/match.h i2c/busses/i801_ids.h \
	i2c/busses/piix4_ids.h gpu/core/vec.h user/common/vec.h

$(USER_DIR)/i2c_%.o: i2c/core/%.cc $(I2C_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ii2c -c $< -o $@

$(USER_DIR)/i2c_%.o: i2c/busses/%.cc $(I2C_CORE_HDRS) $(I2C_BUS_HDRS) $(wildcard acpi/client/*.h) $(I2C_PLATFORM_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(I2C_PLATFORM_FLAGS) -Ii2c -I. -c $< -o $@

$(USER_DIR)/i2c_%.o: i2c/sensors/%.cc i2c/sensors/sensors.h gpu/core/vec.h user/common/vec.h i2c/sensors/jc42_ids.h hwmon/core/hwmon.h $(I2C_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ii2c -c $< -o $@

$(USER_DIR)/i2c-srv.elf: i2c/i2c-srv/main.cc user/common/vec.h $(I2C_CORE_OBJS) $(I2C_SRV_OBJS) $(HWMON_OBJS) $(I2C_BUS_HDRS) i2c/sensors/sensors.h user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD) $(I2C_PLATFORM_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(I2C_PLATFORM_FLAGS) -Ii2c -c i2c/i2c-srv/main.cc -o $(USER_DIR)/i2c-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/i2c-srv.o $(I2C_SRV_OBJS) $(I2C_CORE_OBJS) $(HWMON_OBJS) $(USER_LIB)

$(USER_DIR)/ext2_i2c%.elf: user/ext2bin/i2c%.cc user/ext2bin/i2c_client.h user/common/parse_num.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_i2c$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_i2c$*.o $(LIBC_LIB)

# Decode logic, provider runtime and servers of intel-temp, amd-temp and intel-power (x86 only)
HWMON_CPU_HDRS := user/common/cpu_topology.h user/common/read_all.h user/common/vec.h hwmon/core/hwmon.h hwmon/cpu/cpu_model.h hwmon/cpu/provider.h hwmon/cpu/topology.h $(ABI_HDRS)
HWMON_CPU_OBJS := $(USER_DIR)/hwmon_cpu_provider.o $(HWMON_OBJS)

$(USER_DIR)/hwmon_cpu_%.o: hwmon/cpu/%.cc hwmon/cpu/%.h $(HWMON_CPU_HDRS) hwmon/cpu/intel_temp_tables.h hwmon/cpu/amd_temp_tables.h user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $@

# Driver directories use dashes, their decode sources underscores (hwmon/cpu/intel_temp.cc).
$(USER_DIR)/intel-temp-drv.elf: $(USER_DIR)/hwmon_cpu_intel_temp.o
$(USER_DIR)/amd-temp-drv.elf: $(USER_DIR)/hwmon_cpu_amd_temp.o
$(USER_DIR)/intel-power-drv.elf: $(USER_DIR)/hwmon_cpu_intel_power.o
$(HWMON_CPU_DRVS:%=$(USER_DIR)/%.elf): $(USER_DIR)/%-drv.elf: hwmon/drivers/%/main.cc $(HWMON_CPU_OBJS) $(HWMON_CPU_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $(USER_DIR)/$*-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/$*-drv.o $(USER_DIR)/hwmon_cpu_$(subst -,_,$*).o $(HWMON_CPU_OBJS) $(USER_LIB)

$(USER_DIR)/apple-smc-hwmon-drv.elf: hwmon/drivers/apple-smc/main.cc user/common/apple_rtkit.h user/common/apple_smc.h hwmon/core/hwmon.h $(HWMON_OBJS) $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $(USER_DIR)/apple-smc-hwmon-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/apple-smc-hwmon-drv.o $(HWMON_OBJS) $(USER_LIB)

$(USER_DIR)/bcm-temp-drv.elf: hwmon/drivers/bcm-temp/main.cc include/hal/bcm_mbox.h user/common/hwio.h user/common/klog.h user/common/pci_client.h user/common/shm_map.h user/common/vec.h hwmon/core/hwmon.h $(HWMON_OBJS) $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $(USER_DIR)/bcm-temp-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/bcm-temp-drv.o $(HWMON_OBJS) $(USER_LIB)

$(USER_DIR)/apple-smc-power-drv.elf: power/drivers/apple-smc/main.cc user/common/apple_rtkit.h user/common/apple_smc.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/apple-smc-power-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/apple-smc-power-drv.o $(USER_LIB)

$(USER_DIR)/apple-cpufreq-drv.elf: power/drivers/apple-cpufreq/main.cc user/common/apple_cpufreq.h user/common/apple_rtkit.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/apple-cpufreq-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/apple-cpufreq-drv.o $(USER_LIB)

$(USER_DIR)/apple-pmp-hwmon-drv.elf: hwmon/drivers/apple-pmp/main.cc user/common/apple_rtkit.h user/common/apple_aop.h hwmon/core/hwmon.h $(HWMON_OBJS) $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihwmon -c $< -o $(USER_DIR)/apple-pmp-hwmon-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/apple-pmp-hwmon-drv.o $(HWMON_OBJS) $(USER_LIB)

# ACPI: interpreter and event core, service, client library and drivers. Objects are named by their directory.
ACPI_HDRS := user/common/cpu_topology.h $(wildcard acpi/*/*.h power/cpu/*.h) user/common/vec.h user/common/read_all.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
ACPI_CORE_OBJS := $(patsubst acpi/core/%.cc,$(USER_DIR)/acpi_core_%.o,$(wildcard acpi/core/*.cc))
POWER_CPU_OBJS := $(patsubst power/cpu/%.cc,$(USER_DIR)/power_cpu_%.o,$(wildcard power/cpu/*.cc))
ACPI_CLIENT_OBJS := $(USER_DIR)/acpi_client_client.o $(USER_DIR)/acpi_core_device.o $(USER_DIR)/acpi_core_aml.o $(USER_DIR)/acpi_core_aml_data.o

$(USER_DIR)/acpi_core_%.o: acpi/core/%.cc $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/acpi_client_%.o: acpi/client/%.cc $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/acpi_srv_%.o: acpi/acpi-srv/%.cc $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/power_cpu_%.o: power/cpu/%.cc $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/acpi_button.o: acpi/drivers/button/main.cc user/common/brightness.h $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/acpi_battery_%.o: acpi/drivers/battery/%.cc $(wildcard acpi/drivers/battery/*.h) i2c/client/client.h $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/cpu_power.o: power/drivers/cpu-power/main.cc $(ACPI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/acpi-srv.elf: $(USER_DIR)/acpi_srv_main.o $(USER_DIR)/acpi_srv_hardware.o $(ACPI_CORE_OBJS) $(USER_LIB) $(USER_LD)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(filter %.o,$^) $(USER_LIB)

$(USER_DIR)/acpi-button-drv.elf: $(USER_DIR)/acpi_button.o $(ACPI_CLIENT_OBJS) $(USER_LIB) $(USER_LD)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(filter %.o,$^) $(USER_LIB)

$(USER_DIR)/acpi-battery-drv.elf: $(USER_DIR)/acpi_battery_main.o $(USER_DIR)/acpi_battery_battery.o $(USER_DIR)/acpi_client_client.o $(USER_LIB) $(USER_LD)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(filter %.o,$^) $(USER_LIB)

$(USER_DIR)/cpu-power-drv.elf: $(USER_DIR)/cpu_power.o $(POWER_CPU_OBJS) $(USER_DIR)/acpi_srv_hardware.o $(USER_DIR)/acpi_core_ec.o $(USER_DIR)/acpi_core_fadt.o $(ACPI_CLIENT_OBJS) $(USER_LIB) $(USER_LD)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(filter %.o,$^) $(USER_LIB)

$(USER_DIR)/ext2_acpi.elf: user/ext2bin/acpi.cc $(ACPI_HDRS) $(ACPI_CLIENT_OBJS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $(USER_DIR)/ext2_acpi.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_acpi.o $(ACPI_CLIENT_OBJS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_cpupower.elf: user/ext2bin/cpupower.cc $(ACPI_HDRS) $(USER_DIR)/power_cpu_perf.o $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $(USER_DIR)/ext2_cpupower.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_cpupower.o $(USER_DIR)/power_cpu_perf.o $(LIBC_LIB) $(USER_LIB)

VOLUME_TOOLS := $(patsubst %,$(USER_DIR)/ext2_%.elf,mkfs.ext2 mkfs.fat mkfs.exfat mkfs.btrfs fsck.fat fsck.exfat fsck.btrfs)
$(VOLUME_TOOLS): user/common/block_dev.h user/common/blk_link.h user/common/klog.h user/common/volume_io.h user/common/disk_size.h user/common/parse_num.h user/common/vec.h user/common/sort.h include/fs/btrfs.h include/fs/exfat.h include/fs/upcase.h include/fs/ext2.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/ext2_mkfs.ext2.elf: user/ext2bin/mkfs_ext2.h
$(USER_DIR)/ext2_mkfs.fat.elf $(USER_DIR)/ext2_fsck.fat.elf: user/ext2bin/mkfs_fat.h user/ext2bin/fsck_fat.h include/fs/fat.h
$(USER_DIR)/ext2_mkfs.exfat.elf $(USER_DIR)/ext2_fsck.exfat.elf: user/ext2bin/mkfs_exfat.h user/ext2bin/fsck_exfat.h user/ext2bin/exfat_upcase.h include/fs/fat.h
$(USER_DIR)/ext2_mkfs.btrfs.elf $(USER_DIR)/ext2_fsck.btrfs.elf: user/ext2bin/mkfs_btrfs.h user/ext2bin/fsck_btrfs.h $(wildcard fs/btrfs-srv/*.h) user/common/crc32c.h user/common/compress.h user/common/decompress.h user/common/lru_cache.h user/common/mem.h
$(USER_DIR)/ext2_mkfs.btrfs.elf $(USER_DIR)/ext2_fsck.btrfs.elf: private USER_CXXFLAGS += -I.

$(USER_DIR)/ext2_tcpdump.elf $(USER_DIR)/ext2_fw.elf: user/common/ring_client.h $(ABI_HDRS)
$(USER_DIR)/video_client.o: user/common/video.cc user/common/video.h user/common/drm2d.h user/common/ring_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $@

$(USER_DIR)/ext2_h264dec.elf: $(USER_DIR)/gpu_video_framing.o
$(USER_DIR)/ext2_h264enc.elf $(USER_DIR)/ext2_h264dec.elf: $(USER_DIR)/ext2_%.elf: user/ext2bin/%.cc $(USER_DIR)/video_client.o $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_$*.o $(filter %.o,$^) $(LIBC_LIB) $(USER_LIB)
$(USER_DIR)/ext2_df.elf: user/common/fs_space.h $(ABI_HDRS)

$(USER_DIR)/ext2_bondsend.elf: tests/bondsend.cc $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $(USER_DIR)/ext2_bondsend.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_bondsend.o $(LIBC_LIB)

$(USER_DIR)/ext2_capturetest.elf: tests/capturetest.cc user/common/ring_client.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_capturetest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_capturetest.o $(LIBC_LIB)

$(USER_DIR)/ext2_nettest.elf: tests/nettest.cc user/common/ring_client.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_nettest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_nettest.o $(LIBC_LIB)

$(USER_DIR)/ext2_usertest.elf: tests/usertest.cc user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_usertest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_usertest.o $(LIBC_LIB)

$(USER_DIR)/ext2_blkload.elf: tests/blkload.cc user/common/block_dev.h user/common/blk_link.h user/common/klog.h user/common/ring_client.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_blkload.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_blkload.o $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_swaptest.elf: tests/swaptest.cc $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_swaptest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_swaptest.o $(LIBC_LIB)

$(USER_DIR)/ext2_oomtest.elf: tests/oomtest.cc user/common/proc_value.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_oomtest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_oomtest.o $(LIBC_LIB)

# FP traps of the i860: results against exact values, as the Linux port tests them
$(USER_DIR)/ext2_fptest.elf: tests/fptest/fpt.cc tests/fptest/gen-fpt.py $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(USER_DIR)/fptest
	python3 tests/fptest/gen-fpt.py $(USER_DIR)/fptest/fpt-vec.h
	$(CXX) $(filter-out -O2,$(USER_CXXFLAGS)) -O1 -Iinclude/libc -I$(USER_DIR)/fptest -c $< -o $(USER_DIR)/ext2_fptest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_fptest.o $(LIBC_LIB)

$(USER_DIR)/ext2_rvvtest.elf: tests/rvvtest.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_rvvtest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_rvvtest.o $(LIBC_LIB)

$(USER_DIR)/ext2_sysinfo.elf: user/common/accounts.h user/common/read_all.h user/common/ring_client.h $(ABI_HDRS)
$(SYSINFO_TOOLS:%=$(USER_DIR)/ext2_%.elf): $(USER_DIR)/ext2_sysinfo.elf
	cp $< $@

# These have the heap of libusr besides libc.
$(USER_DIR)/ext2_login.elf $(USER_DIR)/ext2_chown.elf $(USER_DIR)/ext2_sysinfo.elf $(VOLUME_TOOLS): $(USER_DIR)/ext2_%.elf: user/ext2bin/%.cc $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_$*.o $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_login.elf: user/ext2bin/auth_service.h user/common/accounts.h user/common/klog.h user/common/shm_map.h user/common/read_all.h user/common/random.h include/abi/tty.h user/libc/internal.h $(wildcard include/crypto/*.h)
$(USER_DIR)/ext2_login.elf: private USER_CXXFLAGS += -Iinclude/libc
$(USER_DIR)/ext2_su.elf $(USER_DIR)/ext2_passwd.elf: $(USER_DIR)/ext2_login.elf
	cp $< $@

$(USER_DIR)/ext2_chown.elf: user/common/accounts.h user/common/read_all.h user/libc/internal.h
$(USER_DIR)/ext2_chown.elf: private USER_CXXFLAGS += -Iinclude/libc
$(USER_DIR)/ext2_chgrp.elf: $(USER_DIR)/ext2_chown.elf
	cp $< $@

$(USER_DIR)/ext2_nand.elf: user/common/parse_num.h user/common/ring_client.h $(ABI_HDRS)
$(USER_DIR)/ext2_wg.elf $(USER_DIR)/ext2_luks.elf: $(wildcard include/crypto/*.h)
$(USER_DIR)/ext2_wg.elf $(USER_DIR)/ext2_luks.elf: private USER_CXXFLAGS += -Iinclude/libc
$(USER_DIR)/ext2_luks.elf: user/common/luks.h user/common/json.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)

# Each architecture has its machine in a directory of its own; top-level files are shared.
# On AArch64 we also include the x86 PC/DOS/interpreter/RIR JIT stack so DOS programs run via RIR.
VRTL_MACHINE := $(if $(filter riscv64,$(ARCH)),riscv)$(if $(filter aarch64,$(ARCH)),arm64)$(if $(filter ppc64 ppc64le,$(ARCH)),ppc64)
ifeq ($(VRTL_MACHINE),arm64)
VRTL_SRCS := $(wildcard user/vrtl/*.cc) $(filter-out user/vrtl/x86/main.cc user/vrtl/x86/load.cc user/vrtl/x86/container.cc,$(wildcard user/vrtl/x86/*.cc)) $(wildcard user/vrtl/arm64/*.cc)
else ifneq ($(VRTL_MACHINE),)
VRTL_SRCS := $(wildcard user/vrtl/*.cc) $(wildcard user/vrtl/$(VRTL_MACHINE)/*.cc)
else
VRTL_SRCS := $(wildcard user/vrtl/*.cc) $(wildcard user/vrtl/x86/*.cc)
endif
VRTL_OBJS := $(patsubst user/vrtl/%.cc,$(USER_DIR)/vrtl/%.o,$(VRTL_SRCS))
$(USER_DIR)/vrtl/%.o: user/vrtl/%.cc $(wildcard user/vrtl/*.h user/vrtl/guest/*.h user/vrtl/x86/*.h user/vrtl/riscv/*.h user/vrtl/arm64/*.h user/vrtl/ppc64/*.h) include/snd/synth_plugin.h assets/font8x8.psf assets/font8x16.psf user/common/drm2d.h $(HW_HDRS) $(ABI_HDRS) $(LIBC_HDRS) user/common/ring_client.h user/common/shm_map.h user/common/json.h user/common/fs_space.h user/common/disk_size.h user/common/byte_queue.h user/common/pcm_convert.h user/common/pcm_position.h user/common/pcm_stream.h user/common/parse_num.h user/common/proc_value.h user/common/sort.h user/common/vec.h $(LIBCXX_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX) $(LIBCXX_CXXFLAGS) $(GPU_JIT_FLAGS) -Iuser/vrtl -c $< -o $@

$(USER_DIR)/ext2_vrtl.elf: $(VRTL_OBJS) $(SNDSYNTH_LIB) $(RIVR_JIT_LIB) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(VRTL_OBJS) $(SNDSYNTH_LIB) $(RIVR_JIT_LIB) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_midplay.elf: user/ext2bin/midplay.cc include/snd/synth_plugin.h user/common/pcm_stream.h $(SNDSYNTH_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_midplay.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_midplay.o $(SNDSYNTH_LIB) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/ext2_%.elf: user/ext2bin/%.cc $(LIBC_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c $< -o $(USER_DIR)/ext2_$*.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2_$*.o $(LIBC_LIB)

rivr/build/rivr:
	$(MAKE) -C rivr

$(USER_DIR)/hello_rivr.elf: user/rivr/hello.rv $(RIVR_RUNTIME_DEPS)
	@mkdir -p $(dir $@)
	$(if $(RIVR_TARGET),rivr/build/rivr --target $(RIVR_TARGET) $(RIVR_CPU_FLAG) -O2 $< -o $@,rm -f $@ && touch $@)

$(USER_DIR)/ext2-srv.elf: fs/ext2-srv/main.cc user/common/blk_link.h user/common/wake_timer.h user/common/access.h user/common/path_walk.h fs/ext2-srv/journal.h include/fs/jbd2.h user/common/crc32c.h user/common/sort.h user/common/klog.h user/common/lru_cache.h user/common/fs_space.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h include/fs/ext2.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) user/common/vec.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/ext2-srv/main.cc -o $(USER_DIR)/ext2-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/ext2-srv.o $(USER_LIB)

$(USER_DIR)/fat-srv.elf: fs/fat-srv/main.cc user/common/lru_cache.h user/common/access.h user/common/fs_space.h include/fs/fat.h include/fs/upcase.h include/fs/exfat.h fs/fat-srv/exfat.h fs/fat-srv/exfat_write.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/fat-srv/main.cc -o $(USER_DIR)/fat-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/fat-srv.o $(USER_LIB)

$(USER_DIR)/iso9660-srv.elf: fs/iso9660-srv/main.cc user/common/access.h user/common/path_walk.h user/common/fs_space.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/iso9660-srv/main.cc -o $(USER_DIR)/iso9660-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/iso9660-srv.o $(USER_LIB)

$(USER_DIR)/cdda-srv.elf: fs/cdda-srv/main.cc user/common/fs_space.h user/common/mount_args.h user/common/open_files.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/cdda-srv/main.cc -o $(USER_DIR)/cdda-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/cdda-srv.o $(USER_LIB)

$(USER_DIR)/p9-srv.elf: fs/p9-srv/main.cc user/common/access.h user/common/open_files.h user/common/pci_client.h user/common/klog.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/p9-srv/main.cc -o $(USER_DIR)/p9-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/p9-srv.o $(USER_LIB)

$(USER_DIR)/nfs-srv.elf: fs/nfs-srv/main.cc user/common/mount_args.h user/common/open_files.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/nfs-srv/main.cc -o $(USER_DIR)/nfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/nfs-srv.o $(USER_LIB)

$(USER_DIR)/wm-srv.elf: gpu/wm-srv/main.cc user/common/psf_font.h user/common/read_all.h user/common/sort.h gpu/wm-srv/region.h user/common/drm2d.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c gpu/wm-srv/main.cc -o $(USER_DIR)/wm-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/wm-srv.o $(USER_LIB)

$(USER_DIR)/hfs-srv.elf: fs/hfs-srv/main.cc include/fs/compose.h user/common/lru_cache.h user/common/access.h user/common/path_walk.h user/common/vec.h user/common/fs_space.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/hfs-srv/main.cc -o $(USER_DIR)/hfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hfs-srv.o $(USER_LIB)

$(USER_DIR)/udf-srv.elf: fs/udf-srv/main.cc user/common/access.h user/common/path_walk.h user/common/vec.h user/common/fs_space.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/udf-srv/main.cc -o $(USER_DIR)/udf-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/udf-srv.o $(USER_LIB)

$(USER_DIR)/squashfs-srv.elf: fs/squashfs-srv/main.cc user/common/access.h user/common/path_walk.h user/common/vec.h user/common/decompress.h user/common/fs_space.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/squashfs-srv/main.cc -o $(USER_DIR)/squashfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/squashfs-srv.o $(USER_LIB)

$(USER_DIR)/btrfs-srv.elf: fs/btrfs-srv/main.cc user/common/access.h user/common/path_walk.h include/fs/btrfs.h fs/btrfs-srv/btrfs.h fs/btrfs-srv/subvolume.h fs/btrfs-srv/log_replay.h fs/btrfs-srv/compression.h fs/btrfs-srv/scrub.h user/common/compress.h user/common/sort.h user/common/random.h user/common/crc32c.h user/common/decompress.h user/common/klog.h user/common/fs_space.h user/common/mount_args.h user/common/volume.h user/common/read_all.h user/common/open_files.h user/common/stop.h user/common/vec.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/btrfs-srv/main.cc -o $(USER_DIR)/btrfs-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/btrfs-srv.o $(USER_LIB)

$(USER_DIR)/smb-srv.elf: fs/smb-srv/main.cc include/fs/upcase.h user/common/access.h $(wildcard include/crypto/*.h) user/common/mount_args.h user/common/open_files.h user/common/vec.h user/common/klog.h user/common/random.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c fs/smb-srv/main.cc -o $(USER_DIR)/smb-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/smb-srv.o $(USER_LIB)

$(USER_DIR)/devmgr.elf: srv/devmgr/main.cc user/common/pci_client.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c srv/devmgr/main.cc -o $(USER_DIR)/devmgr.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/devmgr.o $(USER_LIB)

HID_CORE_HDRS := hid/core/hid_report.h hid/core/hid_input.h $(HID_DRV_H) user/common/vec.h include/usr/usr.h $(ABI_HDRS)
USB_HID_OBJS := $(USB_CLIENT_OBJS) $(USER_DIR)/usb_hid.o $(USER_DIR)/hid_report.o $(USER_DIR)/hid_input.o

$(USER_DIR)/hid_report.o $(USER_DIR)/hid_input.o: $(USER_DIR)/%.o: hid/core/%.cc $(HID_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

HID_DRV_OBJS := \
	$(USER_DIR)/hid_probe.o \
	$(USER_DIR)/hid_ipc.o \
	$(USER_DIR)/hid_ps2.o \
	$(USER_DIR)/hid_i2c.o \
	$(USER_DIR)/apple_spi.o \
	$(USER_DIR)/hid_apple_spi.o \
	$(USER_DIR)/hid_apple_dockchannel.o \
	$(USER_DIR)/acpi_client_client.o \
	$(USER_DIR)/hid_ioc3_ps2.o \
	$(USER_DIR)/hid_rk_gamepad.o \
	$(USER_DIR)/hid_gameport.o \
	$(USER_DIR)/hid_virtio.o \
	$(USB_HID_OBJS)

$(USER_DIR)/usb_client.o $(USER_DIR)/usb_desc.o $(USER_DIR)/usb_pipe.o: $(USER_DIR)/%.o: usb/core/%.cc $(USB_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_hid.o: usb/core/usb_hid.cc usb/core/usb_hid.h $(USB_HDRS) $(HID_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -Ihid -c $< -o $@

$(USER_DIR)/usb_ohci.o $(USER_DIR)/usb_uhci.o $(USER_DIR)/usb_ehci.o $(USER_DIR)/usb_xhci.o $(USER_DIR)/usb_dwc2.o $(USER_DIR)/usb_dwc3.o: $(USER_DIR)/usb_%.o: usb/hcd/%.cc $(USB_HDRS) usb/hcd/apple_atcphy.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_srv.o: usb/usb-srv/main.cc user/common/stop.h $(USB_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb_bus.o: usb/usb-srv/bus.cc $(USB_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iusb -c $< -o $@

$(USER_DIR)/usb-srv.elf: $(USB_SRV_OBJS) $(USER_LIB) $(USER_LD)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USB_SRV_OBJS) $(USER_LIB)

$(USER_DIR)/hid_ipc.o: hid/drivers/hid-ipc/driver.cc $(HID_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_rk_gamepad.o: hid/drivers/rk-gamepad/driver.cc $(HID_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_gameport.o: hid/drivers/gameport/driver.cc hid/drivers/gameport/probe.h $(HID_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_probe.o: hid/drivers/probe.cc $(HID_DRV_H) usb/core/usb_hid.h $(USB_HDRS) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -Iusb -c $< -o $@

$(USER_DIR)/hid_ps2.o: hid/drivers/ps2/driver.cc $(HID_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_i2c.o: hid/drivers/i2c-hid/driver.cc $(HID_CORE_HDRS) i2c/client/client.h acpi/client/client.h acpi/client/value.h user/common/klog.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -I. -c $< -o $@

$(USER_DIR)/hid_apple_spi.o: hid/drivers/apple-spi-hid/driver.cc spi/apple_spi.h $(HID_CORE_HDRS) $(HID_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -I. -c $< -o $@

$(USER_DIR)/hid_apple_dockchannel.o: hid/drivers/apple-dockchannel-hid/driver.cc user/common/apple_dockchannel.h $(HID_CORE_HDRS) $(HID_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -I. -c $< -o $@

$(USER_DIR)/hid_ioc3_ps2.o: hid/drivers/ioc3-ps2/driver.cc $(HID_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/hid_virtio.o: hid/drivers/virtio-input/driver.cc $(HID_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c $< -o $@

$(USER_DIR)/virtio-input-drv.elf: hid/drivers/virtio-input/main.cc $(USER_DIR)/hid_virtio.o $(USER_DIR)/hid_ps2.o $(HID_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c hid/drivers/virtio-input/main.cc -o $(USER_DIR)/virtio-input-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-input-drv.o $(USER_DIR)/hid_virtio.o $(USER_DIR)/hid_ps2.o $(USER_LIB)

$(USER_DIR)/bochs-vbe-drv.elf: gpu/drivers/bochs-vbe/main.cc $(USER_DIR)/fb_bochs.o gpu/drivers/fb_drv.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c gpu/drivers/bochs-vbe/main.cc -o $(USER_DIR)/bochs-vbe-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/bochs-vbe-drv.o $(USER_DIR)/fb_bochs.o $(USER_LIB)

$(USER_DIR)/virtio-gpu-drv.elf: gpu/drivers/virtio-gpu/main.cc $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -c gpu/drivers/virtio-gpu/main.cc -o $(USER_DIR)/virtio-gpu-drv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/virtio-gpu-drv.o $(USER_LIB)

$(USER_DIR)/hid-srv.elf: hid/hid-srv/main.cc hid/hid-srv/display_idle.h user/common/brightness.h user/common/open_files.h user/common/ready_files.h user/common/terminal_input.h user/common/vec.h $(HID_DRV_H) $(HID_DRV_OBJS) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ihid -c hid/hid-srv/main.cc -o $(USER_DIR)/hid-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/hid-srv.o $(HID_DRV_OBJS) $(USER_LIB)

SND_INGENIC_OBJS := $(patsubst %,$(USER_DIR)/snd_ingenic_%.o,driver player codec aic)
SND_DRV_OBJS := \
	$(USER_DIR)/snd_probe.o \
	$(USER_DIR)/snd_a64_audio.o \
	$(USER_DIR)/snd_bcm_pwm.o \
	$(USER_DIR)/snd_bcm_pwm_player.o \
	$(USER_DIR)/snd_bcm_hdmi.o \
	$(USER_DIR)/snd_bcm_hdmi_player.o \
	$(USER_DIR)/snd_rk817.o \
	$(USER_DIR)/snd_apple_mca.o \
	$(SND_INGENIC_OBJS) \
	$(USER_DIR)/snd_hda.o \
	$(USER_DIR)/snd_ac97.o \
	$(USER_DIR)/snd_virtio.o \
	$(USER_DIR)/snd_rad1.o \
	$(USER_DIR)/snd_usb_audio.o \
	$(USER_DIR)/snd_sb16.o \
	$(USER_DIR)/snd_gus.o \
	$(USER_DIR)/snd_opl3.o \
	$(USER_DIR)/snd_mpu401.o \
	$(USB_CLIENT_OBJS)

$(USER_DIR)/snd_probe.o: snd/drivers/probe.cc $(SND_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_a64_audio.o: snd/drivers/sun50i-a64/driver.cc $(SND_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_bcm_pwm.o: snd/drivers/bcm-pwm/driver.cc snd/drivers/bcm-pwm/player.h snd/drivers/bcm-common/ring_player.h include/hal/bcm_mbox.h $(SND_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_bcm_pwm_player.o: snd/drivers/bcm-pwm/player.cc snd/drivers/bcm-pwm/player.h snd/drivers/bcm-common/ring_player.h user/common/hwio.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_bcm_hdmi.o: snd/drivers/bcm-hdmi/driver.cc snd/drivers/bcm-hdmi/player.h snd/drivers/bcm-common/ring_player.h include/hal/bcm_mbox.h $(SND_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_bcm_hdmi_player.o: snd/drivers/bcm-hdmi/player.cc snd/drivers/bcm-hdmi/player.h snd/drivers/bcm-common/ring_player.h user/common/hwio.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_rk817.o: snd/drivers/rk817/driver.cc $(SND_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_ingenic_%.o: snd/drivers/ingenic-aic/%.cc $(wildcard snd/drivers/ingenic-aic/*.h) user/common/ingenic_pdma.h user/common/hwio.h user/common/shm_map.h user/common/klog.h $(SND_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_apple_mca.o: snd/drivers/apple-mca/driver.cc $(SND_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_hda.o: snd/drivers/hda/driver.cc snd/drivers/hda/cnl.h snd/drivers/hda/dmic.h user/common/read_all.h $(SND_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_ac97.o: snd/drivers/ac97/driver.cc $(SND_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_virtio.o: snd/drivers/virtio-snd/driver.cc user/common/virtio.h include/hw/virtio.h $(SND_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_rad1.o: snd/drivers/sgi-rad1/driver.cc $(SND_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_usb_audio.o: snd/drivers/usb-audio/driver.cc $(SND_DRV_H) $(USB_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -Iusb -c $< -o $@

$(USER_DIR)/snd_sb16.o: snd/drivers/sb16/driver.cc $(HW_HDRS) $(SND_DRV_H) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_gus.o: snd/drivers/gus/driver.cc $(HW_HDRS) $(SND_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_opl3.o: snd/drivers/opl3/driver.cc $(HW_HDRS) $(SND_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd_mpu401.o: snd/drivers/mpu401/driver.cc $(HW_HDRS) $(SND_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

SND_SRV_OBJS := $(patsubst %,$(USER_DIR)/snd-srv_%.o,main card fm midi output stream)

$(SND_SRV_OBJS): $(USER_DIR)/snd-srv_%.o: snd/snd-srv/%.cc $(wildcard snd/snd-srv/*.h) user/common/vec.h user/common/mem.h $(SND_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Isnd -c $< -o $@

$(USER_DIR)/snd-srv.elf: $(SND_SRV_OBJS) $(SND_DRV_OBJS) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(SND_SRV_OBJS) $(SND_DRV_OBJS) $(USER_LIB)

BT_HDRS := \
	bt/core/bt_types.h \
	bt/core/hci.h \
	bt/core/l2cap.h \
	bt/core/smp.h \
	bt/core/bond_store.h \
	bt/core/sdp.h \
	bt/core/gatt.h \
	bt/profiles/hid.h \
	bt/profiles/sbc.h \
	bt/profiles/aptx.h \
	bt/profiles/a2dp.h \
	bt/drivers/btmtk.h \
	bt/drivers/usb_hci.h \
	bt/drivers/uart_hci.h

BT_CORE_OBJS := \
	$(USER_DIR)/bt_hci.o \
	$(USER_DIR)/bt_l2cap.o \
	$(USER_DIR)/bt_smp.o \
	$(USER_DIR)/bt_sdp.o \
	$(USER_DIR)/bt_gatt.o

BT_PROFILE_OBJS := \
	$(USER_DIR)/bt_hid.o \
	$(USER_DIR)/bt_sbc.o \
	$(USER_DIR)/bt_aptx.o \
	$(USER_DIR)/bt_a2dp.o

BT_DRV_OBJS := \
	$(USER_DIR)/bt_btmtk.o \
	$(USER_DIR)/bt_usb_hci.o \
	$(USER_DIR)/bt_uart_hci.o \
	$(USB_CLIENT_OBJS)

$(filter-out $(USER_DIR)/bt_smp.o,$(BT_CORE_OBJS)): $(USER_DIR)/bt_%.o: bt/core/%.cc $(BT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -Inet -c $< -o $@

$(USER_DIR)/bt_smp.o: bt/core/smp.cc $(BT_HDRS) $(ABI_HDRS) $(wildcard include/crypto/*.h)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Wno-unused-function -I. -c $< -o $@

$(BT_PROFILE_OBJS): $(USER_DIR)/bt_%.o: bt/profiles/%.cc $(BT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/bt_btmtk.o: bt/drivers/btmtk.cc $(BT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/bt_usb_hci.o: bt/drivers/usb_hci.cc $(BT_HDRS) $(USB_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -Iusb -c $< -o $@

$(USER_DIR)/bt_uart_hci.o: bt/drivers/uart_hci.cc $(BT_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -c $< -o $@

$(USER_DIR)/bt-srv.elf: bt/bt-srv/main.cc $(BT_HDRS) $(BT_CORE_OBJS) $(BT_PROFILE_OBJS) $(BT_DRV_OBJS) $(USB_HDRS) $(ABI_HDRS) user/common/klog.h user/common/random.h user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -Iusb -c bt/bt-srv/main.cc -o $(USER_DIR)/bt-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/bt-srv.o $(BT_CORE_OBJS) $(BT_PROFILE_OBJS) $(BT_DRV_OBJS) $(USER_LIB)

$(USER_DIR)/uvc-srv.elf: usb/uvc-srv/main.cc $(USB_CLIENT_OBJS) $(USB_HDRS) $(ABI_HDRS) user/common/klog.h user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -I. -Iusb -c usb/uvc-srv/main.cc -o $(USER_DIR)/uvc-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/uvc-srv.o $(USB_CLIENT_OBJS) $(USER_LIB)

# In-process native JIT library (librivr.a) for 2D/3D software GPU acceleration.
RIVR_JIT_BACKEND :=
ifeq ($(ARCH),x86_64)
  RIVR_JIT_BACKEND := x86
  RIVR_JIT_DEFINE  := RIVR_BACKEND_X86
else ifeq ($(ARCH),x86)
  RIVR_JIT_BACKEND := x86
  RIVR_JIT_DEFINE  := RIVR_BACKEND_X86
else ifeq ($(ARCH),aarch64)
  RIVR_JIT_BACKEND := arm
  RIVR_JIT_DEFINE  := RIVR_BACKEND_ARM
else ifeq ($(ARCH),arm)
  RIVR_JIT_BACKEND := arm32
  RIVR_JIT_DEFINE  := RIVR_BACKEND_ARM32
else ifneq ($(filter riscv64 riscv32,$(ARCH)),)
  RIVR_JIT_BACKEND := riscv
  RIVR_JIT_DEFINE  := RIVR_BACKEND_RISCV
else ifneq ($(filter ppc ppc64 ppc64le,$(ARCH)),)
  RIVR_JIT_BACKEND := ppc
  RIVR_JIT_DEFINE  := RIVR_BACKEND_PPC
else ifeq ($(ARCH),mips64)
  RIVR_JIT_BACKEND := mips
  RIVR_JIT_DEFINE  := RIVR_BACKEND_MIPS
else ifneq ($(filter sparc sparc64,$(ARCH)),)
  RIVR_JIT_BACKEND := sparc
  RIVR_JIT_DEFINE  := RIVR_BACKEND_SPARC
else ifeq ($(ARCH),ia64)
  RIVR_JIT_BACKEND := ia64
  RIVR_JIT_DEFINE  := RIVR_BACKEND_IA64
else ifeq ($(ARCH),alpha)
  RIVR_JIT_BACKEND := alpha
  RIVR_JIT_DEFINE  := RIVR_BACKEND_ALPHA
else ifeq ($(ARCH),hppa)
  RIVR_JIT_BACKEND := hppa
  RIVR_JIT_DEFINE  := RIVR_BACKEND_HPPA
else ifeq ($(ARCH),i860)
  RIVR_JIT_BACKEND := i860
  RIVR_JIT_DEFINE  := RIVR_BACKEND_I860
  RIVR_JIT_HOST    := i860
else ifneq ($(filter mipsel mips,$(ARCH)),)
  RIVR_JIT_BACKEND := mips
  RIVR_JIT_DEFINE  := RIVR_BACKEND_MIPS
  RIVR_JIT_HOST    := $(ARCH)
endif

# The software pipe uses threads and atomics with or without the JIT
GPU_LIBC_FLAGS := -Iinclude/c++ -Iinclude/libc
ifneq ($(RIVR_JIT_BACKEND),)
RIVR_JIT_DIR  := build/$(ARCH)/rivr
RIVR_JIT_LIB  := build/$(ARCH)/librivr.a
RIVR_JIT_SRCS := $(filter-out rivr/comp/main.cc rivr/comp/compile.cc rivr/comp/prelude.cc,$(sort $(wildcard rivr/comp/*.cc))) \
                 $(sort $(wildcard rivr/codegen/*.cc)) \
                 $(sort $(wildcard rivr/codegen/$(RIVR_JIT_BACKEND)/*.cc))
RIVR_JIT_OBJS := $(RIVR_JIT_SRCS:rivr/%.cc=$(RIVR_JIT_DIR)/%.o) $(RIVR_JIT_DIR)/comp/compile.o
RIVR_JIT_CXXFLAGS := $(filter-out -std=c++20 -Werror,$(USER_CXXFLAGS)) -std=c++17 \
                     -Iinclude/c++ -Iinclude/libc -Irivr -Irivr/comp -D$(RIVR_JIT_DEFINE) -DRIVR_NO_FRONT -DRIVR_NO_DLOPEN \
                     -Wno-unused-parameter -Wno-error $(if $(filter hppa,$(ARCH)),-O1) \
                     $(if $(RIVR_JIT_HOST),-DRIVR_HOST_TARGET=\"$(RIVR_JIT_HOST)\")
GPU_JIT_FLAGS := -DGPU_HAVE_RIVR_JIT=1 $(GPU_LIBC_FLAGS) -isystem rivr -isystem rivr/comp

# A rivr pin change has to rebuild what includes its headers
RIVR_HDRS := $(wildcard rivr/comp/*.h rivr/codegen/*.h rivr/codegen/*/*.h rivr/front/*.h rivr/front/c/*.h) $(LIBC_HDRS) $(LIBCXX_HEADERS)

$(RIVR_JIT_DIR)/%.o: rivr/%.cc $(RIVR_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(RIVR_JIT_CXXFLAGS) -c $< -o $@

$(RIVR_JIT_LIB): $(RIVR_JIT_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@ $(RIVR_JIT_OBJS)

# Native on-target rivr compiler (/bin/rivr in disk.img)
RIVR_NATIVE_DIR      := build/$(ARCH)/rivr-native
RIVR_NATIVE_SRCS     := rivr/comp/main.cc rivr/comp/compile.cc rivr/comp/prelude.cc rivr/codegen/jit.cc \
                        $(sort $(wildcard rivr/front/*.cc)) \
                        $(sort $(wildcard rivr/front/c/*.cc))
RIVR_NATIVE_OBJS     := $(RIVR_NATIVE_SRCS:rivr/%.cc=$(RIVR_NATIVE_DIR)/%.o)
RIVR_NATIVE_CXXFLAGS := $(filter-out -DRIVR_NO_FRONT -DRIVR_HOST_TARGET=%,$(RIVR_JIT_CXXFLAGS)) -DRIVR_HOST_TARGET=\"$(RIVR_TARGET)\"

$(RIVR_NATIVE_DIR)/%.o: rivr/%.cc $(RIVR_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(RIVR_NATIVE_CXXFLAGS) -c $< -o $@

$(USER_DIR)/rivr_native.elf: $(RIVR_NATIVE_OBJS) $(filter-out %/comp/compile.o %/codegen/jit.o,$(RIVR_JIT_OBJS)) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(RIVR_NATIVE_OBJS) $(filter-out %/comp/compile.o %/codegen/jit.o,$(RIVR_JIT_OBJS)) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LIB)
# The objects built with GPU_JIT_FLAGS include the rivr headers, too
$(USER_DIR)/gpu_shader_jit.o $(USER_DIR)/gpu_sw_pipe_rast_jit.o $(USER_DIR)/gpu_sw_2d_jit.o $(USER_DIR)/fb_common_tnl.o $(filter %/jit_flags.o %/jit_insns.o %/jit_lower.o %/jit_memory.o,$(VRTL_OBJS)): $(RIVR_HDRS)
$(USER_DIR)/ext2_vrtl.elf: $(RIVR_JIT_LIB)
else
RIVR_JIT_LIB  :=
GPU_JIT_FLAGS := $(GPU_LIBC_FLAGS)
endif
# gpu-srv links libc, so it needs CRT startup to initialize TLS before probing.
$(USER_DIR)/gpu-srv.elf: private USER_CXXFLAGS += -DGPU_LIBC_ENTRY

GPU_CORE_HDRS := $(wildcard gpu/core/*.h gpu/core/shader/*.h gpu/core/util/*.h) $(ABI_HDRS) user/common/vec.h user/common/mem.h \
	user/common/session.h user/common/lock.h user/common/tlsf.h user/common/ring_client.h user/common/shm_map.h include/libc/setjmp.h include/usr/usr.h
FB_DRV_H := gpu/pnv_profile.h gpu/drivers/fb_drv.h gpu/drivers/probe_scope.h $(GPU_CORE_HDRS)
GPU_SHADER_OBJS := $(USER_DIR)/gpu_shader_ir.o $(USER_DIR)/gpu_shader_webs.o $(USER_DIR)/gpu_shader_fragtest.o $(USER_DIR)/gpu_shader_doubles.o \
	$(USER_DIR)/gpu_shader_interp.o $(if $(RIVR_JIT_BACKEND),$(USER_DIR)/gpu_shader_jit.o) $(USER_DIR)/gpu_pipe.o \
	$(USER_DIR)/gpu_sw_pipe.o $(USER_DIR)/gpu_sw_pipe_geom.o $(USER_DIR)/gpu_sw_pipe_rast.o $(if $(RIVR_JIT_BACKEND),$(USER_DIR)/gpu_sw_pipe_rast_jit.o) $(USER_DIR)/gpu_sw_pipe_blit.o \
	$(USER_DIR)/gpu_sw_pipe_fixed.o $(USER_DIR)/gpu_sw_tess.o $(USER_DIR)/gpu_sw_tex.o $(USER_DIR)/gpu_sw_2d.o $(if $(RIVR_JIT_BACKEND),$(USER_DIR)/gpu_sw_2d_jit.o,$(USER_DIR)/gpu_sw_nojit.o) $(USER_DIR)/gpu_sw_compute.o
GPU_SRV_OBJS := $(USER_DIR)/gpu_srv_pipe.o $(USER_DIR)/gpu_srv_sw.o $(USER_DIR)/gpu_srv_draw2d.o $(USER_DIR)/gpu_srv_draw2d_fs.o $(USER_DIR)/gpu_srv_drm_cs.o $(USER_DIR)/gpu_srv_drm_ctl.o
# The GPU core computes as written: the same results on ISAs with and without fused multiply-add (docs/sw-pipe.md)
$(USER_DIR)/gpu_%.o: private USER_CXXFLAGS += -ffp-contract=off
$(PIC_DIR)/gpu_%.o: private USER_PIC_CXXFLAGS += -ffp-contract=off
$(USER_DIR)/gl_shader_interp.o: private USER_CXXFLAGS += -ffp-contract=off
$(PIC_DIR)/gl_shader_interp.o: private USER_PIC_CXXFLAGS += -ffp-contract=off
GPU_VIDEO_SRCS := annexb av1 avc_headers convert decode encode framing h264 hevc jpeg nv12 rgb
GPU_SRV_OBJS += $(patsubst %,$(USER_DIR)/gpu_video_%.o,$(GPU_VIDEO_SRCS))

$(USER_DIR)/gpu_video_%.o: gpu/video/%.cc
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_shader_spirv.o $(USER_DIR)/gpu_glsl_spirv.o: $(wildcard gpu/core/shader/spirv/*)
$(USER_DIR)/gpu_shader_%.o: gpu/core/shader/%.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(GPU_JIT_FLAGS) -Igpu -c $< -o $@

GLSL_SRCS := binary builtins decimal eval join link lower lower_ops lower_expr opt parse parse_expr parse_type pp spirv util
GLSL_OBJS := $(patsubst %,$(USER_DIR)/gpu_glsl_%.o,$(GLSL_SRCS))

$(USER_DIR)/gpu_glsl_%.o: gpu/core/shader/glsl/%.cc gpu/core/shader/glsl/internal.h gpu/core/shader/glsl/parse_internal.h gpu/core/shader/glsl/lower_internal.h $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_sw_pipe.o $(USER_DIR)/gpu_sw_pipe_geom.o $(USER_DIR)/gpu_sw_pipe_rast.o $(USER_DIR)/gpu_sw_pipe_rast_jit.o $(USER_DIR)/gpu_sw_pipe_blit.o $(USER_DIR)/gpu_sw_pipe_fixed.o $(USER_DIR)/gpu_sw_tess.o $(USER_DIR)/gpu_sw_tex.o $(USER_DIR)/gpu_sw_2d.o $(USER_DIR)/gpu_sw_2d_jit.o $(USER_DIR)/gpu_sw_compute.o $(USER_DIR)/gpu_sw_nojit.o: $(USER_DIR)/gpu_sw_%.o: gpu/core/util/sw_%.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(GPU_JIT_FLAGS) -Igpu -c $< -o $@


$(USER_DIR)/gpu_pipe.o: gpu/core/pipe.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_srv_pipe.o: gpu/gpu-srv/pipe_srv.cc gpu/drivers/common/host_bindings.h gpu/gpu-srv/pipe_srv.h gpu/gpu-srv/work_log.h gpu/gpu-srv/draw2d.h gpu/gpu-srv/color_view.h gpu/drivers/common/tnl.h $(FB_DRV_H) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_srv_draw2d.o $(USER_DIR)/gpu_srv_draw2d_fs.o: $(USER_DIR)/gpu_srv_%.o: gpu/gpu-srv/%.cc gpu/gpu-srv/draw2d.h gpu/gpu-srv/color_view.h gpu/gpu-srv/draw2d_fs.h gpu/gpu-srv/pipe_srv.h gpu/gpu-srv/work_log.h $(FB_DRV_H) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_srv_sw.o: gpu/gpu-srv/sw_backend.cc gpu/gpu-srv/pipe_srv.h gpu/gpu-srv/work_log.h $(FB_DRV_H) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gl_arb.o $(PIC_DIR)/gl_arb.o: include/GL/krnl_fp.h
GPU_CORE_OBJS := \
	$(USER_DIR)/gpu_shader_arb.o \
	$(GPU_SHADER_OBJS) \
	$(USER_DIR)/gpu_ir_opt.o \
	$(USER_DIR)/gpu_ir_ff.o \
	$(USER_DIR)/gpu_ir_spirv.o \
	$(USER_DIR)/gpu_ir_tgsi.o \
	$(USER_DIR)/gpu_sw_tnl.o \
	$(USER_DIR)/gpu_prim_aa.o \
	$(USER_DIR)/gpu_line_vs.o \
	$(USER_DIR)/gpu_fallback_geom.o

# Code shared by the NVIDIA drivers: VBIOS, init scripts, PLLs, DDC/AUX, the NV50 and GF119 EVO
# displays, GF100 VM and PGRAPH helpers, the NV40-format vertex program compiler (NV4x, Tegra 2/3).
NVC_SRCS := bios init pll ddc disp vm_gf100 gr_gf100 dpaux disp_gf119 disp_gf119_dp vp/compile vp/emit vp/ra fp/compile
NVC_OBJS := $(patsubst %,$(USER_DIR)/fb_nvc_%.o,$(NVC_SRCS))
NVC_HDRS := gpu/drivers/nv-common/nv_mmio.h gpu/drivers/nv-common/gpu.h gpu/drivers/nv-common/bios.h gpu/drivers/nv-common/vm_gf100.h gpu/drivers/nv-common/gr_gf100.h \
	gpu/drivers/nv-common/g80_state.h gpu/drivers/nv-common/img_fmt.h gpu/drivers/nv-common/gf100_layout.h gpu/drivers/nv-common/gf100_3d.h gpu/drivers/nv-common/seg_ring.h \
	gpu/drivers/nv-common/init.h gpu/drivers/nv-common/pll.h gpu/drivers/nv-common/ddc.h $(wildcard gpu/drivers/nv-common/vp/*.h) $(wildcard gpu/drivers/nv-common/fp/*.h) \
	gpu/drivers/nv-common/disp.h gpu/drivers/nv-common/disp_gf119.h gpu/drivers/nv-common/dpaux.h gpu/drivers/common/mode.h gpu/drivers/common/edid.h $(I2C_CORE_HDRS) \
	gpu/core/util/range_heap.h gpu/core/vec.h user/common/vec.h $(FB_DRV_H) $(ABI_HDRS)

NVF_SRCS := driver vm fifo gr accel lost pipe compute prog sm20
NVF_CG_SRCS := isel ra emit
NVF_OBJS := $(patsubst %,$(USER_DIR)/fb_nvf_%.o,$(NVF_SRCS)) $(patsubst %,$(USER_DIR)/fb_nvf_cg_%.o,$(NVF_CG_SRCS))
NVF_HDRS := gpu/drivers/nv-fermi/cg/sm20_cg.h gpu/drivers/nv-fermi/cg/lir.h gpu/drivers/nv-kepler/cg/sm30.h gpu/drivers/nv-kepler/cg/kep_cg.h gpu/drivers/nv-fermi/nvf.h gpu/drivers/nv-fermi/accel.h gpu/drivers/nv-fermi/prog.h gpu/drivers/nv-fermi/pipe_int.h gpu/drivers/nv-fermi/sm20.h gpu/drivers/nv-fermi/gr_gf100_data.h gpu/drivers/nv-fermi/layout.h \
	$(NVC_HDRS) user/common/ring_client.h user/common/shm_map.h

NVK_SRCS := driver vm fifo ce gr grfw grload prog pipe compute
NVK_OBJS := $(patsubst %,$(USER_DIR)/fb_nvk_%.o,$(NVK_SRCS))
NVK_HDRS := gpu/drivers/nv-kepler/kep.h gpu/drivers/nv-kepler/grfw.h gpu/drivers/nv-kepler/pipe.h gpu/drivers/nv-kepler/cg/kep_cg.h gpu/drivers/nv-common/pipe_query.h gpu/drivers/nv-fermi/cg/sm20_cg.h gpu/drivers/nv-common/pushbuf.h gpu/drivers/nv-common/fifo_fence.h $(NVC_HDRS) \
	user/common/ring_client.h
NVK_CG_SRCS := kep_cg sm35
NVK_OBJS += $(patsubst %,$(USER_DIR)/fb_nvk_cg_%.o,$(NVK_CG_SRCS))
NVK_CG_HDRS := gpu/drivers/nv-kepler/cg/kep_cg.h gpu/drivers/nv-kepler/cg/sm35.h $(NVF_HDRS)

NVT_SRCS := driver vm fifo gr grctx grctx_gene accel accel3d pipe pipe_state pipe_blit compute
NVT_CG_SRCS := $(basename $(notdir $(wildcard gpu/drivers/nv-tesla/cg/*.cc)))
NVT_OBJS := $(patsubst %,$(USER_DIR)/fb_nvt_%.o,$(NVT_SRCS)) $(patsubst %,$(USER_DIR)/fb_nvt_cg_%.o,$(NVT_CG_SRCS))
NVT_HDRS := gpu/drivers/nv-tesla/nvt.h gpu/drivers/nv-tesla/accel.h gpu/drivers/nv-tesla/grctx_int.h gpu/drivers/nv-tesla/pipe_int.h $(wildcard gpu/drivers/nv-tesla/cg/*.h) \
	gpu/core/mem.h user/common/mem.h gpu/core/shader/ir.h gpu/core/pipe.h $(NVC_HDRS) user/common/ring_client.h user/common/shm_map.h

# Render code shared by the Intel drivers, built for each of them
INTEL_RENDER := render render_rect render_shadow render_native render_hiz render_ms render_pipe render_index render_query render_fmt
INTEL_RENDER_HDRS := gpu/drivers/intel-common/render.h gpu/drivers/common/shader_cache.h gpu/drivers/intel-common/render_state.h gpu/drivers/intel-common/render_compute.h gpu/drivers/intel-common/device.h gpu/drivers/intel-common/hang.h gpu/core/util/sw_fmt.h gpu/core/pipe.h gpu/drivers/intel-xe/eu/cg.h

INTEL_AVC_HDRS := $(wildcard gpu/drivers/intel-common/avc*.h) $(wildcard gpu/drivers/intel-common/video_*.h)
GEN6_OBJS := $(patsubst %,$(USER_DIR)/fb_gen6_%.o,driver avc_packets avc_pak video_decode video_encode video_present gt irq gtt ring blt rcs display outputs modeset modeset_hsw iclk tiles crc render_gen render_state render_state60 render_state70 render_compute render_compute60 render_compute70 layout watermark $(INTEL_RENDER)) $(USER_DIR)/fb_intel_io.o
GEN6_HDRS := $(INTEL_AVC_HDRS) $(wildcard gpu/video/*.h) user/common/cmdline.h $(wildcard gpu/drivers/intel-gen6/*.h) $(INTEL_RENDER_HDRS) gpu/drivers/intel-xe/eu/gen.h gpu/drivers/intel-common/io.h gpu/drivers/intel-common/gmbus.h gpu/drivers/intel-common/dp_aux.h gpu/drivers/intel-common/dp_link.h gpu/drivers/intel-common/ddi.h gpu/drivers/intel-common/wrpll.h gpu/drivers/intel-common/wrpll_tables.h gpu/drivers/common/mode.h gpu/drivers/intel-xe/mmio.h gpu/core/util/range_heap.h \
	gpu/core/vec.h user/common/vec.h gpu/core/mem.h user/common/mem.h user/common/lru_cache.h $(FB_DRV_H) $(ABI_HDRS) \
	include/abi/pci.h user/common/ring_client.h user/common/stop.h user/common/shm_map.h

# fb_intel_io.o comes with GEN6_OBJS
GEN8_OBJS := $(patsubst %,$(USER_DIR)/fb_gen8_%.o,driver vcs avc_packets avc_pak video_decode video_encode video_present uncore topology gtt ppgtt lrc engine blt display display_ddi display_skl display_icl display_chv dpio_chv pll \
	layout rcs render_state render_depth render_compute $(INTEL_RENDER))
GEN8_HDRS := $(INTEL_AVC_HDRS) $(wildcard gpu/video/*.h) user/common/cmdline.h $(wildcard gpu/drivers/intel-gen8/*.h) $(INTEL_RENDER_HDRS) gpu/drivers/intel-xe/eu/gen.h gpu/drivers/intel-common/io.h gpu/drivers/intel-common/gmbus.h gpu/drivers/intel-common/dp_aux.h gpu/drivers/intel-common/ddi.h gpu/drivers/intel-common/dp_link.h gpu/drivers/intel-common/wrpll.h gpu/drivers/intel-common/wrpll_tables.h gpu/drivers/common/mode.h gpu/drivers/intel-common/hang.h gpu/drivers/intel-common/devid.h \
	gpu/drivers/intel-xe/mmio.h gpu/core/util/range_heap.h gpu/core/vec.h user/common/vec.h gpu/core/mem.h user/common/mem.h user/common/lru_cache.h \
	$(FB_DRV_H) $(ABI_HDRS) include/abi/pci.h user/common/ring_client.h

XE_SRCS := driver uncore mem mtl disp_core disp14 cx0 tc14 dpll ddi modeset display display_fw platform engine blt tiles rcs render_gen render_state render_depth render_compute render_state125 render_depth125 render_compute125 layout $(INTEL_RENDER)
XE_EU_SRCS := gen encode flow msg swsb isel fp64 stage geom geom60 tess tess75 compute compute60 opt sched ra spill legalize cg
XE_OBJS := $(patsubst %,$(USER_DIR)/fb_xe_%.o,$(XE_SRCS)) $(patsubst %,$(USER_DIR)/fb_xe_eu_%.o,$(XE_EU_SRCS))
XE_HDRS := gpu/drivers/intel-xe/xe.h gpu/drivers/intel-xe/render_cmd.h gpu/drivers/intel-xe/render_gen.h gpu/drivers/intel-xe/xe_genxml125.h gpu/drivers/intel-xe/eu/gen.h gpu/drivers/intel-xe/gt.h $(INTEL_RENDER_HDRS) \
	gpu/drivers/intel-xe/xe_genxml.h gpu/drivers/intel-xe/eu/cg.h gpu/core/util/sw_fmt.h gpu/drivers/intel-xe/regs.h gpu/drivers/intel-xe/mmio.h \
	gpu/drivers/intel-xe/display.h gpu/drivers/intel-common/gmbus.h gpu/drivers/intel-common/dp_aux.h gpu/drivers/intel-common/dp_link.h gpu/drivers/intel-xe/xe_tables.h gpu/drivers/intel-common/devid.h gpu/drivers/common/mode.h \
	gpu/core/util/range_heap.h gpu/core/vec.h user/common/vec.h gpu/core/mem.h user/common/mem.h gpu/core/pipe.h $(FB_DRV_H) \
	$(ABI_HDRS) user/common/ring_client.h user/common/stop.h user/common/shm_map.h

RDNA_SRCS := driver rdna_vcn rdna_vcn_packets rdna_enc_packets rdna_av1 rdna_av1_cdf rdna_hevc rdna_jpeg \
             rdna_device rdna_gart rdna_cg rdna_queue rdna_fw rdna_pipe rdna_pipe3d rdna_pipe3d_draw rdna_gfx_ring rdna_graphics_cg rdna_format rdna_draw rdna_raster rdna_discovery rdna_gfx11 rdna_smu rdna_dcn
RDNA_OBJS := $(patsubst %,$(USER_DIR)/fb_rdna_%.o,$(RDNA_SRCS))
SGI_IMPACT_SRCS := driver impact_board impact_fifo impact_dma impact_display impact_2d impact_mode impact_vfc impact_ddc impact_ge impact_ge_fw impact_3d impact_tex
SGI_IMPACT_OBJS := $(patsubst %,$(USER_DIR)/fb_sgi_impact_%.o,$(SGI_IMPACT_SRCS))

MALI_VALHALL_OBJS := $(patsubst %,$(USER_DIR)/fb_mali_valhall_%.o,driver device)
SUN_FFB_OBJS := $(patsubst %,$(USER_DIR)/fb_sun_ffb_%.o,driver ffb_2d ffb_display ffb_3d ffb_fog afb)
QCOM_ADRENO_SRCS := driver chip hfi rpmh mmu gmu gpu layout cs fmt desc border ir3_isa rt gfx prim vfd blit tex mem prog surf queue hooks draw ir3_cg ir3_ra ir3_emit compute render static_regs
QCOM_ADRENO_OBJS := $(patsubst %,$(USER_DIR)/fb_qcom_adreno_%.o,$(QCOM_ADRENO_SRCS))
BCM_V3D_OBJS := $(patsubst %,$(USER_DIR)/fb_bcm_v3d_%.o,driver device mem job selftest arena batch pipe texture state cl_decode qpu tiling \
	draw clear blit query cg_isel cg_ra cg_sched)
BCM_VC4_OBJS := $(patsubst %,$(USER_DIR)/fb_bcm_vc4_%.o,driver device power job selftest batch pipe texture tiling state cl_decode qpu \
	draw clear query cg_isel cg_ra cg_sched)
VIVANTE_GC_OBJS := $(patsubst %,$(USER_DIR)/fb_vivante_gc_%.o,driver hwdb device mem batch selftest cg tex pipe draw)
NVIDIA_TEGRA_SRCS := driver core_krnl mem_krnl accel2d soc mmu host1x device gr2d dc hdmi ddc disp_clk \
	gr3d_tex gr3d_job gr3d_prog gr3d_draw gr3d_pipe gr3d_fallback fp/gfp_emit fp/gfp_front fp/gfp_opt fp/gfp_sched
NVIDIA_TEGRA_OBJS := $(patsubst %,$(USER_DIR)/fb_nvidia_tegra_%.o,$(NVIDIA_TEGRA_SRCS))
# Platform (SoC and machine) display drivers and render engines, built and probed only on the arches of their
# platforms. Each has its objects, and a probe.cc entry: FB_PROBE_ X(kind, probe) or FB_RENDER_ X(attach, displays).
FB_PLATFORM_arm := bcm-vc4 nvidia-tegra vivante-gc
FB_PLATFORM_aarch64 := apple-dcp apple-agx bcm-vc4 bcm-v3d sunxi-de2 rk-vop mali-400 mali-bifrost mali-valhall qcom-adreno vivante-gc
FB_PLATFORM_riscv64 := sunxi-de2 pvr-rogue
FB_PLATFORM_ppc := nubus-fb
FB_PLATFORM_ppc64 := sony-rsx
FB_PLATFORM_sparc64 := sun-ffb
FB_PLATFORM_m68k := next-fb x68k-fb
FB_PLATFORM_mipsel := ingenic-lcdc ingenic-sgx
FB_PLATFORM_mips64 := sgi-vpro sgi-impact sgi-crime
FB_PLATFORM_i860 := samsung-magic2-fb

# Apple DCP and AGX are probed from gpu-srv main.cc through weak symbols
FB_OBJS_apple-dcp := $(USER_DIR)/fb_apple_dcp.o
FB_OBJS_apple-agx := $(USER_DIR)/fb_apple_agx.o $(patsubst %,$(USER_DIR)/fb_apple_agx_%.o,isa cg cg_ra desc format layout encode hooks gs fwmem fw submit scratch)
FB_OBJS_bcm-vc4 := $(BCM_VC4_OBJS)
FB_PROBE_bcm-vc4 := X(kPlatformBcmVc4Disp,probe_bcm_vc4)
FB_RENDER_bcm-vc4 := X(attach_bcm_vc4_v3d,kOnPlatformFb)
FB_OBJS_bcm-v3d := $(BCM_V3D_OBJS)
FB_RENDER_bcm-v3d := X(attach_bcm_v3d,kOnPlatformFb)
FB_OBJS_nvidia-tegra := $(NVIDIA_TEGRA_OBJS)
FB_PROBE_nvidia-tegra := X(kPlatformTegra,probe_nvidia_tegra)
FB_OBJS_ingenic-lcdc := $(patsubst %,$(USER_DIR)/fb_ingenic_lcdc_%.o,driver display lcdc) $(USER_DIR)/fb_common_dw_hdmi.o
FB_PROBE_ingenic-lcdc := X(kPlatformIngenicLcdc,probe_ingenic_lcdc)
FB_OBJS_ingenic-sgx := $(USER_DIR)/fb_ingenic_sgx.o
FB_RENDER_ingenic-sgx := X(attach_ingenic_sgx,kOnPlatformFb)
FB_OBJS_sunxi-de2 := $(USER_DIR)/fb_sunxi_de2.o $(USER_DIR)/fb_common_dw_hdmi.o
FB_PROBE_sunxi-de2 := X(kPlatformSunxiDe2,probe_sunxi_de2)
FB_OBJS_rk-vop := $(USER_DIR)/fb_rk_vop.o
FB_PROBE_rk-vop := X(kPlatformRkVop,probe_rk_vop)
FB_OBJS_mali-400 := $(USER_DIR)/fb_mali400.o $(USER_DIR)/fb_mali400_mali_render.o
FB_RENDER_mali-400 := X(attach_mali400,kOnBootFb)
FB_OBJS_mali-bifrost := $(USER_DIR)/fb_mali_bifrost.o
FB_RENDER_mali-bifrost := X(attach_mali_bifrost,kOnPlatformFb|kOnBootFb)
FB_OBJS_mali-valhall := $(MALI_VALHALL_OBJS)
FB_RENDER_mali-valhall := X(attach_mali_valhall,kOnPlatformFb|kOnBootFb)
FB_OBJS_qcom-adreno := $(QCOM_ADRENO_OBJS)
FB_RENDER_qcom-adreno := X(attach_qcom_adreno,kOnPlatformFb|kOnBootFb)
FB_OBJS_pvr-rogue := $(USER_DIR)/fb_pvr_rogue.o $(patsubst %,$(USER_DIR)/fb_pvr_rogue_%.o,boot rt pipe tri raster tri_capture cs_data pds usc cdm)
FB_RENDER_pvr-rogue := X(attach_pvr_rogue,kOnBootFb)
FB_OBJS_nubus-fb := $(USER_DIR)/fb_nubus_fb.o
FB_PROBE_nubus-fb := X(kPlatformPdmFb,probe_pdm_fb) X(kPlatformValkyrieFb,probe_valkyrie_fb)
FB_OBJS_sun-ffb := $(SUN_FFB_OBJS)
FB_PROBE_sun-ffb := X(kPlatformSunFfb,probe_sun_ffb)
FB_OBJS_next-fb := $(USER_DIR)/fb_next_fb.o
FB_PROBE_next-fb := X(kPlatformNextFb,probe_next_fb)
FB_OBJS_x68k-fb := $(USER_DIR)/fb_x68k_fb.o
FB_PROBE_x68k-fb := X(kPlatformX68kFb,probe_x68k_fb)
FB_OBJS_sgi-vpro := $(USER_DIR)/fb_sgi_vpro.o $(patsubst %,$(USER_DIR)/fb_sgi_vpro_vpro_%.o,vtg dma 2d 3d display)
FB_PROBE_sgi-vpro := X(kPlatformSgiOdyssey,probe_sgi_vpro)
FB_OBJS_sgi-impact := $(SGI_IMPACT_OBJS)
FB_PROBE_sgi-impact := X(kPlatformSgiImpact,probe_sgi_impact)
FB_OBJS_sgi-crime := $(USER_DIR)/fb_sgi_crime.o $(patsubst %,$(USER_DIR)/fb_sgi_crime_crime_%.o,display 2d 3d)
FB_PROBE_sgi-crime := X(kPlatformSgiCrime,probe_sgi_crime)
FB_OBJS_samsung-magic2-fb := $(USER_DIR)/fb_samsung_magic2_fb.o
FB_OBJS_sony-rsx := $(USER_DIR)/fb_sony_rsx.o
FB_PROBE_sony-rsx := X(kPlatformSonyRsx,probe_sony_rsx)
FB_PROBE_samsung-magic2-fb := X(kPlatformMagicst2Fb,probe_samsung_magic2_fb)
FB_OBJS_vivante-gc := $(VIVANTE_GC_OBJS)
FB_RENDER_vivante-gc := X(attach_vivante_gc,kOnPlatformFb|kOnBootFb)

FB_PLATFORM_OBJS := $(foreach d,$(FB_PLATFORM_$(ARCH)),$(FB_OBJS_$(d)))
$(USER_DIR)/fb_probe.o: private USER_CXXFLAGS += '-DFB_PLATFORM_DRIVERS(X)=$(foreach d,$(FB_PLATFORM_$(ARCH)),$(FB_PROBE_$(d)))' \
	'-DFB_PLATFORM_RENDER(X)=$(foreach d,$(FB_PLATFORM_$(ARCH)),$(FB_RENDER_$(d)))'
$(USER_DIR)/fb_probe.o: Makefile

VMWARE_SVGA_OBJS := $(patsubst %,$(USER_DIR)/fb_vmware_svga_%.o,driver gb cmdbuf mem display sm4 expand pipe query)
FB_DRV_OBJS := \
	$(USER_DIR)/fb_probe.o \
	$(USER_DIR)/fb_boot.o \
	$(FB_PLATFORM_OBJS) \
	$(USER_DIR)/fb_visfx.o \
	$(USER_DIR)/fb_visfx_visfx_mem.o \
	$(USER_DIR)/fb_visfx_visfx_2d.o \
	$(USER_DIR)/fb_visfx_visfx_3d.o \
	$(USER_DIR)/fb_visfx_visfx_display.o \
	$(USER_DIR)/fb_matrox.o \
	$(USER_DIR)/fb_matrox_mga_display.o \
	$(USER_DIR)/fb_matrox_mga_pll.o \
	$(USER_DIR)/fb_matrox_mga_server.o \
	$(USER_DIR)/fb_matrox_mga_2d.o \
	$(USER_DIR)/fb_matrox_mga_3d.o \
	$(USER_DIR)/fb_matrox_mga_tvp3026.o \
	$(USER_DIR)/fb_3dfx.o \
	$(USER_DIR)/fb_3dfx_voodoo_display.o \
	$(USER_DIR)/fb_3dfx_voodoo_2d.o \
	$(USER_DIR)/fb_3dfx_voodoo_3d.o \
	$(USER_DIR)/fb_3dfx_voodoo_tiles.o \
	$(USER_DIR)/fb_3dfx_sst_init.o \
	$(USER_DIR)/fb_3dfx_sst_display.o \
	$(USER_DIR)/fb_3dfx_sst_2d.o \
	$(USER_DIR)/fb_3dfx_sst_3d.o \
	$(USER_DIR)/fb_s3_savage.o \
	$(USER_DIR)/fb_s3_savage_savage_display.o \
	$(USER_DIR)/fb_s3_savage_savage_2d.o \
	$(USER_DIR)/fb_s3_savage_savage_3d.o \
	$(USER_DIR)/fb_parhelia.o \
	$(USER_DIR)/fb_parhelia_parhelia_display.o \
	$(USER_DIR)/fb_parhelia_parhelia_2d.o \
	$(USER_DIR)/fb_parhelia_parhelia_3d.o \
	$(USER_DIR)/fb_parhelia_parhelia_shader.o \
	$(USER_DIR)/fb_m9x.o \
	$(USER_DIR)/fb_m9x_m9x_display.o \
	$(USER_DIR)/fb_m9x_m9x_2d.o \
	$(USER_DIR)/fb_m9x_m9x_3d.o \
	$(USER_DIR)/fb_m9x_m9x_shader.o \
	$(USER_DIR)/fb_chrome9.o \
	$(USER_DIR)/fb_chrome9_chrome9_display.o \
	$(USER_DIR)/fb_chrome9_chrome9_2d.o \
	$(USER_DIR)/fb_chrome9_chrome9_3d.o \
	$(USER_DIR)/fb_chrome9_chrome9_shader.o \
	$(USER_DIR)/fb_i128.o \
	$(USER_DIR)/fb_i128_i128_display.o \
	$(USER_DIR)/fb_i128_i128_2d.o \
	$(USER_DIR)/fb_i128_i128_3d.o \
	$(USER_DIR)/fb_kyro.o \
	$(USER_DIR)/fb_kyro_kyro_display.o \
	$(USER_DIR)/fb_kyro_kyro_3d.o \
	$(USER_DIR)/fb_kyro_kyro_render.o \
	$(USER_DIR)/fb_kyro_kyro_ucode.o \
	$(USER_DIR)/fb_wildcat.o \
	$(USER_DIR)/fb_wildcat_wildcat_hw.o \
	$(USER_DIR)/fb_wildcat_wildcat_engine.o \
	$(USER_DIR)/fb_wildcat_wildcat_os.o \
	$(USER_DIR)/fb_wildcat_wildcat_3d.o \
	$(USER_DIR)/fb_riva.o \
	$(USER_DIR)/fb_riva_riva_display.o \
	$(USER_DIR)/fb_riva_riva_3d.o \
	$(USER_DIR)/fb_riva_riva_celsius.o \
	$(USER_DIR)/fb_riva_riva_kelvin.o \
	$(USER_DIR)/fb_riva_riva_tile.o \
	$(USER_DIR)/fb_riva_riva_nv3.o \
	$(USER_DIR)/fb_riva_riva_nv3_3d.o \
	$(USER_DIR)/fb_curie.o \
	$(USER_DIR)/fb_curie_display.o \
	$(USER_DIR)/fb_curie_grctx.o \
	$(USER_DIR)/fb_curie_pipe.o \
	$(USER_DIR)/fb_3dlabs_glint.o \
	$(USER_DIR)/fb_permedia.o \
	$(USER_DIR)/fb_permedia_pm_display.o \
	$(USER_DIR)/fb_permedia_pm_2d.o \
	$(USER_DIR)/fb_permedia_pm_3d.o \
	$(USER_DIR)/fb_gamma.o \
	$(USER_DIR)/fb_gamma_gl_display.o \
	$(USER_DIR)/fb_gamma_gl_2d.o \
	$(USER_DIR)/fb_gamma_gl_3d.o \
	$(USER_DIR)/fb_s3_virge.o \
	$(USER_DIR)/fb_s3_virge_virge_display.o \
	$(USER_DIR)/fb_s3_virge_virge_2d.o \
	$(USER_DIR)/fb_s3_virge_virge_3d.o \
	$(USER_DIR)/fb_mach64.o \
	$(USER_DIR)/fb_mach64_mach64_display.o \
	$(USER_DIR)/fb_mach64_mach64_2d.o \
	$(USER_DIR)/fb_mach64_mach64_3d.o \
	$(USER_DIR)/fb_unichrome.o \
	$(USER_DIR)/fb_unichrome_unichrome_display.o \
	$(USER_DIR)/fb_unichrome_unichrome_2d.o \
	$(USER_DIR)/fb_unichrome_unichrome_3d.o \
	$(USER_DIR)/fb_r128.o \
	$(USER_DIR)/fb_r128_r128_display.o \
	$(USER_DIR)/fb_r128_r128_2d.o \
	$(USER_DIR)/fb_r128_r128_3d.o \
	$(USER_DIR)/fb_i810.o \
	$(USER_DIR)/fb_i810_i810_display.o \
	$(USER_DIR)/fb_i810_i810_2d.o \
	$(USER_DIR)/fb_i810_i810_3d.o \
	$(USER_DIR)/fb_i810_i810_tiles.o \
	$(USER_DIR)/fb_i740.o \
	$(USER_DIR)/fb_i740_i740_display.o \
	$(USER_DIR)/fb_i740_i740_2d.o \
	$(USER_DIR)/fb_i740_i740_3d.o \
	$(USER_DIR)/fb_tga.o \
	$(USER_DIR)/fb_tga_tga_display.o \
	$(USER_DIR)/fb_tga_tga_2d.o \
	$(USER_DIR)/fb_tga_tga_3d.o \
	$(USER_DIR)/fb_radeon.o \
	$(USER_DIR)/fb_radeon_radeon_display.o \
	$(USER_DIR)/fb_radeon_radeon_2d.o \
	$(USER_DIR)/fb_radeon_radeon_3d.o \
	$(USER_DIR)/fb_radeon_r200_3d.o \
	$(USER_DIR)/fb_verite.o \
	$(USER_DIR)/fb_verite_verite_display.o \
	$(USER_DIR)/fb_verite_verite_2d.o \
	$(USER_DIR)/fb_verite_verite_3d.o \
	$(USER_DIR)/fb_nv1.o \
	$(USER_DIR)/fb_nv1_nv1_display.o \
	$(USER_DIR)/fb_nv1_nv1_2d.o \
	$(USER_DIR)/fb_nv1_nv1_3d.o \
	$(USER_DIR)/fb_r300.o \
	$(USER_DIR)/fb_r300_r300_display.o \
	$(USER_DIR)/fb_r300_r300_2d.o \
	$(USER_DIR)/fb_r300_r300_3d.o \
	$(USER_DIR)/fb_r300_r300_us.o \
	$(USER_DIR)/fb_r300_r300_pvs.o \
	$(USER_DIR)/fb_r300_r300_fs.o \
	$(USER_DIR)/fb_r300_r300_draw.o \
	$(USER_DIR)/fb_r300_r300_tcl.o \
	$(USER_DIR)/fb_juniper.o \
	$(USER_DIR)/fb_r600.o \
	$(USER_DIR)/fb_r600_r600_display.o \
	$(USER_DIR)/fb_r600_r600_2d.o \
	$(USER_DIR)/fb_r600_cp.o \
	$(USER_DIR)/fb_r600_engine.o \
	$(USER_DIR)/fb_r600_fixed.o \
	$(USER_DIR)/fb_r600_pipe.o \
	$(USER_DIR)/fb_r600_compile.o \
	$(USER_DIR)/fb_r600_prog.o \
	$(USER_DIR)/fb_r600_query.o \
	$(USER_DIR)/fb_r600_msaa.o \
	$(RDNA_OBJS) \
	$(USER_DIR)/fb_gcn.o \
	$(USER_DIR)/fb_gcn_display.o \
	$(USER_DIR)/fb_gcn_2d.o \
	$(USER_DIR)/fb_gcn_3d.o \
	$(USER_DIR)/fb_gcn_cg.o \
	$(USER_DIR)/fb_gcn_cg_isel.o \
	$(USER_DIR)/fb_gcn_cg_ra_enc.o \
	$(USER_DIR)/fb_gcn_pipe.o \
	$(USER_DIR)/fb_gcn_pipe_state.o \
	$(USER_DIR)/fb_gcn_pipe_draw.o \
	$(USER_DIR)/fb_gcn_pipe_blit.o \
	$(USER_DIR)/fb_gcn_gart.o \
	$(USER_DIR)/fb_gcn_tiling.o \
	$(USER_DIR)/fb_gcn_ring.o \
	$(USER_DIR)/fb_common_mode.o \
	$(USER_DIR)/fb_sis_common.o \
	$(USER_DIR)/fb_sis300.o \
	$(USER_DIR)/fb_sis300_sis300_state.o \
	$(USER_DIR)/fb_sis300_sis300_display.o \
	$(USER_DIR)/fb_sis300_sis300_2d.o \
	$(USER_DIR)/fb_sis300_sis300_3d.o \
	$(USER_DIR)/fb_sis300_sis6326_3d.o \
	$(USER_DIR)/fb_sis315.o \
	$(USER_DIR)/fb_sis315_sis315_3d.o \
	$(USER_DIR)/fb_trident.o \
	$(USER_DIR)/fb_trident_trident_display.o \
	$(USER_DIR)/fb_trident_trident_2d.o \
	$(USER_DIR)/fb_trident_trident_setup.o \
	$(USER_DIR)/fb_trident_trident_3d.o \
	$(USER_DIR)/fb_laguna.o \
	$(USER_DIR)/fb_laguna_laguna_display.o \
	$(USER_DIR)/fb_laguna_laguna_2d.o \
	$(USER_DIR)/fb_laguna_laguna_tex.o \
	$(USER_DIR)/fb_laguna_laguna_3d.o \
	$(USER_DIR)/fb_lynx3d.o \
	$(USER_DIR)/fb_lynx3d_lynx3d_display.o \
	$(USER_DIR)/fb_lynx3d_lynx3d_2d.o \
	$(USER_DIR)/fb_lynx3d_lynx3d_3d.o \
	$(USER_DIR)/fb_pcx.o \
	$(USER_DIR)/fb_pcx_pcx_hw.o \
	$(USER_DIR)/fb_pcx_pcx_render.o \
	$(USER_DIR)/fb_pcx_pcx_scene.o \
	$(USER_DIR)/fb_pcx_pcx_tsp.o \
	$(USER_DIR)/fb_pcx_pcx_tex.o \
	$(USER_DIR)/fb_pcx_pcx_texfmt.o \
	$(USER_DIR)/fb_pcx_pcx_tables.o \
	$(USER_DIR)/fb_pcx_pcx_3d.o \
	$(USER_DIR)/fb_common_agp.o \
	$(USER_DIR)/fb_common_tnl.o \
	$(NVC_OBJS) \
	$(NVF_OBJS) \
	$(NVK_OBJS) \
	$(NVT_OBJS) \
	$(XE_OBJS) \
	$(GEN6_OBJS) \
	$(GEN8_OBJS) \
	$(USER_DIR)/fb_i915.o \
	$(USER_DIR)/fb_i915_i915_display.o \
	$(USER_DIR)/fb_i915_i915_2d.o \
	$(USER_DIR)/fb_i915_i915_3d.o \
	$(USER_DIR)/fb_pvr_sgx.o \
	$(USER_DIR)/fb_pvr_sgx_core.o \
	$(USER_DIR)/fb_pvr_sgx_usse.o \
	$(USER_DIR)/fb_pvr_sgx_usse_frag.o \
	$(USER_DIR)/fb_pvr_sgx_frame.o \
	$(USER_DIR)/fb_pvr_sgx_pipe.o \
	$(USER_DIR)/fb_pvr_sgx_pipe_geom.o \
	$(USER_DIR)/fb_pvr_sgx_pipe_ops.o \
	$(USER_DIR)/fb_pvr_sgx_ring_host.o \
	$(USER_DIR)/fb_poulsbo.o \
	$(USER_DIR)/fb_poulsbo_poulsbo_display.o \
	$(USER_DIR)/fb_poulsbo_poulsbo_2d.o \
	$(USER_DIR)/fb_i965.o \
	$(USER_DIR)/fb_i965_i965_display.o \
	$(USER_DIR)/fb_i965_i965_2d.o \
	$(USER_DIR)/fb_virgl.o \
	$(USER_DIR)/fb_virgl_hooks.o \
	$(USER_DIR)/fb_virgl_2d.o \
	$(USER_DIR)/fb_virgl_tgsi.o \
	$(USER_DIR)/fb_virgl_pipe.o \
	$(USER_DIR)/fb_virgl_venus.o \
	$(VMWARE_SVGA_OBJS) \
	$(USER_DIR)/fb_bochs.o

# Keep the complete software renderer and PCI drivers within the smaller
# mac99 and SGI IP32 address spaces.
ifneq ($(filter ppc mips64,$(ARCH)),)
$(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(GPU_SRV_OBJS) $(USER_DIR)/gpu-srv.elf: private USER_CXXFLAGS += -Oz
$(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(GPU_SRV_OBJS) $(USER_DIR)/gpu-srv.elf: Makefile
endif
ifeq ($(ARCH),mips64)
# clang 23 -Oz leaves a branch of the interpreter out of range
$(USER_DIR)/gpu_shader_interp.o: private USER_CXXFLAGS += -Os
endif

ifeq ($(ARCH),ppc)
# The 7400 lowers the shader square root to a call to sqrtf.
GPU_CORE_OBJS += $(USER_DIR)/libc_math.o
endif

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

$(USER_DIR)/gpu_bc.o: gpu/core/util/bc.cc gpu/core/util/bc.h gpu/core/util/etc2.h gpu/core/util/bptc.h gpu/core/util/bptc_encode.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_sw_tnl.o: gpu/core/util/sw_tnl.cc gpu/core/util/sw_tnl.h gpu/core/state.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_prim_aa.o: gpu/core/util/prim_aa.cc gpu/core/util/prim_aa.h $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_line_vs.o: gpu/core/util/line_vs.cc gpu/core/util/line_vs.h gpu/core/util/prim_aa.h $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/gpu_fallback_geom.o: gpu/core/util/fallback_geom.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_boot.o: gpu/drivers/boot-fb/driver.cc gpu/drivers/boot-fb/de2.h user/common/klog.h $(FB_DRV_H) user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

BCM_VC4_HDRS := $(wildcard gpu/drivers/bcm-vc4/*.h) $(wildcard gpu/drivers/bcm-common/*.h) include/hal/bcm_mbox.h $(FB_DRV_H) $(ABI_HDRS) \
	$(wildcard gpu/core/*.h) $(wildcard gpu/core/util/*.h) $(wildcard gpu/core/shader/*.h) gpu/drivers/common/mode.h \
	user/common/hwio.h user/common/klog.h user/common/ring_client.h user/common/pci_client.h
$(USER_DIR)/fb_bcm_vc4_%.o: gpu/drivers/bcm-vc4/%.cc $(BCM_VC4_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
BCM_V3D_HDRS := $(wildcard gpu/drivers/bcm-v3d/*.h) $(wildcard gpu/drivers/bcm-common/*.h) include/hal/bcm_mbox.h gpu/core/util/range_heap.h $(FB_DRV_H) $(ABI_HDRS) \
	user/common/hwio.h user/common/klog.h user/common/ring_client.h user/common/pci_client.h user/common/lru_cache.h
$(USER_DIR)/fb_bcm_v3d_%.o: gpu/drivers/bcm-v3d/%.cc $(BCM_V3D_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
VIVANTE_GC_HDRS := $(wildcard gpu/drivers/vivante-gc/*.h) gpu/core/util/range_heap.h gpu/core/shader/ir.h $(FB_DRV_H) $(ABI_HDRS) \
	user/common/hwio.h user/common/klog.h user/common/ring_client.h user/common/pci_client.h user/common/vec.h
$(USER_DIR)/fb_vivante_gc_%.o: gpu/drivers/vivante-gc/%.cc $(VIVANTE_GC_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

SUN_FFB_HDRS := $(wildcard gpu/drivers/sun-ffb/*.h) gpu/drivers/common/firmware.h gpu/drivers/common/fixed_util.h gpu/drivers/common/tnl.h \
	gpu/core/fixed.h gpu/core/pipe.h user/common/klog.h user/common/pci_client.h user/common/read_all.h $(FB_DRV_H) $(ABI_HDRS)
$(USER_DIR)/fb_sun_ffb_%.o: gpu/drivers/sun-ffb/%.cc $(SUN_FFB_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

DW_HDMI_HDRS := gpu/drivers/common/dw_hdmi.h gpu/drivers/common/mode.h $(I2C_CORE_HDRS)
$(USER_DIR)/fb_common_dw_hdmi.o: gpu/drivers/common/dw_hdmi.cc $(DW_HDMI_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_ingenic_lcdc_%.o: gpu/drivers/ingenic-lcdc/%.cc gpu/drivers/ingenic-lcdc/display.h gpu/drivers/ingenic-lcdc/lcdc.h \
	gpu/drivers/common/edid.h $(DW_HDMI_HDRS) $(FB_DRV_H) user/common/hwio.h user/common/klog.h user/common/pci_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_sunxi_de2.o: gpu/drivers/sunxi-de2/driver.cc $(DW_HDMI_HDRS) $(FB_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_nubus_fb.o: gpu/drivers/nubus-fb/driver.cc $(FB_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_next_fb.o: gpu/drivers/next-fb/driver.cc $(FB_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_x68k_fb.o: gpu/drivers/x68k-fb/driver.cc $(FB_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_samsung_magic2_fb.o: gpu/drivers/samsung-magic2-fb/driver.cc $(FB_DRV_H) user/common/klog.h user/common/pci_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_sony_rsx.o: gpu/drivers/sony-rsx/driver.cc gpu/drivers/sony-rsx/modes.h gpu/drivers/sony-rsx/rsx_dev.h gpu/drivers/sony-rsx/chan.h gpu/drivers/nv-common/nv04_chan.h include/hw/ps3av.h $(FB_DRV_H) user/common/klog.h user/common/pci_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_rk_vop.o: gpu/drivers/rockchip-vop/driver.cc $(FB_DRV_H) user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/bcm_spi.o: spi/bcm_spi.cc spi/bcm_spi.h user/common/hwio.h user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ispi -c $< -o $@

$(USER_DIR)/apple_spi.o: spi/apple_spi.cc spi/apple_spi.h user/common/klog.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Ispi -c $< -o $@

$(USER_DIR)/fb_apple_dcp.o: gpu/drivers/apple-dcp/driver.cc gpu/drivers/apple-dcp/dcp.h $(FB_DRV_H) user/common/klog.h user/common/pci_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

# Shader compiler, descriptors, layouts and firmware interface of the AGX driver
APPLE_AGX_HDRS := $(wildcard gpu/drivers/apple-agx/*.h) gpu/core/shader/ir.h gpu/core/pipe.h gpu/core/vec.h gpu/core/util/range_heap.h gpu/drivers/fb_drv.h user/common/vec.h user/common/apple_rtkit.h user/common/fdt_prop.h user/common/klog.h user/common/pci_client.h $(ABI_HDRS)
$(USER_DIR)/fb_apple_agx.o: gpu/drivers/apple-agx/driver.cc $(APPLE_AGX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
$(USER_DIR)/fb_apple_agx_%.o: gpu/drivers/apple-agx/%.cc $(APPLE_AGX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_probe.o: gpu/drivers/probe.cc $(FB_DRV_H) $(ABI_HDRS) user/common/pci_client.h user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

MALI400_HDRS := $(wildcard gpu/drivers/mali-400/*.h) gpu/drivers/common/raster.h $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h
$(USER_DIR)/fb_mali400.o: gpu/drivers/mali-400/driver.cc $(MALI400_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
$(USER_DIR)/fb_mali400_%.o: gpu/drivers/mali-400/%.cc $(MALI400_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_mali_bifrost.o: gpu/drivers/mali-bifrost/driver.cc gpu/drivers/mali-bifrost/bifrost_regs.h $(wildcard gpu/drivers/mali-common/*.h) gpu/drivers/common/raster.h $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_mali_valhall_%.o: gpu/drivers/mali-valhall/%.cc $(wildcard gpu/drivers/mali-valhall/*.h) $(wildcard gpu/drivers/mali-common/*.h) gpu/drivers/common/firmware.h gpu/core/util/range_heap.h $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue.o: gpu/drivers/pvr-rogue/driver.cc gpu/drivers/pvr-rogue/boot.h gpu/drivers/pvr-rogue/regs.h $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_boot.o: gpu/drivers/pvr-rogue/boot.cc gpu/drivers/pvr-rogue/boot.h gpu/drivers/pvr-rogue/fw_defs.h gpu/drivers/pvr-rogue/fw_image.h gpu/drivers/pvr-rogue/mmu.h gpu/drivers/pvr-rogue/regs.h $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h user/common/read_all.h user/common/vec.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_rt.o: gpu/drivers/pvr-rogue/rt.cc gpu/drivers/pvr-rogue/rt.h gpu/drivers/pvr-rogue/boot.h gpu/drivers/pvr-rogue/fw_defs.h gpu/drivers/pvr-rogue/mmu.h $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_pipe.o: gpu/drivers/pvr-rogue/pipe.cc gpu/drivers/pvr-rogue/pipe.h gpu/drivers/pvr-rogue/rt.h gpu/drivers/pvr-rogue/raster.h gpu/drivers/pvr-rogue/usc.h gpu/drivers/pvr-rogue/target.h gpu/drivers/pvr-rogue/boot.h gpu/drivers/pvr-rogue/fw_defs.h gpu/drivers/pvr-rogue/mmu.h $(FB_DRV_H) gpu/core/util/sw_pipe.h gpu/core/pipe.h gpu/core/shader/ir.h $(ABI_HDRS) user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_tri.o: gpu/drivers/pvr-rogue/tri.cc gpu/drivers/pvr-rogue/tri.h gpu/drivers/pvr-rogue/raster.h gpu/drivers/pvr-rogue/rt.h gpu/drivers/pvr-rogue/boot.h $(FB_DRV_H) $(ABI_HDRS) user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_raster.o: gpu/drivers/pvr-rogue/raster.cc gpu/drivers/pvr-rogue/raster.h gpu/drivers/pvr-rogue/tri.h gpu/drivers/pvr-rogue/tri_capture.h gpu/drivers/pvr-rogue/cs_data.h gpu/drivers/pvr-rogue/rt.h gpu/drivers/pvr-rogue/boot.h gpu/drivers/pvr-rogue/fw_defs.h gpu/drivers/pvr-rogue/mmu.h gpu/drivers/pvr-rogue/pds.h gpu/drivers/pvr-rogue/usc.h gpu/drivers/pvr-rogue/target.h $(FB_DRV_H) gpu/core/shader/ir.h gpu/core/util/sw_pipe.h gpu/core/pipe.h $(ABI_HDRS) user/common/klog.h user/common/ring_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_tri_capture.o: gpu/drivers/pvr-rogue/tri_capture.cc gpu/drivers/pvr-rogue/tri_capture.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_cs_data.o: gpu/drivers/pvr-rogue/cs_data.cc gpu/drivers/pvr-rogue/cs_data.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_pds.o: gpu/drivers/pvr-rogue/pds.cc gpu/drivers/pvr-rogue/pds.h gpu/drivers/pvr-rogue/target.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_usc.o: gpu/drivers/pvr-rogue/usc.cc gpu/drivers/pvr-rogue/usc.h gpu/core/shader/ir.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_rogue_cdm.o: gpu/drivers/pvr-rogue/cdm.cc gpu/drivers/pvr-rogue/cdm.h gpu/drivers/pvr-rogue/boot.h gpu/drivers/pvr-rogue/fw_defs.h gpu/drivers/pvr-rogue/pds.h gpu/drivers/pvr-rogue/rt.h gpu/drivers/pvr-rogue/target.h gpu/drivers/pvr-rogue/usc.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

VISFX_HDRS := $(wildcard gpu/drivers/hp-visfx/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h $(FB_DRV_H) $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS)
$(USER_DIR)/fb_visfx.o: gpu/drivers/hp-visfx/driver.cc $(VISFX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_visfx_%.o: gpu/drivers/hp-visfx/%.cc $(VISFX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

MATROX_HDRS := $(wildcard gpu/drivers/matrox-mga/*.h) gpu/drivers/common/firmware.h gpu/drivers/common/mode.h gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_matrox.o: gpu/drivers/matrox-mga/driver.cc $(MATROX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_matrox_%.o: gpu/drivers/matrox-mga/%.cc $(MATROX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

VPRO_HDRS := $(wildcard gpu/drivers/sgi-vpro/*.h) gpu/drivers/sgi-common/xio.h gpu/drivers/common/tnl.h gpu/drivers/common/mode.h $(FB_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/klog.h
$(USER_DIR)/fb_sgi_vpro.o: gpu/drivers/sgi-vpro/driver.cc $(VPRO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
$(USER_DIR)/fb_sgi_vpro_%.o: gpu/drivers/sgi-vpro/%.cc $(VPRO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

CRIME_HDRS := $(wildcard gpu/drivers/sgi-crime/*.h) gpu/drivers/common/mode.h gpu/drivers/common/edid.h $(I2C_CORE_HDRS) $(FB_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/klog.h user/common/read_all.h
$(USER_DIR)/fb_sgi_crime.o: gpu/drivers/sgi-crime/driver.cc $(CRIME_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_sgi_crime_%.o: gpu/drivers/sgi-crime/%.cc $(CRIME_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

VOODOO_HDRS := $(wildcard gpu/drivers/3dfx-voodoo/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/vga_io.h gpu/drivers/common/fixed_util.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_3dfx.o: gpu/drivers/3dfx-voodoo/driver.cc $(VOODOO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_3dfx_%.o: gpu/drivers/3dfx-voodoo/%.cc $(VOODOO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

QCOM_ADRENO_HDRS := $(wildcard gpu/drivers/qcom-adreno/*.h) $(FB_DRV_H) $(ABI_HDRS) user/common/vec.h user/common/hwio.h user/common/klog.h
$(USER_DIR)/fb_qcom_adreno_%.o: gpu/drivers/qcom-adreno/%.cc $(QCOM_ADRENO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

SGI_IMPACT_HDRS := $(wildcard gpu/drivers/sgi-impact/*.h) gpu/drivers/sgi-common/xio.h gpu/drivers/common/tnl.h gpu/drivers/common/firmware.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h gpu/drivers/common/edid.h $(FB_DRV_H) $(I2C_CORE_HDRS) $(ABI_HDRS) user/common/klog.h
$(USER_DIR)/fb_sgi_impact_%.o: gpu/drivers/sgi-impact/%.cc $(SGI_IMPACT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

GLINT_HDRS := $(wildcard gpu/drivers/3dlabs-common/*.h) $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_3dlabs_glint.o: gpu/drivers/3dlabs-common/glint.cc $(GLINT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

PERMEDIA_HDRS := $(wildcard gpu/drivers/3dlabs-permedia/*.h) $(GLINT_HDRS) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h user/common/klog.h
$(USER_DIR)/fb_permedia.o: gpu/drivers/3dlabs-permedia/driver.cc $(PERMEDIA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_permedia_%.o: gpu/drivers/3dlabs-permedia/%.cc $(PERMEDIA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

GAMMA_HDRS := $(wildcard gpu/drivers/3dlabs-glint/*.h) $(GLINT_HDRS) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h user/common/klog.h user/common/pci_client.h
$(USER_DIR)/fb_gamma.o: gpu/drivers/3dlabs-glint/driver.cc $(GAMMA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_gamma_%.o: gpu/drivers/3dlabs-glint/%.cc $(GAMMA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

SAVAGE_HDRS := $(wildcard gpu/drivers/s3-savage/*.h gpu/drivers/s3-common/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/mode.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_s3_savage.o: gpu/drivers/s3-savage/driver.cc $(SAVAGE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_s3_savage_%.o: gpu/drivers/s3-savage/%.cc $(SAVAGE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

VIRGE_HDRS := $(wildcard gpu/drivers/s3-virge/*.h gpu/drivers/s3-common/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/mode.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_s3_virge.o: gpu/drivers/s3-virge/driver.cc $(VIRGE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_s3_virge_%.o: gpu/drivers/s3-virge/%.cc $(VIRGE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

PARHELIA_HDRS := $(wildcard gpu/drivers/matrox-parhelia/*.h) gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_parhelia.o: gpu/drivers/matrox-parhelia/driver.cc $(PARHELIA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_parhelia_%.o: gpu/drivers/matrox-parhelia/%.cc $(PARHELIA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

M9X_HDRS := $(wildcard gpu/drivers/matrox-m9x/*.h) gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_m9x.o: gpu/drivers/matrox-m9x/driver.cc $(M9X_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_m9x_%.o: gpu/drivers/matrox-m9x/%.cc $(M9X_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

CHROME9_HDRS := $(wildcard gpu/drivers/via-chrome9/*.h) $(wildcard gpu/drivers/via-common/*.h) gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_chrome9.o: gpu/drivers/via-chrome9/driver.cc $(CHROME9_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_chrome9_%.o: gpu/drivers/via-chrome9/%.cc $(CHROME9_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

I128_HDRS := $(wildcard gpu/drivers/number9-i128/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_i128.o: gpu/drivers/number9-i128/driver.cc $(I128_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_i128_%.o: gpu/drivers/number9-i128/%.cc $(I128_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
KYRO_HDRS := $(wildcard gpu/drivers/powervr-kyro/*.h) gpu/drivers/common/firmware.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/core/fixed.h gpu/drivers/common/mode.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/pci_client.h
$(USER_DIR)/fb_kyro.o: gpu/drivers/powervr-kyro/driver.cc $(KYRO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_kyro_%.o: gpu/drivers/powervr-kyro/%.cc $(KYRO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
TGA_HDRS := $(wildcard gpu/drivers/dec-tga/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_tga.o: gpu/drivers/dec-tga/driver.cc $(TGA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
$(USER_DIR)/fb_tga_%.o: gpu/drivers/dec-tga/%.cc $(TGA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

MACH64_HDRS := $(wildcard gpu/drivers/ati-mach64/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_mach64.o: gpu/drivers/ati-mach64/driver.cc $(MACH64_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_mach64_%.o: gpu/drivers/ati-mach64/%.cc $(MACH64_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

UNICHROME_HDRS := $(wildcard gpu/drivers/via-unichrome/*.h) $(wildcard gpu/drivers/via-common/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h gpu/drivers/common/vga_io.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/pci_client.h
$(USER_DIR)/fb_unichrome.o: gpu/drivers/via-unichrome/driver.cc $(UNICHROME_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_unichrome_%.o: gpu/drivers/via-unichrome/%.cc $(UNICHROME_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

R128_HDRS := $(wildcard gpu/drivers/ati-rage128/*.h) gpu/drivers/amd-common/ddc_gpio.h gpu/drivers/amd-common/legacy_pll.h gpu/drivers/common/pm4.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h gpu/drivers/common/firmware.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_r128.o: gpu/drivers/ati-rage128/driver.cc $(R128_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_r128_%.o: gpu/drivers/ati-rage128/%.cc $(R128_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

I810_HDRS := $(wildcard gpu/drivers/intel-i810/*.h) gpu/drivers/intel-common/vga_ext.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/mode.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_i810.o: gpu/drivers/intel-i810/driver.cc $(I810_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_i810_%.o: gpu/drivers/intel-i810/%.cc $(I810_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

I740_HDRS := $(wildcard gpu/drivers/intel-i740/*.h) gpu/drivers/intel-common/vga_ext.h gpu/drivers/common/mode.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/agp.h gpu/drivers/common/fixed_util.h gpu/drivers/common/tnl.h gpu/core/util/range_heap.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_i740.o: gpu/drivers/intel-i740/driver.cc $(I740_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_i740_%.o: gpu/drivers/intel-i740/%.cc $(I740_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

WILDCAT_HDRS := $(wildcard gpu/drivers/3dlabs-wildcat/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/core/util/sw_fmt.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/mode.h gpu/drivers/common/firmware.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_wildcat.o: gpu/drivers/3dlabs-wildcat/driver.cc $(WILDCAT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_wildcat_%.o: gpu/drivers/3dlabs-wildcat/%.cc $(WILDCAT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

RIVA_HDRS := $(wildcard gpu/drivers/nv-riva/*.h) gpu/drivers/nv-common/nv04_chan.h gpu/drivers/nv-common/nv04_vga.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_riva.o: gpu/drivers/nv-riva/driver.cc $(RIVA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_riva_%.o: gpu/drivers/nv-riva/%.cc $(RIVA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

CURIE_HDRS := $(wildcard gpu/drivers/nv-curie/*.h) gpu/drivers/nv-common/nv04_chan.h gpu/drivers/nv-common/nv40_3d.h gpu/drivers/nv-common/nv40_pipe.h \
	gpu/drivers/nv-common/fp/fp.h gpu/drivers/nv-common/vp/vp.h gpu/core/pipe.h gpu/core/shader/ir.h gpu/drivers/nv-common/nv04_vga.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h $(NVC_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_curie.o: gpu/drivers/nv-curie/driver.cc $(CURIE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_curie_%.o: gpu/drivers/nv-curie/%.cc $(CURIE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

RADEON_HDRS := $(wildcard gpu/drivers/ati-radeon/*.h) gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_radeon.o: gpu/drivers/ati-radeon/driver.cc $(RADEON_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_radeon_%.o: gpu/drivers/ati-radeon/%.cc $(RADEON_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

VERITE_HDRS := $(wildcard gpu/drivers/rendition-verite/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/firmware.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_verite.o: gpu/drivers/rendition-verite/driver.cc $(VERITE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_verite_%.o: gpu/drivers/rendition-verite/%.cc $(VERITE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

NV1_HDRS := $(wildcard gpu/drivers/nv-nv1/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_nv1.o: gpu/drivers/nv-nv1/driver.cc $(NV1_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_nv1_%.o: gpu/drivers/nv-nv1/%.cc $(NV1_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

R300_HDRS := $(wildcard gpu/drivers/amd-r300/*.h) $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h gpu/drivers/common/amd_fw.h gpu/drivers/common/firmware.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_r300.o: gpu/drivers/amd-r300/driver.cc $(R300_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_r300_%.o: gpu/drivers/amd-r300/%.cc $(R300_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

R600_HDRS := $(wildcard gpu/drivers/amd-r600/*.h) $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h gpu/drivers/common/amd_fw.h gpu/drivers/common/firmware.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_juniper.o: gpu/drivers/amd-juniper/driver.cc $(wildcard gpu/drivers/amd-juniper/*.h) gpu/drivers/common/amd_fw.h gpu/drivers/common/pm4.h gpu/drivers/common/gpu_util.h user/common/ring_client.h $(FB_DRV_H) $(ABI_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/mode.h $(I2C_CORE_HDRS)
	@mkdir -p $(USER_DIR)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_r600.o: gpu/drivers/amd-r600/driver.cc $(R600_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@
$(USER_DIR)/fb_r600_%.o: gpu/drivers/amd-r600/%.cc $(R600_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

RDNA_HDRS := $(wildcard gpu/video/*.h) user/common/cmdline.h gpu/drivers/common/host_bindings.h gpu/drivers/common/raster.h $(wildcard gpu/drivers/amd-rdna/*.h) gpu/drivers/common/wc_read.h gpu/drivers/common/linear_blit.h gpu/drivers/common/pm4.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/amd_fw.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/mode.h $(ABI_HDRS) user/common/ring_client.h

$(USER_DIR)/fb_rdna_%.o: gpu/drivers/amd-rdna/%.cc $(RDNA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

GCN_HDRS := $(wildcard gpu/drivers/amd-gcn/*.h) $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/pm4.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h

$(USER_DIR)/fb_gcn.o: gpu/drivers/amd-gcn/driver.cc $(GCN_HDRS) gpu/drivers/common/amd_fw.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_gcn_%.o: gpu/drivers/amd-gcn/gcn_%.cc $(GCN_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

NVIDIA_TEGRA_HDRS := $(wildcard gpu/drivers/nvidia-tegra/*.h gpu/drivers/nvidia-tegra/fp/*.h gpu/drivers/nv-common/vp/*.h) gpu/drivers/common/mode.h gpu/drivers/common/edid.h \
	gpu/core/util/fallback_geom.h gpu/core/util/prim_convert.h \
	gpu/core/util/range_heap.h $(I2C_CORE_HDRS) $(FB_DRV_H) $(ABI_HDRS) user/common/klog.h user/common/pci_client.h \
	user/common/ring_client.h
$(USER_DIR)/fb_nvidia_tegra_%.o: gpu/drivers/nvidia-tegra/%.cc $(NVIDIA_TEGRA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_nvc_%.o: gpu/drivers/nv-common/%.cc $(NVC_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_nvf_%.o: gpu/drivers/nv-fermi/%.cc $(NVF_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_nvk_%.o: gpu/drivers/nv-kepler/%.cc $(NVK_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_nvt_%.o: gpu/drivers/nv-tesla/%.cc $(NVT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_nvf_cg_%.o: gpu/drivers/nv-fermi/cg/%.cc $(NVF_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_nvk_cg_%.o: gpu/drivers/nv-kepler/cg/%.cc $(NVK_CG_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_nvt_cg_%.o: gpu/drivers/nv-tesla/cg/%.cc $(NVT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_gen6_%.o: gpu/drivers/intel-gen6/%.cc $(GEN6_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -DINTEL_GEN6 -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_gen6_%.o: gpu/drivers/intel-common/%.cc $(GEN6_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -DINTEL_GEN6 -Igpu -c $< -o $@

# the Gen7 builds include the source of Gen7.5
$(foreach f,render_state render_compute,$(eval $(USER_DIR)/fb_gen6_$(f)70.o: gpu/drivers/intel-gen6/$(f).cc))

$(USER_DIR)/fb_gen8_%.o: gpu/drivers/intel-gen8/%.cc $(GEN8_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -DINTEL_GEN8 -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_gen8_%.o: gpu/drivers/intel-common/%.cc $(GEN8_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -DINTEL_GEN8 -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_intel_%.o: gpu/drivers/intel-common/%.cc $(GEN6_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_xe_%.o: gpu/drivers/intel-xe/%.cc $(XE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

# the Gfx12.5 builds include the source of Gfx12
$(foreach f,render_state render_depth render_compute,$(eval $(USER_DIR)/fb_xe_$(f)125.o: gpu/drivers/intel-xe/$(f).cc))

$(USER_DIR)/fb_xe_%.o: gpu/drivers/intel-common/%.cc $(XE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

XE_EU_HDRS := gpu/drivers/intel-xe/eu/eu.h gpu/drivers/intel-xe/eu/gen.h gpu/drivers/intel-xe/eu/msg.h gpu/drivers/intel-xe/eu/live.h gpu/drivers/intel-xe/eu/cg.h gpu/drivers/intel-xe/eu/cg_int.h \
	gpu/drivers/intel-xe/eu/isel.h gpu/core/shader/ir.h gpu/core/vec.h user/common/vec.h gpu/core/mem.h user/common/mem.h

$(USER_DIR)/fb_xe_eu_%.o: gpu/drivers/intel-xe/eu/%.cc $(XE_EU_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

# Unfused, as the JIT kernels of tnl_jit.h: both give bit-identical positions
$(USER_DIR)/fb_common_tnl.o: private USER_CXXFLAGS += $(GPU_JIT_FLAGS) -ffp-contract=off
$(USER_DIR)/fb_common_tnl.o: gpu/drivers/common/tnl_jit.h gpu/drivers/common/tnl_sse2.h
$(USER_DIR)/fb_common_tnl.o: gpu/drivers/common/tnl.cc gpu/drivers/common/tnl.h $(FB_DRV_H)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_common_mode.o: gpu/drivers/common/mode.cc gpu/drivers/common/mode.h gpu/drivers/common/dmt_data.h gpu/core/vec.h user/common/vec.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_sis_common.o: gpu/drivers/sis-common/sis.cc gpu/drivers/sis-common/sis.h gpu/core/fmt2d.h gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/mode.h $(I2C_CORE_HDRS) $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

SIS300_HDRS := $(wildcard gpu/drivers/sis-300/*.h) gpu/drivers/sis-common/sis.h gpu/drivers/common/vga_io.h gpu/drivers/common/fixed_util.h gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/mode.h $(ABI_HDRS) user/common/ring_client.h user/common/pci_client.h
$(USER_DIR)/fb_sis300.o: gpu/drivers/sis-300/driver.cc $(SIS300_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_sis300_%.o: gpu/drivers/sis-300/%.cc $(SIS300_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

SIS315_HDRS := $(wildcard gpu/drivers/sis-315/*.h) gpu/drivers/sis-common/sis.h gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/drivers/common/vga_io.h gpu/drivers/common/mode.h gpu/drivers/common/edid.h $(I2C_CORE_HDRS) $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_sis315.o: gpu/drivers/sis-315/driver.cc $(SIS315_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_sis315_%.o: gpu/drivers/sis-315/%.cc $(SIS315_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

TRIDENT_HDRS := $(wildcard gpu/drivers/trident-3dimage/*.h) gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/fixed_util.h gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/mode.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_trident.o: gpu/drivers/trident-3dimage/driver.cc $(TRIDENT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_trident_%.o: gpu/drivers/trident-3dimage/%.cc $(TRIDENT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

LAGUNA_HDRS := $(wildcard gpu/drivers/cirrus-laguna/*.h) gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/fixed_util.h gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/mode.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_laguna.o: gpu/drivers/cirrus-laguna/driver.cc $(LAGUNA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_laguna_%.o: gpu/drivers/cirrus-laguna/%.cc $(LAGUNA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

LYNX3D_HDRS := $(wildcard gpu/drivers/smi-lynx3d/*.h) gpu/drivers/common/vga_io.h gpu/drivers/common/vga_crtc.h gpu/drivers/common/fixed_util.h gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h gpu/drivers/common/mode.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_lynx3d.o: gpu/drivers/smi-lynx3d/driver.cc $(LYNX3D_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_lynx3d_%.o: gpu/drivers/smi-lynx3d/%.cc $(LYNX3D_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

PCX_HDRS := $(wildcard gpu/drivers/powervr-pcx/*.h) gpu/drivers/common/tnl.h gpu/drivers/common/fixed_util.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h gpu/core/util/range_heap.h $(ABI_HDRS) user/common/ring_client.h user/common/pci_client.h user/common/klog.h
$(USER_DIR)/fb_pcx.o: gpu/drivers/powervr-pcx/driver.cc $(PCX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_pcx_%.o: gpu/drivers/powervr-pcx/%.cc $(PCX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/fb_common_agp.o: gpu/drivers/common/agp.cc gpu/drivers/common/agp.h user/common/read_all.h user/common/ring_client.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

I915_HDRS := $(wildcard gpu/drivers/intel-i915/*.h) gpu/drivers/intel-common/display_i915.h gpu/drivers/common/tnl.h $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_i915.o: gpu/drivers/intel-i915/driver.cc $(I915_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_i915_%.o: gpu/drivers/intel-i915/%.cc $(I915_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

PVR_SGX_HDRS := gpu/drivers/pvr-sgx/regs.h gpu/drivers/pvr-sgx/core.h gpu/drivers/pvr-sgx/mmu.h gpu/drivers/pvr-sgx/hw.h \
	gpu/drivers/pvr-sgx/state.h gpu/drivers/pvr-sgx/usse.h gpu/drivers/pvr-sgx/usse_internal.h \
	gpu/drivers/pvr-sgx/frame.h gpu/drivers/pvr-sgx/sgx.h gpu/drivers/pvr-sgx/pipe.h \
	gpu/drivers/pvr-sgx/pipe_internal.h include/abi/endian.h

$(USER_DIR)/fb_pvr_sgx.o: gpu/drivers/pvr-sgx/sgx.cc $(PVR_SGX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_sgx_usse.o $(USER_DIR)/fb_pvr_sgx_usse_frag.o: $(USER_DIR)/fb_pvr_sgx_%.o: gpu/drivers/pvr-sgx/%.cc $(PVR_SGX_HDRS) gpu/core/ir/ir.h gpu/core/state.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_sgx_core.o $(USER_DIR)/fb_pvr_sgx_frame.o: $(USER_DIR)/fb_pvr_sgx_%.o: gpu/drivers/pvr-sgx/%.cc $(PVR_SGX_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_pvr_sgx_pipe.o $(USER_DIR)/fb_pvr_sgx_pipe_geom.o $(USER_DIR)/fb_pvr_sgx_pipe_ops.o: $(USER_DIR)/fb_pvr_sgx_%.o: gpu/drivers/pvr-sgx/%.cc $(PVR_SGX_HDRS) $(FB_DRV_H) gpu/core/pipe.h gpu/core/state.h gpu/core/ir/ir.h gpu/core/util/format.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

PVR_SGX_HOST_HDRS := gpu/drivers/pvr-sgx/ring_host.h $(PVR_SGX_HDRS) $(FB_DRV_H) user/common/ring_client.h user/common/shm_map.h user/common/vec.h $(ABI_HDRS)
$(USER_DIR)/fb_pvr_sgx_ring_host.o: gpu/drivers/pvr-sgx/ring_host.cc $(PVR_SGX_HOST_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_ingenic_sgx.o: gpu/drivers/ingenic-sgx/driver.cc $(PVR_SGX_HOST_HDRS) user/common/klog.h user/common/pci_client.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

POULSBO_HDRS := gpu/drivers/common/mode.h gpu/drivers/pvr-sgx/ring_host.h $(wildcard gpu/drivers/intel-poulsbo/*.h) gpu/drivers/intel-common/display_i915.h $(PVR_SGX_HDRS) $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/klog.h user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_poulsbo.o: gpu/drivers/intel-poulsbo/driver.cc $(POULSBO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_poulsbo_%.o: gpu/drivers/intel-poulsbo/%.cc $(POULSBO_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

I965_HDRS := $(wildcard gpu/drivers/intel-i965/*.h) $(FB_DRV_H) gpu/drivers/common/gpu_util.h $(I2C_CORE_HDRS) gpu/drivers/common/edid.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_i965.o: gpu/drivers/intel-i965/driver.cc $(I965_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@
$(USER_DIR)/fb_i965_%.o: gpu/drivers/intel-i965/%.cc $(I965_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

VIRGL_HDRS := $(wildcard gpu/drivers/virtio-gpu/*.h) include/hw/virtio_gpu.h $(FB_DRV_H) gpu/core/ir/ir.h gpu/core/state.h gpu/core/util/format.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
$(USER_DIR)/fb_virgl.o: gpu/drivers/virtio-gpu/driver.cc $(VIRGL_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl_2d.o: gpu/drivers/virtio-gpu/scanout_2d.cc $(VIRGL_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl_hooks.o: gpu/drivers/virtio-gpu/virgl_hooks.cc $(VIRGL_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl_tgsi.o: gpu/drivers/virtio-gpu/virgl_tgsi.cc gpu/drivers/virtio-gpu/virgl_internal.h $(FB_DRV_H) gpu/core/shader/ir.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl_pipe.o: gpu/drivers/virtio-gpu/virgl_pipe.cc gpu/drivers/virtio-gpu/virgl_internal.h $(FB_DRV_H) gpu/core/pipe.h gpu/core/shader/ir.h $(ABI_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_virgl_venus.o: gpu/drivers/virtio-gpu/venus.cc $(VIRGL_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

VMWARE_SVGA_HDRS := $(wildcard gpu/drivers/vmware-svga/*.h) $(FB_DRV_H) gpu/core/util/wait.h $(ABI_HDRS) user/common/ring_client.h
$(USER_DIR)/fb_vmware_svga_%.o: gpu/drivers/vmware-svga/%.cc $(VMWARE_SVGA_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_DIR)/fb_bochs.o: gpu/drivers/bochs-vbe/driver.cc $(FB_DRV_H) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

GPU_SRV_HDRS := $(wildcard gpu/video/*.h) gpu/gpu-srv/srv_internal.h gpu/gpu-srv/audio_node.h gpu/gpu-srv/draw2d.h gpu/gpu-srv/color_view.h gpu/gpu-srv/pipe_srv.h gpu/gpu-srv/shared_buf.h gpu/gpu-srv/pace.h gpu/gpu-srv/vram_zero.h gpu/gpu-srv/work_log.h $(FB_DRV_H) user/common/stop.h user/common/ring_client.h user/common/shm_map.h

$(USER_DIR)/gpu_srv_drm_%.o: gpu/gpu-srv/drm_%.cc $(GPU_SRV_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c $< -o $@

$(USER_DIR)/gpu-srv.elf: gpu/gpu-srv/main.cc $(GPU_SRV_HDRS) $(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(GPU_SRV_OBJS) $(I2C_CORE_OBJS) $(RIVR_JIT_LIB) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -Ii2c -c gpu/gpu-srv/main.cc -o $(USER_DIR)/gpu-srv.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gpu-srv.o $(GPU_SRV_OBJS) $(FB_DRV_OBJS) $(GPU_CORE_OBJS) $(I2C_CORE_OBJS) $(RIVR_JIT_LIB) $(LIBCXX_LIB) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/term.elf: user/term/main.cc user/common/psf_font.h user/common/read_all.h user/common/sort.h user/common/vec.h $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h user/common/terminal_input.h $(USER_LIB) $(USER_LD) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) $(RIVR_SHELL_FLAGS) -c user/term/main.cc -o $(USER_DIR)/term.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/term.o $(USER_LIB)

USER_GL_LIB  := build/$(ARCH)/libGL.a
USER_SDL_LIB := build/$(ARCH)/libSDL.a

$(USER_DIR)/gl_ctx.o $(USER_DIR)/gl_state.o $(USER_DIR)/gl_tex.o $(USER_DIR)/gl_draw.o $(USER_DIR)/gl_drm.o $(USER_DIR)/gl_fbo.o $(USER_DIR)/gl_glsl.o $(USER_DIR)/gl_glsl_pipe.o $(USER_DIR)/gl_ff_src.o $(USER_DIR)/gl_glsl_draw.o $(USER_DIR)/gl_glsl_api.o $(USER_DIR)/gl_variants.o $(USER_DIR)/gl_pixels.o $(USER_DIR)/gl_eval.o $(USER_DIR)/gl_select.o $(USER_DIR)/gl_compress.o $(USER_DIR)/gl_vao.o $(USER_DIR)/gl_ext.o $(USER_DIR)/gl_sampler.o $(USER_DIR)/gl_multisample.o $(USER_DIR)/gl_integer.o $(USER_DIR)/gl_xfb.o $(USER_DIR)/gl_ubo.o $(USER_DIR)/gl_storage.o $(USER_DIR)/gl_tess.o $(USER_DIR)/gl_subroutine.o $(USER_DIR)/gl_debug.o $(USER_DIR)/gl_robust.o $(USER_DIR)/gl_texbuf.o $(USER_DIR)/gl_core.o $(USER_DIR)/gl_sync.o $(USER_DIR)/gl_blend.o $(USER_DIR)/gl_arb.o $(USER_DIR)/gl_ifmt.o $(USER_DIR)/gl_sso.o $(USER_DIR)/gl_bind.o $(USER_DIR)/gl_dsa.o $(USER_DIR)/gl_viewport.o $(USER_DIR)/gl_resource.o $(USER_DIR)/gl_image.o $(USER_DIR)/gl_fixed.o $(USER_DIR)/gl_krnl_vp.o: $(USER_DIR)/gl_%.o: gpu/gl/gl_%.cc gpu/gl/gl.h gpu/gl/gl_int.h gpu/gl/gl_ctx_int.h gpu/gl/gl_glsl_int.h gpu/gl/gl_pipe.h $(GPU_CORE_HDRS) user/common/math.h user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

# libGL runs the shader interpreter only for the raster position: optimised for size in every GL program
$(USER_DIR)/gl_shader_interp.o: gpu/core/shader/interp.cc $(GPU_CORE_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Os -Igpu -c $< -o $@

$(USER_DIR)/gl_glut.o: gpu/gl/gl_glut.cc include/GL/glut.h include/EGL/egl.h gpu/gl/gl.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_GL_LIB): $(USER_DIR)/gl_ctx.o $(USER_DIR)/gl_state.o $(USER_DIR)/gl_tex.o $(USER_DIR)/gl_draw.o $(USER_DIR)/gl_drm.o $(USER_DIR)/gl_fbo.o $(USER_DIR)/gl_glsl.o $(USER_DIR)/gl_glsl_pipe.o $(USER_DIR)/gl_ff_src.o $(USER_DIR)/gl_glsl_draw.o $(USER_DIR)/gl_glsl_api.o $(USER_DIR)/gl_variants.o $(USER_DIR)/gl_pixels.o $(USER_DIR)/gl_eval.o $(USER_DIR)/gl_select.o $(USER_DIR)/gl_compress.o $(USER_DIR)/gl_vao.o $(USER_DIR)/gl_ext.o $(USER_DIR)/gl_sampler.o $(USER_DIR)/gl_multisample.o $(USER_DIR)/gl_integer.o $(USER_DIR)/gl_xfb.o $(USER_DIR)/gl_ubo.o $(USER_DIR)/gl_storage.o $(USER_DIR)/gl_tess.o $(USER_DIR)/gl_subroutine.o $(USER_DIR)/gl_debug.o $(USER_DIR)/gl_robust.o $(USER_DIR)/gl_texbuf.o $(USER_DIR)/gl_core.o $(USER_DIR)/gl_sync.o $(USER_DIR)/gl_blend.o $(USER_DIR)/gl_arb.o $(USER_DIR)/gl_ifmt.o $(USER_DIR)/gl_sso.o $(USER_DIR)/gl_bind.o $(USER_DIR)/gl_dsa.o $(USER_DIR)/gl_viewport.o $(USER_DIR)/gl_resource.o $(USER_DIR)/gl_image.o $(USER_DIR)/gl_fixed.o $(USER_DIR)/gpu_bc.o $(USER_DIR)/gpu_pipe.o $(USER_DIR)/gl_glut.o $(USER_DIR)/gpu_sw_tnl.o $(GLSL_OBJS) $(USER_DIR)/gpu_shader_spirv.o $(USER_DIR)/gpu_shader_ir.o $(USER_DIR)/gl_shader_interp.o $(if $(RIVR_JIT_BACKEND),$(USER_DIR)/gpu_shader_jit.o) $(USER_DIR)/gpu_shader_arb.o $(USER_DIR)/gl_krnl_vp.o
	@mkdir -p $(dir $@)
	rm -f $@ && $(AR) rcs $@ $^

USER_GL_LIBS := $(USER_GL_LIB) $(RIVR_JIT_LIB) $(if $(RIVR_JIT_BACKEND),$(LIBCXX_LIB))

$(USER_DIR)/sdl.o: user/libsdl/sdl.cc user/common/pcm_stream.h user/common/pcm_position.h include/SDL/SDL.h include/SDL/SDL_audio.h include/SDL/SDL_endian.h include/GL/gl.h $(ABI_HDRS) $(LIBC_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_DIR)/sdl_render.o: user/libsdl/sdl_render.cc user/common/drm2d.h user/common/ring_client.h user/common/shm_map.h include/SDL/SDL.h $(ABI_HDRS) $(LIBC_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c $< -o $@

$(USER_SDL_LIB): $(USER_DIR)/sdl.o $(USER_DIR)/sdl_render.o
	@mkdir -p $(dir $@)
	rm -f $@ && $(AR) rcs $@ $^

# What programs outside this tree are built with (ports/): absolute paths, read as a part of their Makefile
SDK_MK   := build/$(ARCH)/sdk.mk
SDK_LIBS := $(USER_SDL_LIB) $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)
.PHONY: sdk
sdk: $(SDK_LIBS)
	@{ echo 'KRNL_CC := clang'; echo 'KRNL_CXX := $(CXX)'; echo 'KRNL_AR := $(AR)'; echo 'KRNL_LD := $(LD)'; \
	echo 'KRNL_CFLAGS := --target=$(USER_TRIPLE) $(USER_AFLAGS) -ffreestanding -fno-pic -fno-pie -ftls-model=local-exec -ffunction-sections -fdata-sections -nostdinc $(foreach d,include/libc include include/SDL,-isystem $(CURDIR)/$(d)) -isystem $(shell clang -print-resource-dir)/include'; \
	echo 'KRNL_CXXFLAGS := $$(KRNL_CFLAGS) -isystem $(CURDIR)/user -std=c++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit -fno-c++-static-destructors -nostdinc++'; \
	echo 'KRNL_LDFLAGS := -T $(CURDIR)/$(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib'; \
	echo 'KRNL_DYN_LDFLAGS := -pie $(DYN_ENTRY) -z now -z max-page-size=4096 --dynamic-linker=/boot/ld.so -nostdlib $(CURDIR)/$(PIC_DIR)/crt1.o'; \
	echo 'KRNL_SHARED_LIBS := $(CURDIR)/build/$(ARCH)/libSDL.so $(CURDIR)/build/$(ARCH)/libGL.so $(CURDIR)/build/$(ARCH)/libc.so'; \
	echo 'KRNL_LIBS := $(addprefix $(CURDIR)/,$(SDK_LIBS))'; \
	echo 'KRNL_SDL_LIB := $(CURDIR)/$(USER_SDL_LIB)'; \
	echo 'KRNL_HEADERS := $$(shell find $(CURDIR)/include $(CURDIR)/user/common -name "*.h")'; } > $(SDK_MK).new
	@cmp -s $(SDK_MK).new $(SDK_MK) && rm $(SDK_MK).new || mv $(SDK_MK).new $(SDK_MK)

# The SDL ports in QEMU, x86_64 (docs/sdl-automation.md): their upstream test suites, or the smoke tests
.PHONY: sdl-test-images test-sdl test-sdl-smoke
sdl-test-images:
	$(MAKE) --no-print-directory ARCH=x86_64 INTERACTIVE=1 build/x86_64-efi/esp/EFI/BOOT/BOOTX64.EFI build/x86_64/disk.img
	$(MAKE) --no-print-directory -C ports ARCH=x86_64 sdl12-compat

test-sdl: sdl-test-images
	python3 scripts/test-sdl.py auto

test-sdl-smoke: sdl-test-images
	python3 scripts/test-sdl.py smoke

$(USER_DIR)/gldemo.elf: user/gldemo/main.cc include/usr/usr.h gpu/gl/gl.h $(USER_GL_LIBS) $(LIBC_LIB) user/common/ring_client.h user/common/shm_map.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c user/gldemo/main.cc -o $(USER_DIR)/gldemo.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gldemo.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/tri3d.elf: user/tri3d/main.cc include/GL/gl.h gpu/gl/gl.h user/common/math.h $(ABI_HDRS) $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/tri3d/main.cc -o $(USER_DIR)/tri3d.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tri3d.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/glgears.elf: user/glgears/main.cc user/glgears/reference.h include/GL/gl.h gpu/gl/gl.h user/common/math.h $(ABI_HDRS) $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/glgears/main.cc -o $(USER_DIR)/glgears.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/glgears.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/gltest.elf: tests/gltest/main.cc include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/gltest/main.cc -o $(USER_DIR)/gltest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/gltest.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/glsuite.elf: tests/glsuite/main.cc tests/glsuite/gl4.cc tests/glsuite/gl43.cc tests/glsuite/precision.cc tests/glsuite/shaders.h tests/glsuite/gl4.h tests/glsuite/gltest.h include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/glsuite/main.cc -o $(USER_DIR)/glsuite.o
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/glsuite/gl4.cc -o $(USER_DIR)/glsuite_gl4.o
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/glsuite/gl43.cc -o $(USER_DIR)/glsuite_gl43.o
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/glsuite/precision.cc -o $(USER_DIR)/glsuite_precision.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/glsuite.o $(USER_DIR)/glsuite_gl4.o $(USER_DIR)/glsuite_gl43.o $(USER_DIR)/glsuite_precision.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

# What drawing puts on the screen: OpenGL frames read back from /dev/fb0/data; deployed over NFS with 2dsuite and glbench.
# GL programs need the rivr JIT for shading, so arches without a backend (m68k) leave them out.
GL_JIT_ELFS := $(if $(RIVR_JIT_BACKEND),$(USER_DIR)/fbsuite.elf $(USER_DIR)/glbench.elf)
all: $(USER_DIR)/2dsuite.elf $(GL_JIT_ELFS)

$(USER_DIR)/fbsuite.elf: tests/fbsuite/main.cc user/common/fbshown.h include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/fbsuite/main.cc -o $(USER_DIR)/fbsuite.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/fbsuite.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/glbench.elf: user/glbench/main.cc user/glbench/raster.cc user/glbench/read.cc user/glbench/glsl.cc user/glbench/bench.h include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/glbench/main.cc -o $(USER_DIR)/glbench.o
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/glbench/raster.cc -o $(USER_DIR)/glbench_raster.o
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/glbench/read.cc -o $(USER_DIR)/glbench_read.o
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c user/glbench/glsl.cc -o $(USER_DIR)/glbench_glsl.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/glbench.o $(USER_DIR)/glbench_raster.o $(USER_DIR)/glbench_read.o $(USER_DIR)/glbench_glsl.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

$(USER_DIR)/2dsuite.elf: tests/2dsuite/main.cc user/common/fbshown.h user/common/drm2d.h user/common/ring_client.h user/common/shm_map.h $(ABI_HDRS) include/SDL/SDL.h $(USER_SDL_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -Iinclude -c tests/2dsuite/main.cc -o $(USER_DIR)/2dsuite.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/2dsuite.o $(USER_SDL_LIB) $(LIBC_LIB) $(USER_LIB)

USER_VK_LIB  := build/$(ARCH)/libvk.a
VK_OBJS      := $(patsubst %,$(USER_DIR)/vk_%.o,cmd device drm exec format object phys2 proc wsi)
VK_HDRS      := include/vulkan/vulkan.h include/vulkan/vulkan_core.h include/vulkan/vk_platform.h

$(VK_OBJS): $(USER_DIR)/vk_%.o: gpu/vk/vk_%.cc gpu/vk/vk_int.h gpu/vk/vk_cmd.h $(VK_HDRS) $(GPU_CORE_HDRS) $(ABI_HDRS) user/common/ring_client.h user/common/shm_map.h
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Igpu -c $< -o $@

$(USER_VK_LIB): $(VK_OBJS) $(USER_DIR)/gpu_shader_spirv.o $(USER_DIR)/gpu_shader_ir.o $(USER_DIR)/gpu_sw_tnl.o
	@mkdir -p $(dir $@)
	rm -f $@ && $(AR) rcs $@ $^

$(USER_DIR)/vkdemo.elf: user/vkdemo/main.cc $(VK_HDRS) $(USER_VK_LIB) user/common/math.h $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Wno-missing-field-initializers -Igpu -c user/vkdemo/main.cc -o $(USER_DIR)/vkdemo.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/vkdemo.o $(USER_VK_LIB) $(USER_LIB)

# Vulkan conformance suite: built with the system, deployed over NFS (not in the initrd)
all: $(USER_DIR)/vksuite.elf

VKSUITE_SRCS := main test_core test_pipeline test_stages test_compute
VKSUITE_OBJS := $(patsubst %,$(USER_DIR)/vksuite_%.o,$(VKSUITE_SRCS))
$(VKSUITE_OBJS): $(USER_DIR)/vksuite_%.o: tests/vksuite/%.cc tests/vksuite/vksuite_priv.h tests/vksuite/shaders.h gpu/core/util/bptc.h $(VK_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Wno-missing-field-initializers -Iinclude/libc -Igpu -Itests/vksuite -c $< -o $@

$(USER_DIR)/vksuite.elf: $(VKSUITE_OBJS) $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(VKSUITE_OBJS) $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB)

# Lock-ups of the GPU seen from Vulkan: hangs the GPU on purpose, only for runs by hand
all: $(USER_DIR)/vklost.elf

$(USER_DIR)/vklost.elf: tests/vklost/main.cc tests/vklost/shaders.h gpu/vk/vk_int.h $(VK_HDRS) $(ABI_HDRS) $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Wno-missing-field-initializers -Iinclude/libc -Igpu -Itests/vklost -c tests/vklost/main.cc -o $(USER_DIR)/vklost.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/vklost.o $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB)

all: $(USER_DIR)/shmbuf.elf

$(USER_DIR)/shmbuf.elf: tests/shmbuf/main.cc gpu/vk/vk_int.h $(VK_HDRS) $(ABI_HDRS) $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Wno-missing-field-initializers -Iinclude/libc -Igpu -c tests/shmbuf/main.cc -o $(USER_DIR)/shmbuf.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/shmbuf.o $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB)

# Colour buffers in the driver's layout, on the screen as well: run by hand
$(USER_DIR)/tiletest.elf: tests/tiletest/main.cc user/common/drm2d.h $(ABI_HDRS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/tiletest/main.cc -o $(USER_DIR)/tiletest.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/tiletest.o $(LIBC_LIB) $(USER_LIB)

# More render targets than video memory holds: run by hand
$(USER_DIR)/bigbuf.elf: tests/bigbuf/main.cc include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/bigbuf/main.cc -o $(USER_DIR)/bigbuf.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/bigbuf.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

# Depth in the shader against the depth of the fixed function: run by hand
$(USER_DIR)/dbits.elf: tests/dbits/main.cc include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/dbits/main.cc -o $(USER_DIR)/dbits.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/dbits.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

# Depth and stencil tests of fragment shaders that store: run by hand
$(USER_DIR)/order.elf: tests/order/main.cc include/GL/gl.h $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Iinclude/libc -c tests/order/main.cc -o $(USER_DIR)/order.o
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(USER_DIR)/order.o $(USER_GL_LIBS) $(LIBC_LIB) $(USER_LIB)

# Speed of transfers between programs and the GPU: run by hand
XFER_OBJS := $(patsubst %,$(USER_DIR)/xfer_%.o,main gl vk)

$(XFER_OBJS): $(USER_DIR)/xfer_%.o: user/xferbench/%.cc user/xferbench/xferbench.h include/GL/gl.h gpu/gl/gl.h $(VK_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(USER_CXXFLAGS) -Wno-missing-field-initializers -Iinclude/libc -c $< -o $@

$(USER_DIR)/xferbench.elf: $(XFER_OBJS) $(USER_GL_LIBS) $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) -T $(USER_LD) -z max-page-size=4096 --gc-sections -nostdlib -o $@ $(XFER_OBJS) $(USER_GL_LIBS) $(USER_VK_LIB) $(LIBC_LIB) $(USER_LIB)

# Boot modules are embedded without symbol tables; the unstripped ELFs stay in $(USER_DIR) for symbolizing
BOOT_STRIP ?= llvm-strip
ifeq ($(ARCH),x86_64)
$(BUILD_DIR)/hal/boot_mods.o: lib/firmware/iwlwifi-7260-17.ucode lib/firmware/LICENCE.iwlwifi_firmware
$(BUILD_DIR)/hal/hal.o $(BUILD_DIR)/hal/boot_mods.o: hal/common/intel_7260_bt_files.h
$(BUILD_DIR)/hal/boot_mods.o: $(wildcard lib/firmware/intel-7260-bt/*)

# Optional Intel-signed DSP firmware. Track both replacement and removal.
$(USER_DIR)/boot/sof-cnl.ri: FORCE
	@mkdir -p $(dir $@)
	@if [ -n "$(SOF_CNL_FW)" ]; then \
		test -s "$(SOF_CNL_FW)" || { echo "Missing SOF_CNL_FW: $(SOF_CNL_FW)" >&2; exit 1; }; \
		cmp -s "$(SOF_CNL_FW)" "$@" || cp "$(SOF_CNL_FW)" "$@"; \
	elif [ ! -e "$@" ] || [ -s "$@" ]; then : > "$@"; fi
$(BUILD_DIR)/hal/hal.o $(BUILD_DIR)/hal/boot_mods.o: $(USER_DIR)/boot/sof-cnl.ri
ifneq ($(strip $(SOF_CNL_FW)),)
BOOT_TOOL_FLAGS += -DKRNL_SOF_CNL
endif
endif
$(BUILD_DIR)/hal/hal.o: private CXXFLAGS += $(BOOT_TOOL_FLAGS)
$(BUILD_DIR)/hal/boot_mods.o: private ASFLAGS += $(BOOT_TOOL_FLAGS)
$(BUILD_DIR)/hal/hal.o $(BUILD_DIR)/hal/boot_mods.o: $(USER_DIR)/.interactive_mode

BOOT_ELFS := $(patsubst $(USER_DIR)/%,$(USER_DIR)/boot/%,$(USER_ELFS))
$(USER_DIR)/boot/%.elf: $(USER_DIR)/%.elf
	@mkdir -p $(dir $@)
	@if [ -s $< ]; then $(BOOT_STRIP) -o $@ $<; else cp $< $@; fi

$(BUILD_DIR)/hal/boot_mods.o: hal/common/boot_mods.S $(BOOT_ELFS) assets/console8x16.psf assets/font8x8.psf $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $(RIVR_SHELL_FLAGS) $(HAL_PLATFORM_FLAGS) -I$(USER_DIR)/boot -I$(USER_DIR) -Iassets -Wa,-I$(USER_DIR)/boot -Wa,-I$(USER_DIR) -Wa,-Iassets -c $< -o $@

ifeq ($(ARCH),m68k)
$(BUILD_DIR)/hal/trap.o: hal/m68k/common/trap.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@
else
$(BUILD_DIR)/hal/trap.o: $(HAL_DIR)/trap.S $(HAL_EL2_DEPS)
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@
endif

# Rewritten only when the version or source revision changes, so the objects that print it are rebuilt then
KRNL_REV_STAMP := $(BUILD_DIR)/krnl_rev
$(KRNL_REV_STAMP): FORCE
	@mkdir -p $(dir $@)
	@echo '$(KRNL_VERSION) $(KRNL_GIT_REV)' | cmp -s - $@ || echo '$(KRNL_VERSION) $(KRNL_GIT_REV)' > $@

$(BUILD_DIR)/hal/hal.o: $(HAL_DIR)/hal.cc $(KRNL_REV_STAMP) $(wildcard $(HAL_DIR)/*.h $(HAL_DIR)/../common/*.h hal/$(ARCH)/$(PLATFORM)/*.h hal/$(ARCH)/common/*.h hal/common/*.h include/hw/*.h include/hal/*.h include/abi/*.h) $(USER_DIR)/.interactive_mode
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(RIVR_SHELL_FLAGS) $(HAL_PLATFORM_FLAGS) -c $< -o $@

# Platform-independent microkernel archive (built once per ISA).
KERN_HDRS := $(HW_HDRS) $(wildcard kern/*.h include/hal/*.h include/abi/*.h include/crypto/*.h)
$(KERN_DIR)/mem.o: kern/mem.cc $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/pmm.o: kern/pmm.cc $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/elf.o: kern/elf.cc $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/pci.o: kern/pci.cc $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@


# Rebuild all kernel objects when the RT build switches change. The stamp lives in
# the arch-shared kernel build dir because KERN_DIR and KERN_LIB are shared by all
# platforms of an architecture. Update it while parsing so unchanged settings keep
# the stamp timestamp.
KRNL_RT_STAMP := build/$(ARCH)/krnl_rt
KRNL_RT_FLAGS := -DKRNL_RT_CLASS=$(RT_CLASS) -DKRNL_RT_RESERVE=$(RT_RESERVE) -DKRNL_RT_LOCAL_TIMER=$(RT_LOCAL_TIMER)
KRNL_RT_CONFIG := $(RT_CLASS) $(RT_RESERVE) $(RT_LOCAL_TIMER)
KRNL_RT_SYNC := $(shell mkdir -p $(dir $(KRNL_RT_STAMP)); [ "$$(cat $(KRNL_RT_STAMP) 2>/dev/null)" = "$(KRNL_RT_CONFIG)" ] || printf '%s\n' "$(KRNL_RT_CONFIG)" > $(KRNL_RT_STAMP))
$(KERN_OBJS): private CXXFLAGS += $(KRNL_RT_FLAGS)
$(KERN_OBJS): $(KRNL_RT_STAMP)

$(KERN_DIR)/main.o: kern/main.cc $(KERN_HDRS) $(KRNL_REV_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/kernfs.o: private CXXFLAGS += -DKRNL_BUILD_EPOCH=$(or $(SOURCE_DATE_EPOCH),$(shell date +%s))ULL
$(KERN_DIR)/kernfs.o: kern/kernfs.cc $(KERN_HDRS) $(KRNL_REV_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/vfs.o: kern/vfs.cc $(KERN_HDRS) $(KRNL_REV_STAMP)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/%.o: kern/%.cc $(KERN_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/div64.o: user/libusr/div64.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/arm_aeabi.o: user/libusr/arm_aeabi.S
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) -c $< -o $@

$(KERN_DIR)/sparc64_bits.o: user/libusr/sparc64_bits.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_DIR)/sparc32_atomic.o: user/libusr/sparc32_atomic.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KERN_LIB): $(KERN_OBJS)
	rm -f $@ && $(AR) rcs $@ $(KERN_OBJS)

NFS_DIR ?= /mnt

deploy-nfs: all $(BNX2_FILES) $(if $(RIVR_JIT_BACKEND),$(USER_DIR)/gltest.elf $(USER_DIR)/glsuite.elf)
	@mkdir -p $(NFS_DIR)/$(ARCH)/bin $(NFS_DIR)/$(ARCH)/lib/firmware/bnx2
	@cp $(BNX2_FILES) $(NFS_DIR)/$(ARCH)/lib/firmware/bnx2/
	@if [ -f $(BUILD_DIR)/krnl.elf ]; then cp $(BUILD_DIR)/krnl.elf $(NFS_DIR)/$(ARCH)/krnl.elf; fi
	@if [ -f $(BUILD_DIR)/krnl.bzImage ]; then cp $(BUILD_DIR)/krnl.bzImage $(NFS_DIR)/$(ARCH)/krnl.bzImage; fi
	@if [ -f $(BUILD_DIR)/krnl64.elf ]; then cp $(BUILD_DIR)/krnl64.elf $(NFS_DIR)/$(ARCH)/krnl64.elf; fi
	@if [ -f $(BUILD_DIR)/esp/EFI/BOOT/BOOTX64.EFI ]; then cp $(BUILD_DIR)/esp/EFI/BOOT/BOOTX64.EFI $(NFS_DIR)/$(ARCH)/BOOTX64.EFI; fi
	@for f in gpu-srv term gltest glsuite tri3d vksuite vklost fbsuite 2dsuite glbench; do \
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

# libc has to replace heap_ring() and heap_session() of libusr in every program that links both, whatever the order of the libraries.
# sparc32's ld_sparc32.py emits stripped ELFs without .symtab, so llvm-nm cannot inspect them.
ifneq ($(ARCH),sparc)
all: $(BUILD_DIR)/heap-ring.ok
endif
$(BUILD_DIR)/heap-ring.ok: $(USER_ELFS) $(EXT2_BIN_ELFS) $(GL_JIT_ELFS) $(USER_DIR)/vksuite.elf $(USER_DIR)/vklost.elf $(USER_DIR)/shmbuf.elf
	@llvm-nm -A $(USER_DIR)/*.elf 2>/dev/null | awk '/ _ZN9krnl_libc6t_selfE$$/ { sub(/: .*/, ""); libc[$$0] = 1 } \
		/ W _ZN3usr(9heap_ring|12heap_session)Ev$$/ { sub(/: .*/, ""); weak[$$0] = 1 } / T _ZN3usr9heap_ringEv$$/ { ++n } \
		END { for (f in weak) if (f in libc) { print f ": heap_ring() or heap_session() is not that of libc"; bad = 1 } exit bad || !n }'
	@touch $@

test-gl-lists:
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror -Igpu -Iinclude -Iuser -ffunction-sections -Wl,--gc-sections \
		scripts/test_gl_lists.cc gpu/gl/gl_ctx.cc gpu/gl/gl_state.cc gpu/gl/gl_tex.cc gpu/gl/gl_draw.cc gpu/gl/gl_drm.cc gpu/gl/gl_fbo.cc gpu/gl/gl_glsl.cc gpu/gl/gl_glsl_pipe.cc gpu/gl/gl_ff_src.cc gpu/gl/gl_glsl_draw.cc gpu/gl/gl_glsl_api.cc gpu/gl/gl_variants.cc gpu/gl/gl_pixels.cc gpu/gl/gl_eval.cc gpu/gl/gl_select.cc gpu/gl/gl_compress.cc gpu/gl/gl_vao.cc gpu/gl/gl_ext.cc gpu/gl/gl_sampler.cc gpu/gl/gl_multisample.cc gpu/gl/gl_integer.cc gpu/gl/gl_xfb.cc gpu/gl/gl_ubo.cc gpu/gl/gl_storage.cc gpu/gl/gl_tess.cc gpu/gl/gl_subroutine.cc gpu/gl/gl_debug.cc gpu/gl/gl_robust.cc gpu/gl/gl_texbuf.cc gpu/gl/gl_core.cc gpu/gl/gl_sync.cc gpu/gl/gl_blend.cc gpu/gl/gl_arb.cc gpu/gl/gl_ifmt.cc gpu/gl/gl_sso.cc gpu/gl/gl_bind.cc gpu/gl/gl_dsa.cc gpu/gl/gl_viewport.cc gpu/gl/gl_resource.cc gpu/gl/gl_image.cc gpu/gl/gl_fixed.cc gpu/core/util/bc.cc gpu/core/util/sw_tnl.cc \
		$(patsubst %,gpu/core/shader/glsl/%.cc,$(GLSL_SRCS)) gpu/core/shader/spirv.cc gpu/core/shader/ir.cc gpu/core/shader/interp.cc gpu/core/shader/arb.cc gpu/core/pipe.cc \
		-o build/test_gl_lists
	@build/test_gl_lists

test-glgears:
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror -Iuser scripts/test_glgears.cc -o build/test_glgears
	@build/test_glgears

.PHONY: test-access test-calendar test-input
test-access:
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror -Iinclude -Iuser scripts/test-access.cc -o build/test-access
	@build/test-access

test-calendar:
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror -fno-builtin -Iinclude \
		scripts/test-calendar.cc user/libc/calendar.cc -o build/test-calendar
	@build/test-calendar

test-input:
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Iinclude -Iuser -Ihid scripts/test-input.cc -o build/test-input
	@build/test-input

test: test-access test-calendar test-input test-gl-lists test-glgears
	@bash scripts/test.sh

clean:
	rm -rf build

-include $(shell find build/$(ARCH) $(BUILD_DIR) -name '*.d' 2>/dev/null)
