# RP2350-UnixMixt (tests/rp2350-unix-lite, tests/rp2350-unix-mixt)
# built with CMake on µOS++ IIIe SMP, both roots from the same sources:
#
#   ARM root    (cmake --preset arm)    2x Cortex-M33, RISC-V apps on Core 1 = Hazard3
#   RISC-V root (cmake --preset riscv)  2x Hazard3, ARM apps on Core 1 = Cortex-M33
#
# The ISA is the toolchain's (cmake/toolchains/, from micro-os-plus-iii tests).
# The µOS++ packages are the git clones scripts/clone-deps.sh makes under
# build/xpacks/@micro-os-plus/, used as their INTERFACE libraries.

cmake_minimum_required (VERSION 3.20)

project (
  micro-os-tlb-smmu-elf-opt
  DESCRIPTION "RP2350-UnixMixt on µOS++ IIIe SMP and libtlb_smmu"
  LANGUAGES C CXX ASM
)

# The cross compiler must be the xPack of package.json (xpacks/.bin, from
# `xpm install`); the presets put that folder first in PATH.
get_filename_component (_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
if (NOT _cc_dir STREQUAL "${PROJECT_SOURCE_DIR}/xpacks/.bin")
  message (FATAL_ERROR
    "The compiler is ${CMAKE_C_COMPILER}, not the xPack in "
    "${PROJECT_SOURCE_DIR}/xpacks/.bin: run 'xpm install', then configure "
    "with a preset (cmake --preset arm | riscv) in a fresh build folder.")
endif ()

if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|riscv)$")
  message (FATAL_ERROR
    "Configure with a preset (cmake --preset arm | riscv) or with "
    "-DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/<arm-none-eabi|riscv-none-elf>-gcc.cmake")
endif ()

# --- Options (the old Makefiles' variables) ---------------------------------
set (BOARD_PROFILE "pico2" CACHE STRING
     "Board/resource profile: pico2 (os_config.json, 4 MB flash) or weact-rp2350 (os_config-weact-rp2350.json, 16 MB flash)")
set_property (CACHE BOARD_PROFILE PROPERTY STRINGS pico2 weact-rp2350)
if (BOARD_PROFILE STREQUAL "weact-rp2350")
  set (BOARD_TITLE "WeAct RP2350B")
  set (BOARD_DESC "WeAct RP2350B (RP2350B)")
elseif (BOARD_PROFILE STREQUAL "pico2")
  set (BOARD_TITLE "Pico 2")
  set (BOARD_DESC "standard Raspberry Pi Pico 2 (RP2350A)")
else ()
  message (FATAL_ERROR
    "BOARD_PROFILE='${BOARD_PROFILE}' is not one of: pico2, weact-rp2350")
endif ()
set (SYS_KHZ 250000 CACHE STRING "System clock, kHz")
set (SD_SPI_MHZ 12 CACHE STRING "SD card clock, MHz (Pico 2: 12 MHz validated)")
set (PICO2_NO_PSRAM ON CACHE BOOL "No PSRAM (Pico 2 / WeAct RP2350B without PSRAM): SRAM L2 pool and lean boot")
option (SD_PIO_SDIO "SD card over PIO0 4-bit SDIO instead of SPI1" OFF)
if (SD_PIO_SDIO)
  message (FATAL_ERROR "Standard Pico 2 has an external SPI0 microSD adapter on GPIO16-19; 4-bit PIO SDIO is not supported in this target")
endif ()
option (INTERACTIVE_SHELL "Interactive UART shell (OFF: run the self-test)" OFF)
set (EXTRA_DEFS "" CACHE STRING "Extra compile definitions (;-list, without -D)")
set (APPS "all" CACHE STRING
     "Built-in apps put in the image and on the SD card: all, none, or names like 'HELLO MAT-ARM'")
set (EXTRA_APPS "" CACHE STRING
     "Your own prebuilt .ELF apps / .lib files to add (absolute paths)")

# --- µOS++ packages ---------------------------------------------------------
set (UOS_XPACKS_DIR "${PROJECT_SOURCE_DIR}/build/xpacks"
     CACHE PATH "Folder with @micro-os-plus/<package> (scripts/clone-deps.sh)")
set (UOS_KERNEL_DIR "${UOS_XPACKS_DIR}/@micro-os-plus/micro-os-plus-iii")

# The local patches (patches/<package>/) are applied at each build:
# configure runs scripts/clone-deps.sh, which clones what is missing and
# applies the patches not yet on the local branch (a quick no-op when all
# are there). CONFIGURE_DEPENDS: a patch added to patches/ makes the next
# build configure again, so it is applied before the build.
file (GLOB _uos_patches CONFIGURE_DEPENDS
      "${PROJECT_SOURCE_DIR}/patches/micro-os-plus-iii*/*.patch")
