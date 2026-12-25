# make ARCH=x86_64 btop builds the standalone ELF. BTOP=1 includes it in disk.img.
BTOP_CXX ?= g++-14
BTOP_DIR := build/$(ARCH)/btop
BTOP_SRC := $(BTOP_DIR)/btop-1.4.8
BTOP_FLAGS := -std=c++23 -Os -fPIC -fno-stack-protector -ffunction-sections -fdata-sections \
              -DGPU_SUPPORT -DFMT_HEADER_ONLY -I$(BTOP_SRC)/include -I$(BTOP_SRC)/src -idirafter include -idirafter .
BTOP_OBJS := $(addprefix $(BTOP_DIR)/,draw.o theme.o config.o tools.o main.o platform.o runtime.o native.o)
BTOP_OBJS += $(USER_DIR)/power_cpu_perf.o $(USER_DIR)/hwmon_core.o

$(BTOP_DIR)/source.tar.gz:
	@mkdir -p $(BTOP_DIR)
	curl -fLsS https://codeload.github.com/aristocratos/btop/tar.gz/refs/tags/v1.4.8 -o $@.tmp
	mv $@.tmp $@

$(BTOP_SRC)/.ready: user/btop/controls.patch $(BTOP_DIR)/source.tar.gz
	echo '67e07c21b770a6d884c5e50ba1d2cfc90732ea57459367d8732ec7ecbeb3be5f  $(BTOP_DIR)/source.tar.gz' | sha256sum -c -
	tar -xzf $(BTOP_DIR)/source.tar.gz -C $(BTOP_DIR)
	patch -d $(BTOP_SRC) -p1 < $<
	touch $@

$(addprefix $(BTOP_DIR)/,main.o platform.o runtime.o native.o): $(BTOP_DIR)/%.o: user/btop/%.cc $(BTOP_SRC)/.ready user/btop/build.mk
	$(BTOP_CXX) $(BTOP_FLAGS) -MMD -c $< -o $@

$(addprefix $(BTOP_DIR)/,draw.o theme.o config.o tools.o): $(BTOP_DIR)/%.o: $(BTOP_SRC)/.ready user/btop/build.mk
	$(BTOP_CXX) $(BTOP_FLAGS) -MMD -c $(BTOP_SRC)/src/btop_$*.cpp -o $@

.PHONY: btop
btop: $(USER_DIR)/ext2_btop.elf

$(USER_DIR)/ext2_btop.elf: $(BTOP_OBJS) $(LIBC_LIB) $(USER_LIB) $(USER_LD) user/btop/build.mk
	$(LD) -T $(USER_LD) --gc-sections --defsym=__isoc23_sscanf=sscanf -o $@ $(BTOP_OBJS) \
		$$($(BTOP_CXX) -print-file-name=libstdc++.a) $$($(BTOP_CXX) -print-libgcc-file-name) \
		$$($(BTOP_CXX) -print-file-name=libgcc_eh.a) $(LIBC_LIB) $(USER_LIB)

.PHONY: btop-test
btop-test: $(BTOP_DIR)/telemetry-test
	$<

$(BTOP_DIR)/telemetry-test: user/btop/test/telemetry.cc user/btop/telemetry.hpp hwmon/core/hwmon.cc hwmon/core/hwmon.h
	@mkdir -p $(@D)
	$(BTOP_CXX) -std=c++23 -Wall -Wextra -I. -Ihwmon $< hwmon/core/hwmon.cc -o $@
