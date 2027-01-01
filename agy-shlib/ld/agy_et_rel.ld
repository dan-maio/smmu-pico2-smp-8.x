/*
 * agy_et_rel.ld - Partial-link (-r) script for Agy-ShLib apps (.elf) and
 *                 single-copy shared libraries (.lib) on ARM & RISC-V.
 *
 * Dissolves C++ COMDAT groups (--force-group-allocation) and merges sections
 * into <= 12 sections for agy::reloc.
 */
SECTIONS {
    .text : {
        *(.text.app_entry)
        *(.text .text.*)
    }
    .rodata : {
        *(.rodata .rodata.*)
        *(.srodata .srodata.*)
    }
    .ARM.extab : {
        *(.ARM.extab .ARM.extab.*)
    }
    .ARM.exidx : {
        *(.ARM.exidx .ARM.exidx.*)
    }
    .init_array : {
        KEEP(*(SORT(.init_array.*)))
        KEEP(*(.init_array))
    }
    .fini_array : {
        KEEP(*(SORT(.fini_array.*)))
        KEEP(*(.fini_array))
    }
    .data : {
        *(.data .data.*)
        *(.sdata .sdata.*)
    }
    .bss : {
        *(.bss .bss.*)
        *(.sbss .sbss.*)
        *(COMMON)
    }
    /DISCARD/ : {
        *(.eh_frame)
        *(.comment)
    }
}
