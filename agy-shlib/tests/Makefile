# Agy-ShLib Host & Cross-ISA Verification Suite
#
# Builds & runs:
#   1. Native Linux .so + -rdynamic reciprocal C++ virtual class test (libdsp + app_alpha/beta/gamma)
#   2. Real ARM Cortex-M33 & RISC-V Hazard3 pure-relocation (-fno-pic -r) ET_REL binaries
#   3. Full host unit & integration test suite exercising agy::reloc on those real ARM & RV32 ET_REL files!

REPO_ROOT  := ../..
XPACKS_BIN := $(REPO_ROOT)/xpacks/.bin
SCL_DIR    := $(REPO_ROOT)/build/xpacks/@dan-maio/SCL-shared-new
OUT        := build_host

ARM_CXX     := $(XPACKS_BIN)/arm-none-eabi-g++
ARM_OBJCOPY := $(XPACKS_BIN)/arm-none-eabi-objcopy
RV_CXX      := $(XPACKS_BIN)/riscv-none-elf-g++
RV_OBJCOPY  := $(XPACKS_BIN)/riscv-none-elf-objcopy

ET_LD := ../ld/agy_et_rel.ld
ARM_ET_FLAGS := -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
                -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 -fno-exceptions -fno-rtti \
                -fno-threadsafe-statics -r -Wl,--force-group-allocation -T $(ET_LD)
RV_ET_FLAGS  := -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany \
                -mno-relax -msmall-data-limit=0 -fno-asynchronous-unwind-tables -fno-unwind-tables \
                -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 -fno-exceptions -fno-rtti \
                -fno-threadsafe-statics -r -Wl,--force-group-allocation -T $(ET_LD)

HOST_CXX   := g++
HOST_FLAGS := -O2 -std=gnu++20 -Wall -Wextra -I.. -I$(SCL_DIR)/include -I$(SCL_DIR)/common-elf-reader/include

ET_MODS := $(OUT)/libdsp-arm.lib $(OUT)/app_alpha-arm.elf $(OUT)/app_beta-arm.elf $(OUT)/app_gamma-arm.elf \
           $(OUT)/libdsp-riscv.lib $(OUT)/app_alpha-riscv.elf $(OUT)/app_beta-riscv.elf $(OUT)/app_gamma-riscv.elf

NATIVE_BINS := $(OUT)/libdsp.so $(OUT)/native_alpha $(OUT)/native_beta

.PHONY: all test clean

all: $(OUT)/test_agy_loader $(ET_MODS) $(NATIVE_BINS)

$(OUT):
	mkdir -p $(OUT)

# ---- 1. Native Linux .so + -rdynamic reciprocal C++ virtual tests -----------
$(OUT)/libdsp.so: ../examples/libdsp.cpp ../examples/dsp_iface.hpp ../examples/agy_rt.h | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -fPIC -shared -Wl,-z,lazy -Wall -Wextra $< -o $@

$(OUT)/native_alpha: ../examples/app_alpha.cpp $(OUT)/libdsp.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed $(OUT)/libdsp.so -o $@

$(OUT)/native_beta: ../examples/app_beta.cpp $(OUT)/libdsp.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed $(OUT)/libdsp.so -o $@

$(OUT)/native_gamma: ../examples/app_gamma.cpp $(OUT)/libdsp.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed -Wl,--allow-shlib-undefined $(OUT)/libdsp.so -o $@

# ---- 2. Real ARM Cortex-M33 & RISC-V Hazard3 ET_REL modules -----------------
$(OUT)/libdsp-arm.lib: ../examples/libdsp.cpp ../examples/dsp_iface.hpp $(ET_LD) | $(OUT)
	$(ARM_CXX) $(ARM_ET_FLAGS) $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/%-arm.elf: ../examples/%.cpp ../examples/crt0_agy.c ../examples/dsp_iface.hpp $(ET_LD) | $(OUT)
	$(ARM_CXX) $(ARM_ET_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/libdsp-riscv.lib: ../examples/libdsp.cpp ../examples/dsp_iface.hpp $(ET_LD) | $(OUT)
	$(RV_CXX) $(RV_ET_FLAGS) $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

$(OUT)/%-riscv.elf: ../examples/%.cpp ../examples/crt0_agy.c ../examples/dsp_iface.hpp $(ET_LD) | $(OUT)
	$(RV_CXX) $(RV_ET_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

# ---- 3. Full agy::reloc / mem_mgr / flash_store / sd_fat_cache test binary --
$(OUT)/test_agy_loader: test_agy_loader.cpp ../core/mem_mgr.cpp ../core/sd_fat_cache.cpp \
                        ../core/flash_store.cpp ../loader/agy_reloc.cpp | $(OUT)
	$(HOST_CXX) $(HOST_FLAGS) $^ -o $@

test: all
	@echo "=== Running Native Linux Reciprocal C++ Virtual Class Tests (1 libdsp.so, app_alpha & app_beta) ==="
	./$(OUT)/native_alpha
	./$(OUT)/native_beta
	@echo ""
	@echo "=== Running Agy-ShLib Core + Real ARM/RISC-V ET_REL Loader Suite (including partial-subset app_gamma) ==="
	./$(OUT)/test_agy_loader $(OUT)

clean:
	rm -rf $(OUT)
