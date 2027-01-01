/*
 * agy_rv.ld - Minimal RP2350 Hazard3 RISC-V Flash-XIP linker script for Agy-ShLib.
 *
 * No ARM guest supervisor reserve, no embedded seed apps:
 *   FLASH  0x10000000 .. __agy_store_base : compact firmware (~150-256 KB)
 *   FLASH  __agy_store_base .. end        : 3.5 MB (Pico 2) / 15.5 MB (WeAct) XIP Store
 *   RAM    0x20000000 (512 KB)            : hot libtlb_smmu + .data/.bss + unified mem_mgr
 *   VRAM   0x60000000 (256 MB)            : .vram_data / .vram_bss (0 B SRAM at boot)
 */

OUTPUT_ARCH(riscv)
ENTRY(_start)

MEMORY
{
  FLASH (rx)  : ORIGIN = 0x10000000, LENGTH = __agy_flash_len
  RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 512K
  VRAM  (rw)  : ORIGIN = 0x60000000, LENGTH = 256M
}

__irq_stack_size  = 8K;
__boot_stack_size = 8K;

SECTIONS
{
  .text : ALIGN(4)
  {
    KEEP(*(.embedded_block))
    . = ALIGN(64);
    KEEP(*(.text.entry))
    *(.text.secondary)
    PROVIDE(__uos_gated_end = ORIGIN(FLASH));
    *(EXCLUDE_FILE(*/tlb_smmu/src/* */src/trap.*) .text EXCLUDE_FILE(*/tlb_smmu/src/* */src/trap.*) .text.*)
    */src/trap.*(.text .text._* .text.riscv_board_*)
    */tlb_smmu/src/*(.text.tlb_uos_smp_init .text.tlb_sd_init)
    *(.gnu.linkonce.t.*)
  } > FLASH

  .rodata : ALIGN(16)
  {
    *(.rodata .rodata.*)
    *(.srodata .srodata.*)
    *(.gnu.linkonce.r.*)
  } > FLASH

  .preinit_array : ALIGN(8)
  {
    PROVIDE_HIDDEN(__preinit_array_start = .);
    KEEP(*(.preinit_array))
    PROVIDE_HIDDEN(__preinit_array_end = .);
  } > FLASH

  .init_array : ALIGN(8)
  {
    PROVIDE_HIDDEN(__init_array_start = .);
    KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
    KEEP(*(.init_array))
    PROVIDE_HIDDEN(__init_array_end = .);
  } > FLASH

  .fini_array : ALIGN(8)
  {
    PROVIDE_HIDDEN(__fini_array_start = .);
    KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
    KEEP(*(.fini_array))
    PROVIDE_HIDDEN(__fini_array_end = .);
  } > FLASH

  .eh_frame : ALIGN(8)
  {
    __eh_frame_start = .;
    KEEP(*(.eh_frame))
    LONG(0)
  } > FLASH

  .noinit (NOLOAD) : ALIGN(4)
  {
    *(.noinit .noinit.*)
    . = ALIGN(4);
  } > RAM

  .data : ALIGN(16)
  {
    __data_start = .;
    */tlb_smmu/src/*(.text .text.*)
    */src/trap.*(.text.trap .text.riscv_trap_dispatch)
    *(.data .data.*)
    *(.data.amo)
    *(.gnu.linkonce.d.*)
    . = ALIGN(8);
    PROVIDE(__global_pointer$ = . + 0x800);
    *(.sdata .sdata.*)
    *(.gnu.linkonce.s.*)
    . = ALIGN(8);
    __data_end = .;
  } > RAM AT > FLASH
  __data_load = LOADADDR(.data);

  .bss (NOLOAD) : ALIGN(16)
  {
    __bss_start = .;
    *(.sbss .sbss.*)
    *(.gnu.linkonce.sb.*)
    *(.bss .bss.*)
    *(.bss.amo)
    *(.gnu.linkonce.b.*)
    *(COMMON)
    . = ALIGN(16);
    __bss_end = .;
  } > RAM

  .irq_stack (NOLOAD) : ALIGN(16)
  {
    __irq_stack_bottom = .;
    . += __irq_stack_size;
    __irq_stack_top = .;
  } > RAM

  .boot_stack (NOLOAD) : ALIGN(16)
  {
    __stack_bottom = .;
    . += __boot_stack_size;
    __stack_top = .;
  } > RAM

  .heap (NOLOAD) : ALIGN(16)
  {
    __end__ = .;
    end = __end__;
    PROVIDE(_end = __end__);
    _Heap_Begin = .;
    . += 0x8000; /* 32 KB µOS++ kernel heap */
    _Heap_Limit = .;
    __heap_end = .;
  } > RAM

  .agy_sram_arena (NOLOAD) : ALIGN(4096)
  {
    __agy_arena_start = .;
    . = ORIGIN(RAM) + LENGTH(RAM);
    __agy_arena_end = .;
  } > RAM

  .vram_data : ALIGN(4096)
  {
    __vram_data_start__ = .;
    *(.vram_data .vram_data.*)
    . = ALIGN(4096);
    __vram_data_end__ = .;
  } > VRAM AT> FLASH
  __vram_data_load__ = LOADADDR(.vram_data);

  .vram_bss (NOLOAD) : ALIGN(4096)
  {
    __vram_bss_start__ = .;
    *(.vram_bss .vram_bss.*)
    . = ALIGN(4096);
    __vram_bss_end__ = .;
  } > VRAM

  .flash_end : ALIGN(4)
  {
    KEEP(*(.embedded_end_block))
    __flash_image_end = .;
  } > FLASH
  ASSERT(__flash_image_end <= __agy_store_base,
         "Agy-ShLib RISC-V firmware runs into the Flash XIP store: raise __agy_store_base")
}
