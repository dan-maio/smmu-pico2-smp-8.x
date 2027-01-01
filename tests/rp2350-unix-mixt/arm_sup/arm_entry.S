/*
 * arm_entry.S - Cortex-M33 Core 1 Guest Supervisor vector table, startup,
 *               MemManage/HardFault veneer, and cooperative task switcher
 *               (used ONLY when Core 0 runs RISC-V Root & Core 1 runs ARM!).
 */

.syntax unified
.cpu cortex-m33
.fpu fpv5-sp-d16
.thumb

.section .arm_vectors, "a"
.align 7
.globl arm_sup_vectors
arm_sup_vectors:
    .word 0x20080000               /* 0: Initial MSP (GUEST_SUP_STACK_TOP) */
    .word arm_sup_start + 1        /* 1: Reset */
    .word arm_unhandled_entry + 1  /* 2: NMI */
    .word arm_hardfault_entry + 1  /* 3: HardFault */
    .word arm_memmanage_entry + 1  /* 4: MemManage (0x60xxxxxx trap!) */
    .word arm_unhandled_entry + 1  /* 5: BusFault */
    .word arm_unhandled_entry + 1  /* 6: UsageFault */
    .word arm_sup_export_tab       /* 7: exports for ARM .ELF apps (arm_sup_exports.h) */
    .word g_arm_api                /* 8: the unix_api_t of the apps */
    .word 0, 0                     /* 9..10 */
    .word arm_unhandled_entry + 1  /* 11: SVCall */
    .word arm_unhandled_entry + 1  /* 12: DebugMon */
    .word 0                        /* 13 */
    .word arm_unhandled_entry + 1  /* 14: PendSV */
    .word arm_systick_entry + 1    /* 15: SysTick (kill -9) */

.section .arm_start, "ax"
.align 2
.globl arm_sup_start
.thumb_func
arm_sup_start:
    cpsid i

    /* Point VTOR at our 0x2007A000 vector table (arm_sup.ld). */
    ldr  r0, =0xE000ED08
    ldr  r1, =0x2007A000
    str  r1, [r0]

    /* Enable hardware FPU (CPACR CP10/CP11 full access + FPCCR ASPEN|LSPEN). */
    ldr  r0, =0xE000ED88
    ldr  r1, =0x00F00000
    str  r1, [r0]
    ldr  r0, =0xE000EF34
    ldr  r1, [r0]
    orr  r1, r1, #0xC0000000
    str  r1, [r0]
    dsb  sy
    isb

    /* Enable DWT CYCCNT for sys->cycles(). */
    ldr  r0, =0xE000EDFC
    ldr  r1, [r0]
    orr  r1, r1, #(1 << 24)
    str  r1, [r0]
    ldr  r0, =0xE0001000
    ldr  r1, [r0]
    orr  r1, r1, #1
    str  r1, [r0]

    /* Zero supervisor .bss. */
    ldr  r0, =__arm_bss_start
    ldr  r1, =__arm_bss_end
    movs r2, #0
1:
    cmp  r0, r1
    bcs  2f
    str  r2, [r0], #4
    b    1b
2:
    bl   arm_sup_main
3:
    wfi
    b    3b

/* Fault entry veneers matching arm_exc_t layout in arm_sup.c:
 *   s[0..31] (128 B), r4_r11[8] (32 B), msp, psp, kind, exc_return (16 B) */
.text
.align 2
.globl arm_memmanage_entry
.thumb_func
arm_memmanage_entry:
    mov  r0, #0
    b    arm_fault_common

.align 2
.globl arm_hardfault_entry
.thumb_func
arm_hardfault_entry:
    mov  r0, #1
    b    arm_fault_common

.align 2
.globl arm_unhandled_entry
.thumb_func
arm_unhandled_entry:
    mov  r0, #2
    b    arm_fault_common

.align 2
.thumb_func
arm_fault_common:
    mrs  r1, msp
    mrs  r2, psp
    push {r0, lr}           /* kind, exc_return */
    push {r1, r2}           /* msp, psp */
    stmdb sp!, {r4-r11}
    vstmdb sp!, {s16-s31}
    vstmdb sp!, {s0-s15}
    mov  r0, sp
    bl   arm_fault_handler
    vldmia sp!, {s0-s15}
    vldmia sp!, {s16-s31}
    ldmia sp!, {r4-r11}
    add  sp, sp, #8         /* skip saved msp, psp */
    pop  {r0, pc}           /* restore exc_return into pc -> exception return */

.align 2
.globl arm_systick_entry
.thumb_func
arm_systick_entry:
    tst  lr, #4
    ite  eq
    mrseq r0, msp
    mrsne r0, psp
    b    arm_tick_handler

/* void arm_ctx_switch (uint32_t** old_sp, uint32_t* new_sp, uint32_t lim):
 * lim 0: to the scheduler, on MSP; else to a task, on PSP with PSPLIM lim
 * (its stack check: an overflow faults at once, the handler runs on MSP). */
.align 2
.globl arm_ctx_switch
.thumb_func
arm_ctx_switch:
    push {r4-r11, lr}
    vstmdb sp!, {s16-s31}
    str  sp, [r0]
    mrs  r3, control
    cbz  r2, 1f
    movs r0, #0
    msr  psplim, r0
    msr  psp, r1
    msr  psplim, r2
    orr  r3, r3, #2         /* SPSEL: PSP */
    msr  control, r3
    isb
    b    2f
1:
    bic  r3, r3, #2         /* SPSEL: MSP */
    msr  control, r3
    isb
    mov  sp, r1
2:
    vldmia sp!, {s16-s31}
    pop  {r4-r11, pc}

/* Initial entry of each newly launched ARM .ELF app: r7 = slot.
 * arm_task_run (arm_rt.c) runs its constructors, app_entry and destructors,
 * then ends the task. */
.align 2
.globl arm_task_trampoline
.thumb_func
arm_task_trampoline:
    mov  r0, r7
    bl   arm_task_run
1:
    b    1b

/* User mode (exec -u). arm_user_enter (entry, api, arg): app_entry (api,
 * arg) without privilege; its return lands on arm_user_ret, which it may not
 * run: the fault ends the task with r0 (arm_fault_handler). A call into the
 * supervisor faults the same way and is run privileged (the gate); it
 * returns through arm_user_drop, which drops the privilege again. Without
 * privilege the supervisor's own next instruction faults too: arm_user_go's
 * branch, which arm_fault_handler then makes (pc = r12). An interrupt taken
 * right after the msr returns to the isb without privilege: that one faults
 * then, and is handled the same way. */
.align 2
.globl arm_user_enter
.thumb_func
arm_user_enter:
    mov  r12, r0
    mov  r0, r1
    mov  r1, r2
    ldr  lr, =arm_user_ret
    b    arm_user_nopriv

.globl arm_user_ret
.thumb_func
arm_user_ret:
    udf  #0

.globl arm_user_drop
.thumb_func
arm_user_drop:
    ldr  r2, =g_cur_slot
    ldr  r2, [r2]
    ldr  r3, =g_ulr
    ldr  r12, [r3, r2, lsl #2]
arm_user_nopriv:
    mrs  r3, control
    orr  r3, r3, #1         /* nPRIV */
    msr  control, r3
.globl arm_user_isb
arm_user_isb:
    isb
.globl arm_user_go
arm_user_go:
    bx   r12
.ltorg
