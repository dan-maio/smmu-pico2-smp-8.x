/*
 * rp2350_uos_smp.cpp - One-call RP2350 + µOS++ IIIe SMP port for tlb_smmu.
 *
 * Provides:
 *   - Early RP2350 bring-up (clocks 150/250 MHz, UART0, board LED, DWT, PSRAM
 *     GP47 with 250 MHz QMI M1 timing, µOS++ free-store init)
 *   - Hardware SIO spinlock 31 for tlb_port_lock/unlock
 *   - Automatic per-thread tlb_space_t lookup via
 *     os::rtos::scheduler::current_thread_[cpu] (zero context-switch hook!)
 *   - Fault chaining from tlb_fault_m33.S to Core-0-safe fault_report()
 *   - One-call tlb_uos_smp_init() supporting PSRAM or 1 GB microSD swap
 *     (and optional automatic L2 page-table pool placement in PSRAM!)
 */

#include <cmsis_device.h>

#include <cmsis-plus/rtos/os.h>
#include <cmsis-plus/estd/memory_resource>

#include <bsp/clocks.hpp>
#include <bsp/led.hpp>
#include <bsp/multicore.hpp>
#include <bsp/psram.hpp>
#include <bsp/rp2350.hpp>
#include <bsp/uart.hpp>

extern "C"
{
  void     port_smp_secondary_start (void);
  uint32_t port_core1_stack_top (void);
  void     port_smp_core0_ipi_enable (void);
}

#include <tlb_smmu/port.h>
#include <tlb_smmu/uos_smp.h>
#include "../tlb_internal.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#if !defined(PICO2_SYS_CLK_KHZ)
#define PICO2_SYS_CLK_KHZ 250000
#endif

namespace
{
  using rp2350::reg;

  constexpr uint32_t kSioCpuid       = 0xD0000000u;
  constexpr uint32_t kSioSpinlock31  = 0xD0000100u + 31u * 4u;
  constexpr uint32_t kSioSpinlock30  = 0xD0000100u + 30u * 4u; /* the SD card */
  constexpr uint32_t kQmiM1Timing    = 0x400D0020u;
  constexpr uint32_t kPsramCached    = 0x11000000u;
  constexpr uint32_t kPsramUncached  = 0x15000000u;
  constexpr uint32_t kPsramSize      = 8u << 20;
  constexpr uint32_t kPsramL2Offset  = 0u;        /* first 512 KB for L2 pool */
  constexpr uint32_t kPsramL2Tables  = 256u;      /* 256 x 2 KB = 512 KB = 256 MB! */
  /* The PSRAM swap tier: from TLB_PSRAM_SWAP_OFF (the OS's build sets it
   * after its library data windows: 1.5 MB) to the end of the 8 MB. */
#ifndef TLB_PSRAM_SWAP_OFF
#define TLB_PSRAM_SWAP_OFF (1u << 20)
#endif
  constexpr uint32_t kPsramSwapOff   = TLB_PSRAM_SWAP_OFF;
  constexpr uint32_t kPsramSwapBytes = (8u << 20) - kPsramSwapOff;
  static_assert (kPsramSwapOff >= (1u << 20) && kPsramSwapOff % 4096u == 0u
                     && kPsramSwapBytes >= (1u << 20),
                 "TLB_PSRAM_SWAP_OFF: 4 KB aligned, from 1 MB, leaving at least 1 MB of swap");

  /* Threads bound to a private address space (every thread of every
   * process): the OS's build sets TLB_MAX_THREAD_BINDS, else 16. Searched
   * linearly at every trap. */
#ifndef TLB_MAX_THREAD_BINDS
#define TLB_MAX_THREAD_BINDS 16u
#endif
  constexpr unsigned kMaxThreadBinds = TLB_MAX_THREAD_BINDS;

  struct thread_bind_t
  {
    void*        thread;
    tlb_space_t* space;
  };

  thread_bind_t g_binds[kMaxThreadBinds];
  bool          g_psram_ok    = false;
  bool          g_semi_enable = true;

  uint8_t       s_idle1_stack[2048] __attribute__ ((aligned (8)));
  volatile bool g_core1_launched = false;
  volatile bool g_core1_mpu_req  = false;
  volatile bool g_core1_mpu_done = false;

  /* 32 KB swap bitmap in SRAM: supports up to 262,144 x 4 KB = 1 GB swap! */
  uint32_t g_swap_bitmap[TLB_MAX_SWAP_SLOTS / 32u];
  uint32_t g_swap_bitmap_words = sizeof (g_swap_bitmap) / sizeof (g_swap_bitmap[0]);
  uint32_t
  swap_bitmap_reserve (uint32_t slots)
  {
    if (slots > TLB_MAX_SWAP_SLOTS)
      slots = TLB_MAX_SWAP_SLOTS;
    g_swap_bitmap_words = (slots + 31u) / 32u;
    return 0u;
  }
#ifndef TLB_SRAM_L2_TABLES
#define TLB_SRAM_L2_TABLES 32u
#endif
#ifndef VRAM_WINDOW_MB
#define VRAM_WINDOW_MB TLB_SRAM_L2_TABLES
#endif
  tlb_l2_table_t g_l2_sram[TLB_SRAM_L2_TABLES] __attribute__ ((aligned (4)));

  tlb_backend_t       g_swap_be;
  tlb_backend_t       g_fast_be;
  tlb_backend_t       g_slow_be;
  tlb_mem_be_ctx_t    g_psram_ctx;
  tlb_sd_be_ctx_t     g_sd_ctx;
  tlb_tiered_be_ctx_t g_tiered_ctx;
  bool                g_tiered_active = false;
  uint32_t            g_psram_hz      = 0u;

