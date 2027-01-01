/*
 * agy_arm.ld - Minimal RP2350 ARM Cortex-M33 Flash-XIP linker script for Agy-ShLib.
 *
 * No dual-ISA guest supervisor reserve, no embedded seed apps:
 *   FLASH  0x10000000 .. __agy_store_base : compact firmware (~150-256 KB)
 *   FLASH  __agy_store_base .. end        : 3.5 MB (Pico 2) / 15.5 MB (WeAct) XIP Store
 *   RAM    0x20000000 (512 KB)            : hot libtlb_smmu + .data/.bss + unified mem_mgr
 *   VRAM   0x60000000 (256 MB)            : .vram_data / .vram_bss (0 B SRAM at boot)
 */

ENTRY(_entry_point)

MEMORY {
    FLASH (rx)  : ORIGIN = 0x10000000, LENGTH = __agy_flash_len
    RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 512K
    VRAM  (rw)  : ORIGIN = 0x60000000, LENGTH = 256M
}

SECTIONS {
    .text : ALIGN(4) {
        KEEP(*(.vectors))
        KEEP(*(.embedded_block))
        *(.reset)
        *tlb_shm.c.*(.text .text.*)
        *tlb_vma.c.*(.text.tlb_m* .text.tlb_vmalloc* .text.tlb_vfree .text.find_free_va_l*)
        *(EXCLUDE_FILE(*/tlb_smmu/src/*) .after_vectors)
        *(EXCLUDE_FILE(*/tlb_smmu/src/*) .text*)
        *(.rodata*)
        *(.srodata*)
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

    .data : ALIGN(4) {
        __data_start__ = .;
        *(.data*)
        *(.sdata*)
        . = ALIGN(4);
        *(.sram_text)
        *(.sram_text*)
        *(.psram_ram)
        */tlb_smmu/src/*(.after_vectors .after_vectors.*)
        */tlb_smmu/src/*(.text .text.*)
        . = ALIGN(4);
        __data_end__ = .;
    } > RAM AT> FLASH
    __etext = LOADADDR(.data);

    .bss : ALIGN(4) {
        __bss_start__ = .;
        *(SORT_BY_ALIGNMENT(SORT_BY_NAME(.bss*)))
        *(COMMON)
        *(.sbss*)
        . = ALIGN(4);
        __bss_end__ = .;
    } > RAM

    .noinit (NOLOAD) : ALIGN(4) {
        *(.noinit)
        *(.noinit*)
        . = ALIGN(4);
    } > RAM

    .heap (NOLOAD) : ALIGN(8) {
        __end__ = .;
        end = __end__;
        PROVIDE(_end = __end__);
        __heap_start = .;
        _Heap_Begin = .;
        . += 0x6000; /* 24 KB µOS++ kernel heap (main thread stack = 12 KB) */
        __heap_limit = .;
        _Heap_Limit = .;
        __heap_end = .;
    } > RAM

    .stack (NOLOAD) : ALIGN(8) {
        . += 0x2000;
        __StackTop = .;
        __stack = __StackTop;
        __StackLimit = __StackTop - 0x2000;
    } > RAM

    /* Unified dynamic SRAM arena: all remaining 4 KB-aligned SRAM goes to mem_mgr! */
    .agy_sram_arena (NOLOAD) : ALIGN(4096) {
        __agy_arena_start = .;
        . = ORIGIN(RAM) + LENGTH(RAM);
        __agy_arena_end = .;
    } > RAM

    .vram_data : ALIGN(4096) {
        __vram_data_start__ = .;
        *(.vram_data .vram_data.*)
        . = ALIGN(4096);
        __vram_data_end__ = .;
    } > VRAM AT> FLASH
    __vram_data_load__ = LOADADDR(.vram_data);

    .vram_bss (NOLOAD) : ALIGN(4096) {
        __vram_bss_start__ = .;
        *(.vram_bss .vram_bss.*)
        . = ALIGN(4096);
        __vram_bss_end__ = .;
    } > VRAM

    .flash_end : ALIGN(4) {
        KEEP(*(.embedded_end_block))
        __flash_image_end = .;
    } > FLASH
    ASSERT(__flash_image_end <= __agy_store_base,
           "Agy-ShLib firmware runs into the Flash XIP store: raise __agy_store_base")
}
