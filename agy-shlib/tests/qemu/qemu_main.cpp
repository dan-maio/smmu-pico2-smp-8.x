/**
 * @file qemu_main.cpp
 * @brief Live ARM Cortex-M33 QEMU (mps2-an505) hardware-emulation test suite for Agy-ShLib!
 *
 * Executes REAL relocated ARM Cortex-M33 ET_REL binaries (.lib & .elf) on emulated
 * ARMv8-M Cortex-M33 silicon with:
 *   - Real ARMv8-M MPU fault window (libtlb_smmu: 32 MB SRAM-only OR 256 MB 8 MB PSRAM!)
 *   - Real Thumb-2 Mode A & Mode B Adaptive SRAM Import Veneers
 *   - Real C++ vtables, templates, RTTI (dynamic_cast), and ARM EHABI C++ exceptions
 *     unwinding across single-copy .lib <-> SRAM veneer <-> .elf boundaries!
 *   - Real preemptive Cortex-M33 PendSV + SysTick multi-threading (Thread/Mutex/CondVar/Sem)
 *   - Real FAT32 driver (fat32.cpp) against an 8 MB MBR + FAT32 + Swap disk image
 *   - Real agy_shell CLI (ls, run, demo, ps, libs, mem, rm <name|*.elf|*>, flash-clear)
 */

#include "../../core/agy_shell.hpp"
#include "../modules/flash_copies.hpp"
#include "../../core/agy_shm.hpp"
#include "../../core/app_heap.hpp"
#include "../../core/app_print.hpp"
#include "../lines_check.hpp"
#include "../../core/rt_memory.hpp"
#include "../../core/atomic_rt.hpp"
#include "../../core/wait_list.hpp"
#include "../../core/timed_wait.hpp"
#include "../../core/flash_store.hpp"
#include "../../core/mem_mgr.hpp"
#include "../../core/tlb_tables.hpp"
#include "../../core/sd_fat_cache.hpp"
#include "../../core/sym_db.hpp"
#include "../../core/load_report.hpp"
#include "../../loader/agy_reloc.hpp"

#include "fat32.h"
#include "scl/unwind-exidx.h"
#include <tlb_smmu/backend.h>
#include <tlb_smmu/posix.h>
#include <tlb_smmu/port.h>
#include <tlb_smmu/tlb_smmu.h>
#include <unwind.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

extern "C" {
extern char __agy_arena_start[];
extern char __agy_arena_end[];
extern char __end__[];
extern char __heap_end__[];
}

#ifndef AGY_QEMU_PSRAM
#define AGY_QEMU_PSRAM 0
#endif
#ifndef AGY_QEMU_SHELL
#define AGY_QEMU_SHELL 0
#endif

namespace {

constexpr uint32_t kFlashStoreBase  = 0x10080000u;
constexpr uint32_t kFlashStoreBytes = 3584u * 1024u; // 3.5 MB (matches Pico 2!)
constexpr uint32_t kPsramBase       = 0x80000000u;
constexpr uint32_t kPsramBytes      = 8u * 1024u * 1024u;
constexpr uint32_t kSdImgBase       = 0x80800000u;   // 8 MB MBR + FAT32 + Swap disk image
constexpr uint32_t kSdTotalSectors  = 16384u;
constexpr uint32_t kSdSwapLba       = 10240u;        // Partition 2 (3 MB raw swap)
constexpr uint32_t kSdSwapBytes     = (kSdTotalSectors - kSdSwapLba) * 512u;

// CMSDK UART0 (Secure alias on mps2-an505)
constexpr uint32_t kUart0Data    = 0x50200000u;
constexpr uint32_t kUart0State   = 0x50200004u;
constexpr uint32_t kUart0Ctrl    = 0x50200008u;
constexpr uint32_t kUart0Bauddiv = 0x50200010u;

constexpr uint32_t kScbIcsr      = 0xE000ED04u;
constexpr uint32_t kScbShpr3     = 0xE000ED20u;
constexpr uint32_t kSystCsr      = 0xE000E010u;
constexpr uint32_t kSystRvr      = 0xE000E014u;
constexpr uint32_t kSystCvr      = 0xE000E018u;

inline volatile uint32_t& reg32(uint32_t addr) noexcept {
    return *reinterpret_cast<volatile uint32_t*>(addr);
}

inline uint32_t irq_save() noexcept {
    uint32_t pm;
    __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(pm) :: "memory");
    return pm;
}

inline void irq_restore(uint32_t pm) noexcept {
    __asm__ volatile("msr primask, %0" :: "r"(pm) : "memory");
}

// One lock for mem_mgr and the app heaps: no thread switch while it is held.
uint32_t s_mem_depth = 0u, s_mem_pm = 0u;
void mem_lock() noexcept {
    const uint32_t pm = irq_save();
    if (s_mem_depth++ == 0u) s_mem_pm = pm;
}
void mem_unlock() noexcept {
    if (--s_mem_depth == 0u) irq_restore(s_mem_pm);
}

void uart_init() noexcept {
    reg32(kUart0Bauddiv) = 16u;
    reg32(kUart0Ctrl)    = 3u; // TX + RX enable
}

#if AGY_QEMU_SHELL
char uart_getc_blocking() noexcept {
    while ((reg32(kUart0State) & 2u) == 0u) {
        __asm__ volatile("wfi");
    }
    return static_cast<char>(reg32(kUart0Data) & 0xFFu);
}
#endif

void uart_putc(char c) noexcept {
    if (c == '\n') {
        while (reg32(kUart0State) & 1u) {}
        reg32(kUart0Data) = '\r';
    }
    while (reg32(kUart0State) & 1u) {}
    reg32(kUart0Data) = static_cast<uint8_t>(c);
}

void uart_puts(const char* s) noexcept {
    while (*s) uart_putc(*s++);
}

void uart_puthex(uint32_t v) noexcept {
    static const char kHex[] = "0123456789ABCDEF";
    uart_puts("0x");
    for (int i = 28; i >= 0; i -= 4) uart_putc(kHex[(v >> i) & 0xFu]);
}
[[noreturn]] void qemu_exit(int code) noexcept {
    const uint32_t reason = (code == 0) ? 0x20026u : 1u; // ADP_Stopped_ApplicationExit
    __asm__ volatile(
        "mov r0, #0x18\n\t"
        "mov r1, %0\n\t"
        "bkpt #0xAB\n\t"
        :: "r"(reason) : "r0", "r1", "memory");
    for (;;) {}
}

// ============================================================================
// Minimal Preemptive Cortex-M33 Thread Scheduler (SysTick + PendSV + FPU)
// ============================================================================
constexpr uint32_t kMaxThreads = 16u;

enum thr_state : uint8_t {
    THR_FREE    = 0,
    THR_READY   = 1,
    THR_BLOCKED = 2,
    THR_DONE    = 3,
};

struct q_thread {
    uint32_t     psp;
    void*        stack_buf;
    void* (*entry)(void*);
    void*        arg;
    void*        ret;
    tlb_space_t* space;
    uint32_t     eh_globals[4];
    void*        data;
    void (*end)(void*);
    volatile uint8_t  state;
    volatile uint32_t wake_tick;
    void*        wait_obj;
    bool         owns_stack;
    bool         detached;
};

q_thread          s_thr[kMaxThreads]{};
volatile int32_t  s_cur_thr   = -1;
volatile uint32_t s_ticks_ms  = 0u;
volatile bool     s_sched_on  = false;
uint32_t          s_fallback_eh[4]{};

inline void trigger_pendsv() noexcept {
    reg32(kScbIcsr) = (1u << 28); // PENDSVSET
    __asm__ volatile("dsb\n\tisb" ::: "memory");
}

void wake_waiters(void* obj, bool all) noexcept {
    const uint32_t pm = irq_save();
    for (auto& t : s_thr) {
        if (t.state == THR_BLOCKED && t.wait_obj == obj) {
            t.wait_obj = nullptr;
            t.state    = THR_READY;
            if (!all) break;
        }
    }
    irq_restore(pm);
}

// As on the board: one pointer for each thread, and what to do at its end.
void end_thread_data() noexcept {
    const q_thread& t = s_thr[s_cur_thr];
    if (t.data && t.end) t.end(t.data);
}

void thread_trampoline(uint32_t idx) noexcept {
    q_thread& t = s_thr[idx];
    if (t.space) {
        tlb_activate(t.space);
    }
    t.ret = t.entry ? t.entry(t.arg) : nullptr;
    end_thread_data();

    const uint32_t pm = irq_save();
    t.state = THR_DONE;
    tlb_activate(tlb_global_space());
    wake_waiters(&t, true); // Before any tick: a thread that is done never runs again.
    irq_restore(pm);

    for (;;) {
        trigger_pendsv();
        __asm__ volatile("wfi");
    }
}

int32_t alloc_thread(void* (*fn)(void*), void* arg, void* stk, uint32_t stk_bytes,
                     bool owns_stk, tlb_space_t* sp) noexcept {
    const uint32_t pm = irq_save();
    int32_t slot = -1;
    for (uint32_t i = 0u; i < kMaxThreads; ++i) {
        if (s_thr[i].state == THR_FREE) {
            slot = static_cast<int32_t>(i);
            s_thr[i] = q_thread{};
            s_thr[i].state = THR_BLOCKED; // reserve
            break;
        }
    }
    irq_restore(pm);
    if (slot < 0) return -1;

    uint32_t top = (reinterpret_cast<uintptr_t>(stk) + stk_bytes) & ~7u;
    auto* sp_ptr = reinterpret_cast<uint32_t*>(top);

    // Hardware exception frame (8 words: r0-r3, r12, lr, pc, xpsr)
    *(--sp_ptr) = 0x01000000u;                                                // xPSR (Thumb)
    *(--sp_ptr) = reinterpret_cast<uintptr_t>(&thread_trampoline) | 1u;       // PC
    *(--sp_ptr) = 0xFFFFFFFFu;                                                // LR
    *(--sp_ptr) = 0u;                                                         // R12
    *(--sp_ptr) = 0u;                                                         // R3
    *(--sp_ptr) = 0u;                                                         // R2
    *(--sp_ptr) = 0u;                                                         // R1
    *(--sp_ptr) = static_cast<uint32_t>(slot);                                // R0 = thread idx

    // Software frame popped by PendSV_Handler: ldmia r0!, {r4-r11, lr}
    *(--sp_ptr) = 0xFFFFFFFDu; // EXC_RETURN: Thread mode, PSP, basic frame
    for (int r = 0; r < 8; ++r) *(--sp_ptr) = 0u; // r4..r11

    q_thread& t = s_thr[slot];
    t.psp        = reinterpret_cast<uintptr_t>(sp_ptr);
    t.stack_buf  = stk;
    t.entry      = fn;
    t.arg        = arg;
    t.ret        = nullptr;
    t.space      = sp;
    t.owns_stack = owns_stk;
    t.state      = THR_READY;
    return slot;
}

// ---- Sync primitives backed by our Cortex-M33 scheduler --------------------
struct q_mutex {
    volatile int32_t owner{-1};
    bool             recursive{false};
    int32_t          again{0};
};
struct q_cond {
    uint32_t tag{0xC04Du};
};
struct q_sem {
    volatile int32_t count{0};
    int32_t          max_v{64};
};

} // namespace

// ---- Scheduler & Fault C symbols called from qemu_startup.S ----------------
extern "C" uint32_t qemu_sched_switch(uint32_t cur_psp) noexcept {
    if (s_cur_thr >= 0 && cur_psp != 0u) {
        s_thr[s_cur_thr].psp = cur_psp;
    }

    const uint32_t now = s_ticks_ms;
    for (auto& t : s_thr) {
        if (t.state == THR_BLOCKED && t.wake_tick != 0u &&
            static_cast<int32_t>(now - t.wake_tick) >= 0) {
            t.wake_tick = 0u;
            t.state     = THR_READY;
        }
    }

    int32_t start = (s_cur_thr >= 0) ? ((s_cur_thr + 1) % static_cast<int32_t>(kMaxThreads)) : 0;
    int32_t next  = -1;
    for (int32_t i = 0; i < static_cast<int32_t>(kMaxThreads); ++i) {
        const int32_t idx = (start + i) % static_cast<int32_t>(kMaxThreads);
        if (s_thr[idx].state == THR_READY) {
            next = idx;
            break;
        }
    }
    if (next < 0) next = (s_cur_thr >= 0) ? s_cur_thr : 0;
    s_cur_thr = next;

    tlb_space_t* sp = s_thr[next].space;
    tlb_activate(sp ? sp : tlb_global_space());
    return s_thr[next].psp;
}

extern "C" void SysTick_Handler(void) {
    s_ticks_ms = s_ticks_ms + 1u;
    if (s_sched_on) {
        trigger_pendsv();
    }
}

extern "C" void qemu_unhandled_fault(uint32_t kind) {
    uint32_t psp = 0u, msp = 0u;
    __asm__ volatile("mrs %0, psp" : "=r"(psp));
    __asm__ volatile("mrs %0, msp" : "=r"(msp));
    auto* f = reinterpret_cast<const uint32_t*>(psp ? psp : msp);
    uart_puts("[qemu] FATAL: fault kind=");
    uart_puthex(kind);
    uart_puts(" CFSR=");  uart_puthex(reg32(0xE000ED28u));
    uart_puts(" HFSR=");  uart_puthex(reg32(0xE000ED2Cu));
    uart_puts(" BFAR=");  uart_puthex(reg32(0xE000ED38u));
    uart_puts(" PC=");    uart_puthex(f[6]);
    uart_puts(" LR=");    uart_puthex(f[5]);
    uart_puts(" R0=");    uart_puthex(f[0]);
    uart_puts("\n");
    qemu_exit(1);
}

