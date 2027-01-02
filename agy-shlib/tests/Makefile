# Agy-ShLib Host & Cross-ISA Verification Suite
#
# Builds & runs:
#   1. Native Linux .so + -rdynamic reciprocal C++ virtual class tests (libdsp + app_alpha/beta)
#   2. Native Linux complex C++20 multi-library + templates + exceptions + RTTI + multithreaded tests
#      (libbroker.so + libcompute.so + native_mt_cpp + native_mt_cpp2)
#   3. Real ARM Cortex-M33 & RISC-V Hazard3 pure-relocation (-fno-pic -r) ET_REL binaries
#      (both minimal -fno-exceptions and full -fexceptions -frtti multi-lib C++20!)
#   4. Full host unit & integration test suite exercising agy::reloc on all real ARM & RV32 ET_REL files!

REPO_ROOT  := ../..
XPACKS_BIN := $(REPO_ROOT)/xpacks/.bin
SCL_DIR    := $(REPO_ROOT)/build/xpacks/@dan-maio/SCL-shared-new
OUT        := build_host

ARM_CXX     := $(XPACKS_BIN)/arm-none-eabi-g++
ARM_OBJCOPY := $(XPACKS_BIN)/arm-none-eabi-objcopy
RV_CXX      := $(XPACKS_BIN)/riscv-none-elf-g++
RV_OBJCOPY  := $(XPACKS_BIN)/riscv-none-elf-objcopy

ET_LD  := ../ld/agy_et_rel.ld
APP_LD := ../ld/agy_app_rel.ld
ARM_ET_FLAGS     := -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
                    -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 -fno-exceptions -fno-rtti \
                    -fno-threadsafe-statics -r -Wl,--force-group-allocation -T $(ET_LD)
ARM_APP_FLAGS    := -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
                    -Os -ffreestanding -nostdlib -fno-pic -fdata-sections -std=gnu++20 -fno-exceptions -fno-rtti \
                    -fno-threadsafe-statics -r -Wl,--force-group-allocation -T $(APP_LD)
ARM_ET_EH_FLAGS  := -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
                    -Os -fno-builtin-printf -isystem ../libcxx/include -nostdlib -fno-pic -std=gnu++20 -fexceptions -frtti \
                    -r -Wl,--force-group-allocation -T $(ET_LD)
ARM_APP_EH_FLAGS := -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls \
                    -Os -fno-builtin-printf -isystem ../libcxx/include -nostdlib -fno-pic -fdata-sections -std=gnu++20 -fexceptions -frtti \
                    -r -Wl,--force-group-allocation -T $(APP_LD)

RV_ET_FLAGS      := -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany \
                    -mno-relax -msmall-data-limit=0 -fno-asynchronous-unwind-tables -fno-unwind-tables \
                    -Os -ffreestanding -nostdlib -fno-pic -std=gnu++20 -fno-exceptions -fno-rtti \
                    -fno-threadsafe-statics -r -Wl,--force-group-allocation -T $(ET_LD)
RV_APP_FLAGS     := -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany \
                    -mno-relax -msmall-data-limit=0 -fno-asynchronous-unwind-tables -fno-unwind-tables \
                    -Os -ffreestanding -nostdlib -fno-pic -fdata-sections -std=gnu++20 -fno-exceptions -fno-rtti \
                    -fno-threadsafe-statics -r -Wl,--force-group-allocation -T $(APP_LD)
RV_ET_EH_FLAGS   := -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany \
                    -mno-relax -msmall-data-limit=0 \
                    -Os -fno-builtin-printf -isystem ../libcxx/include -nostdlib -fno-pic -std=gnu++20 -fexceptions -frtti \
                    -r -Wl,--force-group-allocation -T $(ET_LD)
RV_APP_EH_FLAGS  := -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany \
                    -mno-relax -msmall-data-limit=0 \
                    -Os -fno-builtin-printf -isystem ../libcxx/include -nostdlib -fno-pic -fdata-sections -std=gnu++20 -fexceptions -frtti \
                    -r -Wl,--force-group-allocation -T $(APP_LD)

HOST_CXX   := g++
HOST_FLAGS := -O2 -std=gnu++20 -Wall -Wextra -I.. -I$(SCL_DIR)/include -I$(SCL_DIR)/common-elf-reader/include

