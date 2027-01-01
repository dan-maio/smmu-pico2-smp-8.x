# micro-os-plus::board for the RISC-V root: 2x Hazard3 on the RP2350, with
# the kernel's riscv-pico2 platform files (the same set the root-rv Makefile
# took from the old micro-os-plus-iii-riscv test/boards/pico2 folder).
# micro-os-plus::riscv brings the port and the kernel (micro-os-plus::iii-core).

set (_p "${UOS_KERNEL_DIR}/tests/platforms/riscv-pico2")

add_library (board-rp2350-riscv-interface INTERFACE EXCLUDE_FROM_ALL)

# root-rv/include first: its cmsis-plus/os-app-config.h include_next's the
# port's one.
target_include_directories (
  board-rp2350-riscv-interface
  INTERFACE "${PROJECT_SOURCE_DIR}/tests/rp2350-unix-mixt/root-rv/include"
            "${_p}/include"
)

target_sources (
  board-rp2350-riscv-interface
  INTERFACE "${_p}/src/board.cpp"
            "${_p}/src/clocks.cpp"
            "${_p}/src/led.cpp"
            "${_p}/src/multicore.cpp"
            "${_p}/src/uart.cpp"
            "${_p}/src/image-def.S"
            "${_p}/src/secondary.S"
)

target_compile_definitions (
  board-rp2350-riscv-interface
  INTERFACE "OS_USE_OS_APP_CONFIG_H"
            "PICO2_NO_PSRAM=1"
            "TRACE"
            "RISCV_USER_MODE" # apps in U-mode: the port's trap entry
            "SEMIHOST_TRAP_CHOSEN"
            "PICO2_UART_TX_PIN=${CFG_UART_TX_PIN}"
            "PICO2_UART_RX_PIN=${CFG_UART_RX_PIN}"
            "PICO2_LED_PIN=${CFG_LED_PIN}"
            "PORT_GREETING=\"RP2350-UnixMixt-RV32-Root\""
            "PICO2_SYS_CLK_KHZ=${SYS_KHZ}"
)

set (_arch -march=rv32ima_zicsr_zifencei_zba_zbb_zbs_zbkb_zca_zcb_zcmp
           -mabi=ilp32 -mcmodel=medany)
target_compile_options (board-rp2350-riscv-interface INTERFACE ${_arch})
target_link_options (board-rp2350-riscv-interface INTERFACE ${_arch}
                     -march=rv32imc_zicsr_zifencei -mabi=ilp32)

target_link_libraries (board-rp2350-riscv-interface INTERFACE micro-os-plus::riscv)

add_library (micro-os-plus::board ALIAS board-rp2350-riscv-interface)
