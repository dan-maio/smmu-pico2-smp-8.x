/*
 * qemu_startup.S - ARM Cortex-M33 startup, vector table, and PendSV preemptive
 *                  context switcher (with hardware FPU s16-s31 save/restore)
 *                  for QEMU mps2-an505 live Agy-ShLib execution tests.
 */

    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb

    .section .vectors, "a", %progbits
    .align 2
    .global __isr_vectors
__isr_vectors:
    .word __StackTop
    .word Reset_Handler
    .word Default_Handler        /* NMI */
    .word HardFault_Handler      /* libtlb_smmu tlb_fault_m33.S */
    .word MemManage_Handler      /* libtlb_smmu tlb_fault_m33.S (ARMv8-M MPU!) */
    .word BusFault_Handler
    .word UsageFault_Handler
    .word SecureFault_Handler
    .word 0
    .word 0
    .word 0
    .word Default_Handler        /* SVCall */
    .word Default_Handler        /* DebugMon */
    .word 0
    .word PendSV_Handler         /* Preemptive Cortex-M33 thread switcher */
    .word SysTick_Handler        /* 1 ms tick */

    .text
    .align 2
    .global Reset_Handler
    .type Reset_Handler, %function
    .thumb_func
Reset_Handler:
    /* Enable FPU (CP10 + CP11 full access in SCB->CPACR @ 0xE000ED88). */
    ldr     r0, =0xE000ED88
    ldr     r1, [r0]
    orr     r1, r1, #(0xF << 20)
    str     r1, [r0]
    dsb
    isb

    /* Copy .data from Flash to SRAM */
    ldr     r0, =__data_start__
    ldr     r1, =__data_end__
    ldr     r2, =__etext
1:
    cmp     r0, r1
    bhs     2f
    ldr     r3, [r2], #4
    str     r3, [r0], #4
    b       1b
2:
    /* Zero .bss */
    ldr     r0, =__bss_start__
    ldr     r1, =__bss_end__
    movs    r2, #0
3:
    cmp     r0, r1
    bhs     4f
    str     r2, [r0], #4
    b       3b
4:
    /* Run static C++ constructors (.init_array) */
    ldr     r4, =__init_array_start
    ldr     r5, =__init_array_end
5:
    cmp     r4, r5
    bhs     6f
    ldr     r0, [r4], #4
    blx     r0
    b       5b
6:
    bl      qemu_main
    b       .

/*
 * PendSV_Handler: Context switch between Cortex-M33 threads using PSP.
 *
 * Saved software frame on thread's PSP:
 *   [if !(exc_return & 0x10)] s16..s31 (64 B)
 *   r4..r11 (32 B)
 *   exc_return (4 B)
 *   [hardware frame pushed by CPU: r0-r3, r12, lr, pc, xpsr (+ s0-s15, fpscr)]
 */
    .global PendSV_Handler
    .type PendSV_Handler, %function
    .thumb_func
PendSV_Handler:
    cpsid   i
    mrs     r0, psp
    cbz     r0, 1f                  /* First switch from bootstrap MSP -> load initial PSP */

    /* Save callee-saved FP registers if FPU context active (EXC_RETURN bit 4 == 0). */
    tst     lr, #0x10
    it      eq
    vstmdbeq r0!, {s16-s31}

    stmdb   r0!, {r4-r11, lr}       /* Save r4-r11 + EXC_RETURN on thread PSP */
1:
    bl      qemu_sched_switch       /* uint32_t next_psp = qemu_sched_switch(uint32_t cur_psp) */

    ldmia   r0!, {r4-r11, lr}       /* Restore r4-r11 + EXC_RETURN */
    tst     lr, #0x10
    it      eq
    vldmiaeq r0!, {s16-s31}

    msr     psp, r0
    dsb
    isb
    cpsie   i
    bx      lr

    .global BusFault_Handler
    .type BusFault_Handler, %function
    .thumb_func
BusFault_Handler:
    movs    r0, #1
    b       qemu_unhandled_fault

    .global UsageFault_Handler
    .type UsageFault_Handler, %function
    .thumb_func
UsageFault_Handler:
    movs    r0, #2
    b       qemu_unhandled_fault

    .global SecureFault_Handler
    .type SecureFault_Handler, %function
    .thumb_func
SecureFault_Handler:
    movs    r0, #3
    b       qemu_unhandled_fault

    .global Default_Handler
    .type Default_Handler, %function
    .thumb_func
Default_Handler:
    movs    r0, #4
    b       qemu_unhandled_fault