ET_MODS := \
    $(OUT)/libdsp-arm.lib     $(OUT)/app_alpha-arm.elf   $(OUT)/app_beta-arm.elf   $(OUT)/app_gamma-arm.elf \
    $(OUT)/app_prod-arm.elf   $(OUT)/app_cons-arm.elf \
    $(OUT)/libdsp-riscv.lib   $(OUT)/app_alpha-riscv.elf $(OUT)/app_beta-riscv.elf $(OUT)/app_gamma-riscv.elf \
    $(OUT)/app_prod-riscv.elf $(OUT)/app_cons-riscv.elf \
    $(OUT)/libbroker-arm.lib  $(OUT)/libcompute-arm.lib  $(OUT)/app_mt_cpp-arm.elf  $(OUT)/app_mt_cpp2-arm.elf \
    $(OUT)/libbroker-riscv.lib $(OUT)/libcompute-riscv.lib $(OUT)/app_mt_cpp-riscv.elf $(OUT)/app_mt_cpp2-riscv.elf

TEST_MODS := $(foreach i,arm riscv,$(OUT)/libkinds-$(i).lib $(OUT)/libkinds2-$(i).lib $(OUT)/libdup_a-$(i).lib $(OUT)/libdup_b-$(i).lib $(OUT)/libdup_c-$(i).lib $(OUT)/app_kinds-$(i).elf $(OUT)/app_kinds2-$(i).elf $(OUT)/app_kinds3-$(i).elf $(OUT)/app_dup-$(i).elf $(OUT)/app_dup_ab-$(i).elf $(OUT)/app_dup_c-$(i).elf $(OUT)/app_dup_own-$(i).elf $(OUT)/libwork-$(i).lib $(OUT)/app_work-$(i).elf $(OUT)/libpair_a-$(i).lib $(OUT)/libpair_b-$(i).lib $(OUT)/libpair_c-$(i).lib $(OUT)/app_pair-$(i).elf $(OUT)/app_pair2-$(i).elf $(OUT)/libvar-$(i).lib $(OUT)/librtti-$(i).lib \
             $(OUT)/app_var-$(i).elf $(OUT)/app_var2-$(i).elf $(OUT)/app_var_big-$(i).elf $(OUT)/app_var_sec-$(i).elf $(OUT)/app_rtti-$(i).elf $(OUT)/app_lines-$(i).elf)
# app_many and its 32 libraries. The name of the first one has 63 characters, the most that there can be.
MANY_K    := 00 01 02 03 04 05 06 07 08 09 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30 31
many_name  = libmany_$(1)_$(if $(filter 00,$(1)),a_name_as_long_as_the_driver_of_a_card_can,with_a_long_name)
many_next  = $(if $(filter 15,$(1)),00,$(if $(filter-out 0% 10 11 12 13 14,$(1)),$(1),$(shell printf %02d $$((1$(1) - 99)))))
MANY_ARM  := $(foreach k,$(MANY_K),$(OUT)/$(call many_name,$(k))-arm.lib) $(OUT)/app_many-arm.elf
MANY_RV   := $(foreach k,$(MANY_K),$(OUT)/$(call many_name,$(k))-riscv.lib) $(OUT)/app_many-riscv.elf
CXX_MODS  := $(foreach i,arm riscv,$(OUT)/libcxx-$(i).lib $(OUT)/libwords-$(i).lib $(OUT)/app_cxx1-$(i).elf $(OUT)/app_cxx2-$(i).elf $(OUT)/app_stdcpp-$(i).elf)

NATIVE_BINS := \
    $(OUT)/libdsp.so $(OUT)/native_alpha $(OUT)/native_beta \
    $(OUT)/libbroker.so $(OUT)/libcompute.so $(OUT)/native_mt_cpp $(OUT)/native_mt_cpp2

.PHONY: all test qemu-test qemu-shell qemu-shell-psram clean

all: $(OUT)/test_agy_loader $(ET_MODS) $(TEST_MODS) $(MANY_ARM) $(MANY_RV) $(CXX_MODS) $(NATIVE_BINS)

$(OUT):
	mkdir -p $(OUT)

# ---- 1. Native Linux .so + -rdynamic reciprocal C++ virtual tests -----------
$(OUT)/libdsp.so: ../examples/libdsp.cpp ../examples/dsp_iface.hpp ../examples/agy_rt.h | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -fPIC -shared -Wl,-z,lazy -Wall -Wextra $< -o $@