// ---- libtlb_smmu platform port hooks ---------------------------------------
extern "C" {

volatile uint32_t tlb_sd_reset_req = 0u;

uint32_t tlb_port_lock(void)            { return irq_save(); }
void     tlb_port_unlock(uint32_t pm)   { irq_restore(pm); }
uint32_t tlb_port_sd_lock(void)         { return irq_save(); }
void     tlb_port_sd_unlock(uint32_t p) { irq_restore(p); }
bool     tlb_port_sd_held(void)         { return false; }
void     tlb_port_sd_recover(void)      {}
unsigned tlb_port_cpu_id(void)          { return 0u; }

struct tlb_space* tlb_port_current_space(void) {
    if (s_cur_thr >= 0 && s_cur_thr < static_cast<int32_t>(kMaxThreads)) {
        return s_thr[s_cur_thr].space;
    }
    return nullptr;
}

__attribute__((noreturn)) void tlb_port_panic(const struct tlb_fault_info* info, const char* msg) {
    uart_puts("[qemu] TLB PANIC: ");
    uart_puts(msg ? msg : "?");
    uart_puts(" va=");
    uart_puthex(info ? info->va : 0u);
    uart_puts(" pc=");
    uart_puthex(info ? info->pc : 0u);
    uart_puts(" insn=");
    uart_puthex(info ? info->insn : 0u);
    uart_puts("\n");
    qemu_exit(1);
}

void tlb_memmanage_unhandled(void) { qemu_unhandled_fault(10u); }
void tlb_hardfault_unhandled(void) { qemu_unhandled_fault(11u); }

// Emulated microSD block I/O backed by real 8 MB MBR+FAT32+Swap image @ 0x80800000
int tlb_sd_read_sectors(uint32_t lba, uint32_t count, void* dst) {
    if (lba + count > kSdTotalSectors) return -1;
    std::memcpy(dst, reinterpret_cast<const uint8_t*>(kSdImgBase + lba * 512u), count * 512u);
    return 0;
}

int tlb_sd_write_sectors(uint32_t lba, uint32_t count, const void* src) {
    if (lba + count > kSdTotalSectors) return -1;
    std::memcpy(reinterpret_cast<uint8_t*>(kSdImgBase + lba * 512u), src, count * 512u);
    return 0;
}

// ---- Newlib syscalls for printf / malloc -----------------------------------
int _write(int, const char* ptr, int len) {
    for (int i = 0; i < len; ++i) uart_putc(ptr[i]);
    return len;
}
void* _sbrk(int incr) {
    static char* cur = __end__;
    char* prev = cur;
    if (cur + incr > __heap_end__) return reinterpret_cast<void*>(-1);
    cur += incr;
    return prev;
}
int _close(int)                   { return -1; }
int _fstat(int, void*)            { return 0; }
int _isatty(int)                  { return 1; }
int _lseek(int, int, int)         { return 0; }
int _read(int, char*, int)        { return 0; }
void _exit(int code)              { qemu_exit(code); }
int _kill(int, int)               { return -1; }
int _getpid(void)                 { return 1; }

// ---- ARM EHABI C++ Exceptions: per-thread globals + dynamic allocator ------
struct agy_cxa_header_t {
    int                   reference_count;
    void*                 type;
    void*                 destructor;
    void*                 unexpected_handler;
    void*                 terminate_handler;
    void*                 next_exception;
    int                   handler_count;
    void*                 next_propagating;
    int                   propagation_count;
    _Unwind_Control_Block unwind_header;
};
static_assert(sizeof(agy_cxa_header_t) == 128u, "ARM EHABI header mismatch");

[[noreturn]] void qemu_terminate() {
    std::printf("[qemu] FATAL: uncaught C++ exception (std::terminate)\n");
    qemu_exit(1);
}

void* __cxa_get_globals(void) {
    if (s_cur_thr >= 0 && s_cur_thr < static_cast<int32_t>(kMaxThreads)) {
        return s_thr[s_cur_thr].eh_globals;
    }
    return s_fallback_eh;
}

void* __cxa_get_globals_fast(void) { return __cxa_get_globals(); }

void* __cxa_allocate_exception(size_t thrown_size) {
    void* p = agy::global_mem().alloc(sizeof(agy_cxa_header_t) + thrown_size, 16u, agy::mem_tier::any);
    if (!p) qemu_terminate();
    std::memset(p, 0, sizeof(agy_cxa_header_t));
    return static_cast<uint8_t*>(p) + sizeof(agy_cxa_header_t);
}

void* __cxa_allocate_dependent_exception(void) {
    void* p = agy::global_mem().alloc(sizeof(agy_cxa_header_t), 16u, agy::mem_tier::any);
    if (!p) qemu_terminate();
    return std::memset(p, 0, sizeof(agy_cxa_header_t));
}
void __cxa_free_dependent_exception(void* p) { agy::global_mem().free(p); }

void __cxa_free_exception(void* obj) {
    if (!obj) return;
    agy::global_mem().free(static_cast<uint8_t*>(obj) - sizeof(agy_cxa_header_t));
}

// ---- Exported RTOS C ABI for ET_REL apps & single-copy libs ----------------
// This thread is marked as blocked: let the others run. If none is ready, the
// scheduler comes back at once, and the thread must still wait.
static void wait_here() {
    trigger_pendsv();
    while (s_thr[s_cur_thr].state == THR_BLOCKED) {}
}
void* agy_mutex_create(const char*) {
    void* p = agy::global_mem().alloc(sizeof(q_mutex), 8u, agy::mem_tier::sram_only);
    return p ? new (p) q_mutex{} : nullptr;
}
void agy_mutex_destroy(void* p) { agy::global_mem().free(p); }
int agy_mutex_lock(void* p) {
    auto* m = static_cast<q_mutex*>(p);
    if (!m) return -1;
    for (;;) {
        const uint32_t pm = irq_save();
        if (m->owner < 0) {
            m->owner = s_cur_thr;
            irq_restore(pm);
            return 0;
        }
        if (m->recursive && m->owner == s_cur_thr) {
            ++m->again;
            irq_restore(pm);
            return 0;
        }
        s_thr[s_cur_thr].wait_obj = m;
        s_thr[s_cur_thr].state    = THR_BLOCKED;
        irq_restore(pm);
        wait_here();
    }
}
int agy_mutex_try_lock(void* p) {
    auto* m = static_cast<q_mutex*>(p);
    if (!m) return -1;
    const uint32_t pm = irq_save();
    int rc = -1;
    if (m->owner < 0) { m->owner = s_cur_thr; rc = 0; }
    else if (m->recursive && m->owner == s_cur_thr) { ++m->again; rc = 0; }
    irq_restore(pm);
    return rc;
}
int agy_mutex_unlock(void* p) {
    auto* m = static_cast<q_mutex*>(p);
    if (!m) return -1;
    const uint32_t pm = irq_save();
    if (m->again) {
        --m->again;
        irq_restore(pm);
        return 0;
    }
    m->owner = -1;
    irq_restore(pm);
    wake_waiters(m, false);
    return 0;
}
void* agy_mutex_create_recursive(const char* name) {
    auto* m = static_cast<q_mutex*>(agy_mutex_create(name));
    if (m) m->recursive = true;
    return m;
}

void* agy_cond_create(const char*) {
    void* p = agy::global_mem().alloc(sizeof(q_cond), 8u, agy::mem_tier::sram_only);
    return p ? new (p) q_cond{} : nullptr;
}
void agy_cond_destroy(void* p) { agy::global_mem().free(p); }
int agy_cond_wait(void* cv, void* mtx) {
    auto* m = static_cast<q_mutex*>(mtx);
    if (!cv || !m) return -1;
    const uint32_t pm = irq_save();
    m->owner = -1;
    s_thr[s_cur_thr].wait_obj = cv;
    s_thr[s_cur_thr].state    = THR_BLOCKED;
    irq_restore(pm);
    wake_waiters(m, false);
    wait_here();
    return agy_mutex_lock(mtx);
}
/// As in the kernel: the present tick counts as a whole one.
static int cond_wait_ticks(void* cv, void* mtx, uint32_t ticks) {
    auto* m = static_cast<q_mutex*>(mtx);
    if (!cv || !m) return -1;
    q_thread& me = s_thr[s_cur_thr];
    uint32_t pm = irq_save();
    m->owner = -1;
    me.wait_obj  = cv;
    me.wake_tick = s_ticks_ms + ticks;
    if (me.wake_tick == 0u) me.wake_tick = 1u; // 0 is "no time"
    me.state     = THR_BLOCKED;
    irq_restore(pm);
    wake_waiters(m, false);
    wait_here();
    pm = irq_save();
    const int rc = me.wait_obj == cv ? ETIMEDOUT : 0;
    me.wait_obj  = nullptr;
    me.wake_tick = 0u;
    irq_restore(pm);
    (void)agy_mutex_lock(mtx);
    return rc;
}
uint64_t agy_time_us(void);
int agy_cond_timed_wait(void* cv, void* mtx, uint32_t ms) {
    return agy::wait_at_least_ms(ms, agy_time_us, [&](uint32_t t) { return cond_wait_ticks(cv, mtx, t); });
}
int agy_cond_signal(void* cv)    { wake_waiters(cv, false); return 0; }
int agy_cond_broadcast(void* cv) { wake_waiters(cv, true);  return 0; }

void* agy_sem_create(const char*, int32_t init_v, int32_t max_v) {
    void* p = agy::global_mem().alloc(sizeof(q_sem), 8u, agy::mem_tier::sram_only);
    return p ? new (p) q_sem{init_v, max_v > 0 ? max_v : 1} : nullptr;
}
void agy_sem_destroy(void* p) { agy::global_mem().free(p); }
int agy_sem_post(void* p) {
    auto* s = static_cast<q_sem*>(p);
    if (!s) return -1;
    const uint32_t pm = irq_save();
    if (s->count < s->max_v) s->count = s->count + 1;
    irq_restore(pm);
    wake_waiters(s, false);
    return 0;
}
int agy_sem_wait(void* p) {
    auto* s = static_cast<q_sem*>(p);
    if (!s) return -1;
    for (;;) {
        const uint32_t pm = irq_save();
        if (s->count > 0) {
            s->count = s->count - 1;
            irq_restore(pm);
            return 0;
        }
        s_thr[s_cur_thr].wait_obj = s;
        s_thr[s_cur_thr].state    = THR_BLOCKED;
        irq_restore(pm);
        wait_here();
    }
}
int agy_sem_try_wait(void* p) {
    auto* s = static_cast<q_sem*>(p);
    if (!s) return -1;
    const uint32_t pm = irq_save();
    int rc = -1;
    if (s->count > 0) { s->count = s->count - 1; rc = 0; }
    irq_restore(pm);
    return rc;
}

int agy_thread_join(void* handle, void** out_ret);

// As on the board: the memory of a detached thread comes back later, and an app waits for its own ones.
void end_detached(const tlb_space_t* space) {
    for (auto& t : s_thr) {
        const uint32_t pm = irq_save();
        const bool mine = t.detached && (space ? t.space == space : t.state == THR_DONE);
        if (mine) t.detached = false;
        irq_restore(pm);
        if (mine) (void)agy_thread_join(&t, nullptr);
    }
}
int agy_thread_detach(void* handle) {
    if (!handle) return -1;
    static_cast<q_thread*>(handle)->detached = true;
    return 0;
}
void* agy_thread_data(void) { return s_cur_thr >= 0 ? s_thr[s_cur_thr].data : nullptr; }
int agy_thread_set_data(void* data, void (*end)(void*)) {
    if (s_cur_thr < 0) return -1;
    s_thr[s_cur_thr].data = data;
    s_thr[s_cur_thr].end  = end;
    return 0;
}
void* agy_thread_self(void) { return s_cur_thr >= 0 ? &s_thr[s_cur_thr] : nullptr; }

void* agy_thread_create(const char*, void* (*fn)(void*), void* arg, uint32_t stack_bytes) {
    if (!fn) return nullptr;
    end_detached(nullptr);
    if (stack_bytes < 4096u) stack_bytes = 4096u;
    void* stk = agy::global_mem().alloc(stack_bytes, 8u, agy::mem_tier::sram_only);
    if (!stk) return nullptr;
    tlb_space_t* inherit_sp = (s_cur_thr >= 0) ? s_thr[s_cur_thr].space : nullptr;
    int32_t slot = alloc_thread(fn, arg, stk, stack_bytes, true, inherit_sp);
    if (slot < 0) {
        agy::global_mem().free(stk);
        return nullptr;
    }
    return &s_thr[slot];
}

int agy_thread_join(void* handle, void** out_ret) {
    if (!handle) return -1;
    auto* t = static_cast<q_thread*>(handle);
    for (;;) {
        const uint32_t pm = irq_save();
        if (t->state == THR_DONE) {
            if (out_ret) *out_ret = t->ret;
            void* stk = t->owns_stack ? t->stack_buf : nullptr;
            *t = q_thread{};
            irq_restore(pm);
            if (stk) agy::global_mem().free(stk);
            return 0;
        }
        s_thr[s_cur_thr].wait_obj = t;
        s_thr[s_cur_thr].state    = THR_BLOCKED;
        irq_restore(pm);
        wait_here();
    }
}

void     agy_thread_yield(void)        { trigger_pendsv(); }
void     agy_sleep_ms(uint32_t ms)     {
    const uint32_t end = s_ticks_ms + (ms ? ms : 1u);
    while (static_cast<int32_t>(end - s_ticks_ms) > 0) { // With no other thread ready this one goes on at once.
        const uint32_t pm = irq_save();
        s_thr[s_cur_thr].wake_tick = end;
        s_thr[s_cur_thr].state     = THR_BLOCKED;
        irq_restore(pm);
        wait_here();
    }
}
uint32_t agy_ticks_ms(void)            { return s_ticks_ms; }
uint64_t agy_time_us(void) {
    const uint32_t pm = irq_save();
    uint32_t       ms = s_ticks_ms, left = reg32(kSystCvr); // 24999 down to 0, in 1 ms
    if (reg32(0xE000ED04u) & (1u << 26)) { // a tick that is not counted yet
        ++ms;
        left = reg32(kSystCvr);
    }
    irq_restore(pm);
    return uint64_t(ms) * 1000u + (left ? (25000u - left) / 25u : 0u);
}
uint32_t agy_core_id(void)             { return 0u; }

// ---- Cooperative per-app stop flag (`kill` -> `agy_should_stop()`) ---------
static volatile uintptr_t s_q_stop_spaces[agy::reloc::kMaxActiveApps]{};

static void q_set_app_stop(const void* sp) noexcept {
    const uintptr_t key = reinterpret_cast<uintptr_t>(sp);
    if (key == 0u) return;
    const uint32_t pm = irq_save();
    for (auto& slot : s_q_stop_spaces) {
        if (slot == key) { irq_restore(pm); return; }
    }
    for (auto& slot : s_q_stop_spaces) {
        if (slot == 0u) { slot = key; break; }
    }
    irq_restore(pm);
}

static void q_clear_app_stop(const void* sp) noexcept {
    const uintptr_t key = reinterpret_cast<uintptr_t>(sp);
    if (key == 0u) return;
    const uint32_t pm = irq_save();
    for (auto& slot : s_q_stop_spaces) {
        if (slot == key) slot = 0u;
    }
    irq_restore(pm);
}

int agy_should_stop(void) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(tlb_port_current_space());
    if (key == 0u) return 0;
    for (const auto& slot : s_q_stop_spaces) {
        if (slot == key) return 1;
    }
    return 0;
}