get_filename_component (_uos_build_dir "${UOS_XPACKS_DIR}" DIRECTORY)
execute_process (
  COMMAND "${PROJECT_SOURCE_DIR}/scripts/clone-deps.sh" "${_uos_build_dir}"
  RESULT_VARIABLE _uos_deps_rc)
if (NOT _uos_deps_rc EQUAL 0)
  message (FATAL_ERROR "scripts/clone-deps.sh failed (the patches in patches/ do not apply?)")
endif ()

if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  set (_uos_packages micro-os-plus-iii micro-os-plus-iii-riscv)
else ()
  set (_uos_packages micro-os-plus-iii micro-os-plus-iii-cortexm
                     micro-os-plus-iii-devices-rp2xxx)
endif ()
foreach (_pkg IN LISTS _uos_packages)
  set (_dir "${UOS_XPACKS_DIR}/@micro-os-plus/${_pkg}")
  if (NOT EXISTS "${_dir}/CMakeLists.txt")
    message (FATAL_ERROR "${_dir} is missing: run scripts/clone-deps.sh first.")
  endif ()
  add_subdirectory ("${_dir}" "${CMAKE_BINARY_DIR}/xpacks/${_pkg}" EXCLUDE_FROM_ALL)
endforeach ()

# --- SCL, the .ELF app loader (scl::reloc) ------------------------------------
# On both roots: every app is an .ELF (ARM or RISC-V), native on the root of
# its ISA, a guest on Core 1 of the other root (the root places and links it).
set (SCL_DIR "${UOS_XPACKS_DIR}/@dan-maio/SCL-shared-new")
if (NOT EXISTS "${SCL_DIR}/CMakeLists.txt")
  message (FATAL_ERROR "${SCL_DIR} is missing: run scripts/clone-deps.sh first.")
endif ()
add_subdirectory ("${SCL_DIR}" "${CMAKE_BINARY_DIR}/xpacks/SCL-shared-new" EXCLUDE_FROM_ALL)

# --- Libraries --------------------------------------------------------------
# The OS's build-time constants (board pins, slots, stacks, frames, app area,
# flash): selected os_config*.json -> gen/os_config.h and CFG_* variables.
include (cmake/os-config.cmake)
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  include (cmake/board-rp2350-riscv.cmake)
else ()
  include (cmake/board-rp2350-arm.cmake)
endif ()
add_subdirectory (tlb_smmu)
include (cmake/guest-apps.cmake)

# --- The OS image -----------------------------------------------------------
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv")
  set (OS_NAME rp2350-unix-mixt-rv)
  set (OS_LD "${MIXT}/root-rv/unix_rv.ld")
else ()
  set (OS_NAME rp2350-unix-lite)
  set (OS_LD "${LITE}/unix.ld")
endif ()

# The kernel's objects are an OBJECT library, so the µOS++ export table can
# be generated from them (cmake/gen-uos-exports.py) and linked with them.
set (OS_OBJS ${OS_NAME}-objs)
add_library (${OS_OBJS} OBJECT "${LITE}/main.cpp" "${LITE}/fat32.cpp" "${SEED_HEADER}")
set (UOS_EXPORTS_S "${CMAKE_CURRENT_BINARY_DIR}/gen/uos_exports.S")
add_custom_command (
  OUTPUT "${UOS_EXPORTS_S}"
  COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/gen-uos-exports.py"
          "${CMAKE_NM}" "${UOS_EXPORTS_S}" "$<TARGET_OBJECTS:${OS_OBJS}>"
  DEPENDS "$<TARGET_OBJECTS:${OS_OBJS}>" "${PROJECT_SOURCE_DIR}/cmake/gen-uos-exports.py"
  COMMAND_EXPAND_LISTS
  COMMENT "Generating the µOS++ export table for native apps"
  VERBATIM)
add_executable (${OS_NAME} "${UOS_EXPORTS_S}")
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
  # The CPU flags reach the kernel objects through the board library; the
  # table needs the same (the linker refuses mixed architectures).
  set_source_files_properties ("${UOS_EXPORTS_S}" PROPERTIES COMPILE_OPTIONS "${ARM_CPU}")