$(OUT)/native_alpha: ../examples/app_alpha.cpp $(OUT)/libdsp.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed $(OUT)/libdsp.so -o $@

$(OUT)/native_beta: ../examples/app_beta.cpp $(OUT)/libdsp.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fno-rtti -fno-exceptions -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed $(OUT)/libdsp.so -o $@

# ---- 2. Native Linux complex C++20 multi-lib + templates + exceptions + threads
$(OUT)/libbroker.so: ../examples/libbroker.cpp ../examples/broker_iface.hpp ../examples/agy_rtos.hpp ../examples/agy_rt.h | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fexceptions -frtti -pthread -fPIC -shared -Wl,-z,lazy -Wall -Wextra $< -o $@

$(OUT)/libcompute.so: ../examples/libcompute.cpp ../examples/compute_iface.hpp ../examples/broker_iface.hpp ../examples/agy_rtos.hpp $(OUT)/libbroker.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fexceptions -frtti -pthread -fPIC -shared -Wl,-z,lazy -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' $(OUT)/libbroker.so -o $@

$(OUT)/native_mt_cpp: ../examples/app_mt_cpp.cpp $(OUT)/libcompute.so $(OUT)/libbroker.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fexceptions -frtti -pthread -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed $(OUT)/libcompute.so $(OUT)/libbroker.so -o $@

$(OUT)/native_mt_cpp2: ../examples/app_mt_cpp2.cpp $(OUT)/libcompute.so $(OUT)/libbroker.so | $(OUT)
	$(HOST_CXX) -O2 -std=gnu++20 -fexceptions -frtti -pthread -rdynamic -Wall -Wextra $< -L$(OUT) -Wl,-rpath,'$$ORIGIN' -Wl,--no-as-needed $(OUT)/libcompute.so $(OUT)/libbroker.so -o $@