  /* Hybrid µOS++ pmr::memory_resource (Linux glibc MMAP_THRESHOLD style):
   *   bytes < threshold  -> fast SRAM free store (safe for RTOS stacks/DMA)
   *   bytes >= threshold -> tlb_vmalloc_global() in 256 MB VRAM (+ guard page)
   */
  class tlb_hybrid_memory_resource final : public os::estd::pmr::memory_resource
  {
  public:
    void
    configure (os::estd::pmr::memory_resource* sram_res, std::size_t threshold)
    {
      sram_      = sram_res;
      threshold_ = threshold;
    }

  protected:
    void*
    do_allocate (std::size_t bytes, std::size_t alignment) override
    {
      if (tlb_g.ready && threshold_ > 0u && bytes >= threshold_)
        return tlb_vmalloc_global (bytes);
      return sram_ ? sram_->allocate (bytes, alignment) : nullptr;
    }

    void
    do_deallocate (void* addr, std::size_t bytes,
                   std::size_t alignment) noexcept override
    {
      if (tlb_g.ready && addr != nullptr
          && tlb_in_window (
              static_cast<uint32_t> (reinterpret_cast<uintptr_t> (addr))))
        {
          tlb_vfree (addr);
          return;
        }
      if (sram_)
        sram_->deallocate (addr, bytes, alignment);
    }

  private:
    os::estd::pmr::memory_resource* sram_      = nullptr;
    std::size_t                     threshold_ = 0u;
  };

  tlb_hybrid_memory_resource      g_hybrid_res;
  os::estd::pmr::memory_resource* g_orig_sram_res    = nullptr;
  bool                            g_hybrid_installed = false;

  bool
  debugger (void)
  {
    return (reg (0xE000EDF0u) & 1u) != 0u;
  }

  void
  semi_write0 (const char* s)
  {
    if (!g_semi_enable || !debugger ())
      return;
    register unsigned    r0 __asm__ ("r0") = 0x04u;
    register const char* r1 __asm__ ("r1") = s;
    __asm__ volatile ("bkpt 0xAB" : "+r"(r0) : "r"(r1) : "memory");
  }

  bool
  psram_verify_uncached (void)
  {
    volatile uint32_t* lo = reinterpret_cast<volatile uint32_t*> (kPsramUncached);
    volatile uint32_t* hi = reinterpret_cast<volatile uint32_t*> (
        kPsramUncached + kPsramSize - 4u);
    *lo = 0xA55A1234u;
    *hi = 0x5AA5FEDCu;
    __asm__ volatile ("dmb sy" ::: "memory");
    return (*lo == 0xA55A1234u) && (*hi == 0x5AA5FEDCu);
  }

  /* Thorough multi-region 4 KB DMA burst + pattern stress check for QMI M1. */
  /* The 8 KB the PSRAM test copies through (16-byte aligned). It is only
   * used while PSRAM is tuned at boot, so it borrows memory that is free
   * then, instead of keeping 8 KB of SRAM for it: the ARM root's heap area
   * (tuned in a constructor, before the free store exists), the RISC-V
   * root's TLB frames (tuned in tlb_uos_smp_init, before tlb_init). */
  uint32_t* g_psram_scratch;

  bool
  psram_stress_dma (uint32_t pages)
  {
    uint32_t* const s_w = g_psram_scratch;        /* 4 KB written */
    uint32_t* const s_r = g_psram_scratch + 1024; /* 4 KB read back */
    static const uint32_t kOffs[4]
        = { 0x000E0000u, 0x00100000u, 0x00400000u, 0x007E0000u };

    for (uint32_t p = 0u; p < pages; ++p)
      {
        uint32_t base = kPsramUncached + kOffs[p & 3u] + ((p >> 2) << 12);
        uint32_t seed = 0x9E3779B9u ^ (p * 0x45D9F3Bu);
        for (uint32_t i = 0u; i < 1024u; ++i)
          {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            uint32_t v = (i < 4u)
                             ? ((i == 0u) ? 0x00000000u
                                : (i == 1u) ? 0xFFFFFFFFu
                                : (i == 2u) ? 0xA55A5AA5u
                                            : 0x5AA5A55Au)
                             : (seed ^ (1u << (i & 31u)));
            s_w[i] = v;
            s_r[i] = 0u;
          }
        tlb_mem_copy_fast (reinterpret_cast<void*> (base), s_w, 4096u);
        tlb_mem_copy_fast (s_r, reinterpret_cast<const void*> (base), 4096u);
        for (uint32_t i = 0u; i < 1024u; ++i)
          if (s_r[i] != s_w[i])
            return false;
      }
    return psram_verify_uncached ();
  }

