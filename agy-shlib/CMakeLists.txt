# Agy-ShLib: Minimal Single-Copy Shared Libraries & Extended Virtual Memory on Pico 2
#
# Standalone CMake project that reuses libtlb_smmu, µOS++ IIIe SMP, and SCL's
# header-only ARM/RISC-V relocation appliers from the parent repository.
#
# Configure & build (from repo root):
#   cmake --preset agy-arm   && cmake --build --preset agy-arm
#   cmake --preset agy-riscv && cmake --build --preset agy-riscv

cmake_minimum_required (VERSION 3.20)

project (
  agy-shlib
  DESCRIPTION "Minimal single-copy ET_REL shared-library runtime with libtlb_smmu on RP2350"
  LANGUAGES C CXX ASM
)

get_filename_component (REPO_ROOT "${PROJECT_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component (_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
if (NOT _cc_dir STREQUAL "${REPO_ROOT}/xpacks/.bin")
  message (FATAL_ERROR
    "Expected xPack toolchain in ${REPO_ROOT}/xpacks/.bin (got ${CMAKE_C_COMPILER}). "
    "Configure via preset: cmake --preset agy-arm | agy-riscv")
endif ()

set (BOARD_PROFILE "pico2" CACHE STRING "pico2 (4 MB Flash) or weact-rp2350 (16 MB Flash)")
set (SYS_KHZ 250000 CACHE STRING "RP2350 system clock, kHz")
set (SD_SPI_MHZ 25 CACHE STRING "SPI0 microSD clock, MHz. Above 12 it is tested at the start; if the card fails, 12 is used")
option (PICO2_NO_PSRAM "Disable QMI PSRAM probing (ON for Pico 2 / WeAct; OFF for PSRAM boards)" ON)
option (SD_PIO_SDIO "Use PIO0 4-bit SDIO instead of SPI0" OFF)

# Board pins & Flash dimensions
set (CFG_UART_TX_PIN 0)
set (CFG_UART_RX_PIN 1)
set (CFG_LED_PIN     25)
if (BOARD_PROFILE STREQUAL "weact-rp2350")
  set (AGY_FLASH_BYTES 16777216) # 16 MB
  set (AGY_STORE_BASE  0x10080000)
  set (AGY_STORE_BYTES 16252928) # 15.5 MB persistent XIP store!
else ()
  set (AGY_FLASH_BYTES 4194304)  # 4 MB
  set (AGY_STORE_BASE  0x10080000)
  set (AGY_STORE_BYTES 3670016)  # 3.5 MB persistent XIP store!
endif ()

# The board test has all modules in its image; they need more than 1 MB, so in that
# build (and only there) the store starts 1 MB later.
option (AGY_BOARD_TEST "Run the board test at start, then the shell" OFF)
option (AGY_SHELL_ONLY "Boot straight into the interactive UART0 shell without auto-running demos/tests" OFF)
if (AGY_BOARD_TEST)
  set (AGY_STORE_BASE 0x10180000)
  math (EXPR AGY_STORE_BYTES "${AGY_STORE_BYTES} - 1048576")
endif ()
math (EXPR _store_end "${AGY_STORE_BASE} - 0x10000000 + ${AGY_STORE_BYTES}")
if (NOT _store_end EQUAL AGY_FLASH_BYTES)
  message (FATAL_ERROR "The Flash store ends at ${_store_end}, the Flash at ${AGY_FLASH_BYTES}")
endif ()

# ---- Reuse µOS++ IIIe SMP & SCL headers from repo build/xpacks (patch-free smp-8.1) ----
set (UOS_XPACKS_DIR "${REPO_ROOT}/build/xpacks" CACHE PATH "xpacks clone directory")
set (UOS_KERNEL_DIR "${UOS_XPACKS_DIR}/@micro-os-plus/micro-os-plus-iii")
set (SCL_DIR        "${UOS_XPACKS_DIR}/@dan-maio/SCL-shared-new")

get_filename_component (_uos_build_dir "${UOS_XPACKS_DIR}" DIRECTORY)
execute_process (
  COMMAND "${REPO_ROOT}/scripts/clone-deps.sh" "${_uos_build_dir}"
  RESULT_VARIABLE _uos_deps_rc)
if (NOT _uos_deps_rc EQUAL 0)
  message (FATAL_ERROR "scripts/clone-deps.sh failed (no network, or a trial patch in patches/ that does not apply?)")
endif ()

if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  set (_uos_packages micro-os-plus-iii micro-os-plus-iii-riscv)
else ()
  set (_uos_packages micro-os-plus-iii micro-os-plus-iii-cortexm
                     micro-os-plus-iii-devices-rp2xxx)
endif ()
foreach (_pkg IN LISTS _uos_packages)
  add_subdirectory ("${UOS_XPACKS_DIR}/@micro-os-plus/${_pkg}"
                    "${CMAKE_BINARY_DIR}/xpacks/${_pkg}" EXCLUDE_FROM_ALL)
endforeach ()

# Minimal board interface (honors PICO2_NO_PSRAM dynamically!)
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  set (_p "${UOS_KERNEL_DIR}/tests/platforms/riscv-pico2")
  add_library (agy-board INTERFACE)
  target_include_directories (agy-board INTERFACE
    "${REPO_ROOT}/tests/rp2350-unix-mixt/root-rv/include" "${_p}/include")
  target_sources (agy-board INTERFACE
    "${_p}/src/board.cpp" "${_p}/src/clocks.cpp" "${_p}/src/led.cpp"
    "${_p}/src/multicore.cpp" "${_p}/src/uart.cpp"
    "${_p}/src/image-def.S" "${_p}/src/secondary.S")
  target_compile_definitions (agy-board INTERFACE
    "OS_USE_OS_APP_CONFIG_H"
    "TRACE"
    "SEMIHOST_TRAP_CHOSEN"
    "PICO2_UART_TX_PIN=${CFG_UART_TX_PIN}"
    "PICO2_UART_RX_PIN=${CFG_UART_RX_PIN}"
    "PICO2_LED_PIN=${CFG_LED_PIN}"
    "PORT_GREETING=\"Agy-ShLib-RV32\""
    "PICO2_SYS_CLK_KHZ=${SYS_KHZ}")
  if (PICO2_NO_PSRAM)
    target_compile_definitions (agy-board INTERFACE "PICO2_NO_PSRAM=1")
  endif ()
  set (_arch -march=rv32ima_zicsr_zifencei_zba_zbb_zbs_zbkb_zca_zcb_zcmp -mabi=ilp32 -mcmodel=medany)
  target_compile_options (agy-board INTERFACE ${_arch})
  target_link_options    (agy-board INTERFACE ${_arch} -march=rv32imc_zicsr_zifencei -mabi=ilp32)
  target_link_libraries  (agy-board INTERFACE micro-os-plus::riscv)
else ()
  set (_p "${UOS_KERNEL_DIR}/tests/platforms/cortexm-pico2")
  add_library (agy-board INTERFACE)
  target_include_directories (agy-board INTERFACE "${_p}/include")
  target_sources (agy-board INTERFACE
    "${_p}/glue/multicore.cpp" "${_p}/glue/psram.cpp" "${_p}/glue/uart.cpp"
    "${_p}/src/clocks.cpp" "${_p}/src/led.cpp" "${_p}/src/init-fini-stubs.c"
    "${_p}/src/boot.S" "${_p}/src/interrupt-vectors.S"
    "${UOS_KERNEL_DIR}/tests/board-tests/cortexm/syscalls.c")
  target_compile_definitions (agy-board INTERFACE
    "OS_USE_OS_APP_CONFIG_H"
    "__ARM_ARCH_8M_MAIN__"
    "SEMIHOST"
    "PICO2_UART_TX_PIN=${CFG_UART_TX_PIN}"
    "PICO2_UART_RX_PIN=${CFG_UART_RX_PIN}"
    "PICO2_LED_PIN=${CFG_LED_PIN}"
    "PICO2_SYS_CLK_KHZ=${SYS_KHZ}")
  if (PICO2_NO_PSRAM)
    target_compile_definitions (agy-board INTERFACE "PICO2_NO_PSRAM=1")
  endif ()
  set (_cpu -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16)
  target_compile_options (agy-board INTERFACE ${_cpu} -fsigned-char)
  target_link_options    (agy-board INTERFACE ${_cpu})
  target_link_libraries  (agy-board INTERFACE
    micro-os-plus::iii micro-os-plus::cortexm-rp2350 micro-os-plus::soc-rp2350)
endif ()

# Reuse libtlb_smmu directly from repo root
add_subdirectory ("${REPO_ROOT}/tlb_smmu" "${CMAKE_BINARY_DIR}/tlb_smmu")

# ---- Agy-ShLib Minimal Firmware Image ---------------------------------------
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  set (FW_NAME agy-shlib-riscv)
  set (FW_LD   "${PROJECT_SOURCE_DIR}/ld/agy_rv.ld")
  set (MAIN_STACK_DEF "OS_INTEGER_RTOS_MAIN_STACK_SIZE_BYTES=12288")
else ()
  set (FW_NAME agy-shlib-arm)
  set (FW_LD   "${PROJECT_SOURCE_DIR}/ld/agy_arm.ld")
  set (MAIN_STACK_DEF "OS_INTEGER_RTOS_MAIN_STACK_SIZE_BYTES=12288")
endif ()

add_executable (${FW_NAME}
  "${PROJECT_SOURCE_DIR}/core/main.cpp"
  "${PROJECT_SOURCE_DIR}/core/agy_shell.cpp"
  "${PROJECT_SOURCE_DIR}/core/agy_shm.cpp"
  "${PROJECT_SOURCE_DIR}/core/mem_mgr.cpp"
  "${PROJECT_SOURCE_DIR}/core/app_heap.cpp"
  "${PROJECT_SOURCE_DIR}/core/atomic_rt.cpp"
  "${PROJECT_SOURCE_DIR}/core/wait_list.cpp"
  "${PROJECT_SOURCE_DIR}/core/sd_fat_cache.cpp"
  "${PROJECT_SOURCE_DIR}/core/load_report.cpp"
  "${PROJECT_SOURCE_DIR}/core/app_print.cpp"
  "${PROJECT_SOURCE_DIR}/core/sym_db.cpp"
  "${PROJECT_SOURCE_DIR}/core/flash_store.cpp"
  "${PROJECT_SOURCE_DIR}/core/cpp_runtime.cpp"
  "${PROJECT_SOURCE_DIR}/loader/agy_reloc.cpp"
  "${REPO_ROOT}/tests/rp2350-unix-lite/fat32.cpp"
)
if (NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  target_sources (${FW_NAME} PRIVATE "${SCL_DIR}/src/port/unwind-find-exidx.c")
endif ()

set_target_properties (${FW_NAME} PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${FW_LD}")

target_include_directories (${FW_NAME} PRIVATE
  "${PROJECT_SOURCE_DIR}"
  "${REPO_ROOT}/tests/rp2350-unix-lite"
  "${SCL_DIR}/include"
  "${SCL_DIR}/common-elf-reader/include"
)

target_compile_definitions (${FW_NAME} PRIVATE
  "AGY_HW_BUILD=1"
  "OS_NCPU=2"
  "OS_USE_SMP_SCHEDULER=1"
  "TLB_SRAM_L2_TABLES=48u"
  "VRAM_WINDOW_MB=32u"
  "TLB_PSRAM_SWAP_OFF=0x200000u"
  "TLB_MAX_THREAD_BINDS=64u" # 48 threads of apps and the main threads of 16 apps (core/cpp_runtime.cpp)
  "DL_EXIDX_MAX=80"          # exception tables: kMaxLinkedImages (loader/agy_reloc.hpp)
  "AGY_STORE_BASE=${AGY_STORE_BASE}u"
  "AGY_STORE_BYTES=${AGY_STORE_BYTES}u"
  ${MAIN_STACK_DEF}
)
if (PICO2_NO_PSRAM)
  target_compile_definitions (${FW_NAME} PRIVATE "PICO2_NO_PSRAM=1")
endif ()
if (AGY_SHELL_ONLY)
  target_compile_definitions (${FW_NAME} PRIVATE "AGY_SHELL_ONLY=1")
endif ()

target_compile_options (${FW_NAME} PRIVATE
  -Os -g3 -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter
  $<$<COMPILE_LANGUAGE:C>:-std=gnu11>
  $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++20 -fno-exceptions -fno-rtti -fno-use-cxa-atexit>
)

target_link_options (${FW_NAME} PRIVATE
  -nostartfiles -Wl,--gc-sections
  "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/${FW_NAME}.map"
  "-T${FW_LD}" --specs=nano.specs -u _printf_float -Wl,--no-warn-rwx-segments
  "LINKER:--defsym=__agy_store_base=${AGY_STORE_BASE}"
  "LINKER:--defsym=__agy_flash_len=${AGY_FLASH_BYTES}"
)

target_link_libraries (${FW_NAME} PRIVATE tlb-smmu::tlb-smmu agy-board m)

# Link full libsupc++.a (newlib-nano's stub lacks unwind tables) for C++ exceptions & RTTI in ET_REL!
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  execute_process (
    # The one with atomic instructions: both cores can hold the same exception (std::exception_ptr).
    COMMAND "${CMAKE_CXX_COMPILER}" -march=rv32imac_zicsr_zifencei -mabi=ilp32
            -print-file-name=libsupc++.a
    OUTPUT_VARIABLE AGY_LIBSUPCXX OUTPUT_STRIP_TRAILING_WHITESPACE)
  target_link_libraries (${FW_NAME} PRIVATE "${AGY_LIBSUPCXX}")
  target_link_options   (${FW_NAME} PRIVATE "LINKER:--wrap=_Unwind_Find_FDE")
else ()
  execute_process (
    COMMAND "${CMAKE_CXX_COMPILER}" -mcpu=cortex-m33 -mthumb -mfloat-abi=hard
            -mfpu=fpv5-sp-d16 -print-file-name=libsupc++.a
    OUTPUT_VARIABLE AGY_LIBSUPCXX OUTPUT_STRIP_TRAILING_WHITESPACE)
  target_link_libraries (${FW_NAME} PRIVATE "${AGY_LIBSUPCXX}")
endif ()
if (NOT EXISTS "${AGY_LIBSUPCXX}")
  message (FATAL_ERROR "Full libsupc++.a not found (${AGY_LIBSUPCXX})")
endif ()

add_custom_command (TARGET ${FW_NAME} POST_BUILD
  COMMAND "${CMAKE_SIZE}" "$<TARGET_FILE:${FW_NAME}>"
  VERBATIM)

# ---- Build Pure-Relocation ET_REL Shared Lib & Example Apps for SD Card -----
set (SD_OUT "${CMAKE_CURRENT_BINARY_DIR}/sdcard")
file (MAKE_DIRECTORY "${SD_OUT}")

if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  set (MOD_SUF "riscv")
  set (MOD_ARCH -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32
                -mcmodel=medany -mno-relax -msmall-data-limit=0
                -fno-asynchronous-unwind-tables -fno-unwind-tables)
  set (MOD_ARCH_EH -march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32
                   -mcmodel=medany -mno-relax -msmall-data-limit=0)
  set (MOD_STRIP_ATTR -R .riscv.attributes)
else ()
  set (MOD_SUF "arm")
  set (MOD_ARCH -mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls)
  set (MOD_ARCH_EH ${MOD_ARCH})
  set (MOD_STRIP_ATTR -R .ARM.attributes)
endif ()

set (MOD_COMMON ${MOD_ARCH} -Os -ffreestanding -nostdlib -fno-pic
                -Wall -Wextra -r -Wl,--force-group-allocation
                -T "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld")
set (MOD_APP_COMMON ${MOD_ARCH} -Os -ffreestanding -nostdlib -fno-pic -fdata-sections
                    -Wall -Wextra -r -Wl,--force-group-allocation
                    -T "${PROJECT_SOURCE_DIR}/ld/agy_app_rel.ld")
set (MOD_CXX_FLAGS -std=gnu++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics)

file (GLOB CXX_HEADERS LIST_DIRECTORIES false CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/libcxx/include/*" "${PROJECT_SOURCE_DIR}/libcxx/include/bits/*.h")
# Full C++: the standard headers too (libcxx.lib on the card has their functions).
set (MOD_COMMON_EH ${MOD_ARCH_EH} -Os -fno-builtin-printf -isystem "${PROJECT_SOURCE_DIR}/libcxx/include" -nostdlib -fno-pic
                   -Wall -Wextra -r -Wl,--force-group-allocation
                   -T "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld")
set (MOD_APP_COMMON_EH ${MOD_ARCH_EH} -Os -fno-builtin-printf -isystem "${PROJECT_SOURCE_DIR}/libcxx/include" -nostdlib -fno-pic -fdata-sections
                       -Wall -Wextra -r -Wl,--force-group-allocation
                       -T "${PROJECT_SOURCE_DIR}/ld/agy_app_rel.ld")
set (MOD_CXX_EH_FLAGS -std=gnu++20 -fexceptions -frtti)

set (LIBDSP_OUT "${SD_OUT}/libdsp-${MOD_SUF}.lib")
add_custom_command (
  OUTPUT "${LIBDSP_OUT}"
  COMMAND "${CMAKE_CXX_COMPILER}" ${MOD_COMMON} ${MOD_CXX_FLAGS}
          "${PROJECT_SOURCE_DIR}/examples/libdsp.cpp" -o "${LIBDSP_OUT}.full"
  COMMAND "${CMAKE_OBJCOPY}" --strip-unneeded -R .comment ${MOD_STRIP_ATTR}
          "${LIBDSP_OUT}.full" "${LIBDSP_OUT}"
  COMMAND "${CMAKE_COMMAND}" -E rm -f "${LIBDSP_OUT}.full"
  DEPENDS "${PROJECT_SOURCE_DIR}/examples/libdsp.cpp"
          "${PROJECT_SOURCE_DIR}/examples/dsp_iface.hpp"
          "${PROJECT_SOURCE_DIR}/examples/agy_rt.h"
          "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld"
  COMMENT "Building single-copy ET_REL shared library libdsp-${MOD_SUF}.lib"
  VERBATIM)

set (SD_MODULES "${LIBDSP_OUT}")
foreach (_app IN ITEMS app_alpha app_beta app_gamma app_prod app_cons)
  set (_out "${SD_OUT}/${_app}-${MOD_SUF}.elf")
  add_custom_command (
    OUTPUT "${_out}"
    COMMAND "${CMAKE_CXX_COMPILER}" ${MOD_APP_COMMON} ${MOD_CXX_FLAGS}
            -x c++ "${PROJECT_SOURCE_DIR}/examples/crt0_agy.c"
            "${PROJECT_SOURCE_DIR}/examples/${_app}.cpp" -o "${_out}.full"
    COMMAND "${CMAKE_OBJCOPY}" --strip-unneeded -R .comment ${MOD_STRIP_ATTR}
            "${_out}.full" "${_out}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${_out}.full"
    DEPENDS "${PROJECT_SOURCE_DIR}/examples/${_app}.cpp"
            "${PROJECT_SOURCE_DIR}/examples/crt0_agy.c"
            "${PROJECT_SOURCE_DIR}/examples/dsp_iface.hpp"
            "${PROJECT_SOURCE_DIR}/examples/ipc_shm_demo.hpp"
            "${PROJECT_SOURCE_DIR}/examples/agy_rt.h"
            "${PROJECT_SOURCE_DIR}/ld/agy_app_rel.ld"
    COMMENT "Building ET_REL main app ${_app}-${MOD_SUF}.elf"
    VERBATIM)
  list (APPEND SD_MODULES "${_out}")
endforeach ()

# ---- The standard C++ library, one copy for all apps and libraries ------------
find_package (Python3 REQUIRED COMPONENTS Interpreter)
set (LIBCXX_OUT "${SD_OUT}/libcxx-${MOD_SUF}.lib")
add_custom_command (
  OUTPUT "${LIBCXX_OUT}"
  COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/libcxx/mk_libcxx.py"
          --cxx "${CMAKE_CXX_COMPILER}" --isa ${MOD_SUF} --out "${LIBCXX_OUT}"
          -- ${MOD_ARCH_EH} -Os ${MOD_CXX_EH_FLAGS}
  DEPENDS "${PROJECT_SOURCE_DIR}/libcxx/mk_libcxx.py"
          "${PROJECT_SOURCE_DIR}/libcxx/symbols.txt"
          "${PROJECT_SOURCE_DIR}/libcxx/glue.cpp"
          "${PROJECT_SOURCE_DIR}/libcxx/tls.cpp"
          "${PROJECT_SOURCE_DIR}/libcxx/stdcpp.cpp"
          "${PROJECT_SOURCE_DIR}/stdcpp/stateos-stdc++/src/future.cc"
          "${PROJECT_SOURCE_DIR}/stdcpp/stateos-stdc++/src/emutls.cc"
          ${CXX_HEADERS}
          "${PROJECT_SOURCE_DIR}/core/cpp_runtime.cpp"
          "${PROJECT_SOURCE_DIR}/core/atomic_rt.hpp"
          "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld"
  COMMENT "Building the shared C++ library libcxx-${MOD_SUF}.lib"
  VERBATIM)
list (APPEND SD_MODULES "${LIBCXX_OUT}")

# ---- Complex C++20 Multi-Library Modules (-fexceptions -frtti + µOS++ SMP) --
foreach (_lib IN ITEMS libbroker libcompute)
  set (_lout "${SD_OUT}/${_lib}-${MOD_SUF}.lib")
  add_custom_command (
    OUTPUT "${_lout}"
    COMMAND "${CMAKE_CXX_COMPILER}" ${MOD_COMMON_EH} ${MOD_CXX_EH_FLAGS}
            "${PROJECT_SOURCE_DIR}/examples/${_lib}.cpp" -o "${_lout}.full"
    COMMAND "${CMAKE_OBJCOPY}" --strip-unneeded -R .comment ${MOD_STRIP_ATTR}
            "${_lout}.full" "${_lout}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${_lout}.full"
    DEPENDS "${PROJECT_SOURCE_DIR}/examples/${_lib}.cpp"
            "${PROJECT_SOURCE_DIR}/examples/broker_iface.hpp"
            "${PROJECT_SOURCE_DIR}/examples/compute_iface.hpp"
            "${PROJECT_SOURCE_DIR}/examples/agy_rtos.hpp"
            ${CXX_HEADERS}
            "${PROJECT_SOURCE_DIR}/examples/agy_rt.h"
            "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld"
    COMMENT "Building C++20 exception/template shared library ${_lib}-${MOD_SUF}.lib"
    VERBATIM)
  list (APPEND SD_MODULES "${_lout}")
endforeach ()

foreach (_app IN ITEMS app_mt_cpp app_mt_cpp2)
  set (_aout "${SD_OUT}/${_app}-${MOD_SUF}.elf")
  add_custom_command (
    OUTPUT "${_aout}"
    COMMAND "${CMAKE_CXX_COMPILER}" ${MOD_APP_COMMON_EH} ${MOD_CXX_EH_FLAGS}
            -x c++ "${PROJECT_SOURCE_DIR}/examples/crt0_agy.c"
            "${PROJECT_SOURCE_DIR}/examples/${_app}.cpp" -o "${_aout}.full"
    COMMAND "${CMAKE_OBJCOPY}" --strip-unneeded -R .comment ${MOD_STRIP_ATTR}
            "${_aout}.full" "${_aout}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${_aout}.full"
    DEPENDS "${PROJECT_SOURCE_DIR}/examples/${_app}.cpp"
            "${PROJECT_SOURCE_DIR}/examples/crt0_agy.c"
            "${PROJECT_SOURCE_DIR}/examples/broker_iface.hpp"
            "${PROJECT_SOURCE_DIR}/examples/compute_iface.hpp"
            "${PROJECT_SOURCE_DIR}/examples/agy_rtos.hpp"
            ${CXX_HEADERS}
            "${PROJECT_SOURCE_DIR}/examples/agy_rt.h"
            "${PROJECT_SOURCE_DIR}/ld/agy_app_rel.ld"
    COMMENT "Building C++20 multithreaded exception app ${_app}-${MOD_SUF}.elf"
    VERBATIM)
  list (APPEND SD_MODULES "${_aout}")
endforeach ()

add_custom_target (agy-sd-modules ALL DEPENDS ${SD_MODULES})

# ---- Test of the firmware on a board: cmake --preset <p> -DAGY_BOARD_TEST=ON -
# The modules are inside the image; the test writes them to the card.
if (AGY_BOARD_TEST)
  set (BT_DIR "${PROJECT_SOURCE_DIR}/tests")
  set (BT_MODULES ${SD_MODULES})
  file (GLOB STDCPP_SUITES CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/stdcpp/mtp-stdcpp/*.cpp")
  foreach (_m IN ITEMS libvar librtti libkinds libkinds2 libdup_a libdup_b libdup_c app_kinds app_kinds2 app_kinds3 app_dup app_dup_ab app_dup_c app_var app_var2 app_var_big app_var_sec app_rtti app_lines app_static app_vram libwork app_work libpair_a libpair_b libpair_c app_pair app_pair2 app_many libwords app_cxx1 app_cxx2 app_stdcpp)
    if (_m MATCHES "^lib")
      set (_o "${CMAKE_CURRENT_BINARY_DIR}/test-modules/${_m}-${MOD_SUF}.lib")
      set (_crt)
      set (_mflags ${MOD_COMMON_EH})
      set (_mld "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld")
    else ()
      set (_o "${CMAKE_CURRENT_BINARY_DIR}/test-modules/${_m}-${MOD_SUF}.elf")
      set (_crt "${PROJECT_SOURCE_DIR}/examples/crt0_agy.c")
      set (_mflags ${MOD_APP_COMMON_EH})
      set (_mld "${PROJECT_SOURCE_DIR}/ld/agy_app_rel.ld")
    endif ()
    add_custom_command (
      OUTPUT "${_o}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/test-modules"
      COMMAND "${CMAKE_CXX_COMPILER}" ${_mflags} ${MOD_CXX_EH_FLAGS}
              "-I${BT_DIR}/modules" -x c++ ${_crt} "${BT_DIR}/modules/${_m}.cpp" -o "${_o}.full"
      COMMAND "${CMAKE_OBJCOPY}" --strip-unneeded -R .comment ${MOD_STRIP_ATTR} "${_o}.full" "${_o}"
      DEPENDS "${BT_DIR}/modules/${_m}.cpp" "${BT_DIR}/modules/rtti_iface.hpp" "${BT_DIR}/modules/work_iface.hpp"
              "${BT_DIR}/modules/app_kinds.cpp" "${BT_DIR}/modules/kinds_iface.hpp" "${BT_DIR}/modules/dup_iface.hpp" "${BT_DIR}/modules/pair_iface.hpp" "${BT_DIR}/modules/pair_checks.hpp" "${BT_DIR}/modules/many_iface.hpp"
              "${BT_DIR}/modules/words_iface.hpp" "${BT_DIR}/modules/cxx_checks.hpp" "${BT_DIR}/modules/mtp_board.hpp" ${STDCPP_SUITES} ${_crt}
              ${CXX_HEADERS}
              "${_mld}"
      VERBATIM)
    list (APPEND BT_MODULES "${_o}")
  endforeach ()
  # app_many: 32 libraries from one source; the name of the first has 63 characters, the most that there can be.
  foreach (_i RANGE 0 31)
    set (_k ${_i})
    set (_next ${_i})
    if (_i LESS 16)
      math (EXPR _next "(${_i} + 1) % 16")
    endif ()
    foreach (_v IN ITEMS _k _next)
      if (${_v} LESS 10)
        set (${_v} "0${${_v}}")
      endif ()
    endforeach ()
    set (_name "libmany_${_k}_with_a_long_name")
    if (_i EQUAL 0)
      set (_name "libmany_00_a_name_as_long_as_the_driver_of_a_card_can")
    endif ()
    set (_o "${CMAKE_CURRENT_BINARY_DIR}/test-modules/${_name}-${MOD_SUF}.lib")
    add_custom_command (
      OUTPUT "${_o}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/test-modules"
      COMMAND "${CMAKE_CXX_COMPILER}" ${MOD_COMMON_EH} ${MOD_CXX_EH_FLAGS} -DMANY_K=${_k} -DMANY_NEXT=${_next}
              "${BT_DIR}/modules/libmany.cpp" -o "${_o}.full"
      COMMAND "${CMAKE_OBJCOPY}" --strip-unneeded -R .comment ${MOD_STRIP_ATTR} "${_o}.full" "${_o}"
      DEPENDS "${BT_DIR}/modules/libmany.cpp" "${BT_DIR}/modules/many_iface.hpp" "${PROJECT_SOURCE_DIR}/ld/agy_et_rel.ld"
      VERBATIM)
    list (APPEND BT_MODULES "${_o}")
  endforeach ()
  set (_list "")
  set (_tab "")
  set (_n 0)
  foreach (_f IN LISTS BT_MODULES)
    get_filename_component (_b "${_f}" NAME)
    string (APPEND _list "module agy_mod_${_n}, ${_f}\n.section .rodata.agy_modules\nagy_modn_${_n}: .asciz \"${_b}\"\n")
    string (APPEND _tab ".word agy_modn_${_n}, agy_mod_${_n}, agy_mod_${_n}_end\n")
    math (EXPR _n "${_n} + 1")
  endforeach ()
  file (WRITE "${CMAKE_CURRENT_BINARY_DIR}/modules_list.h"
    "${_list}.balign 4\n.global agy_modules\nagy_modules:\n${_tab}.global agy_module_count\nagy_module_count: .word ${_n}\n")
  enable_language (ASM)
  target_sources (${FW_NAME} PRIVATE "${BT_DIR}/board/board_test.cpp" "${BT_DIR}/board/modules.S")
  set_source_files_properties ("${BT_DIR}/board/modules.S" PROPERTIES
    OBJECT_DEPENDS "${BT_MODULES}" INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}")
  if (PICO2_NO_PSRAM)
    target_compile_definitions (${FW_NAME} PRIVATE AGY_BOARD_TEST=1 AGY_BT_PSRAM=0)
  else ()
    target_compile_definitions (${FW_NAME} PRIVATE AGY_BOARD_TEST=1 AGY_BT_PSRAM=1)
  endif ()
endif ()