# ---- 3. Real ARM Cortex-M33 & RISC-V Hazard3 ET_REL modules (minimal) -------
$(OUT)/libdsp-arm.lib: ../examples/libdsp.cpp ../examples/dsp_iface.hpp $(ET_LD) | $(OUT)
	$(ARM_CXX) $(ARM_ET_FLAGS) $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_alpha-arm.elf $(OUT)/app_beta-arm.elf $(OUT)/app_gamma-arm.elf $(OUT)/app_prod-arm.elf $(OUT)/app_cons-arm.elf: $(OUT)/%-arm.elf: ../examples/%.cpp ../examples/crt0_agy.c ../examples/dsp_iface.hpp ../examples/ipc_shm_demo.hpp ../examples/agy_rt.h $(APP_LD) | $(OUT)
	$(ARM_CXX) $(ARM_APP_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/libdsp-riscv.lib: ../examples/libdsp.cpp ../examples/dsp_iface.hpp $(ET_LD) | $(OUT)
	$(RV_CXX) $(RV_ET_FLAGS) $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_alpha-riscv.elf $(OUT)/app_beta-riscv.elf $(OUT)/app_gamma-riscv.elf $(OUT)/app_prod-riscv.elf $(OUT)/app_cons-riscv.elf: $(OUT)/%-riscv.elf: ../examples/%.cpp ../examples/crt0_agy.c ../examples/dsp_iface.hpp ../examples/ipc_shm_demo.hpp ../examples/agy_rt.h $(APP_LD) | $(OUT)
	$(RV_CXX) $(RV_APP_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

# ---- 4. Real ARM & RISC-V ET_REL modules (C++20 templates + exceptions + RTTI + µOS++)
$(OUT)/libbroker-arm.lib $(OUT)/libcompute-arm.lib: $(OUT)/%-arm.lib: ../examples/%.cpp ../examples/broker_iface.hpp ../examples/compute_iface.hpp ../examples/agy_rtos.hpp $(ET_LD) | $(OUT)
	$(ARM_CXX) $(ARM_ET_EH_FLAGS) $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_mt_cpp-arm.elf $(OUT)/app_mt_cpp2-arm.elf: $(OUT)/%-arm.elf: ../examples/%.cpp ../examples/crt0_agy.c ../examples/broker_iface.hpp ../examples/compute_iface.hpp ../examples/agy_rtos.hpp $(APP_LD) | $(OUT)
	$(ARM_CXX) $(ARM_APP_EH_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/libbroker-riscv.lib $(OUT)/libcompute-riscv.lib: $(OUT)/%-riscv.lib: ../examples/%.cpp ../examples/broker_iface.hpp ../examples/compute_iface.hpp ../examples/agy_rtos.hpp $(ET_LD) | $(OUT)
	$(RV_CXX) $(RV_ET_EH_FLAGS) $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_mt_cpp-riscv.elf $(OUT)/app_mt_cpp2-riscv.elf: $(OUT)/%-riscv.elf: ../examples/%.cpp ../examples/crt0_agy.c ../examples/broker_iface.hpp ../examples/compute_iface.hpp ../examples/agy_rtos.hpp $(APP_LD) | $(OUT)
	$(RV_CXX) $(RV_APP_EH_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

# ---- Modules of Test 10: Lib -> App variables & App RTTI (ARM + RISC-V) + work
$(OUT)/libkinds-arm.lib $(OUT)/libkinds2-arm.lib $(OUT)/libdup_a-arm.lib $(OUT)/libdup_b-arm.lib $(OUT)/libdup_c-arm.lib $(OUT)/libvar-arm.lib $(OUT)/librtti-arm.lib $(OUT)/libwork-arm.lib $(OUT)/libpair_a-arm.lib $(OUT)/libpair_b-arm.lib $(OUT)/libpair_c-arm.lib: $(OUT)/%-arm.lib: modules/%.cpp modules/app_kinds.cpp modules/kinds_iface.hpp modules/dup_iface.hpp modules/pair_iface.hpp modules/rtti_iface.hpp modules/work_iface.hpp $(ET_LD) | $(OUT)
	$(ARM_CXX) $(ARM_ET_EH_FLAGS) $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_kinds-arm.elf $(OUT)/app_kinds2-arm.elf $(OUT)/app_kinds3-arm.elf $(OUT)/app_dup-arm.elf $(OUT)/app_dup_ab-arm.elf $(OUT)/app_dup_c-arm.elf $(OUT)/app_dup_own-arm.elf $(OUT)/app_var-arm.elf $(OUT)/app_var2-arm.elf $(OUT)/app_var_big-arm.elf $(OUT)/app_var_sec-arm.elf $(OUT)/app_rtti-arm.elf $(OUT)/app_lines-arm.elf $(OUT)/app_work-arm.elf $(OUT)/app_pair-arm.elf $(OUT)/app_pair2-arm.elf: $(OUT)/%-arm.elf: modules/%.cpp modules/app_kinds.cpp modules/kinds_iface.hpp modules/dup_iface.hpp modules/pair_iface.hpp modules/pair_checks.hpp modules/lines_format.hpp modules/rtti_iface.hpp modules/work_iface.hpp ../examples/crt0_agy.c $(APP_LD) | $(OUT)
	$(ARM_CXX) $(ARM_APP_EH_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/libkinds-riscv.lib $(OUT)/libkinds2-riscv.lib $(OUT)/libdup_a-riscv.lib $(OUT)/libdup_b-riscv.lib $(OUT)/libdup_c-riscv.lib $(OUT)/libvar-riscv.lib $(OUT)/librtti-riscv.lib $(OUT)/libwork-riscv.lib $(OUT)/libpair_a-riscv.lib $(OUT)/libpair_b-riscv.lib $(OUT)/libpair_c-riscv.lib: $(OUT)/%-riscv.lib: modules/%.cpp modules/app_kinds.cpp modules/kinds_iface.hpp modules/dup_iface.hpp modules/pair_iface.hpp modules/rtti_iface.hpp modules/work_iface.hpp $(ET_LD) | $(OUT)
	$(RV_CXX) $(RV_ET_EH_FLAGS) $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_kinds-riscv.elf $(OUT)/app_kinds2-riscv.elf $(OUT)/app_kinds3-riscv.elf $(OUT)/app_dup-riscv.elf $(OUT)/app_dup_ab-riscv.elf $(OUT)/app_dup_c-riscv.elf $(OUT)/app_dup_own-riscv.elf $(OUT)/app_var-riscv.elf $(OUT)/app_var2-riscv.elf $(OUT)/app_var_big-riscv.elf $(OUT)/app_var_sec-riscv.elf $(OUT)/app_rtti-riscv.elf $(OUT)/app_lines-riscv.elf $(OUT)/app_work-riscv.elf $(OUT)/app_pair-riscv.elf $(OUT)/app_pair2-riscv.elf: $(OUT)/%-riscv.elf: modules/%.cpp modules/app_kinds.cpp modules/kinds_iface.hpp modules/dup_iface.hpp modules/pair_iface.hpp modules/pair_checks.hpp modules/lines_format.hpp modules/rtti_iface.hpp modules/work_iface.hpp ../examples/crt0_agy.c $(APP_LD) | $(OUT)
	$(RV_CXX) $(RV_APP_EH_FLAGS) -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

# ---- app_many: 32 libraries from one source
MANY_DEPS := modules/many_iface.hpp ../examples/agy_rt.h
define many_rules
$(OUT)/$(call many_name,$(1))-arm.lib: modules/libmany.cpp $$(MANY_DEPS) $$(ET_LD) | $$(OUT)
	$$(ARM_CXX) $$(ARM_ET_EH_FLAGS) -Wall -Wextra -DMANY_K=$(1) -DMANY_NEXT=$(call many_next,$(1)) $$< -o $$@.full
	$$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $$@.full $$@
	rm -f $$@.full
$(OUT)/$(call many_name,$(1))-riscv.lib: modules/libmany.cpp $$(MANY_DEPS) $$(ET_LD) | $$(OUT)
	$$(RV_CXX) $$(RV_ET_EH_FLAGS) -Wall -Wextra -DMANY_K=$(1) -DMANY_NEXT=$(call many_next,$(1)) $$< -o $$@.full
	$$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $$@.full $$@
	rm -f $$@.full
endef
$(foreach k,$(MANY_K),$(eval $(call many_rules,$(k))))

$(OUT)/app_many-arm.elf: modules/app_many.cpp ../examples/crt0_agy.c $(MANY_DEPS) $(APP_LD) | $(OUT)
	$(ARM_CXX) $(ARM_APP_EH_FLAGS) -Wall -Wextra -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full
$(OUT)/app_many-riscv.elf: modules/app_many.cpp ../examples/crt0_agy.c $(MANY_DEPS) $(APP_LD) | $(OUT)
	$(RV_CXX) $(RV_APP_EH_FLAGS) -Wall -Wextra -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

# ---- The standard C++ library, and two apps and a library that use it
GTHR := $(filter-out %/bits,$(wildcard ../libcxx/include/* ../libcxx/include/bits/*))
LIBCXX_SRC := $(GTHR) ../libcxx/mk_libcxx.py ../libcxx/symbols.txt ../libcxx/glue.cpp ../libcxx/tls.cpp ../libcxx/stdcpp.cpp $(wildcard ../stdcpp/stateos-stdc++/src/*.cc) ../core/cpp_runtime.cpp ../core/atomic_rt.hpp $(ET_LD)
$(OUT)/libcxx-arm.lib: $(LIBCXX_SRC) | $(OUT)
	python3 ../libcxx/mk_libcxx.py --cxx $(ARM_CXX) --isa arm --out $@ --exports $(OUT)/firmware-arm.txt -- $(filter -m%,$(ARM_ET_EH_FLAGS)) -Os -std=gnu++20 -fexceptions -frtti

$(OUT)/libcxx-riscv.lib: $(LIBCXX_SRC) | $(OUT)
	python3 ../libcxx/mk_libcxx.py --cxx $(RV_CXX) --isa riscv --out $@ --exports $(OUT)/firmware-riscv.txt -- $(filter -m%,$(RV_ET_EH_FLAGS)) -Os -std=gnu++20 -fexceptions -frtti

CXX_DEPS := $(GTHR) modules/words_iface.hpp modules/cxx_checks.hpp modules/mtp_board.hpp $(wildcard ../stdcpp/mtp-stdcpp/*.cpp) ../examples/agy_rt.h ../examples/agy_rtos.hpp $(ET_LD)
$(OUT)/libwords-arm.lib: modules/libwords.cpp $(CXX_DEPS) | $(OUT)
	$(ARM_CXX) $(ARM_ET_EH_FLAGS) -Wall -Wextra $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/libwords-riscv.lib: modules/libwords.cpp $(CXX_DEPS) | $(OUT)
	$(RV_CXX) $(RV_ET_EH_FLAGS) -Wall -Wextra $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_cxx1-arm.elf $(OUT)/app_cxx2-arm.elf $(OUT)/app_stdcpp-arm.elf: $(OUT)/%-arm.elf: modules/%.cpp ../examples/crt0_agy.c $(CXX_DEPS) $(APP_LD) | $(OUT)
	$(ARM_CXX) $(ARM_APP_EH_FLAGS) -Wall -Wextra -Imodules -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(ARM_OBJCOPY) --strip-unneeded -R .comment -R .ARM.attributes $@.full $@
	rm -f $@.full

$(OUT)/app_cxx1-riscv.elf $(OUT)/app_cxx2-riscv.elf $(OUT)/app_stdcpp-riscv.elf: $(OUT)/%-riscv.elf: modules/%.cpp ../examples/crt0_agy.c $(CXX_DEPS) $(APP_LD) | $(OUT)
	$(RV_CXX) $(RV_APP_EH_FLAGS) -Wall -Wextra -Imodules -x c++ ../examples/crt0_agy.c $< -o $@.full
	$(RV_OBJCOPY) --strip-unneeded -R .comment -R .riscv.attributes $@.full $@
	rm -f $@.full

# ---- 5. Full agy::reloc / agy_shell / mem_mgr / flash_store / sd_fat_cache test binary
$(OUT)/test_agy_loader: test_agy_loader.cpp ../core/agy_shell.cpp ../core/agy_shm.cpp ../core/mem_mgr.cpp ../core/app_heap.cpp \
                        ../core/sd_fat_cache.cpp ../core/load_report.cpp ../core/app_print.cpp ../core/sym_db.cpp ../core/flash_store.cpp ../loader/agy_reloc.cpp \
                        ../core/cpp_runtime.cpp ../core/atomic_rt.cpp $(wildcard ../core/*.hpp ../loader/*.hpp) | $(OUT)
	$(HOST_CXX) $(HOST_FLAGS) -pthread $(filter %.cpp,$^) -o $@

test: all
	@echo "=== 1. Native Linux Reciprocal C++ Virtual Class Tests (1 libdsp.so, app_alpha & app_beta) ==="
	./$(OUT)/native_alpha
	./$(OUT)/native_beta
	@echo ""
	@echo "=== 2. Native Linux Complex C++20 Multi-Lib + Templates + Exceptions + RTTI + Threads ==="
	./$(OUT)/native_mt_cpp
	./$(OUT)/native_mt_cpp2
	@echo ""
	@echo "=== 3. Agy-ShLib Core + Real ARM/RISC-V ET_REL Loader Suite (Minimal + Complex C++20) ==="
	./$(OUT)/test_agy_loader $(OUT)

clean:
	rm -rf $(OUT) build_qemu

# ---- 6. Live ARM Cortex-M33 QEMU Hardware-Emulation Tests (mps2-an505) ------
# Executes REAL relocated ARM ET_REL modules (.lib & .elf) on emulated Cortex-M33
# silicon with real ARMv8-M MPU (libtlb_smmu), real FAT32 SD disk image, real
# Thumb-2 Mode A/B veneers, real ARM EHABI C++ exceptions, and real threads —
# in BOTH SRAM-only (32 MB VRAM) and 8 MB PSRAM (256 MB VRAM) configurations!
QOUT        := build_qemu
ARM_CC      := $(XPACKS_BIN)/arm-none-eabi-gcc
ARM_LIBSUP  := $(shell $(ARM_CXX) -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -print-file-name=libsupc++.a)
QEMU_ARCH   := -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -Os -g3 \
               -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter
QEMU_INCS   := -I.. -I$(REPO_ROOT)/tlb_smmu/include -I$(REPO_ROOT)/tests/rp2350-unix-lite \
               -I$(SCL_DIR)/include -I$(SCL_DIR)/common-elf-reader/include
QEMU_C_SRCS := $(SCL_DIR)/src/port/unwind-find-exidx.c \
               $(REPO_ROOT)/tlb_smmu/src/tlb_core.c \
               $(REPO_ROOT)/tlb_smmu/src/tlb_vma.c \
               $(REPO_ROOT)/tlb_smmu/src/tlb_shm.c \
               $(REPO_ROOT)/tlb_smmu/src/tlb_mpu.c \
               $(REPO_ROOT)/tlb_smmu/src/tlb_emulate.c \
               $(REPO_ROOT)/tlb_smmu/src/backends/backend_memory.c \
               $(REPO_ROOT)/tlb_smmu/src/backends/backend_tiered.c
QEMU_S_SRCS := qemu/qemu_startup.S $(REPO_ROOT)/tlb_smmu/src/tlb_fault_m33.S
QEMU_CXX_SRCS := qemu/qemu_main.cpp \
                 ../core/agy_shell.cpp ../core/agy_shm.cpp ../core/mem_mgr.cpp ../core/app_heap.cpp ../core/atomic_rt.cpp ../core/wait_list.cpp ../core/sd_fat_cache.cpp ../core/load_report.cpp ../core/app_print.cpp \
                 ../core/sym_db.cpp ../core/flash_store.cpp ../loader/agy_reloc.cpp \
                 $(REPO_ROOT)/tests/rp2350-unix-lite/fat32.cpp
QEMU_ARM_MODS := $(OUT)/libdsp-arm.lib $(OUT)/app_alpha-arm.elf $(OUT)/app_beta-arm.elf $(OUT)/app_gamma-arm.elf \
                 $(OUT)/app_prod-arm.elf $(OUT)/app_cons-arm.elf \
                 $(OUT)/libbroker-arm.lib $(OUT)/libcompute-arm.lib $(OUT)/app_mt_cpp-arm.elf $(OUT)/app_mt_cpp2-arm.elf \
                 $(OUT)/libvar-arm.lib $(OUT)/librtti-arm.lib $(OUT)/app_var-arm.elf $(OUT)/app_var2-arm.elf \
                 $(OUT)/app_var_big-arm.elf $(OUT)/app_var_sec-arm.elf $(OUT)/app_rtti-arm.elf $(OUT)/app_lines-arm.elf \
                 $(OUT)/libwork-arm.lib $(OUT)/app_work-arm.elf \
                 $(OUT)/libkinds-arm.lib $(OUT)/libkinds2-arm.lib $(OUT)/libdup_a-arm.lib $(OUT)/libdup_b-arm.lib $(OUT)/libdup_c-arm.lib $(OUT)/app_kinds-arm.elf $(OUT)/app_kinds2-arm.elf $(OUT)/app_kinds3-arm.elf $(OUT)/app_dup-arm.elf $(OUT)/app_dup_ab-arm.elf $(OUT)/app_dup_c-arm.elf \
                 $(OUT)/libpair_a-arm.lib $(OUT)/libpair_b-arm.lib $(OUT)/libpair_c-arm.lib $(OUT)/app_pair-arm.elf $(OUT)/app_pair2-arm.elf \
                 $(OUT)/libcxx-arm.lib $(OUT)/libwords-arm.lib $(OUT)/app_cxx1-arm.elf $(OUT)/app_cxx2-arm.elf $(OUT)/app_stdcpp-arm.elf
QEMU_ARM_MODS += $(MANY_ARM)
QEMU_LDFLAGS  := -nostartfiles --specs=nano.specs -u _printf_float -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
                 -T qemu/mps2_an505.ld

$(QOUT):
	mkdir -p $(QOUT)

$(QOUT)/sdcard.img: $(QEMU_ARM_MODS) qemu/mk_sdcard_img.py | $(QOUT)
	python3 qemu/mk_sdcard_img.py $@ $(QEMU_ARM_MODS)

$(QOUT)/tlb_sram.o: $(QEMU_C_SRCS) $(QEMU_S_SRCS) Makefile | $(QOUT)
	$(ARM_CC) $(QEMU_ARCH) -std=gnu11 -Wno-missing-field-initializers $(QEMU_INCS) \
	  -DDL_EXIDX_MAX=80 -DTLB_SRAM_L2_TABLES=48u -DVRAM_WINDOW_MB=32u -r -nostdlib $(QEMU_C_SRCS) $(QEMU_S_SRCS) -o $@

$(QOUT)/tlb_psram.o: $(QEMU_C_SRCS) $(QEMU_S_SRCS) Makefile | $(QOUT)
	$(ARM_CC) $(QEMU_ARCH) -std=gnu11 -Wno-missing-field-initializers $(QEMU_INCS) \
	  -DDL_EXIDX_MAX=80 -DVRAM_WINDOW_MB=256u -r -nostdlib $(QEMU_C_SRCS) $(QEMU_S_SRCS) -o $@

$(QOUT)/qemu_sram.elf: $(QEMU_CXX_SRCS) $(wildcard ../core/*.hpp ../loader/*.hpp) $(QOUT)/tlb_sram.o qemu/mps2_an505.ld | $(QOUT)
	$(ARM_CXX) $(QEMU_ARCH) -std=gnu++20 $(QEMU_INCS) -DAGY_QEMU_PSRAM=0 -DTLB_SRAM_L2_TABLES=48u -DVRAM_WINDOW_MB=32u \
	  -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
	  $(QEMU_LDFLAGS) $(QEMU_CXX_SRCS) $(QOUT)/tlb_sram.o "$(ARM_LIBSUP)" -lm -o $@

$(QOUT)/qemu_psram.elf: $(QEMU_CXX_SRCS) $(wildcard ../core/*.hpp ../loader/*.hpp) $(QOUT)/tlb_psram.o qemu/mps2_an505.ld | $(QOUT)
	$(ARM_CXX) $(QEMU_ARCH) -std=gnu++20 $(QEMU_INCS) -DAGY_QEMU_PSRAM=1 -DVRAM_WINDOW_MB=256u \
	  -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
	  $(QEMU_LDFLAGS) $(QEMU_CXX_SRCS) $(QOUT)/tlb_psram.o "$(ARM_LIBSUP)" -lm -o $@

$(QOUT)/qemu_shell_sram.elf: $(QEMU_CXX_SRCS) $(wildcard ../core/*.hpp ../loader/*.hpp) $(QOUT)/tlb_sram.o qemu/mps2_an505.ld | $(QOUT)
	$(ARM_CXX) $(QEMU_ARCH) -std=gnu++20 $(QEMU_INCS) -DAGY_QEMU_PSRAM=0 -DAGY_QEMU_SHELL=1 -DTLB_SRAM_L2_TABLES=48u -DVRAM_WINDOW_MB=32u \
	  -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
	  $(QEMU_LDFLAGS) $(QEMU_CXX_SRCS) $(QOUT)/tlb_sram.o "$(ARM_LIBSUP)" -lm -o $@

$(QOUT)/qemu_shell_psram.elf: $(QEMU_CXX_SRCS) $(wildcard ../core/*.hpp ../loader/*.hpp) $(QOUT)/tlb_psram.o qemu/mps2_an505.ld | $(QOUT)
	$(ARM_CXX) $(QEMU_ARCH) -std=gnu++20 $(QEMU_INCS) -DAGY_QEMU_PSRAM=1 -DAGY_QEMU_SHELL=1 -DVRAM_WINDOW_MB=256u \
	  -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
	  $(QEMU_LDFLAGS) $(QEMU_CXX_SRCS) $(QOUT)/tlb_psram.o "$(ARM_LIBSUP)" -lm -o $@

qemu-shell: $(QOUT)/sdcard.img $(QOUT)/qemu_shell_sram.elf
	qemu-system-arm -M mps2-an505 -nographic -monitor none \
	  -semihosting-config enable=on,target=native \
	  -kernel $(QOUT)/qemu_shell_sram.elf \
	  -device loader,file=$(QOUT)/sdcard.img,addr=0x80800000,force-raw=on

qemu-shell-psram: $(QOUT)/sdcard.img $(QOUT)/qemu_shell_psram.elf
	qemu-system-arm -M mps2-an505 -nographic -monitor none \
	  -semihosting-config enable=on,target=native \
	  -kernel $(QOUT)/qemu_shell_psram.elf \
	  -device loader,file=$(QOUT)/sdcard.img,addr=0x80800000,force-raw=on

qemu-test: $(QOUT)/sdcard.img $(QOUT)/qemu_sram.elf $(QOUT)/qemu_psram.elf
	@echo "=== Running LIVE ARM Cortex-M33 QEMU Test #1: SRAM-only (32 MB VRAM + real FAT32 SD) ==="
	qemu-system-arm -M mps2-an505 -nographic -monitor none \
	  -semihosting-config enable=on,target=native \
	  -kernel $(QOUT)/qemu_sram.elf \
	  -device loader,file=$(QOUT)/sdcard.img,addr=0x80800000,force-raw=on
	@echo ""
	@echo "=== Running LIVE ARM Cortex-M33 QEMU Test #2: 8 MB PSRAM (256 MB VRAM + Tiered Swap + real FAT32 SD) ==="
	qemu-system-arm -M mps2-an505 -nographic -monitor none \
	  -semihosting-config enable=on,target=native \
	  -kernel $(QOUT)/qemu_psram.elf \
	  -device loader,file=$(QOUT)/sdcard.img,addr=0x80800000,force-raw=on