  bool
  psram_tune_qmi (uint32_t khz)
  {
    uint32_t min_des = (50u * khz + 999999u) / 1000000u;
    if (min_des < 6u)
      min_des = 6u;
    if (min_des > 31u)
      min_des = 31u;
    /* APS6404 tCEM <= 8 us; MAX_SELECT is in units of 64 clk_sys cycles. */
    uint32_t max_sel = (7u * khz) / 64000u;
    if (max_sel < 14u)
      max_sel = 14u;
    if (max_sel > 31u)
      max_sel = 31u;

    /* Try fastest -> safest dividers within APS6404L 133 MHz rating:
     *   250 MHz: div=2 (125 MHz) -> div=3 (83.33 MHz) -> div=4 (62.5 MHz). */
    const uint32_t divs[3] = { 2u, 3u, 4u };
    for (unsigned di = 0u; di < 3u; ++di)
      {
        uint32_t div = divs[di];
        if (khz / div > 133000u)
          continue;
        uint32_t best_first = 0u;
        uint32_t best_len   = 0u;
        uint32_t cur_first  = 0u;
        uint32_t cur_len    = 0u;
        for (uint32_t rx = 0u; rx <= 5u; ++rx)
          {
            reg (kQmiM1Timing) = (1u << 30) | (0x2u << 28) | (3u << 23)
                                 | (max_sel << 17) | (min_des << 12)
                                 | (rx << 8) | (div & 0xFFu);
            __asm__ volatile ("dsb sy\n\tisb" ::: "memory");
            if (psram_stress_dma (4u))
              {
                if (cur_len == 0u)
                  cur_first = rx;
                cur_len++;
                if (cur_len > best_len)
                  {
                    best_first = cur_first;
                    best_len   = cur_len;
                  }
              }
            else
              {
                cur_len = 0u;
              }
          }
        if (best_len > 0u)
          {
            uint32_t rx = best_first + (best_len >> 1);
            reg (kQmiM1Timing) = (1u << 30) | (0x2u << 28) | (3u << 23)
                                 | (max_sel << 17) | (min_des << 12)
                                 | (rx << 8) | (div & 0xFFu);
            __asm__ volatile ("dsb sy\n\tisb" ::: "memory");
            /* Full 64 KB (16 x 4 KB DMA) confirmation before accepting! */
            if (psram_stress_dma (16u))
              {
                g_psram_hz = (khz * 1000u) / div;
                return true;
              }
          }
      }
    g_psram_hz = 0u;
    return false;
  }
} // namespace

/* Symbols referenced by micro-os-plus-iii-cortexm/src/rtos/os-core-rp2350.cpp */
extern "C"
{
  volatile void*         g_sw_old      = nullptr;
  volatile void*         g_sw_new      = nullptr;
  volatile void*         g_sw_outsp    = nullptr;
  const char*            g_sw_old_name = "none";
  const char*            g_sw_new_name = "none";
  volatile unsigned long g_sw_count    = 0;
  const char*            g_sw_hist[8]  = { 0 };
  volatile unsigned      g_boot_stage  = 0;

  void g_boot_mark (unsigned s) { g_boot_stage = s; }

  void os_startup_initialize_free_store (void* heap_address,
                                         unsigned int heap_size_bytes);
  extern char _Heap_Begin;
  extern char _Heap_Limit;

  /* Optional linker-script VRAM sections (weak: 0 if script omits VRAM). */
  extern char __vram_bss_start__[]  __attribute__ ((weak));
  extern char __vram_bss_end__[]    __attribute__ ((weak));
  extern char __vram_data_start__[] __attribute__ ((weak));
  extern char __vram_data_end__[]   __attribute__ ((weak));
  extern char __vram_data_load__[]  __attribute__ ((weak));
}

namespace os
{
  namespace rtos
  {
    namespace scheduler
    {
      extern thread* os_idle_thread_core[OS_NCPU];
    }
    namespace port
    {
      volatile void* os_dbg_last_frame = nullptr;
    }
  }
}