endif ()
target_link_libraries (${OS_NAME} PRIVATE ${OS_OBJS})
set_target_properties (${OS_NAME} PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${OS_LD}")

target_include_directories (${OS_OBJS} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen" "${LITE}")

# The shell runs the ELF loader and the flash cache: the ARM root needs a
# 16 KB main-thread stack. The RISC-V root's OS heap is small (the rest of
# RAM), so it keeps the platform's 8 KB.
if (CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
  set (OS_MAIN_STACK_DEF "OS_INTEGER_RTOS_MAIN_STACK_SIZE_BYTES=16384")
else ()
  set (OS_MAIN_STACK_DEF "OS_INTEGER_RTOS_MAIN_STACK_SIZE_BYTES=8192")
endif ()

target_compile_definitions (
  ${OS_OBJS}
  PRIVATE "HW_BUILD"
          "OS_NCPU=2"
          "OS_USE_SMP_SCHEDULER=1"
          "INTERACTIVE_SHELL=$<BOOL:${INTERACTIVE_SHELL}>"
          "BOARD_PROFILE_NAME=\"${BOARD_PROFILE}\""
          "BOARD_TITLE=\"${BOARD_TITLE}\""
          "BOARD_DESC=\"${BOARD_DESC}\""
          "TLB_PSRAM_SWAP_OFF=${CFG_TLB_PSRAM_SWAP_OFF}u" # libtlb_smmu: swap after the library windows and the PSRAM heap area
          "PICO2_NO_PSRAM=$<BOOL:${PICO2_NO_PSRAM}>"
          "TLB_SRAM_L2_TABLES=${CFG_L2_TABLES}u"
          "VRAM_WINDOW_MB=${CFG_VRAM_WINDOW_MB}u"
          "TLB_MAX_THREAD_BINDS=${CFG_TLB_MAX_THREAD_BINDS}u" # libtlb_smmu: every thread of every process
          "DL_EXIDX_MAX=${CFG_DL_EXIDX_MAX}" # SCL: an app's and its libraries' unwind tables, per process
          ${OS_MAIN_STACK_DEF}
          ${EXTRA_DEFS}
)

# The linker scripts check that the kernel image ends below the app store,
# and take the flash size from the selected os_config*.json.
target_link_options (${OS_NAME} PRIVATE
  "LINKER:--defsym=__os_app_store_base=${CFG_APP_STORE_BASE}"
  "LINKER:--defsym=__os_flash_len=${CFG_FLASH_BYTES}")

target_compile_options (
  ${OS_OBJS}
  PRIVATE -O2 -g3 -ffunction-sections -fdata-sections -Wall -Wextra
          -Wno-unused-parameter
          # __FILE__ (assert messages) relative to the project: the flash
          # image is the same whatever folder the project is in.
          "-fmacro-prefix-map=${PROJECT_SOURCE_DIR}/="
          $<$<COMPILE_LANGUAGE:C>:-std=gnu11>
          $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++20 -fno-exceptions -fno-rtti -fno-use-cxa-atexit>
)

target_link_options (
  ${OS_NAME}
  PRIVATE -nostartfiles -Wl,--gc-sections
          "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/${OS_NAME}.map"
          "-T${OS_LD}" --specs=nano.specs -Wl,--no-warn-rwx-segments
)

target_link_libraries (${OS_OBJS} PRIVATE tlb-smmu::tlb-smmu micro-os-plus::board m)
if (NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
  # The same for RISC-V apps (their exceptions use libgcc's DWARF unwinder,
  # with the frame tables each app and library registers): the full
  # libsupc++ of the multilib the kernel links with (rv32imc, ilp32).
  # _Unwind_Find_FDE is wrapped: main.cpp serialises the two cores' lookups
  # in libgcc's table of registered frames.
  execute_process (
    COMMAND "${CMAKE_CXX_COMPILER}" -march=rv32imc_zicsr_zifencei -mabi=ilp32
            -print-file-name=libsupc++.a
    OUTPUT_VARIABLE LIBSUPCXX_FULL
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if (NOT EXISTS "${LIBSUPCXX_FULL}")
    message (FATAL_ERROR "libsupc++.a not found (${LIBSUPCXX_FULL})")
  endif ()
  target_link_libraries (${OS_OBJS} PRIVATE scl::reloc "${LIBSUPCXX_FULL}")
  target_link_options (${OS_NAME} PRIVATE "LINKER:--wrap=_Unwind_Find_FDE")
else ()
  # C++ exceptions for .ELF apps need the full libsupc++: the newlib nano
  # one (nano.specs) is built without unwind tables, so a throw could not
  # leave __cxa_throw. Named by path, before the default libraries, it
  # provides the exception and RTTI runtime; main.cpp replaces its
  # per-thread state, exception allocation and terminate handler.
  execute_process (
    COMMAND "${CMAKE_CXX_COMPILER}" -mcpu=cortex-m33 -mthumb -mfloat-abi=hard
            -mfpu=fpv5-sp-d16 -print-file-name=libsupc++.a
    OUTPUT_VARIABLE LIBSUPCXX_FULL
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if (NOT EXISTS "${LIBSUPCXX_FULL}")
    message (FATAL_ERROR "libsupc++.a not found (${LIBSUPCXX_FULL})")
  endif ()
  target_link_libraries (${OS_OBJS} PRIVATE scl::reloc "${LIBSUPCXX_FULL}")
  # User mode: the unwinder's table lookup goes through the gate (main.cpp).
  target_link_options (${OS_NAME} PRIVATE "LINKER:--wrap=__gnu_Unwind_Find_exidx")
endif ()

add_custom_command (
  TARGET ${OS_NAME} POST_BUILD
  COMMAND "${CMAKE_SIZE}" "$<TARGET_FILE:${OS_NAME}>"
  VERBATIM)
