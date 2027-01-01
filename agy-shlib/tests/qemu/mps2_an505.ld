/*
 * mps2_an505.ld - ARM Cortex-M33 linker script for QEMU mps2-an505 live test runner.
 *
 * Memory layout (matches RP2350 Flash XIP base 0x10000000 & VRAM window 0x60000000!):
 *   0x10000000..0x1007FFFF (512 KB) : Runner code, libtlb_smmu, agy::reloc, fat32, libsupc++
 *   0x10080000..0x103FFFFF (3.5 MB) : Emulated persistent NOR Flash XIP Store (FK_SHLIB/FK_APP)
 *   0x38000000..0x3807FFFF (512 KB) : Tier 0 Internal SRAM (.data, .bss, heap, stack, mem_mgr)
 *   0x80000000..0x807FFFFF (8 MB)   : Emulated Tier 1 QMI PSRAM (when AGY_QEMU_PSRAM=1)
 *   0x80800000..0x80FFFFFF (8 MB)   : Real MBR + FAT32 Part 1 + Swap Part 2 SD image
 */

ENTRY(Reset_Handler)

MEMORY {
    FLASH (rwx) : ORIGIN = 0x10000000, LENGTH = 4M
    RAM   (rwx) : ORIGIN = 0x38000000, LENGTH = 512K
}

__agy_store_base = 0x10080000;

SECTIONS {
    .text : ALIGN(4) {
        KEEP(*(.vectors))
        *(.after_vectors .after_vectors.*)
        *(.text .text.*)
        *(.rodata .rodata.*)
        *(.srodata .srodata.*)
        KEEP(*(.init))
        KEEP(*(.fini))
        . = ALIGN(4);
        KEEP(*(.gcc_except_table* .gnu.linkonce.gcc_except_table.*))
        . = ALIGN(4);
        *(.ARM.extab* .gnu.linkonce.armextab.*)
        . = ALIGN(4);
        __exidx_start = .;
        *(.ARM.exidx* .gnu.linkonce.armexidx.*)
        __exidx_end = .;
    } > FLASH

    .preinit_array : ALIGN(4) {
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array*))
        PROVIDE_HIDDEN(__preinit_array_end = .);
    } > FLASH

    .init_array : ALIGN(4) {
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array*))
        PROVIDE_HIDDEN(__init_array_end = .);
    } > FLASH

    .fini_array : ALIGN(4) {
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT(.fini_array.*)))
        KEEP(*(.fini_array*))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } > FLASH

    __flash_image_end = .;
    ASSERT(__flash_image_end <= __agy_store_base,
           "QEMU runner exceeds 512 KB firmware slot before 0x10080000 store")

    .data : ALIGN(4) {
        __data_start__ = .;
        *(.data .data.*)
        *(.sdata .sdata.*)
        . = ALIGN(4);
        __data_end__ = .;
    } > RAM AT> FLASH
    __etext = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(4) {
        __bss_start__ = .;
        *(.bss .bss.*)
        *(.sbss .sbss.*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end__ = .;
    } > RAM

    .heap (NOLOAD) : ALIGN(8) {
        __end__ = .;
        end = __end__;
        PROVIDE(_end = __end__);
        . += 0x4000; /* 16 KB newlib heap */
        __heap_end__ = .;
    } > RAM

    .stack (NOLOAD) : ALIGN(8) {
        . += 0x4000; /* 16 KB MSP / main stack */
        __StackTop = .;
        __stack = __StackTop;
    } > RAM

    /* Unified dynamic Tier 0 SRAM arena -> mem_mgr & elastic TLB frames! */
    .agy_sram_arena (NOLOAD) : ALIGN(4096) {
        __agy_arena_start = .;
        . = ORIGIN(RAM) + LENGTH(RAM);
        __agy_arena_end = .;
    } > RAM
}