extern "C"
{
  volatile bool     g_core1_faulted = false;
  char              g_core1_fault_buf[256];
  volatile uint32_t g_core1_fault_sp;
  volatile uint32_t g_core1_fault_stack[32];
  char              g_panic_msg[256];

  void
  core_enable_dwt (void)
  {
    reg (0xE000EDFCu) |= 1u << 24;
    reg (0xE0001004u) = 0u;
    reg (0xE0001000u) |= 1u;
  }

  uint32_t
  app_cycles (void)
  {
    return reg (0xE0001004u);
  }

  uint32_t
  app_cpu_hz (void)
  {
    return PICO2_SYS_CLK_KHZ * 1000u;
  }

  uint32_t
  tlb_uos_core_cycles (void)
  {
    return reg (0xE0001004u);
  }

  bool
  tlb_uos_psram_ok (void)
  {
    return g_psram_ok;
  }

  uint32_t
  tlb_uos_psram_hz (void)
  {
    return g_psram_hz;
  }

  bool
  tlb_uos_tiered_stats (tlb_tiered_stats_t* out)
  {
    if (!g_tiered_active)
      return false;
    if (out)
      {
        uint32_t s = tlb_port_lock ();
        *out       = g_tiered_ctx.stats;
        tlb_port_unlock (s);
      }
    return true;
  }

  void
  tlb_uos_set_semihosting (bool enable)
  {
    g_semi_enable = enable;
  }

  void
  aprintf (const char* fmt, ...)
  {
    char    buf[256];
    va_list ap;
    va_start (ap, fmt);
    vsnprintf (buf, sizeof buf, fmt, ap);
    va_end (ap);
    uart::write (buf);
    if (rp2350::cpu_id () == 0u)
      semi_write0 (buf);
  }

  [[noreturn]] void
  app_exit (int code)
  {
    uart::flush ();
    if (debugger ())
      {
        register unsigned r0 __asm__ ("r0") = 0x18u;
        register unsigned r1 __asm__ ("r1") = code == 0 ? 0x20026u : 0x20023u;
        __asm__ volatile ("bkpt 0xAB" : : "r"(r0), "r"(r1) : "memory");
      }
    for (;;)
      __asm__ volatile ("wfi");
  }

  __attribute__ ((constructor (101))) static void
  tlb_rp2350_early_init (void)
  {
    clocks::init ();
    uart::init ();
    led::init ();
    core_enable_dwt ();

    /* Standard Pico 2 (RP2350A) has no PSRAM: skip QMI/PSRAM bring-up and
     * use the SRAM L2 page-table pool instead. */
#if defined(PICO2_NO_PSRAM)
    g_psram_ok      = false;
    g_psram_hz      = 0u;
    g_psram_scratch = nullptr;
#else
    /* This is the first constructor (.init_array), and the free store is
     * set up only below (this platform's startup does not do it; µOS++'s
     * default resource is still its null one): the heap area is unused. */
    g_psram_scratch = reinterpret_cast<uint32_t*> (
        (reinterpret_cast<uintptr_t> (&_Heap_Begin) + 15u) & ~uintptr_t (15u));
    bool ok = psram::init ();
    if (ok)
      ok = psram_tune_qmi (PICO2_SYS_CLK_KHZ);
    g_psram_ok = ok;
    g_psram_scratch = nullptr; /* the heap area becomes the free store */
#endif

    os_startup_initialize_free_store (
        &_Heap_Begin,
        static_cast<unsigned int> (&_Heap_Limit - &_Heap_Begin));
  }

  /* =========================================================================
   * tlb_smmu port hooks (SIO spinlock 31 + per-thread µOS++ space lookup)
   * ========================================================================= */

  unsigned
  tlb_port_cpu_id (void)
  {
    return reg (kSioCpuid) & 1u;
  }

  uint32_t
  tlb_port_lock (void)
  {
    uint32_t pm;
    __asm__ volatile ("mrs %0, primask\n\tcpsid i" : "=r"(pm)::"memory");
    while (reg (kSioSpinlock31) == 0u)
      {
      }
    __asm__ volatile ("dmb" ::: "memory");
    return pm;
  }

  void
  tlb_port_unlock (uint32_t saved)
  {
    __asm__ volatile ("dmb" ::: "memory");
    reg (kSioSpinlock31) = 1u;
    __asm__ volatile ("msr primask, %0" ::"r"(saved) : "memory");
  }

  static volatile uint32_t s_sd_owner; /* 1 + the core that holds the card's lock; 0: none */
  volatile uint32_t        tlb_sd_reset_req;

  uint32_t
  tlb_port_sd_lock (void)
  {
    uint32_t primask;
    __asm__ volatile ("mrs %0, primask\n\tcpsid i" : "=r"(primask) :: "memory");
    while (reg (kSioSpinlock30) == 0u)
      {
      }
    __asm__ volatile ("dmb" ::: "memory");
    s_sd_owner = tlb_port_cpu_id () + 1u;
    return primask;
  }

  bool
  tlb_port_sd_held (void)
  {
    return s_sd_owner == tlb_port_cpu_id () + 1u;
  }

  void
  tlb_port_sd_recover (void)
  {
    s_sd_owner       = 0u;
    tlb_sd_reset_req = 1u;
    __asm__ volatile ("dmb" ::: "memory");
    reg (kSioSpinlock30) = 1u;
    __asm__ volatile ("cpsie i" ::: "memory"); /* where the trap returns too */
  }

  void
  tlb_port_sd_unlock (uint32_t saved)
  {
    s_sd_owner = 0u;
    __asm__ volatile ("dmb" ::: "memory");
    reg (kSioSpinlock30) = 1u;
    __asm__ volatile ("msr primask, %0" ::"r"(saved) : "memory");
  }

  tlb_space_t*
  tlb_port_current_space (void)
  {
    /* Interrupts off for the reads: preempted between them, the thread could
     * go on on the other core and get that core's thread (and space). */
    uint32_t s;
    __asm__ volatile ("mrs %0, primask\n\tcpsid i" : "=r"(s)::"memory");
    const unsigned     cpu    = tlb_port_cpu_id ();
    void* const        th     = os::rtos::scheduler::current_thread_[cpu];
    tlb_space_t* const active = tlb_g.active[cpu];
    __asm__ volatile ("msr primask, %0" ::"r"(s) : "memory");
    if (th != nullptr)
      {
        for (unsigned i = 0u; i < kMaxThreadBinds; ++i)
          if (g_binds[i].thread == th)
            return g_binds[i].space;
      }
    return active;
  }

  [[noreturn]] void
  tlb_port_panic (const tlb_fault_info_t* info, const char* msg)
  {
    unsigned cpu = tlb_port_cpu_id ();
    char     buf[256];
    std::snprintf (buf, sizeof buf,
                   "\n!! tlb_smmu panic (core %u, asid %u): %s\n"
                   "   va=0x%08lx pc=0x%08lx insn=0x%08lx wr=%u reason=%u\n",
                   cpu, info ? (unsigned)info->asid : 0u, msg ? msg : "",
                   info ? (unsigned long)info->va : 0ul,
                   info ? (unsigned long)info->pc : 0ul,
                   info ? (unsigned long)info->insn : 0ul,
                   info ? (unsigned)info->write : 0u,
                   info ? (unsigned)info->reason : 0u);
    std::snprintf (g_panic_msg, sizeof g_panic_msg, "%.*s",
                   static_cast<int> (sizeof g_panic_msg - 1u), buf);
    uart::write (buf);
    if (cpu == 0u)
      {
        semi_write0 (buf);
        aprintf ("RESULT: FAIL\n");
        app_exit (1);
      }
    for (unsigned i = 0u; i < sizeof (g_core1_fault_buf) - 1u && buf[i]; ++i)
      g_core1_fault_buf[i] = buf[i];
    __asm__ volatile ("dmb" ::: "memory");
    g_core1_faulted = true;
    for (;;)
      __asm__ volatile ("wfi");
  }

  void
  tlb_uos_flush_core1_fault (void)
  {
    if (g_core1_faulted)
      {
        aprintf ("%sRESULT: FAIL\n", g_core1_fault_buf);
        app_exit (1);
      }
  }

  /* =========================================================================
   * One-call µOS++ IIIe SMP initialization & per-thread space binding
   * ========================================================================= */

  int
  tlb_uos_smp_init (const tlb_uos_cfg_t* cfg, tlb_sd_info_t* sd_out)
  {
    if (!cfg || !cfg->frames || cfg->nframes == 0u)
      return TLB_E_INVAL;

    std::memset (g_binds, 0, sizeof (g_binds));

    tlb_config_t tc;
    std::memset (&tc, 0, sizeof (tc));
    tc.window_base = cfg->window_base ? cfg->window_base : 0x60000000u;
    tc.window_size = cfg->window_size ? cfg->window_size
                                      : (VRAM_WINDOW_MB * 1024u * 1024u);
    tc.mpu_region  = 0u;
    tc.shared_base = 0x20000000u;
    tc.shared_size = 0x82000u;
    tc.frames      = cfg->frames;
    tc.nframes     = cfg->nframes;

    if (cfg->l2_pool != nullptr && cfg->nl2_tables > 0u)
      {
        tc.l2_pool    = cfg->l2_pool;
        tc.nl2_tables = cfg->nl2_tables;
      }
#if defined(PICO2_NO_PSRAM)
    else
      {
        /* No external PSRAM on standard Pico 2: keep the L2 page tables in
         * SRAM (TLB_SRAM_L2_TABLES x 2 KB); the window is 1 MB per table. */
        tc.l2_pool    = g_l2_sram;
        tc.nl2_tables = TLB_SRAM_L2_TABLES;
      }
#else
    else
      {
        if (!g_psram_ok)
          return TLB_E_NOMEM;
        /* Place 256 x 2 KB L2 page tables in cached PSRAM (0x11000000) ->
         * covers full 256 MB virtual space with 0 bytes of SRAM L2 overhead! */
        tc.l2_pool    = reinterpret_cast<tlb_l2_table_t*> (
            kPsramCached + kPsramL2Offset);
        tc.nl2_tables = cfg->nl2_tables ? cfg->nl2_tables : kPsramL2Tables;
      }
#endif

    if (cfg->swap_kind == TLB_SWAP_PSRAM)
      {
        if (!g_psram_ok)
          return TLB_E_IO;
        uint32_t bytes = cfg->max_swap_bytes ? cfg->max_swap_bytes
                                             : kPsramSwapBytes;
        if (bytes > kPsramSwapBytes)
          bytes = kPsramSwapBytes;
        const uint32_t bm = swap_bitmap_reserve (kPsramSwapBytes >> TLB_PAGE_SHIFT);
        if (bytes > kPsramSwapBytes - bm)
          bytes = kPsramSwapBytes - bm;
        tlb_backend_memory_init (
            &g_swap_be, &g_psram_ctx,
            reinterpret_cast<void*> (kPsramUncached + kPsramSwapOff), bytes,
            false);
        tc.swap              = &g_swap_be;
        tc.swap_bitmap       = g_swap_bitmap;
        tc.swap_bitmap_words = g_swap_bitmap_words;
      }
    else if (cfg->swap_kind == TLB_SWAP_SDCARD)
      {
        tlb_sd_info_t sd;
        int           rc = tlb_sd_init (&sd, cfg->max_swap_bytes);
        if (rc != 0)
          {
            aprintf ("  [sd] tlb_sd_init failed (rc=%d): no SD swap\n", rc);
            if (sd_out)
              *sd_out = sd;
          }
        else
          {
            if (cfg->clean_sd_swap && sd.ready)
              {
                rc = tlb_sd_clean_swap (&sd);
                if (rc != 0)
                  return TLB_E_IO;
              }
            if (sd.ready)
              {
                /* Reserve top 256 KB of Partition 2 for persistent SMMU/mmap demos. */
                uint32_t swap_sz = (sd.swap_bytes > (512u << 10))
                                       ? (sd.swap_bytes - (256u << 10))
                                       : sd.swap_bytes;
                tlb_backend_sdcard_init (&g_swap_be, &g_sd_ctx, sd.swap_lba,
                                         swap_sz, 0u);
                tc.swap              = &g_swap_be;
                tc.swap_bitmap       = g_swap_bitmap;
                tc.swap_bitmap_words = sizeof (g_swap_bitmap) / sizeof (g_swap_bitmap[0]);
              }
            if (sd_out)
              *sd_out = sd;
          }
      }
    else if (cfg->swap_kind == TLB_SWAP_TIERED)
      {
        tlb_sd_info_t sd;
        int           rc = tlb_sd_init (&sd, cfg->max_swap_bytes);
        if (rc != 0)
          {
            aprintf ("  [sd] tlb_sd_init failed (rc=%d): no SD swap\n", rc);
            if (sd_out)
              *sd_out = sd;
          }
        else
          {
            if (cfg->clean_sd_swap && sd.ready)
              {
                rc = tlb_sd_clean_swap (&sd);
                if (rc != 0)
                  return TLB_E_IO;
              }
            if (sd.ready)
              {
                /* Reserve top 256 KB of Partition 2 for persistent SMMU/mmap demos. */
                uint32_t swap_sz = (sd.swap_bytes > (512u << 10))
                                       ? (sd.swap_bytes - (256u << 10))
                                       : sd.swap_bytes;
                tlb_backend_sdcard_init (&g_slow_be, &g_sd_ctx, sd.swap_lba,
                                         swap_sz, 0u);
                if (g_psram_ok)
                  {
                    tlb_backend_memory_init (
                        &g_fast_be, &g_psram_ctx,
                        reinterpret_cast<void*> (kPsramUncached + kPsramSwapOff),
                        kPsramSwapBytes, false);
                    tlb_backend_tiered_init (&g_swap_be, &g_tiered_ctx, &g_fast_be,
                                             &g_slow_be);
                    tc.fast_swap_slots = g_tiered_ctx.fast_size >> TLB_PAGE_SHIFT;
                    g_tiered_active    = true;
                  }
                else
                  {
                    g_swap_be       = g_slow_be;
                    g_tiered_active = false;
                  }
                tc.swap              = &g_swap_be;
                tc.swap_bitmap       = g_swap_bitmap;
                tc.swap_bitmap_words = sizeof (g_swap_bitmap) / sizeof (g_swap_bitmap[0]);
              }
            if (sd_out)
              *sd_out = sd;
          }
      }

    int rc = tlb_init (&tc);
    if (rc != TLB_OK)
      return rc;
    rc = tlb_mpu_install ();
    if (rc != TLB_OK)
      return rc;

    /* If Core 1 is already active, install Core 1's MPU + DWT right now so
     * unpinned SMP threads can immediately run on EITHER core! */
    if (g_core1_launched && !g_core1_mpu_done)
      {
        g_core1_mpu_req = true;
        __asm__ volatile ("dsb sy\n\tsev" ::: "memory");
        uint32_t t0 = app_cycles ();
        uint32_t lim = app_cpu_hz () / 10u; /* 100 ms safety timeout */
        while (!g_core1_mpu_done && (app_cycles () - t0) < lim)
          __asm__ volatile ("sev" ::: "memory");
      }

    /* Auto-map linker-script .vram_bss (demand-zero) & .vram_data (Flash CoW). */
    if (__vram_bss_start__ && __vram_bss_end__
        && +__vram_bss_end__ > +__vram_bss_start__)
      {
        size_t sz
            = static_cast<size_t> (+__vram_bss_end__ - +__vram_bss_start__);
        if (tlb_mmap (__vram_bss_start__, sz, TLB_PROT_RW,
                      TLB_MAP_ANON | TLB_MAP_FIXED | TLB_MAP_GLOBAL, nullptr,
                      0u)
            == TLB_MAP_FAILED)
          return TLB_E_NOMEM;
      }
    if (__vram_data_start__ && __vram_data_end__ && __vram_data_load__
        && +__vram_data_end__ > +__vram_data_start__)
      {
        size_t sz
            = static_cast<size_t> (+__vram_data_end__ - +__vram_data_start__);
        if (tlb_mmap (__vram_data_start__, sz, TLB_PROT_RW,
                      TLB_MAP_DIRECT | TLB_MAP_PRIVATE | TLB_MAP_FIXED
                          | TLB_MAP_GLOBAL,
                      __vram_data_load__, 0u)
            == TLB_MAP_FAILED)
          return TLB_E_NOMEM;
      }

    if (cfg->malloc_vram_threshold > 0u)
      tlb_uos_enable_vram_heap (cfg->malloc_vram_threshold);

    return TLB_OK;
  }

  void
  tlb_uos_enable_vram_heap (size_t threshold_bytes)
  {
    if (!g_hybrid_installed)
      {
        g_orig_sram_res = os::estd::pmr::get_default_resource ();
        g_hybrid_res.configure (g_orig_sram_res, threshold_bytes);
        os::estd::pmr::set_default_resource (&g_hybrid_res);
        g_hybrid_installed = true;
      }
    else
      {
        g_hybrid_res.configure (g_orig_sram_res, threshold_bytes);
      }
  }

  /* Flash-write parking: core 0 asks core 1 to spin here, in SRAM, with
   * its interrupts masked, while XIP is off. The idle thread itself lives
   * in SRAM (this file is placed there by the linker script). */
  static volatile uint32_t g_flash_park_req;
  static volatile uint32_t g_flash_park_ack;

  __attribute__ ((noinline)) static void
  flash_park_poll (void)
  {
    if (g_flash_park_req == 0u)
      return;
    uint32_t pm;
    __asm__ volatile ("mrs %0, primask\n cpsid i" : "=r"(pm)::"memory");
    g_flash_park_ack = 1u;
    __asm__ volatile ("dmb" ::: "memory");
    while (g_flash_park_req != 0u)
      __asm__ volatile ("dmb" ::: "memory");
    g_flash_park_ack = 0u;
    __asm__ volatile ("dmb" ::: "memory");
    __asm__ volatile ("msr primask, %0" ::"r"(pm) : "memory");
  }

  static void*
  secondary_idle_func (void*)
  {
    for (;;)
      {
        flash_park_poll ();
        if ((g_core1_mpu_req || tlb_g.ready) && !g_core1_mpu_done)
          {
            core_enable_dwt ();
            (void)tlb_mpu_install ();
            __asm__ volatile ("dmb" ::: "memory");
            g_core1_mpu_done = true;
          }
        __asm__ volatile ("wfe");
      }
    return nullptr;
  }

  struct idle1_thread_t : public os::rtos::thread
  {
    idle1_thread_t (const char* name, func_t fn, func_args_t args,
                    const attributes& attr)
        : thread (name, fn, args, attr)
    {
    }
    void
    reset_context (func_t fn)
    {
      os::rtos::port::context::create (&context_,
                                       reinterpret_cast<void*> (fn), nullptr);
      state_ = state::ready;
    }
  };

  static idle1_thread_t* s_idle1_obj = nullptr;

  void
  tlb_uos_smp_launch_core1 (void)
  {
    using namespace os::rtos;
    g_core1_mpu_done = false;
    g_core1_mpu_req  = false;
    thread::attributes attr = thread::initializer;
    attr.th_stack_address    = s_idle1_stack;
    attr.th_stack_size_bytes = sizeof (s_idle1_stack);
    s_idle1_obj              = new idle1_thread_t ("idle1", secondary_idle_func,
                                                   nullptr, attr);
    scheduler::os_idle_thread_core[1] = s_idle1_obj;
    multicore::launch_core1 (port_smp_secondary_start, port_core1_stack_top ());
    port_smp_core0_ipi_enable ();
    g_core1_launched = true;
  }

  void
  tlb_uos_core1_park_request (void)
  {
    g_flash_park_req = 1u;
    __asm__ volatile ("dmb\n sev" ::: "memory");
  }

  bool
  tlb_uos_core1_park_acked (void)
  {
    return g_flash_park_ack != 0u;
  }

  void
  tlb_uos_core1_park_release (void)
  {
    g_flash_park_req = 0u;
    __asm__ volatile ("dmb\n sev" ::: "memory");
  }

  void
  tlb_uos_smp_relaunch_core1_arm (void)
  {
    constexpr uint32_t kOtpArchsel = 0x40120158u;
    NVIC_DisableIRQ (SIO_IRQ_FIFO_IRQn);
    reg (kOtpArchsel) = 0u; /* Core 0 = ARM, Core 1 = ARM */
    __asm__ volatile ("dsb sy" ::: "memory");

    /* Rebuild Core 1's idle thread ARM context (its stack_ptr was NULL while
     * running before Core 1 was reset into Hazard3 RISC-V!). */
    if (s_idle1_obj)
      s_idle1_obj->reset_context (secondary_idle_func);

    g_core1_mpu_done = false;
    g_core1_mpu_req  = true;
    multicore::launch_core1 (port_smp_secondary_start, port_core1_stack_top ());
    port_smp_core0_ipi_enable ();

    uint32_t t0  = app_cycles ();
    uint32_t lim = app_cpu_hz () / 10u; /* 100 ms safety timeout */
    while (!g_core1_mpu_done && (app_cycles () - t0) < lim)
      __asm__ volatile ("sev" ::: "memory");
  }

  int
  tlb_uos_smp_core1_init (void)
  {
    core_enable_dwt ();
    return tlb_mpu_install ();
  }

  int
  tlb_uos_bind_thread (void* uos_thread, tlb_space_t* sp)
  {
    if (!uos_thread)
      return TLB_E_INVAL;
    uint32_t s = tlb_port_lock ();
    int      free_idx = -1;
    for (unsigned i = 0u; i < kMaxThreadBinds; ++i)
      {
        if (g_binds[i].thread == uos_thread)
          {
            g_binds[i].space = sp;
            tlb_port_unlock (s);
            return TLB_OK;
          }
        if (g_binds[i].thread == nullptr && free_idx < 0)
          free_idx = static_cast<int> (i);
      }
    if (free_idx < 0)
      {
        tlb_port_unlock (s);
        return TLB_E_NOMEM;
      }
    g_binds[free_idx].thread = uos_thread;
    g_binds[free_idx].space  = sp;
    tlb_port_unlock (s);
    return TLB_OK;
  }

  void
  tlb_uos_unbind_thread (void* uos_thread)
  {
    if (!uos_thread)
      return;
    uint32_t s = tlb_port_lock ();
    for (unsigned i = 0u; i < kMaxThreadBinds; ++i)
      if (g_binds[i].thread == uos_thread)
        {
          g_binds[i].thread = nullptr;
          g_binds[i].space  = nullptr;
        }
    tlb_port_unlock (s);
  }

  /* =========================================================================
   * Unhandled exception chaining (from tlb_fault_m33.S)
   * ========================================================================= */

  void
  fault_report (unsigned long* frame, const char* which)
  {
    unsigned cpu = rp2350::cpu_id ();
    char     buf[256];
    std::snprintf (
        buf, sizeof buf,
        "\n!! %s on core %u: boot=0x%lx CFSR=0x%08lx HFSR=0x%08lx "
        "MMFAR=0x%08lx BFAR=0x%08lx PC=0x%08lx LR=0x%08lx xPSR=0x%08lx\n",
        which, cpu, static_cast<unsigned long> (g_boot_stage),
        static_cast<unsigned long> (reg (0xE000ED28u)),
        static_cast<unsigned long> (reg (0xE000ED2Cu)),
        static_cast<unsigned long> (reg (0xE000ED34u)),
        static_cast<unsigned long> (reg (0xE000ED38u)),
        frame ? frame[6] : 0ul, frame ? frame[5] : 0ul,
        frame ? frame[7] : 0ul);
    std::snprintf (g_panic_msg, sizeof g_panic_msg, "%.*s",
                   static_cast<int> (sizeof g_panic_msg - 1u), buf);
    if (cpu != 0u && frame)
      {
        g_core1_fault_sp = reinterpret_cast<uint32_t> (frame);
        for (unsigned i = 0u; i < 32u; ++i)
          g_core1_fault_stack[i] = frame[i];
        __asm__ volatile ("dmb" ::: "memory");
      }
    uart::write (buf);
    if (cpu == 0u)
      {
        semi_write0 (buf);
        aprintf ("RESULT: FAIL\n");
        app_exit (1);
      }
    for (unsigned i = 0u; i < sizeof (g_core1_fault_buf) - 1u && buf[i]; ++i)
      g_core1_fault_buf[i] = buf[i];
    __asm__ volatile ("dmb" ::: "memory");
    g_core1_faulted = true;
    for (;;)
      __asm__ volatile ("wfi");
  }

  /* A fault in thread mode that nothing could serve: if the system can end
   * just the app that did it (tlb_port_app_fault), a new exception frame at
   * the top of the thread's stack leads there. PSP may be useless (the
   * stack limit was hit while stacking), so nothing is taken from it but
   * the PC and LR to report. */
  bool
  tlb_port_arm_app_fault (uint32_t* frame, uint32_t* exc_return, const char* what,
                          bool has_va, uint32_t va, bool write)
  {
    if ((*exc_return & 0xCu) != 0xCu) /* not thread mode on PSP */
      return false;
    const uint32_t cfsr = reg (0xE000ED28u);
    if ((cfsr & 0x83u) == 1u && tlb_port_user_call (frame)) /* IACCVIOL */
      {
        reg (0xE000ED28u) = cfsr;
        return true;
      }
    uint32_t       primask, basepri;
    __asm__ volatile ("mrs %0, primask\n\tmrs %1, basepri" : "=r"(primask), "=r"(basepri));
    tlb_app_fault_t f{};
    f.overflow = (cfsr & ((1u << 20) | (1u << 12) | (1u << 4))) != 0u; /* STKOF, STKERR, MSTKERR */
    f.pc       = f.overflow ? 0u : frame[6];
    f.lr       = f.overflow ? 0u : frame[5];
    f.sp       = reinterpret_cast<uintptr_t> (frame);
    f.va       = va;
    f.has_va   = has_va;
    f.write    = write;
    f.irq_on   = primask == 0u && basepri == 0u;
    f.what     = f.overflow ? "stack overflow" : what;
    if (!f.overflow && !has_va)
      {
        if (cfsr & (1u << 15)) /* BFARVALID */
          {
            f.has_va = true;
            f.va     = reg (0xE000ED38u);
          }
        if ((cfsr & 0x82u) == 0x82u) /* MMARVALID, DACCVIOL */
          {
            f.has_va = true;
            f.va     = reg (0xE000ED34u);
            if (f.irq_on && tlb_port_user_access (f.va, 1u, write) == 2)
              {
                reg (0xE000ED28u) = cfsr; /* its region was missing: again */
                return true;
              }
            f.what   = "access to memory that is not its own";
          }
        else if (cfsr & 0xFF00u)
          f.what = (cfsr & (1u << 8)) ? "execution at a bad address" : "bus error";
        else if (cfsr & (1u << 25))
          f.what = "division by zero";
        else if (cfsr & (1u << 24))
          f.what = "misaligned access";
        else if (cfsr & (1u << 17))
          f.what = "jump to a bad address";
        else if (cfsr & (1u << 16))
          f.what = "illegal instruction";
        else if (cfsr & 1u)
          f.what = "execution at a bad address";
      }
    if (!tlb_port_app_fault (&f))
      return false;
    uint32_t* nf = reinterpret_cast<uint32_t*> ((f.stack - 32u) & ~7u);
    nf[0]        = f.arg[0];
    nf[1]        = f.arg[1];
    nf[2]        = f.arg[2];
    nf[3] = nf[4] = nf[5] = 0u;
    nf[6]                 = f.entry & ~1u;
    nf[7]                 = 1u << 24; /* Thumb, no IT block */
    reg (0xE000ED24u) &= ~(1u << 15); /* SHCSR.SVCALLPENDED: an svc whose stacking faulted waits */
    reg (0xE000EF34u) &= ~1u;         /* FPCCR.LSPACT: no lazy save into the old frame */
    __asm__ volatile ("msr psp, %0" ::"r"(nf));
    *exc_return |= 1u << 4;           /* a frame without FP registers */
    reg (0xE000ED28u) = cfsr;         /* write one to clear */
    reg (0xE000ED2Cu) = 1u << 30;     /* HFSR.FORCED */
    __asm__ volatile ("dsb\n\tisb" ::: "memory");
    return true;
  }

  /* From the handlers below: the EXC_RETURN to leave with, or no return. */
  uint32_t
  fault_common (uint32_t* frame, const char* which, uint32_t exc_return)
  {
    if (!tlb_port_arm_app_fault (frame, &exc_return, which, false, 0u, false))
      fault_report (reinterpret_cast<unsigned long*> (frame), which);
    return exc_return;
  }

#define FAULT_HANDLER(name, text)                                             \
  __attribute__ ((naked)) void name (void)                                    \
  {                                                                           \
    __asm__ volatile ("tst lr, #4\n\t"                                        \
                      "ite eq\n\t"                                            \
                      "mrseq r0, msp\n\t"                                     \
                      "mrsne r0, psp\n\t"                                     \
                      "ldr r1, =1f\n\t"                                       \
                      "mov r2, lr\n\t"                                        \
                      "bl fault_common\n\t"                                   \
                      "bx r0\n\t"                                             \
                      ".ltorg\n\t"                                            \
                      "1: .asciz \"" text "\"\n\t"                            \
                      ".align 2\n\t");                                        \
  }
  FAULT_HANDLER (BusFault_Handler, "BUSFAULT")
  FAULT_HANDLER (UsageFault_Handler, "USAGEFAULT")
  FAULT_HANDLER (tlb_memmanage_unhandled, "MEMMANAGE")
  FAULT_HANDLER (tlb_hardfault_unhandled, "HARDFAULT")
#undef FAULT_HANDLER

  /* The kernel's hook at each switch: the next thread's stack limit, so a
   * thread that overflows its stack faults at once (UsageFault, STKOF).
   * The word below it keeps µOS++'s magic, which it also checks. */
  bool tlb_port_switch_in (void* th, uint32_t lim);

  void
  os_rtos_thread_switch_in_hook (os::rtos::thread* th)
  {
    const uint32_t lim
        = (reinterpret_cast<uintptr_t> (th->stack ().bottom ()) + 4u + 7u) & ~7u;
    if (!tlb_port_switch_in (th, lim))
      __asm__ volatile ("msr psplim, %0" ::"r"(lim));
  }

  /* A system with threads in user mode sets PSPLIM, CONTROL.nPRIV and the
   * MPU here (and returns true). */
  __attribute__ ((weak)) bool
  tlb_port_switch_in (void*, uint32_t)
  {
    return false;
  }

  __attribute__ ((weak)) bool
  tlb_port_app_fault (tlb_app_fault_t*)
  {
    return false;
  }

  __attribute__ ((weak)) int
  tlb_port_user_access (uint32_t, uint32_t, bool)
  {
    return 0;
  }

  __attribute__ ((weak)) bool
  tlb_port_user_call (uint32_t*)
  {
    return false;
  }
}
