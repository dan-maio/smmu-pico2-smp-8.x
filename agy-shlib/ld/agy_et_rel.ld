/*
 * agy_et_rel.ld - Partial-link (-r) script for Agy-ShLib apps (.elf) and
 *                 single-copy shared libraries (.lib) on ARM & RISC-V.
 *
 * Dissolves C++ COMDAT groups (--force-group-allocation) and merges sections
 * cleanly for agy::reloc, preserving both ARM EHABI (.ARM.extab / .ARM.exidx)
 * and RISC-V DWARF (.eh_frame / .gcc_except_table) unwind tables for full C++
 * exceptions & RTTI across single-copy shared libraries.
 */
SECTIONS {
    .text : {
        *(.text.app_entry)
        *(.text .text.*)
    }
    .rodata : {
        *(.rodata .rodata.*)
        *(.srodata .srodata.*)
        *(.gcc_except_table .gcc_except_table.*)
    }
    .ARM.extab : {
        *(.ARM.extab .ARM.extab.*)
    }
    .ARM.exidx : {
        *(.ARM.exidx .ARM.exidx.*)
    }
    .eh_frame : {
        KEEP(*(.eh_frame))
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
        *(.comment)
    }
}