// ---- Exported C/C++ runtime wrappers ---------------------------------------
const void* q_app()                    { return s_cur_thr >= 0 ? s_thr[s_cur_thr].space : nullptr; }
void*  q_malloc(size_t n)              { return agy::app_heap_alloc(q_app(), n); }
void   q_free(void* p)                 { agy::app_heap_free(p); }
void*  q_calloc(size_t c, size_t s)    { void* p = q_malloc(c * s); if (p) std::memset(p, 0, c * s); return p; }
void*  q_new(size_t n)                 { return (n >= 8192u) ? tlb_vmalloc(n) : q_malloc(n); }
void   q_delete(void* p)               {
    if (!p) return;
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    if (a >= 0x60000000u && a < 0x70000000u) { tlb_vfree(p); return; }
    q_free(p);
}
void   q_delete_sz(void* p, size_t)    { q_delete(p); }
void*  q_new_al(size_t n, size_t a)    { return agy::new_aligned(n, a, q_new); }
void   q_delete_al(void* p, size_t)    { agy::delete_aligned(p, q_delete); }
void   q_delete_sz_al(void* p, size_t, size_t) { agy::delete_aligned(p, q_delete); }
void   q_pure_virt()                   { std::printf("[qemu] FATAL: pure virtual!\n"); qemu_exit(1); }
void   q_unres_trap()                  { std::printf("[qemu] FATAL: unbound veneer trap!\n"); qemu_exit(1); }
int    q_atexit(void (*fn)(void*), void* o, void*) { return agy::app_heap_atexit(q_app(), fn, o) ? 0 : -1; }
int    q_aeabi_atexit(void* o, void (*fn)(void*), void*) { return agy::app_heap_atexit(q_app(), fn, o) ? 0 : -1; }
// As on the board: one thread makes the object, the others wait for it.
int q_guard_acq(uint64_t* g) {
    auto* b = reinterpret_cast<volatile uint8_t*>(g);
    for (;;) {
        const uint32_t pm   = irq_save();
        const bool     made = b[0] != 0u, mine = !made && b[1] == 0u;
        if (mine) b[1] = 1u;
        irq_restore(pm);
        if (made || mine) return mine ? 1 : 0;
        agy_thread_yield();
    }
}
void q_guard_rel(uint64_t* g) { auto* b = reinterpret_cast<volatile uint8_t*>(g); b[0] = 1u; b[1] = 0u; }
void q_guard_abt(uint64_t* g) { reinterpret_cast<volatile uint8_t*>(g)[1] = 0u; }
q_mutex s_double_mtx{}; // As on the board: one thread at a time turns a double into text.
struct q_double {
    explicit q_double(const char* fmt) : on(s_cur_thr >= 0 && agy::prints_double(fmt)) { if (on) agy_mutex_lock(&s_double_mtx); }
    ~q_double() { if (on) agy_mutex_unlock(&s_double_mtx); }
    bool on;
};
int    q_printf(const char* fmt, ...)  {
    va_list ap;
    va_start(ap, fmt);
    q_double g(fmt);
    const auto* app = agy::app_print_marked(tlb_current_space());
    int r = app ? agy::app_vprintf(*app, fmt, ap) : std::vprintf(fmt, ap);
    va_end(ap);
    return r;
}
int    q_vsnprintf(char* b, size_t c, const char* fmt, va_list ap) { q_double g(fmt); return std::vsnprintf(b, c, fmt, ap); }
int    q_puts(const char* s)           { const auto* app = agy::app_print_marked(tlb_current_space()); return app ? agy::app_puts(*app, s) : std::puts(s); }
int    q_snprintf(char* b, size_t c, const char* fmt, ...) { va_list ap; va_start(ap, fmt); int r = q_vsnprintf(b, c, fmt, ap); va_end(ap); return r; }
void*  q_memcpy(void* d, const void* s, size_t n) { return std::memcpy(d, s, n); }
void*  q_memmove(void* d, const void* s, size_t n){ return std::memmove(d, s, n); }
void*  q_memset(void* d, int c, size_t n)         { return std::memset(d, c, n); }
int    q_memcmp(const void* a, const void* b, size_t n) { return std::memcmp(a, b, n); }
size_t q_strlen(const char* s)         { return std::strlen(s); }
int    q_strcmp(const char* a, const char* b) { return std::strcmp(a, b); }

void __aeabi_memcpy(void*, const void*, size_t);
void __aeabi_memcpy4(void*, const void*, size_t);
void __aeabi_memcpy8(void*, const void*, size_t);
void __aeabi_memmove(void*, const void*, size_t);
void __aeabi_memmove4(void*, const void*, size_t);
void __aeabi_memmove8(void*, const void*, size_t);
void __aeabi_memset(void*, size_t, int);
void __aeabi_memset4(void*, size_t, int);
void __aeabi_memset8(void*, size_t, int);
void __aeabi_memclr(void*, size_t);
void __aeabi_memclr4(void*, size_t);
void __aeabi_memclr8(void*, size_t);

} // extern "C"

namespace __cxxabiv1 {
void (*__terminate_handler)() = qemu_terminate;
}

#define Q_ABI_SYMS(X)                                                          \
    X(__cxa_allocate_exception) X(__cxa_free_exception) X(__cxa_throw)         \
    X(__cxa_rethrow) X(__cxa_begin_catch) X(__cxa_end_catch)                   \
    X(__cxa_end_cleanup) X(__cxa_get_exception_ptr)                            \
    X(__cxa_current_exception_type) X(__cxa_call_unexpected)                   \
    X(__cxa_bad_cast) X(__cxa_bad_typeid) X(_ZSt9terminatev)                   \
    X(__cxa_get_globals) X(__cxa_get_globals_fast)                             \
    X(__gxx_personality_v0) X(__aeabi_unwind_cpp_pr0)                          \
    X(__aeabi_unwind_cpp_pr1) X(__aeabi_unwind_cpp_pr2) X(_Unwind_Resume)      \
    X(__dynamic_cast) X(_ZNKSt9type_infoeqERKS_)                               \
    X(_ZTVN10__cxxabiv117__class_type_infoE)                                   \
    X(_ZTVN10__cxxabiv120__si_class_type_infoE)                                \
    X(_ZTVN10__cxxabiv121__vmi_class_type_infoE)                               \
    X(_ZTVN10__cxxabiv119__pointer_type_infoE)                                 \
    X(_ZTISt9exception) X(_ZTVSt9exception) X(_ZNKSt9exception4whatEv)         \
    X(_ZNSt9exceptionD0Ev) X(_ZNSt9exceptionD1Ev) X(_ZNSt9exceptionD2Ev)       \
    X(_ZTISt9bad_alloc) X(_ZTVSt9bad_alloc) X(_ZNKSt9bad_alloc4whatEv)         \
    X(_ZNSt9bad_allocD0Ev) X(_ZNSt9bad_allocD1Ev) X(_ZNSt9bad_allocD2Ev)                                    \
    X(_ZTISt8bad_cast) X(_ZTVSt8bad_cast) X(_ZNKSt8bad_cast4whatEv)            \
    X(_ZNSt8bad_castD0Ev) X(_ZNSt8bad_castD1Ev) X(_ZNSt8bad_castD2Ev)          \
    X(_ZTISt10bad_typeid) X(_ZTIv)                                             \
    X(_ZNSt15__exception_ptr13exception_ptr9_M_addrefEv) \
    X(_ZNSt15__exception_ptr13exception_ptr10_M_releaseEv) \
    X(_ZNSt15__exception_ptr13exception_ptrC1EPv) \
    X(_ZSt17current_exceptionv) \
    X(_ZSt17rethrow_exceptionNSt15__exception_ptr13exception_ptrE) \
    X(__cxa_init_primary_exception) \
    X(_ZTIa) X(_ZTIb) X(_ZTIc) X(_ZTIh) X(_ZTIs) X(_ZTIt) X(_ZTIi)             \
    X(_ZTIj) X(_ZTIl) X(_ZTIm) X(_ZTIx) X(_ZTIy) X(_ZTIf) X(_ZTId)             \
    X(_ZTIPKc) X(_ZTIPc) X(_ZTIPKv) X(_ZTIPv)                                  \
    X(__aeabi_d2f) X(__aeabi_f2d)                                              \
    X(__aeabi_dadd) X(__aeabi_dsub) X(__aeabi_dmul) X(__aeabi_ddiv)            \
    X(__aeabi_i2d) X(__aeabi_ui2d) X(__aeabi_i2f) X(__aeabi_ui2f)              \
    X(__aeabi_fadd) X(__aeabi_fsub) X(__aeabi_fmul) X(__aeabi_fdiv)            \
    X(__aeabi_dcmplt) X(__aeabi_dcmpgt) X(__aeabi_dcmple) X(__aeabi_dcmpge)    \
    X(__aeabi_fcmplt) X(__aeabi_fcmpgt) X(__aeabi_fcmple) X(__aeabi_fcmpge)

#define Q_DECL(s) extern "C" const char q_abi_##s __asm__(#s);
Q_ABI_SYMS(Q_DECL)
#undef Q_DECL

