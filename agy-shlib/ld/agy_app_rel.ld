/*
 * agy_app_rel.ld - Partial-link (-r) script for Agy-ShLib apps (.elf) on ARM & RISC-V.
 *
 * Same as agy_et_rel.ld, except per-symbol data and RTTI/vtable sections
 * (.data.*, .bss.*, .rodata._ZTI*, .rodata._ZTV*) stay unmerged when compiled
 * with -fdata-sections so agy::reloc can place any App variable or RTTI record
 * imported by a single-copy .lib onto its own per-ASID tlb-smmu page.
 * What a .lib can never import (texts, constants, the type information of std
 * classes) is merged: the loader takes at most 128 sections (kMaxSections).
 */
PROVIDE_HIDDEN(__dso_handle = 0);

SECTIONS {
    .text : {
        *(.text.app_entry)
        *(.text .text.*)
    }
    .rodata : {
        *(.rodata .rodata.str* .rodata.cst* .rodata.L* .rodata._ZTS*)
        *(.rodata.*.str1.* .rodata.*.cst* .rodata.C.* .rodata.CSWTCH.*)
        *(.rodata._ZNSt* .rodata._ZNKSt* .rodata._ZZNSt* .rodata._ZTISt* .rodata._ZTVSt* .rodata._ZTINSt* .rodata._ZTVNSt*)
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
        KEEP(*(.agy_eh_frame))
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
        *(.data)
        *(.sdata)
        *(.data.DW.ref.* .data.rel.local.DW.ref.*)
    }
    .bss : {
        *(.bss)
        *(.sbss)
        *(COMMON)
    }
    /DISCARD/ : {
        *(.comment)
    }
}