namespace {

struct exp_ent { const char* name; uintptr_t addr; };
#define QE(s, f) { s, reinterpret_cast<uintptr_t>(&(f)) }

static const exp_ent kQemuExports[] = {
    QE("malloc", q_malloc), QE("free", q_free), QE("calloc", q_calloc),
    QE("_Znwj", q_new), QE("_Znaj", q_new), QE("_ZdlPv", q_delete),
    QE("_ZdaPv", q_delete), QE("_ZdlPvj", q_delete_sz), QE("_ZdaPvj", q_delete_sz),
    QE("_ZnwjSt11align_val_t", q_new_al), QE("_ZnajSt11align_val_t", q_new_al),
    QE("_ZdlPvSt11align_val_t", q_delete_al), QE("_ZdaPvSt11align_val_t", q_delete_al),
    QE("_ZdlPvjSt11align_val_t", q_delete_sz_al), QE("_ZdaPvjSt11align_val_t", q_delete_sz_al),
    QE("__cxa_pure_virtual", q_pure_virt), QE("__cxa_deleted_virtual", q_pure_virt),
    QE("__cxa_atexit", q_atexit), QE("__aeabi_atexit", q_aeabi_atexit),
    QE("__cxa_guard_acquire", q_guard_acq), QE("__cxa_guard_release", q_guard_rel),
    QE("__cxa_guard_abort", q_guard_abt),
    QE("printf", q_printf), QE("puts", q_puts), QE("snprintf", q_snprintf), QE("vsnprintf", q_vsnprintf),
    QE("memcpy", q_memcpy), QE("memmove", q_memmove), QE("memset", q_memset),
    QE("memcmp", q_memcmp), QE("strlen", q_strlen), QE("strcmp", q_strcmp),
    QE("tlb_vmalloc", tlb_vmalloc), QE("tlb_vmalloc_global", tlb_vmalloc_global),
    QE("tlb_vfree", tlb_vfree),
    QE("tlb_shm_open", tlb_shm_open), QE("tlb_shm_close", tlb_shm_close),
    QE("tlb_shm_unlink", tlb_shm_unlink),
    QE("agy_shm_base", agy_shm_base), QE("agy_shm_size", agy_shm_size),
    QE("agy_shm_open", agy_shm_open), QE("agy_shm_close", agy_shm_close),
    QE("agy_shm_unlink", agy_shm_unlink),
    QE("agy_should_stop", agy_should_stop),
    QE("agy_mutex_create", agy_mutex_create), QE("agy_mutex_destroy", agy_mutex_destroy),
    QE("agy_mutex_lock", agy_mutex_lock), QE("agy_mutex_try_lock", agy_mutex_try_lock),
    QE("agy_mutex_unlock", agy_mutex_unlock),
    QE("agy_cond_create", agy_cond_create), QE("agy_cond_destroy", agy_cond_destroy),
    QE("agy_cond_wait", agy_cond_wait), QE("agy_cond_signal", agy_cond_signal),
    QE("agy_cond_broadcast", agy_cond_broadcast),
    QE("agy_sem_create", agy_sem_create), QE("agy_sem_destroy", agy_sem_destroy),
    QE("agy_sem_post", agy_sem_post), QE("agy_sem_wait", agy_sem_wait),
    QE("agy_sem_try_wait", agy_sem_try_wait),
    QE("agy_mutex_create_recursive", agy_mutex_create_recursive), QE("agy_cond_timed_wait", agy_cond_timed_wait),
    QE("agy_thread_data", agy_thread_data), QE("agy_thread_set_data", agy_thread_set_data),
    QE("agy_wait_begin", agy_wait_begin), QE("agy_wait_cancel", agy_wait_cancel),
    QE("agy_wait_sleep", agy_wait_sleep), QE("agy_wake", agy_wake),
    QE("agy_thread_detach", agy_thread_detach), QE("agy_thread_self", agy_thread_self),
    QE("agy_thread_create", agy_thread_create), QE("agy_thread_join", agy_thread_join),
    QE("agy_thread_yield", agy_thread_yield), QE("agy_sleep_ms", agy_sleep_ms),
    QE("agy_ticks_ms", agy_ticks_ms), QE("agy_time_us", agy_time_us), QE("agy_core_id", agy_core_id),
    QE("__aeabi_memcpy", __aeabi_memcpy), QE("__aeabi_memcpy4", __aeabi_memcpy4),
    QE("__aeabi_memcpy8", __aeabi_memcpy8), QE("__aeabi_memmove", __aeabi_memmove),
    QE("__aeabi_memmove4", __aeabi_memmove4), QE("__aeabi_memmove8", __aeabi_memmove8),
    QE("__aeabi_memset", __aeabi_memset), QE("__aeabi_memset4", __aeabi_memset4),
    QE("__aeabi_memset8", __aeabi_memset8), QE("__aeabi_memclr", __aeabi_memclr),
    QE("__aeabi_memclr4", __aeabi_memclr4), QE("__aeabi_memclr8", __aeabi_memclr8),
#define Q_EXP(s) { #s, reinterpret_cast<uintptr_t>(&q_abi_##s) },
    Q_ABI_SYMS(Q_EXP)
#define Q_ATOMIC(s) { #s, reinterpret_cast<uintptr_t>(&agy##s) },
    AGY_ATOMIC_SYMS(Q_ATOMIC)
#undef Q_ATOMIC
#define Q_COUNT(s, f) { s, reinterpret_cast<uintptr_t>(&f) },
    AGY_COUNT_SYMS(Q_COUNT)
#undef Q_COUNT
#undef Q_EXP
};
#undef QE

bool qemu_rt_find(void*, std::string_view name, uint32_t& out) noexcept {
    for (const auto& e : kQemuExports) {
        if (name == e.name) {
            out = static_cast<uint32_t>(e.addr);
            return true;
        }
    }
    return false;
}

void run_arr(uint32_t base, uint32_t count, bool rev) noexcept {
    if (!base || count == 0u) return;
    const auto* a = reinterpret_cast<const uint32_t*>(base);
    if (!rev) {
        for (uint32_t i = 0u; i < count; ++i)
            if (a[i]) reinterpret_cast<void (*)()>(a[i])();
    } else {
        for (uint32_t i = count; i > 0u; --i)
            if (a[i - 1u]) reinterpret_cast<void (*)()>(a[i - 1u])();
    }
}

int exec_loaded_app(const agy::reloc::app_instance& app, int argc, char** argv) noexcept {
    for (uint32_t i = 0u; i < app.nlibs; ++i)
        if (app.libs[i]) run_arr(app.libs[i]->hdr->init_base, app.libs[i]->hdr->init_count, false);
    run_arr(app.hdr->init_base, app.hdr->init_count, false);

    using entry_fn_t = int (*)(int, char**);
    const uint32_t ep = (app.hdr->code_run + app.hdr->entry_off) | 1u;
    const int rc = reinterpret_cast<entry_fn_t>(ep)(argc, argv);
    end_thread_data();
    if (app.tlb_space) end_detached(static_cast<const tlb_space_t*>(app.tlb_space));
    agy::app_heap_run_atexit(app.tlb_space);
    (void)agy_thread_set_data(nullptr, nullptr);

    run_arr(app.hdr->fini_base, app.hdr->fini_count, true);
    for (uint32_t i = app.nlibs; i > 0u; --i)
        if (app.libs[i - 1u]) run_arr(app.libs[i - 1u]->hdr->fini_base, app.libs[i - 1u]->hdr->fini_count, true);
    return rc;
}

// ============================================================================
// Emulated NOR Flash XIP (0x10080000..0x103FFFFF) + FAT32 + Loader state
// ============================================================================
fat32_vol_t               s_fs{};
agy::flash_store          s_flash;
agy::reloc::loader_engine s_loader;
static uint32_t s_warnings = 0u; // Of agy::print_ambiguous
tlb_backend_t             s_slow_be{};
tlb_mem_be_ctx_t          s_slow_ctx{};
#if AGY_QEMU_PSRAM
tlb_backend_t             s_swap_be{};
tlb_backend_t             s_fast_be{};
tlb_mem_be_ctx_t          s_fast_ctx{};
tlb_tiered_be_ctx_t       s_tiered_ctx{};
#else
alignas(2048) tlb_l2_table_t s_sram_l2[48]{};
uint32_t                     s_sram_swap_bm[1024]{};
#endif

const uint8_t* q_xip_ptr(void*, uint32_t off) noexcept {
    return reinterpret_cast<const uint8_t*>(kFlashStoreBase + off);
}
uint32_t q_xip_run(void*, uint32_t off) noexcept { return kFlashStoreBase + off; }
bool q_erase(void*, uint32_t off) noexcept {
    std::memset(reinterpret_cast<uint8_t*>(kFlashStoreBase + off), 0xFF, agy::flash_store::kSectorBytes);
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    return true;
}
bool q_prog(void*, uint32_t off, const uint8_t* src, uint32_t len) noexcept {
    auto* dst = reinterpret_cast<uint8_t*>(kFlashStoreBase + off);
    for (uint32_t i = 0u; i < len; ++i) dst[i] &= src[i]; // Enforce real NOR 1->0!
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    return true;
}
void q_flush(void*) noexcept { __asm__ volatile("dsb sy\n\tisb" ::: "memory"); }

struct open_fat_handle {
    fat32_file_t            file;
    uint32_t*               clus_map;
    uint32_t                clus_count;
    agy::cached_byte_source cached;
};

bool fat_sec_cb(void* ctx, uint32_t sec, uint8_t dst[512]) noexcept {
    auto* h = static_cast<open_fat_handle*>(ctx);
    const uint32_t off = sec * 512u;
    if (off >= h->file.size) return false;
    uint32_t len = h->file.size - off;
    if (len > 512u) len = 512u;
    std::memset(dst, 0, 512u);
    return fat32_file_read_at(&h->file, h->clus_map, h->clus_count, off, dst, len) == 0;
}

bool sd_list_suffix(void*, const char* suf, void (*cb)(const char*, uint32_t, void*), void* u) noexcept {
    struct lc { const char* s; void (*cb)(const char*, uint32_t, void*); void* u; } c{suf, cb, u};
    return fat32_list_root(&s_fs, [](const fat32_dirent_info_t* e, void* p) {
        auto* l = static_cast<lc*>(p);
        if (e->attr & 0x10u) return;
        const size_t n = std::strlen(e->name), ns = std::strlen(l->s);
        if (n <= ns) return;
        for (size_t i = 0u; i < ns; ++i) {
            char a = e->name[n - ns + i], b = l->s[i];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
            if (a != b) return;
        }
        l->cb(e->name, e->size, l->u);
    }, &c) >= 0;
}

bool sd_list_all(void*, void (*cb)(const char*, uint32_t, void*), void* u) noexcept {
    struct lc { void (*cb)(const char*, uint32_t, void*); void* u; } c{cb, u};
    return fat32_list_root(&s_fs, [](const fat32_dirent_info_t* e, void* p) {
        auto* l = static_cast<lc*>(p);
        if (!(e->attr & 0x10u)) l->cb(e->name, e->size, l->u);
    }, &c) >= 0;
}

int sd_remove(void*, const char* nm) noexcept { return fat32_remove_file(&s_fs, nm); }

bool sd_open(void*, const char* nm, loader::byte_source*& out_src,
             uint32_t& out_sz, uint32_t& out_crc, void*& out_tok) noexcept {
    auto* h = static_cast<open_fat_handle*>(
        agy::global_mem().alloc(sizeof(open_fat_handle), 8u, agy::mem_tier::any));
    if (!h) return false;
    new (h) open_fat_handle{};
    if (fat32_file_open(&s_fs, nm, &h->file) != 0) {
        h->~open_fat_handle(); agy::global_mem().free(h); return false;
    }
    const uint32_t nc = (h->file.size + h->file.cluster_bytes - 1u) / h->file.cluster_bytes;
    h->clus_map = static_cast<uint32_t*>(agy::global_mem().alloc((nc ? nc : 1u) * 4u, 4u, agy::mem_tier::any));
    if (!h->clus_map || fat32_file_chain(&h->file, h->clus_map, nc ? nc : 1u, &h->clus_count) != 0) {
        if (h->clus_map) agy::global_mem().free(h->clus_map);
        h->~open_fat_handle(); agy::global_mem().free(h); return false;
    }
    agy::file_reader_ops rops{fat_sec_cb, h->file.size, h};
    if (!h->cached.init(rops, nullptr, agy::cached_byte_source::kDefaultSlots) ||
        !h->cached.compute_crc32(out_crc)) {
        agy::global_mem().free(h->clus_map);
        h->~open_fat_handle(); agy::global_mem().free(h); return false;
    }
    out_src = &h->cached; out_sz = h->file.size; out_tok = h;
    return true;
}

void sd_close(void*, void* tok) noexcept {
    if (!tok) return;
    auto* h = static_cast<open_fat_handle*>(tok);
    if (h->clus_map) agy::global_mem().free(h->clus_map);
    h->~open_fat_handle();
    agy::global_mem().free(h);
}

agy::symdb::sym_db s_symdb;

bool q_symdb_list(void*, void (*cb)(const char*, uint32_t, uint32_t, void*), void* u) noexcept {
    struct lc { void (*cb)(const char*, uint32_t, uint32_t, void*); void* u; } c{cb, u};
    return fat32_list_root(&s_fs, [](const fat32_dirent_info_t* e, void* p) {
        auto* l = static_cast<lc*>(p);
        if (!(e->attr & 0x10u)) l->cb(e->name, e->size, e->first_clus, l->u);
    }, &c) >= 0;
}
void* q_symdb_open(void*, const char* nm, unsigned mode) noexcept {
    auto* fh = static_cast<fat32_fh_t*>(agy::global_mem().alloc(sizeof(fat32_fh_t), 8u, agy::mem_tier::any));
    if (!fh) return nullptr;
    std::memset(fh, 0, sizeof(fat32_fh_t));
    if (fat32_fh_open(&s_fs, nm, mode, fh) != 0) { agy::global_mem().free(fh); return nullptr; }
    return fh;
}
int32_t q_symdb_read(void*, void* fh, uint32_t off, void* dst, uint32_t len) noexcept {
    return fh ? fat32_fh_read(static_cast<fat32_fh_t*>(fh), off, dst, len) : -1;
}
int32_t q_symdb_write(void*, void* fh, uint32_t off, const void* src, uint32_t len) noexcept {
    return fh ? fat32_fh_write(static_cast<fat32_fh_t*>(fh), off, src, len) : -1;
}
bool q_symdb_sync(void*, void* fh) noexcept { return fh && fat32_fh_sync(static_cast<fat32_fh_t*>(fh)) == 0; }
void q_symdb_close(void*, void* fh) noexcept {
    if (!fh) return;
    (void)fat32_fh_close(static_cast<fat32_fh_t*>(fh));
    agy::global_mem().free(fh);
}
bool q_symdb_rm(void*, const char* nm) noexcept { return fat32_remove_file(&s_fs, nm) == 0; }
uint32_t q_symdb_fsize(void*, void* fh) noexcept { return fh ? static_cast<fat32_fh_t*>(fh)->size : 0u; }

void* q_space_create(void*, const char* nm) noexcept {
    auto* sp = static_cast<tlb_space_t*>(agy::global_mem().alloc(sizeof(tlb_space_t), 8u, agy::mem_tier::sram_only));
    if (!sp) return nullptr;
    if (tlb_space_init(sp, nm) != TLB_OK) { agy::global_mem().free(sp); return nullptr; }
    return sp;
}
void q_space_destroy(void*, void* v) noexcept {
    if (!v) return;
    agy::shm::release_owner(v); // What the app did not close itself.
    tlb_space_destroy(static_cast<tlb_space_t*>(v));
    agy::global_mem().free(v);
}
bool q_map_cow(void*, void* vsp, uint32_t va, uint32_t sz, const uint8_t* tpl) noexcept {
    void* r = tlb_mmap_in(static_cast<tlb_space_t*>(vsp), reinterpret_cast<void*>(va),
                          sz, TLB_PROT_RW,
                          TLB_MAP_FIXED | TLB_MAP_PRIVATE | TLB_MAP_DIRECT | TLB_MAP_LIB,
                          tpl, 0u);
    return r != TLB_MAP_FAILED && agy::tlb_take_tables(static_cast<tlb_space_t*>(vsp), va, sz);
}
bool q_write_asid(void*, void* vsp, uint32_t base, uint32_t k, uint32_t tgt) noexcept {
    auto* sp = static_cast<tlb_space_t*>(vsp);
    if (tlb_write(sp, base + k * 4u, &tgt, 4u) == TLB_OK) return true;
    if (tlb_mmap_in(sp, reinterpret_cast<void*>(base), TLB_PAGE_SIZE, TLB_PROT_RW,
                    TLB_MAP_FIXED | TLB_MAP_PRIVATE | TLB_MAP_ANON | TLB_MAP_LIB,
                    nullptr, 0u) == TLB_MAP_FAILED) {
        return false;
    }
    return tlb_write(sp, base + k * 4u, &tgt, 4u) == TLB_OK;
}
void q_reg_exidx(void*, uint32_t cb, uint32_t cs, uint32_t eb, uint32_t ec) noexcept {
    dl_exidx_register(cb, cs, eb, static_cast<int>(ec));
}
void q_unreg_exidx(void*, uint32_t cb) noexcept { dl_exidx_unregister(cb); }

uint32_t s_q_next_pid = 0u;

bool     s_report_loads = false; // Option -p of the shell
uint32_t s_report_bad   = 0u;    // Addresses in the report that are not right
uint32_t s_reports      = 0u;

/// The real address in the report is where the bytes of the page are.
agy::page_place q_page_of(void* space, uint32_t va) noexcept {
    const agy::page_place p = agy::tlb_page_place(space, va);
    if (p.where == agy::page_place::unmapped) ++s_report_bad;
    if (p.where == agy::page_place::sram) {
        uint8_t b[64]{};
        if (tlb_read(static_cast<tlb_space_t*>(space), va, b, sizeof(b)) != TLB_OK ||
            std::memcmp(b, reinterpret_cast<const void*>(p.real), sizeof(b)) != 0) {
            ++s_report_bad;
        }
    }
    return p;
}

void q_report_load(const agy::reloc::app_instance& app) noexcept {
    if (!s_report_loads) return;
    ++s_reports;
    agy::load_report_env env{};
    env.page_of     = q_page_of;
    env.write       = [](void*, const char* s) noexcept { std::printf("%s", s); };
    env.tlb_entries = TLB_ENTRIES_PER_CPU;
    agy::print_load_report(s_flash, app, s_loader.last_load(), env);
}

int q_run_app(void*, const char* nm, int argc, char** argv, int lib_count, char** lib_names) noexcept {
    agy::reloc::app_instance* app = nullptr;
    auto st = s_loader.load_app(nm, app, 8192u, 8192u, lib_count, lib_names);
    if (st != agy::reloc::status::ok || !app) {
        std::printf("[qemu] load '%s' failed: %s %s\n", nm, agy::reloc::status_name(st), s_loader.last_symbol());
        return -1;
    }
    q_report_load(*app);
    agy::app_print_open(*app, ++s_q_next_pid);
    q_clear_app_stop(app->tlb_space);
    auto* sp = static_cast<tlb_space_t*>(app->tlb_space);
    s_thr[s_cur_thr].space = sp;
    tlb_activate(sp);

    char* fb[2] = {const_cast<char*>(nm), nullptr};
    const int rc = exec_loaded_app(*app, (argc > 0 && argv) ? argc : 1, (argc > 0 && argv) ? argv : fb);

    s_thr[s_cur_thr].space = nullptr;
    tlb_activate(tlb_global_space());
    q_clear_app_stop(app->tlb_space);
    s_loader.unload_app(app);
    return rc;
}

// ---- QEMU Background Job Manager (`spawn`, `wait`, `kill`, `ps`) -----------
q_mutex s_q_loader_mtx{};
q_mutex s_q_shm_mtx{};

enum : uint8_t { kQJobFree = 0u, kQJobRunning = 1u, kQJobDone = 2u };

struct q_bg_job {
    uint32_t                  pid{0};
    uint8_t                   asid_slot{0};
    uint8_t                   state{kQJobFree};
    uint8_t                   stopping{0};
    uint8_t                   nlibs{0};
    int                       rc{0};
    uint32_t                  t0_ms{0};
    uint32_t                  dt_ms{0};
    uint32_t                  code_xip{0};
    char                      name[64]{};
    agy::reloc::app_instance* app{nullptr};
    char*                     arg_buf{nullptr};
    char*                     argv_ptrs[16]{};
    int                       argc{0};
    void*                     thr{nullptr};
};

q_bg_job s_q_jobs[agy::reloc::kMaxActiveApps]{};

void q_reap_slot(q_bg_job& j) noexcept {
    if (j.thr) {
        (void)agy_thread_join(j.thr, nullptr);
        j.thr = nullptr;
    }
    if (j.arg_buf) {
        agy::global_mem().free(j.arg_buf);
        j.arg_buf = nullptr;
    }
    j.state    = kQJobFree;
    j.pid      = 0u;
    j.stopping = 0u;
    j.app      = nullptr;
    j.argc     = 0;
}

void q_reap_finished(bool silent = false) noexcept {
    for (auto& j : s_q_jobs) {
        agy_mutex_lock(&s_q_loader_mtx);
        const bool     is_done = (j.state == kQJobDone);
        const uint32_t pid     = j.pid;
        const int      rc      = j.rc;
        const uint32_t dt      = j.dt_ms;
        char           nm[64]{};
        if (is_done) std::snprintf(nm, sizeof(nm), "%s", j.name);
        agy_mutex_unlock(&s_q_loader_mtx);
        if (is_done) {
            q_reap_slot(j);
            if (!silent) {
                std::printf("[bg] pid=%lu '%s' exited rc=%d (%lu ms)\n",
                            static_cast<unsigned long>(pid), nm, rc,
                            static_cast<unsigned long>(dt));
            }
        }
    }
}

void* q_bg_job_worker(void* raw) noexcept {
    auto* j  = static_cast<q_bg_job*>(raw);
    auto* sp = static_cast<tlb_space_t*>(j->app->tlb_space);
    s_thr[s_cur_thr].space = sp;
    tlb_activate(sp);

    char* fb[2] = {j->name, nullptr};
    const int rc = exec_loaded_app(*j->app, (j->argc > 0) ? j->argc : 1,
                                   (j->argc > 0) ? j->argv_ptrs : fb);

    s_thr[s_cur_thr].space = nullptr;
    tlb_activate(tlb_global_space());

    agy_mutex_lock(&s_q_loader_mtx);
    q_clear_app_stop(j->app->tlb_space);
    s_loader.unload_app(j->app);
    j->app   = nullptr;
    j->rc    = rc;
    j->dt_ms = agy_ticks_ms() - j->t0_ms;
    j->state = kQJobDone;
    agy_mutex_unlock(&s_q_loader_mtx);
    return nullptr;
}

constexpr int kQWaitStopped = -0x7FFFFFFF;

/// Ctrl-C while a command waits (only in the QEMU shell; the firmware has agy::shell_ctrl_c()).
bool q_ctrl_c() noexcept {
#if AGY_QEMU_SHELL
    if ((reg32(kUart0State) & 2u) != 0u && (reg32(kUart0Data) & 0xFFu) == 3u) {
        std::printf("^C\nwait: stopped; the jobs go on (see 'ps', 'kill')\n");
        return true;
    }
#endif
    return false;
}

int q_wait_jobs(void*, int target_pid) noexcept {
    if (target_pid > 0) {
        int found = -1;
        agy_mutex_lock(&s_q_loader_mtx);
        for (uint32_t i = 0u; i < agy::reloc::kMaxActiveApps; ++i) {
            if (s_q_jobs[i].state != kQJobFree && static_cast<int>(s_q_jobs[i].pid) == target_pid) {
                found = static_cast<int>(i);
                break;
            }
        }
        agy_mutex_unlock(&s_q_loader_mtx);
        if (found < 0) return -1;
        auto& j = s_q_jobs[found];
        while (j.state == kQJobRunning) {
            if (q_ctrl_c()) return kQWaitStopped;
            agy_sleep_ms(2u);
        }
        const int      rc  = j.rc;
        const uint32_t pid = j.pid;
        const uint32_t dt  = j.dt_ms;
        char           nm[64];
        std::snprintf(nm, sizeof(nm), "%s", j.name);
        q_reap_slot(j);
        std::printf("[wait] pid=%lu '%s' exited rc=%d (%lu ms)\n",
                    static_cast<unsigned long>(pid), nm, rc, static_cast<unsigned long>(dt));
        return rc;
    }

    int final_rc = 0;
    for (;;) {
        int idx = -1;
        agy_mutex_lock(&s_q_loader_mtx);
        for (uint32_t i = 0u; i < agy::reloc::kMaxActiveApps; ++i) {
            if (s_q_jobs[i].state == kQJobDone) { idx = static_cast<int>(i); break; }
        }
        if (idx < 0) {
            for (uint32_t i = 0u; i < agy::reloc::kMaxActiveApps; ++i) {
                if (s_q_jobs[i].state == kQJobRunning) { idx = static_cast<int>(i); break; }
            }
        }
        agy_mutex_unlock(&s_q_loader_mtx);
        if (idx < 0) break;
        auto& j = s_q_jobs[idx];
        while (j.state == kQJobRunning) {
            if (q_ctrl_c()) return kQWaitStopped;
            agy_sleep_ms(2u);
        }
        const int      rc  = j.rc;
        const uint32_t pid = j.pid;
        const uint32_t dt  = j.dt_ms;
        char           nm[64];
        std::snprintf(nm, sizeof(nm), "%s", j.name);
        q_reap_slot(j);
        std::printf("[wait] pid=%lu '%s' exited rc=%d (%lu ms)\n",
                    static_cast<unsigned long>(pid), nm, rc, static_cast<unsigned long>(dt));
        if (rc != 0 && final_rc == 0) final_rc = rc;
    }
    return final_rc;
}

int q_spawn_apps(void*, const agy::shell_spawn_spec* specs, uint32_t count, bool wait_all) noexcept {
    if (!specs || count == 0u) return -1;
    q_reap_finished(false);

    uint32_t slots[agy::reloc::kMaxActiveApps]{};
    uint32_t pids[agy::reloc::kMaxActiveApps]{};
    uint32_t loaded = 0u;

    agy_mutex_lock(&s_q_loader_mtx);
    for (uint32_t i = 0u; i < count; ++i) {
        int slot = -1;
        for (uint32_t s = 0u; s < agy::reloc::kMaxActiveApps; ++s) {
            if (s_q_jobs[s].state == kQJobFree) {
                bool taken = false;
                for (uint32_t k = 0u; k < loaded; ++k) if (slots[k] == s) taken = true;
                if (!taken) { slot = static_cast<int>(s); break; }
            }
        }
        if (slot < 0) {
            for (uint32_t k = 0u; k < loaded; ++k) {
                auto& prev = s_q_jobs[slots[k]];
                if (prev.app) { s_loader.unload_app(prev.app); prev.app = nullptr; }
                if (prev.arg_buf) { agy::global_mem().free(prev.arg_buf); prev.arg_buf = nullptr; }
                prev.state = kQJobFree;
            }
            agy_mutex_unlock(&s_q_loader_mtx);
            return -1;
        }
        slots[i] = static_cast<uint32_t>(slot);

        agy::reloc::app_instance* app = nullptr;
        const auto st = s_loader.load_app(specs[i].app_name, app, 8192u, 8192u,
                                          specs[i].lib_count, specs[i].lib_names);
        if (st != agy::reloc::status::ok || !app) {
            std::printf("[spawn] load '%s' failed: %s %s\n", specs[i].app_name,
                        agy::reloc::status_name(st), s_loader.last_symbol());
            for (uint32_t k = 0u; k < loaded; ++k) {
                auto& prev = s_q_jobs[slots[k]];
                if (prev.app) { s_loader.unload_app(prev.app); prev.app = nullptr; }
                if (prev.arg_buf) { agy::global_mem().free(prev.arg_buf); prev.arg_buf = nullptr; }
                prev.state = kQJobFree;
            }
            agy_mutex_unlock(&s_q_loader_mtx);
            return -1;
        }

        auto& j = s_q_jobs[slot];
        uint32_t total_arg = 0u;
        const int ac = (specs[i].app_argc > 0 && specs[i].app_argc <= 15) ? specs[i].app_argc : 0;
        for (int a = 0; a < ac; ++a) total_arg += static_cast<uint32_t>(std::strlen(specs[i].app_argv[a]) + 1u);
        j.arg_buf = nullptr;
        j.argc    = 0;
        if (total_arg > 0u) {
            j.arg_buf = static_cast<char*>(agy::global_mem().alloc(total_arg, 4u, agy::mem_tier::any));
            if (j.arg_buf) {
                char* p = j.arg_buf;
                for (int a = 0; a < ac; ++a) {
                    const size_t n = std::strlen(specs[i].app_argv[a]) + 1u;
                    std::memcpy(p, specs[i].app_argv[a], n);
                    j.argv_ptrs[a] = p;
                    p += n;
                }
                j.argv_ptrs[ac] = nullptr;
                j.argc          = ac;
            }
        }
        j.pid       = ++s_q_next_pid;
        j.asid_slot = app->asid_slot;
        j.state     = kQJobRunning;
        j.stopping  = 0u;
        j.nlibs     = static_cast<uint8_t>(app->nlibs);
        j.rc        = 0;
        j.t0_ms     = agy_ticks_ms();
        j.dt_ms     = 0u;
        j.code_xip  = app->hdr->code_run;
        j.app       = app;
        j.thr       = nullptr;
        std::snprintf(j.name, sizeof(j.name), "%s", specs[i].app_name);
        q_clear_app_stop(app->tlb_space);
        pids[i] = j.pid;
        ++loaded;
        q_report_load(*app);
        agy::app_print_open(*app, j.pid);
    }

    for (uint32_t i = 0u; i < loaded; ++i) {
        auto& j = s_q_jobs[slots[i]];
        j.thr = agy_thread_create("spawn", q_bg_job_worker, &j, 8192u);
        if (!j.thr) {
            s_loader.unload_app(j.app);
            j.app = nullptr;
            if (j.arg_buf) { agy::global_mem().free(j.arg_buf); j.arg_buf = nullptr; }
            j.state = kQJobFree;
        }
    }
    agy_mutex_unlock(&s_q_loader_mtx);

    if (!wait_all) return 0;

    int final_rc = 0;
    for (uint32_t i = 0u; i < loaded; ++i) {
        const int r = q_wait_jobs(nullptr, static_cast<int>(pids[i]));
        if (r == kQWaitStopped) return r;
        if (r != 0 && final_rc == 0) final_rc = r;
    }
    return final_rc;
}

int q_kill_jobs(void*, const char* target) noexcept {
    if (!target || !target[0]) return -1;
    const bool all = (std::strcmp(target, "all") == 0);
    int  want_pid  = 0;
    bool is_num    = true;
    for (const char* s = target; *s; ++s) {
        if (*s < '0' || *s > '9') { is_num = false; break; }
        want_pid = want_pid * 10 + (*s - '0');
    }
    char resolved[64];
    std::snprintf(resolved, sizeof(resolved), "%s-arm.elf", target);

    uint32_t signaled = 0u;
    agy_mutex_lock(&s_q_loader_mtx);
    for (auto& j : s_q_jobs) {
        if (j.state != kQJobRunning || !j.app) continue;
        bool match = all;
        if (!match && is_num && want_pid > 0 && static_cast<int>(j.pid) == want_pid) match = true;
        if (!match && (std::strcmp(j.name, target) == 0 || std::strcmp(j.name, resolved) == 0)) match = true;
        if (match) {
            q_set_app_stop(j.app->tlb_space);
            j.stopping = 1u;
            ++signaled;
        }
    }
    agy_mutex_unlock(&s_q_loader_mtx);
    return signaled > 0u ? 0 : -1;
}

bool q_list_jobs(void*) noexcept {
    q_reap_finished(false);
    agy_mutex_lock(&s_q_loader_mtx);
    uint32_t active = 0u;
    for (const auto& j : s_q_jobs) if (j.state != kQJobFree) ++active;
    std::printf("Active Jobs (%lu / %lu slots):\n",
                static_cast<unsigned long>(active),
                static_cast<unsigned long>(agy::reloc::kMaxActiveApps));
    for (const auto& j : s_q_jobs) {
        if (j.state == kQJobFree) continue;
        const char* st = (j.state == kQJobDone) ? "DONE" : (j.stopping ? "STOPPING" : "RUN");
        std::printf("  %-4lu  %-4u  %-8s  %-4u  0x%08lX  %s\n",
                    static_cast<unsigned long>(j.pid), static_cast<unsigned>(j.asid_slot),
                    st, static_cast<unsigned>(j.nlibs), static_cast<unsigned long>(j.code_xip), j.name);
    }
    agy_mutex_unlock(&s_q_loader_mtx);
    return true;
}

bool q_tlb_shm_info(void*, uint32_t& base, uint32_t& sz, uint32_t& used) noexcept {
    tlb_shm_region_info(&base, &sz, &used);
    return sz > 0u;
}
uint32_t q_tlb_shm_list(void*, agy::shm::seg_info* out, uint32_t max_out) noexcept {
    tlb_shm_info_t raw[TLB_MAX_SHM];
    const unsigned n = tlb_shm_list(raw, (max_out < TLB_MAX_SHM) ? max_out : TLB_MAX_SHM);
    for (unsigned i = 0u; i < n; ++i) {
        std::snprintf(out[i].name, sizeof(out[i].name), "%.*s",
                      static_cast<int>(sizeof(out[i].name) - 1u), raw[i].name);
        out[i].addr      = raw[i].va;
        out[i].size      = raw[i].size;
        out[i].ref_count = raw[i].ref_count;
    }
    return n;
}
int q_tlb_shm_unlink(void*, const char* name) noexcept {
    return (tlb_shm_unlink(name) == TLB_OK) ? 0 : -1;
}

int q_run_concurrent(void*, const char* a1, const char* a2) noexcept {
    agy::reloc::app_instance *p1 = nullptr, *p2 = nullptr;
    auto st1 = s_loader.load_app(a1, p1, 8192u, 8192u);
    if (st1 != agy::reloc::status::ok) {
        std::printf("[qemu-demo] load '%s' failed: %s\n", a1, agy::reloc::status_name(st1));
        return -1;
    }
    q_report_load(*p1);
    auto st2 = s_loader.load_app(a2, p2, 8192u, 8192u);
    if (st2 != agy::reloc::status::ok) {
        std::printf("[qemu-demo] load '%s' failed: %s\n", a2, agy::reloc::status_name(st2));
        s_loader.unload_app(p1);
        return -1;
    }
    q_report_load(*p2);
    agy::app_print_open(*p1, ++s_q_next_pid);
    agy::app_print_open(*p2, ++s_q_next_pid);
    const auto ls = s_loader.stats();
    std::printf("[qemu-demo] concurrent '%s' + '%s' -> ModeA=%lu ModeB=%lu\n",
                a1, a2, static_cast<unsigned long>(ls.veneers_mode_a),
                static_cast<unsigned long>(ls.veneers_mode_b));

    struct wctx { agy::reloc::app_instance* app; int rc; };
    wctx c1{p1, -1}, c2{p2, -1};
    auto fn = [](void* raw) -> void* {
        auto* c = static_cast<wctx*>(raw);
        auto* sp = static_cast<tlb_space_t*>(c->app->tlb_space);
        s_thr[s_cur_thr].space = sp;
        tlb_activate(sp);
        char* av[2] = {c->app->name, nullptr};
        c->rc = exec_loaded_app(*c->app, 1, av);
        s_thr[s_cur_thr].space = nullptr;
        tlb_activate(tlb_global_space());
        return nullptr;
    };

    void* t1 = agy_thread_create("d1", fn, &c1, 8192u);
    void* t2 = agy_thread_create("d2", fn, &c2, 8192u);
    if (!t1 || !t2) {
        if (t1) agy_thread_join(t1, nullptr);
        if (t2) agy_thread_join(t2, nullptr);
        s_loader.unload_app(p1);
        s_loader.unload_app(p2);
        return -1;
    }
    agy_thread_join(t1, nullptr);
    agy_thread_join(t2, nullptr);
    s_loader.unload_app(p1);
    s_loader.unload_app(p2);
    return (c1.rc == 0 && c2.rc == 0) ? 0 : -1;
}

alignas(8) uint8_t s_main_thr_stack[12288]; // As large as on the board

// 16 apps loaded at the same time; one more is refused. Without PSRAM the page tables end
// before: then an app is refused while it is loaded. Each one that was loaded runs.
bool q_crowd() noexcept {
    using namespace agy::reloc;
    app_instance* all[kMaxActiveApps]{};
    app_instance* more = nullptr;
    bool          ok   = true;
    for (uint32_t i = 0u; i < kMaxActiveApps; ++i) {
        const auto st = s_loader.load_app(i % 2u ? "app_var2-arm.elf" : "app_var-arm.elf", all[i], 1024u, 0u);
        if (st != status::ok) std::printf("[qemu] app %lu: %s\n", static_cast<unsigned long>(i), status_name(st));
        if (st != status::ok) {
            ok = !AGY_QEMU_PSRAM && st == status::out_of_memory && i > 8u;
            break;
        }
    }
    if (all[kMaxActiveApps - 1u]) ok = s_loader.load_app("app_var-arm.elf", more, 1024u, 0u) == status::too_many_apps;
    for (auto* app : all) {
        if (!app) continue;
        auto* sp = static_cast<tlb_space_t*>(app->tlb_space);
        s_thr[s_cur_thr].space = sp;
        tlb_activate(sp);
        char*     av[2] = {app->name, nullptr};
        const int rc    = ok ? exec_loaded_app(*app, 1, av) : 0;
        s_thr[s_cur_thr].space = nullptr;
        tlb_activate(tlb_global_space());
        if (rc != 0) std::printf("[qemu] %s: rc=%d\n", app->name, rc);
        ok = ok && rc == 0;
    }
    for (auto* app : all) if (app) s_loader.unload_app(app);
    return ok;
}

void q_print_mem(void*) noexcept {
    const auto ms = agy::global_mem().stats();
    const auto fs = s_flash.stats();
    const auto ls = s_loader.stats();
    std::printf("[qemu-mem] SRAM %lu/%lu KB | PSRAM %s (%lu/%lu KB) | Flash %lu KB (%lu libs, %lu apps) | "
                "shlib_links=%lu hits=%lu veneers=%lu(A=%lu B=%lu)\n",
                static_cast<unsigned long>(ms.sram_used_bytes / 1024u),
                static_cast<unsigned long>(ms.sram_total_bytes / 1024u),
                agy::global_mem().has_ext_ram() ? "8MB-ACTIVE" : "none",
                static_cast<unsigned long>(ms.ext_used_bytes / 1024u),
                static_cast<unsigned long>(ms.ext_total_bytes / 1024u),
                static_cast<unsigned long>(fs.used_bytes / 1024u),
                static_cast<unsigned long>(fs.shlib_count),
                static_cast<unsigned long>(fs.app_count),
                static_cast<unsigned long>(ls.shlib_links),
                static_cast<unsigned long>(ls.shlib_cache_hits),
                static_cast<unsigned long>(ls.veneers_allocated),
                static_cast<unsigned long>(ls.veneers_mode_a),
                static_cast<unsigned long>(ls.veneers_mode_b));
}

int g_qpass = 0, g_qfail = 0;
#define QCHECK(cond, msg)                                                      \
    do {                                                                       \
        if (cond) { ++g_qpass; }                                               \
        else { ++g_qfail; std::printf("  [QEMU FAIL] %s\n", msg); }            \
    } while (0)

void* qemu_test_thread(void*) {
    std::printf("\n============================================================\n");
    std::printf("  Agy-ShLib LIVE ARM Cortex-M33 QEMU Suite (%s)\n",
                AGY_QEMU_PSRAM ? "8 MB PSRAM / 256 MB VRAM" : "SRAM-only / 32 MB VRAM");
    std::printf("============================================================\n");

    const uintptr_t alo = reinterpret_cast<uintptr_t>(__agy_arena_start);
    const uintptr_t ahi = reinterpret_cast<uintptr_t>(__agy_arena_end);
    const uint32_t  asz = static_cast<uint32_t>((ahi - alo) & ~4095u);

    void*    psram_p  = AGY_QEMU_PSRAM ? reinterpret_cast<void*>(kPsramBase) : nullptr;
    uint32_t psram_sz = AGY_QEMU_PSRAM ? kPsramBytes : 0u;

    agy::mem_tlb_hooks mh{};
    mh.lock   = mem_lock;
    mh.unlock = mem_unlock;
    agy::app_heap_set_lock(mem_lock, mem_unlock);
    static q_mutex s_atomic_mtx, s_print_mtx;
    agy::app_print_set_lock([]() { if (s_cur_thr >= 0) (void)agy_mutex_lock(&s_print_mtx); },
                            []() { if (s_cur_thr >= 0) (void)agy_mutex_unlock(&s_print_mtx); });
    agy::atomic_set_lock([]() { (void)agy_mutex_lock(&s_atomic_mtx); }, []() { (void)agy_mutex_unlock(&s_atomic_mtx); });
    QCHECK(agy::global_mem().init(reinterpret_cast<void*>(alo), asz, 64u, psram_p, psram_sz, mh),
           "mem_mgr init");
    if (!agy::wait_list_init()) qemu_exit(1);

    // Initialize Direct Shared RAM (2 KB SRAM on non-PSRAM, 0.5 MB PSRAM on PSRAM)
    {
        const auto& el = agy::global_mem().ext_layout();
        auto shm_lk = []() noexcept { (void)agy_mutex_lock(&s_q_shm_mtx); };
        auto shm_ul = []() noexcept { (void)agy_mutex_unlock(&s_q_shm_mtx); };
        if (el.available && el.ipc_shm_addr != 0u && el.ipc_shm_bytes > 0u) {
            QCHECK(agy::shm::init(reinterpret_cast<void*>(el.ipc_shm_addr), el.ipc_shm_bytes,
                                  true, shm_lk, shm_ul),
                   "Direct Shared RAM init (0.5 MB PSRAM)");
        } else {
            QCHECK(agy::shm::init(nullptr, agy::shm::kNonPsramBytes, false, shm_lk, shm_ul),
                   "Direct Shared RAM init (2 KB SRAM)");
        }
        agy::shm::set_owner_hook([]() -> const void* { return tlb_port_current_space(); });
        QCHECK(agy_shm_size() == (AGY_QEMU_PSRAM ? (512u * 1024u) : 2048u) && agy_shm_base() != nullptr,
               "agy_shm_size() matches build config (2 KB SRAM / 512 KB PSRAM)");
    }

    // Configure real libtlb_smmu + ARMv8-M MPU!
    tlb_config_t tc{};
    tc.window_base = 0x60000000u;
    tc.window_size = AGY_QEMU_PSRAM ? (256u << 20) : (32u << 20);
    tc.frames      = reinterpret_cast<void*>(alo);
    tc.nframes     = asz / TLB_PAGE_SIZE;
    tc.mpu_region  = 6u;

    QCHECK(tlb_backend_memory_init(&s_slow_be, &s_slow_ctx,
                                   reinterpret_cast<void*>(kSdImgBase + kSdSwapLba * 512u),
                                   kSdSwapBytes, false) == TLB_OK,
           "SD Partition 2 swap backend init");

#if AGY_QEMU_PSRAM
    const auto& el = agy::global_mem().ext_layout();
    tc.l2_pool           = reinterpret_cast<tlb_l2_table_t*>(el.l2_pool_addr);
    tc.nl2_tables        = el.l2_table_count;
    tc.swap_bitmap       = reinterpret_cast<uint32_t*>(el.swap_bitmap_addr);
    tc.swap_bitmap_words = el.swap_bitmap_bytes / 4u;
    tc.fast_swap_slots   = el.swap_bytes / TLB_PAGE_SIZE;
    std::memset(tc.swap_bitmap, 0, el.swap_bitmap_bytes);
    QCHECK(tlb_backend_memory_init(&s_fast_be, &s_fast_ctx,
                                   reinterpret_cast<void*>(el.swap_addr),
                                   el.swap_bytes, false) == TLB_OK,
           "8 MB PSRAM Tier-1 fast swap init");
    QCHECK(tlb_backend_tiered_init(&s_swap_be, &s_tiered_ctx, &s_fast_be, &s_slow_be) == TLB_OK,
           "Tiered PSRAM -> SD swap backend init");
    tc.swap = &s_swap_be;
#else
    tc.l2_pool           = s_sram_l2;
    tc.nl2_tables        = 46u; // Two fewer than the board: its own pages take some there
    tc.swap_bitmap       = s_sram_swap_bm;
    tc.swap_bitmap_words = sizeof(s_sram_swap_bm) / 4u;
    tc.swap              = &s_slow_be;
#endif

    QCHECK(tlb_init(&tc) == TLB_OK, "libtlb_smmu init");
    QCHECK(tlb_mpu_install() == TLB_OK, "ARMv8-M MPU MemManage trap window installed");
    tlb_frames_set_min(16u);
    mh.lend_frames   = tlb_frames_lend;
    mh.return_frames = tlb_frames_return;
    agy::global_mem().set_tlb_hooks(mh);

    // Mount real MBR + FAT32 SD disk image via fat32.cpp!
    QCHECK(fat32_mount(&s_fs) == 0, "fat32_mount on real 8 MB MBR+FAT32 SD disk image");

    // Initialize & sync persistent Mini-LSM Symbol DB on real FAT32 SD image!
    agy::symdb::sym_db_io dbio{
        q_symdb_list, q_symdb_open, q_symdb_read, q_symdb_write, q_symdb_sync,
        q_symdb_close, q_symdb_rm, q_symdb_fsize, sd_open, sd_close, nullptr};
    QCHECK(s_symdb.init(dbio, agy::reloc::kMachineArm) && s_symdb.sync_sd(false),
           "sym_db init & sync on real FAT32 SD");
    {
        const auto dbs = s_symdb.stats();
        QCHECK(dbs.active_base == 'A' && dbs.machine == agy::reloc::kMachineArm &&
               dbs.lib_count >= 40u && dbs.app_count >= 15u && dbs.base_symbols > 400u,
               "sym_db indexed all ARM .lib & .elf non-local symbols into SYMA_A.IDX");
    }

    // Initialize emulated NOR Flash XIP Store @ 0x10080000
    agy::flash_ops fops{q_xip_ptr, q_xip_run, q_erase, q_prog, q_flush, nullptr};
    QCHECK(s_flash.init(fops, kFlashStoreBytes, 0x51454D55u), "flash_store init");

    agy::reloc::loader_config lcfg{};
    lcfg.machine              = agy::reloc::kMachineArm;
    lcfg.share_va_base        = AGY_QEMU_PSRAM ? 0x6F001000u : 0x61B01000u;
    lcfg.share_va_end         = AGY_QEMU_PSRAM ? 0x6FF00000u : 0x61F00000u;
    lcfg.asid_veneer_va       = AGY_QEMU_PSRAM ? 0x6F000000u : 0x61B00000u;
    lcfg.unresolved_trap_addr = reinterpret_cast<uintptr_t>(&q_unres_trap) | 1u;
    lcfg.flash                = &s_flash;
    lcfg.sym_db               = &s_symdb;
    lcfg.catalog              = agy::reloc::file_catalog{sd_list_suffix, sd_open, sd_close, nullptr};
    lcfg.runtime              = agy::reloc::runtime_resolver{qemu_rt_find, nullptr};
    lcfg.tlb                  = agy::reloc::tlb_loader_hooks{
        q_space_create, q_space_destroy, q_map_cow, q_write_asid,
        q_reg_exidx, q_unreg_exidx, nullptr, nullptr, nullptr};
    lcfg.not_named = [](const char* lib) noexcept {
        std::printf("[agy] '%s' was not named, found on the card\n", lib);
    };
    lcfg.ambiguous = [](const agy::reloc::ambiguity& w) noexcept {
        ++s_warnings;
        agy::print_ambiguous(w);
    };
    QCHECK(s_loader.init(lcfg), "loader_engine init");

    agy::shell_env sh{};
    sh.machine        = agy::reloc::kMachineArm;
    sh.loader         = &s_loader;
    sh.flash          = &s_flash;
    sh.sym_db         = &s_symdb;
    sh.sd_list        = sd_list_all;
    sh.sd_remove      = sd_remove;
    sh.run_app        = q_run_app;
    sh.run_concurrent = q_run_concurrent;
    sh.spawn_apps     = q_spawn_apps;
    sh.report_loads   = [](void*, bool on) noexcept { s_report_loads = on; };
    sh.wait_jobs      = q_wait_jobs;
    sh.kill_jobs      = q_kill_jobs;
    sh.reap_jobs      = [](void*) noexcept { q_reap_finished(false); };
    sh.list_jobs      = q_list_jobs;
    sh.lock_loader    = [](void*, bool on) noexcept { on ? (void)agy_mutex_lock(&s_q_loader_mtx) : (void)agy_mutex_unlock(&s_q_loader_mtx); };
    sh.tlb_shm_info   = q_tlb_shm_info;
    sh.tlb_shm_list   = q_tlb_shm_list;
    sh.tlb_shm_unlink = q_tlb_shm_unlink;
    sh.print_mem      = q_print_mem;

#if AGY_QEMU_SHELL
    sh.read_char = [](void*) noexcept -> int { return static_cast<unsigned char>(uart_getc_blocking()); };
    std::printf("\nInteractive Agy-ShLib QEMU shell (%s). Type 'help' or 'quit'.\n",
                AGY_QEMU_PSRAM ? "8 MB PSRAM" : "SRAM-only");
    char line[200];
    for (;;) {
        std::printf("agy-qemu:/# ");
        std::fflush(stdout);
        uint32_t len = 0u;
        line[0] = '\0';
        for (;;) {
            const char c = uart_getc_blocking();
            if (c == '\r' || c == '\n') { std::printf("\n"); break; }
            if (c == 0x03) { std::printf("^C\n"); len = 0u; line[0] = '\0'; break; }
            if (c == 0x04) { std::printf("\n"); qemu_exit(0); }
            if ((c == 0x08 || c == 0x7F) && len > 0u) { line[--len] = '\0'; std::printf("\b \b"); continue; }
            if (c >= 0x20 && c < 0x7F && len + 1u < sizeof(line)) {
                line[len++] = c; line[len] = '\0'; std::printf("%c", c);
            }
        }
        if (std::strcmp(line, "quit") == 0 || std::strcmp(line, "exit") == 0) qemu_exit(0);
        if (len > 0u) (void)agy::shell_exec_line(sh, line);
    }
#endif

    // 1. Live shell ls
    QCHECK(agy::shell_exec_line(sh, "ls") == 0, "shell: ls real FAT32 SD card");

    // 2. Live Cortex-M33 execution of reciprocal virtual C++ apps (libdsp + alpha/beta/gamma)
    QCHECK(agy::shell_exec_line(sh, "run app_alpha") == 0, "LIVE Cortex-M33: app_alpha (avg=7.50, Mode A veneers, ARMv8-M MPU VRAM)");
    QCHECK(agy::shell_exec_line(sh, "run app_beta")  == 0, "LIVE Cortex-M33: app_beta (avg=-1.00, reuses single-copy libdsp)");
    QCHECK(agy::shell_exec_line(sh, "run app_gamma") == 0, "LIVE Cortex-M33: app_gamma (partial-subset app)");
    QCHECK(agy::shell_exec_line(sh, "run app_alpha") == 0, "LIVE Cortex-M33: app_alpha WARM CACHE HIT");
    QCHECK(s_loader.stats().shlib_links == 1u, "libdsp linked exactly ONCE in Flash XIP");

    // 3. Live CONCURRENT Cortex-M33 Mode B execution (`demo app_alpha app_beta`)!
    QCHECK(agy::shell_exec_line(sh, "demo app_alpha app_beta") == 0,
           "LIVE Cortex-M33 CONCURRENT: demo app_alpha + app_beta (real Mode B per-ASID veneers!)");

    // 4. Live Cortex-M33 execution of COMPLEX C++20 multi-lib + templates + exceptions + RTTI + threads!
    QCHECK(agy::shell_exec_line(sh, "run app_mt_cpp") == 0,
           "LIVE Cortex-M33: app_mt_cpp (libcompute -> libbroker, templates, ARM EHABI throw through SRAM veneer, RTTI, 2 threads!)");
    QCHECK(agy::shell_exec_line(sh, "run app_mt_cpp2") == 0,
           "LIVE Cortex-M33: app_mt_cpp2 (reuses single-copy libbroker & libcompute!)");
    QCHECK(s_loader.stats().shlib_links == 3u, "total 3 single-copy libs (libdsp, libbroker, libcompute)");

    // 5. Live CONCURRENT Cortex-M33 multi-threaded C++20 exception demo!
    QCHECK(agy::shell_exec_line(sh, "demo app_mt_cpp app_mt_cpp2") == 0,
           "LIVE Cortex-M33 CONCURRENT: demo app_mt_cpp + app_mt_cpp2 (concurrent threads + exceptions + Mode B!)");

    QCHECK(agy::shell_exec_line(sh, "run app_work (libwork)") == 0, "app_work, with (libwork) and argc==1 in main()");
    QCHECK(agy::shell_exec_line(sh, "app_work --expect p1 p2 (libwork)") == 0, "app_work --expect p1 p2 (libwork): main() verifies params & stripped libs");
    QCHECK(agy::shell_exec_line(sh, "app_work (libwork)") == 0, "app_work (libwork) shorthand without 'run'");
    QCHECK(agy::shell_exec_line(sh, "run app_work") == 0, "app_work");
    // "[pid name] " in front of each line when several apps run at a time, and only then.
    {
        static agy::lines_check lc;
        auto lines = [&](const char* cmd) {
            lc = agy::lines_check{};
            agy::app_print_set_tap([](const char* s, uint32_t n) { lc.feed(s, n); });
            const int rc = agy::shell_exec_line(sh, cmd);
            agy::app_print_set_tap(nullptr);
            return rc == 0;
        };
        QCHECK(lines("run app_lines") && lc.total() == 0u, "one app alone: its lines are not marked");
        QCHECK(lines("demo app_lines app_lines") && lc.good(2u), "two apps: [pid app_lines] in front of each line");
        QCHECK(lines("spawn -w app_lines app_lines app_lines app_lines") && lc.good(4u), "four apps: the same, and nothing is lost");
        QCHECK(agy::shell_exec_line(sh, "spawn app_prod --forever --seg pr") == 0 && lines("run app_lines") &&
               lc.total() > 0u, "one in front, one in the background: marked");
        QCHECK(agy::shell_exec_line(sh, "kill app_prod") == 0 && agy::shell_exec_line(sh, "wait") == 0 &&
               agy::shell_exec_line(sh, "shm rm pr") == 0 && lines("run app_lines") && lc.total() == 0u, "alone again: not marked");
    }
    QCHECK(s_reports == 0u, "without -p no addresses are printed");
    QCHECK(agy::shell_exec_line(sh, "run -p app_work --expect p1 p2 (libwork)") == 0 && s_reports == 1u, "run -p prints once");
    QCHECK(agy::shell_exec_line(sh, "run -p app_var_big") == 0 && agy::shell_exec_line(sh, "demo -p app_var app_var2") == 0 &&
           agy::shell_exec_line(sh, "spawn -p -w app_var app_var2") == 0 && s_reports == 6u && !s_report_loads,
           "-p with run, demo and spawn: one report for each app");
    QCHECK(s_report_bad == 0u, "the real addresses in the reports hold the bytes of the virtual ones");

    // 5b. Live Lib -> App mutable variables & App RTTI (dynamic_cast + cross-boundary throw/catch)
    QCHECK(agy::shell_exec_line(sh, "run app_var") == 0,
           "LIVE Cortex-M33: app_var (libvar reads & writes mutable App variable via per-ASID VA!)");
    QCHECK(agy::shell_exec_line(sh, "run app_var2") == 0,
           "LIVE Cortex-M33: app_var2 (reuses single-copy libvar with its own App variable)");
    QCHECK(agy::shell_exec_line(sh, "demo app_var app_var2") == 0,
           "LIVE Cortex-M33 CONCURRENT: demo app_var + app_var2 (per-ASID isolation of same VA!)");
    QCHECK(agy::shell_exec_line(sh, "run app_var_big") == 0, "app_var_big: a variable of 3 pages");
    QCHECK(agy::shell_exec_line(sh, "demo app_var app_var_big") == 0, "app_var and app_var_big together");
    QCHECK(agy::shell_exec_line(sh, "run app_var_sec") != 0 &&
           std::strcmp(s_loader.last_symbol(), "app_var") == 0,
           "app_var_sec: a variable inside a section with others is refused");
    // The same app twice: two copies, each with its own variables; both stay for the next time.
    QCHECK(agy::shell_exec_line(sh, "demo app_var app_var") == 0, "app_var twice together");
    QCHECK(agy::shell_exec_line(sh, "demo app_alpha app_alpha") == 0, "app_alpha twice together");
    const auto tw = s_loader.stats();
    QCHECK(agy::shell_exec_line(sh, "run app_alpha") == 0 && agy::shell_exec_line(sh, "demo app_alpha app_alpha") == 0 &&
           agy::shell_exec_line(sh, "run app_alpha") == 0 && s_loader.stats().app_links == tw.app_links,
           "app_alpha alone, twice, alone: nothing linked");
    QCHECK(agy::shell_exec_line(sh, "run app_rtti") == 0,
           "LIVE Cortex-M33: app_rtti (AppBase RTTI: dynamic_cast + throw/catch both directions!)");

    // Three libraries that need each other: variables, classes, exceptions in all directions.
    const auto pr0 = s_loader.stats();
    QCHECK(agy::shell_exec_line(sh, "run app_pair (libpair_c, libpair_a)") == 0, "app_pair, two of three libraries named in ()");
    QCHECK(agy::shell_exec_line(sh, "run app_pair") == 0, "app_pair: three libraries that need each other");
    QCHECK(agy::shell_exec_line(sh, "run app_pair2") == 0, "app_pair2: the same three, with a larger variable of the app");
    QCHECK(agy::shell_exec_line(sh, "demo app_pair app_pair2") == 0, "app_pair and app_pair2 together");
    QCHECK(s_loader.stats().shlib_links == pr0.shlib_links + 6u, "the three libraries: linked once, and once more for the larger variable");

    // Three apps at once on two libraries that are not in the Flash yet: each library is linked once.
    {
        const auto copies = [](const char* lib) { return flash_copies(s_flash, agy::flash_kind::shlib, agy::reloc::kMachineArm, lib); };
        const auto l0     = s_loader.stats();
        QCHECK(copies("libkinds-arm.lib") == 0u && copies("libkinds2-arm.lib") == 0u, "libkinds, libkinds2: not in the Flash yet");
        QCHECK(agy::shell_exec_line(sh, "spawn app_kinds ; app_kinds2 ; app_kinds3") == 0 && s_loader.active_app_count() == 3u,
               "three apps with two libraries are loaded at the same time");
        QCHECK(agy::shell_exec_line(sh, "wait all") == 0, "three apps with two libraries: each has its own values");
        const auto l1 = s_loader.stats();
        QCHECK(l1.shlib_links == l0.shlib_links + 2u && l1.app_links == l0.app_links + 3u &&
               copies("libkinds-arm.lib") == 1u && copies("libkinds2-arm.lib") == 1u, "each of the two libraries is in the Flash once");
        const uint32_t w0 = s_flash.stats().page_programs;
        QCHECK(agy::shell_exec_line(sh, "spawn -w app_kinds ; app_kinds2 ; app_kinds3") == 0 && s_flash.stats().page_programs == w0,
               "the three apps again: nothing is written to the Flash");
        // In another order an app may get another address for its variables, and is linked again. A library never.
        QCHECK(agy::shell_exec_line(sh, "spawn -w app_kinds3 ; app_kinds ; app_kinds2") == 0 &&
               s_loader.stats().shlib_links == l1.shlib_links && copies("libkinds-arm.lib") == 1u && copies("libkinds2-arm.lib") == 1u,
               "the three apps in another order: the libraries are not linked again");
    }

    // Every kind of symbol, both ways: two apps and two libraries, alone and together.
    QCHECK(agy::shell_exec_line(sh, "run app_kinds") == 0 && agy::shell_exec_line(sh, "run app_kinds2 (libkinds, libkinds2)") == 0,
           "app_kinds, app_kinds2: every kind of symbol, app <-> two libraries");
    QCHECK(agy::shell_exec_line(sh, "demo app_kinds app_kinds2") == 0, "the two apps together, with the same two libraries");

    // The same name in two libraries: a warning, and the one in ( ) is used.
    s_warnings   = 0u;
    const int dx = agy::shell_exec_line(sh, "run app_dup");
    QCHECK((dx == 1 || dx == 2) && s_warnings == 1u, "app_dup: two libraries have the name, one warning");
    QCHECK(agy::shell_exec_line(sh, "run app_dup (libdup_a)") == 1 && agy::shell_exec_line(sh, "run app_dup (libdup_b)") == 2 &&
           agy::shell_exec_line(sh, "run app_dup (libdup_a)") == 1, "app_dup: the library in ( ) is used, loaded or not");
    QCHECK(agy::shell_exec_line(sh, "run app_dup_ab (libdup_b)") == 2 && agy::shell_exec_line(sh, "run app_dup_ab (libdup_a)") == 1 &&
           agy::shell_exec_line(sh, "run app_dup_ab (libdup_b, libdup_a)") == 2, "app_dup_ab: needs both, the first in ( ) is used");
    QCHECK(s_warnings == 1u, "no warning when the library is named");
    const int dc = agy::shell_exec_line(sh, "run app_dup_c");
    QCHECK((dc == 1 || dc == 2) && s_warnings == 2u, "libdup_c: the warning for a library that needs another");
    QCHECK(agy::shell_exec_line(sh, "flash-clear") == 0 && agy::shell_exec_line(sh, "run app_dup_c (libdup_b)") == 2 &&
           agy::shell_exec_line(sh, "flash-clear") == 0 && agy::shell_exec_line(sh, "run app_dup_c (libdup_a)") == 1 && s_warnings == 2u,
           "libdup_c: after flash-clear it is linked to the library in ( )");

    // The tables of the loader: 32 libraries (16 of them in a ring), 320 functions, 32 variables; 16 apps.
    QCHECK(agy::shell_exec_line(sh, "run app_many") == 0, "app_many: 32 libraries");
    QCHECK(agy::shell_exec_line(sh, "demo app_many app_many") == 0, "app_many twice together");
    QCHECK(q_crowd(), "16 apps at the same time, or as many as there are page tables for");

    // The standard C++ library (libcxx), one copy for two apps and for libwords.
    const auto cxx0 = s_loader.stats();
    const auto mem0 = agy::global_mem().stats();
    QCHECK(agy::shell_exec_line(sh, "run app_cxx1") == 0, "app_cxx1: vector, string, map, atomic, threads, libwords");
    QCHECK(agy::shell_exec_line(sh, "run app_cxx2") == 0, "app_cxx2: the same library");
    QCHECK(agy::shell_exec_line(sh, "run app_stdcpp") == 0, "app_stdcpp: future, async, thread_local");
    QCHECK(agy::shell_exec_line(sh, "demo app_stdcpp app_cxx1") == 0, "app_stdcpp and app_cxx1 together");
    QCHECK(agy::shell_exec_line(sh, "demo app_cxx1 app_cxx2") == 0, "app_cxx1 and app_cxx2 together");
    QCHECK(agy::shell_exec_line(sh, "demo app_cxx1 app_cxx1") == 0, "app_cxx1 twice together");
    QCHECK(s_loader.stats().shlib_links == cxx0.shlib_links + 2u, "libcxx and libwords linked once");
    QCHECK(agy::global_mem().stats().sram_used_bytes == mem0.sram_used_bytes &&
           agy::global_mem().stats().ext_used_bytes == mem0.ext_used_bytes, "C++ apps give all memory back");

    // 5c. Live `spawn`, `wait`, `kill`, `ps`, `shm` + Direct Shared RAM & Virtual `tlb_shm` IPC!
    {
        const auto mem_ipc0 = agy::global_mem().stats();
        // Background spawn + wait: real producer & consumer communicating over Direct Shared RAM!
        QCHECK(agy::shell_exec_line(sh, "spawn app_prod --count 32 ; app_cons --count 32 --unlink") == 0,
               "LIVE QEMU: background spawn app_prod + app_cons");
        QCHECK(agy::shell_exec_line(sh, "ps") == 0, "LIVE QEMU: ps shows running/done jobs");
        QCHECK(agy::shell_exec_line(sh, "wait") == 0,
               "LIVE QEMU: wait collects app_prod + app_cons with 0 checksum errors");
        QCHECK(agy::shm::region_info().seg_count == 0u,
               "app_cons --unlink reclaimed Direct SHM segment");

        // Synchronous `spawn -w` with custom segment name
        QCHECK(agy::shell_exec_line(sh, "spawn -w app_prod --count 48 --seg ring2 ; app_cons --count 48 --seg ring2 --unlink") == 0,
               "LIVE QEMU: spawn -w app_prod + app_cons IPC (48 msgs)");

        // The first example of agy-spawn.md, three times: the ring of the last run must not disturb the next one.
        bool again = true;
        for (int i = 0; i < 3; ++i) again = agy::shell_exec_line(sh, "spawn -w app_prod app_cons") == 0 && again;
        QCHECK(again, "spawn -w app_prod app_cons, three times without --unlink");
        QCHECK(agy::shell_exec_line(sh, "spawn -w app_cons app_prod") == 0, "the consumer first, on the ring of the last run");
        QCHECK(agy::shell_exec_line(sh, "shm rm ipc_ring") == 0 && agy::shm::region_info().seg_count == 0u,
               "the ring has no user left: shm rm frees it");

        // A name that is removed while an app has the segment open.
        QCHECK(agy::shell_exec_line(sh, "spawn app_prod --forever --seg held") == 0, "spawn app_prod --forever --seg held");
        agy_sleep_ms(25u);
        agy::shm::seg_info held{};
        QCHECK(agy::shm::stat("held", held) && held.ref_count == 1u, "the app has 'held' open");
        QCHECK(agy::shell_exec_line(sh, "shm rm held") == 0 && agy::shm::region_info().used_bytes >= held.size,
               "shm rm: the memory stays while the app uses it");
        auto* const other = static_cast<uint8_t*>(agy_shm_open("other", 512u, AGY_SHM_CREAT));
        QCHECK(other && (reinterpret_cast<uintptr_t>(other) >= held.addr + held.size ||
                         reinterpret_cast<uintptr_t>(other) + 512u <= held.addr), "a new segment gets other memory");
        QCHECK(agy_shm_close("other") == 0 && agy_shm_unlink("other") == 0, "close and remove 'other'");
        QCHECK(agy::shell_exec_line(sh, "kill app_prod") == 0 && agy::shell_exec_line(sh, "wait") == 0 &&
               agy::shm::region_info().seg_count == 0u, "the app ends: now 'held' is free");

        // Cooperative `kill` + `agy_should_stop()` on `--forever` producer
        QCHECK(agy::shell_exec_line(sh, "spawn app_prod --forever --seg live_r") == 0,
               "LIVE QEMU: spawn background --forever app_prod");
        agy_sleep_ms(25u);
        QCHECK(agy::shell_exec_line(sh, "ps") == 0, "LIVE QEMU: ps lists running --forever job");
        QCHECK(agy::shell_exec_line(sh, "shm") == 0, "LIVE QEMU: shm lists live_r segment");
        QCHECK(agy::shell_exec_line(sh, "kill app_prod") == 0,
               "LIVE QEMU: kill app_prod signals agy_should_stop()");
        QCHECK(agy::shell_exec_line(sh, "wait") == 0,
               "LIVE QEMU: killed app_prod exited cleanly");
        QCHECK(agy::shell_exec_line(sh, "shm rm live_r") == 0 && agy::shm::region_info().seg_count == 0u,
               "LIVE QEMU: shm rm live_r frees segment");

        // Shorthand `spawn -w` with parenthesized shared libraries
        QCHECK(agy::shell_exec_line(sh, "spawn -w app_alpha (libdsp) app_beta (libdsp)") == 0,
               "LIVE QEMU: spawn -w shorthand with (libdsp) runs both concurrently");

        // Virtual `tlb_shm` (1 MB demand-paged SHM) check + `shm rm`
        auto* vp = static_cast<uint32_t*>(tlb_shm_open("q_vseg", 4096u, TLB_SHM_CREAT));
        QCHECK(vp != nullptr, "LIVE QEMU: tlb_shm_open allocates 4 KB virtual SHM segment");
        if (vp) {
            vp[0] = 0xCAFEBABEu;
            QCHECK(vp[0] == 0xCAFEBABEu, "LIVE QEMU: virtual tlb_shm read/write verified");
            QCHECK(tlb_shm_close("q_vseg") == TLB_OK, "tlb_shm_close succeeds");
            QCHECK(agy::shell_exec_line(sh, "shm") == 0, "shm displays virtual tlb_shm segment");
            QCHECK(agy::shell_exec_line(sh, "shm rm q_vseg") == 0, "shm rm unlinks virtual tlb_shm");
        }
        QCHECK(agy::shell_exec_line(sh, "shm clear") == 0, "shm clear");
        QCHECK(agy::global_mem().stats().sram_used_bytes == mem_ipc0.sram_used_bytes &&
               agy::global_mem().stats().ext_used_bytes == mem_ipc0.ext_used_bytes,
               "spawn + IPC SHM tests leak 0 bytes of SRAM/PSRAM");
    }

    // 6. Live shell symdb, libs, mem, real FAT32 rm (<name>, *.elf, *), and flash-clear!
    QCHECK(agy::shell_exec_line(sh, "symdb status") == 0, "shell: symdb status");
    QCHECK(agy::shell_exec_line(sh, "symdb find app_entry") == 0, "shell: symdb find app_entry (all .elf apps)");
    QCHECK(agy::shell_exec_line(sh, "symdb compact") == 0, "shell: symdb compact (A->B flip on real FAT32)");
    QCHECK(s_symdb.stats().active_base == 'B' && s_symdb.stats().lookups > 0u && s_symdb.stats().hits > 0u,
           "sym_db served live loader fallback lookups and compacted A -> B");
    // Exercise paged dump with an automated 'q' after first 30-line page!
    sh.read_char = [](void*) noexcept -> int { return 'q'; };
    QCHECK(agy::shell_exec_line(sh, "symdb dump") == 0, "shell: symdb dump (30-line pager + quit)");
    sh.read_char = nullptr;
    QCHECK(agy::shell_exec_line(sh, "libs") == 0, "shell: libs");
    QCHECK(agy::shell_exec_line(sh, "mem")  == 0, "shell: mem");
    QCHECK(agy::shell_exec_line(sh, "rm app_gamma-arm.elf") == 0, "shell: real FAT32 rm app_gamma-arm.elf");
    QCHECK(agy::shell_exec_line(sh, "rm *.elf") == 0, "shell: real FAT32 rm *.elf");
    QCHECK(agy::shell_exec_line(sh, "rm *") == 0, "shell: real FAT32 rm * (clears remaining .lib files)");
    QCHECK(agy::shell_exec_line(sh, "flash-clear") == 0, "shell: flash-clear formats NOR store & resets cache");

    uint32_t left = 0u;
    while (left < sizeof(s_main_thr_stack) && s_main_thr_stack[left] == 0xA5u) ++left;
    QCHECK(left >= 2048u, "main stack: 2 KB or more never used");
    std::printf("\n============================================================\n");
    std::printf("  main stack: %lu bytes never used\n", static_cast<unsigned long>(left));
    std::printf("  QEMU ARM Cortex-M33 Live Suite (%s): %d passed, %d failed\n",
                AGY_QEMU_PSRAM ? "8 MB PSRAM" : "SRAM-only", g_qpass, g_qfail);
    std::printf("============================================================\n");
    qemu_exit(g_qfail == 0 ? 0 : 1);
    return nullptr;
}

} // namespace

extern "C" void qemu_main(void) {
    uart_init();

    // Set PendSV to lowest priority (0xFF), SysTick to 0x80 (1 ms @ 25 MHz mps2-an505)
    reg32(kScbShpr3) = (0x80u << 24) | (0xFFu << 16);
    reg32(kSystRvr)  = 25000u - 1u;
    reg32(kSystCvr)  = 0u;
    reg32(kSystCsr)  = 0x7u; // ENABLE | TICKINT | CLKSOURCE

    // Spawn main test runner as Thread 0 on PSP and launch PendSV scheduler!
    std::memset(s_main_thr_stack, 0xA5, sizeof(s_main_thr_stack));
    alloc_thread(qemu_test_thread, nullptr, s_main_thr_stack, sizeof(s_main_thr_stack), false, nullptr);
    s_sched_on = true;
    __asm__ volatile("msr psp, %0" :: "r"(0u) : "memory");
    trigger_pendsv();
    __asm__ volatile("cpsie i" ::: "memory");
    for (;;) { __asm__ volatile("wfi"); }
}
