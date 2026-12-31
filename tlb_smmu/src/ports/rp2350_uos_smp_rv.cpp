/*
 * rp2350_uos_smp_rv.cpp - One-call RP2350 + micro-os-plus-iii-riscv SMP port
 *                         for libtlb_smmu_rv.a (Hazard3 RV32IMAC dual-core).
 *
 * Mirrors rp2350_uos_smp.cpp for Option 1C (RISC-V Root Kernel + auto-switching
 * Core 1 Hazard3 <-> ARM Cortex-M33):
 *   - SIO hardware spinlock 31 + mstatus.MIE masking for tlb_port_lock/unlock
 *   - Per-thread tlb_space_t lookup via os::rtos::scheduler::current_thread_[cpu]
 *   - 8 MB QSPI PSRAM bring-up (GPIO47, 250 MHz CLKDIV=4) for L2 page tables
 *   - 1 GB microSD SPI1 swap (cleaned on boot)
 *   - One-call Core 1 Hazard3 SMP launch + hot-relaunch (after ARM guest mode)
 */

#include <cmsis-plus/rtos/os.h>
#include <cmsis-plus/estd/memory_resource>

#include <clocks.hpp>
#include <led.hpp>
#include <multicore.hpp>
#include <psram.hpp>
#include <rp2350.hpp>
#include <semihosting.hpp>
#include <uart.hpp>

extern "C"
{
  void           port_smp_secondary_start (void);
  std::uintptr_t port_core1_stack_top (void);
  void           port_smp_core0_ipi_enable (void);
  void           riscv_secondary_trampoline (void);
  void           riscv_trap_entry (void);
  extern void (*volatile riscv_secondary_c_entry) (void);
  extern volatile std::uint32_t riscv_trap_nesting[];
  extern volatile bool          riscv_port_pending[];
  extern volatile bool          riscv_port_yield_deferred[];
}

#include <tlb_smmu/uos_smp.h>
#include "../tlb_internal.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace os
{
  namespace rtos
  {
    namespace scheduler
    {
      extern thread* os_idle_thread_core[OS_NCPU];
    }
  }
}

namespace
{
  using rp2350::reg;

  constexpr uint32_t kSioSpinlock31  = 0xD0000100u + 31u * 4u;
  constexpr uint32_t kSioSpinlock30  = 0xD0000100u + 30u * 4u; /* the SD card */
  constexpr uint32_t kQmiM1Timing    = 0x400D0020u;
  constexpr uint32_t kPsramCached    = 0x11000000u;
  constexpr uint32_t kPsramUncached  = 0x15000000u;
  constexpr uint32_t kPsramL2Offset  = 0u;       /* first 512 KB for L2 pool */
  constexpr uint32_t kPsramL2Tables  = 256u;     /* 256 x 2 KB = 512 KB */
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

  uint8_t       s_idle1_stack[2048] __attribute__ ((aligned (16)));
  volatile bool g_core1_launched = false;
  volatile bool g_core1_pmp_req  = false;
  volatile bool g_core1_pmp_done = false;

  uint32_t         g_swap_bitmap[TLB_MAX_SWAP_SLOTS / 32u];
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

  /* Hazard3 resets mcountinhibit with the cycle and instret counters
   * stopped (pico-sdk's crt0 clears it; µOS++ does not): mcycle stays 0, and
   * every app_cycles() timeout (delay_us in the SD driver, the Core 1 PMP
   * handshake) would wait forever. Start them on the calling hart. */
  inline void
  rv_counters_on (void)
  {
    __asm__ volatile ("csrw 0x320, zero" ::: "memory"); /* mcountinhibit */
  }

  bool
  psram_verify_uncached (void)
  {
    volatile uint32_t* p = reinterpret_cast<volatile uint32_t*> (kPsramUncached);
    static const uint32_t pat[4]
        = { 0xA55A1234u, 0x5AA5FEDC, 0x13579BDFu, 0x2468ACE0u };
    for (unsigned i = 0u; i < 4u; ++i)
      p[i * 1024u] = pat[i];
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
    for (unsigned i = 0u; i < 4u; ++i)
      if (p[i * 1024u] != pat[i])
        return false;
    return true;
  }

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

  void
  psram_bringup (void)
  {
#if defined(PICO2_NO_PSRAM)
    g_psram_ok = false;
    g_psram_hz = 0u;
    return;
#else
    if (g_psram_ok)
      return;
    bool ok = psram::init ();
    if (ok)
      {
        uint32_t khz     = clocks::current_khz ();
        uint32_t min_des = (50u * khz + 999999u) / 1000000u;
        if (min_des < 6u)
          min_des = 6u;
        if (min_des > 31u)
          min_des = 31u;
        uint32_t max_sel = (7u * khz) / 64000u;
        if (max_sel < 14u)
          max_sel = 14u;
        if (max_sel > 31u)
          max_sel = 31u;

        ok = false;
        const uint32_t divs[3] = { 2u, 3u, 4u };
        for (unsigned di = 0u; di < 3u && !ok; ++di)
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
                __asm__ volatile ("fence iorw, iorw" ::: "memory");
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
                __asm__ volatile ("fence iorw, iorw" ::: "memory");
                if (psram_stress_dma (16u))
                  {
                    g_psram_hz = (khz * 1000u) / div;
                    ok         = true;
                  }
              }
          }
      }
    g_psram_ok = ok;
#endif
  }

  /* Reset Core 1 via PSM_FRCE_OFF.PROC1 and perform 6-word bootrom FIFO launch. */
  void
  rv_reset_and_launch_core1 (uint32_t mtvec_val, uint32_t sp_val,
                             uint32_t entry_val)
  {
    constexpr uint32_t kPsmFrceOff      = rp2350::PSM_BASE + 0x04u;
    constexpr uint32_t kPsmFrceOffProc1 = 1u << 24;

    reg (kPsmFrceOff) |= kPsmFrceOffProc1;
    while ((reg (kPsmFrceOff) & kPsmFrceOffProc1) == 0u)
      {
      }
    reg (kPsmFrceOff) &= ~kPsmFrceOffProc1;

    while (reg (rp2350::SIO_FIFO_ST) & rp2350::FIFO_ST_VLD)
      {
        volatile uint32_t sink = reg (rp2350::SIO_FIFO_RD);
        (void)sink;
      }
    for (uint32_t guard = 0u; guard < 2000000u; ++guard)
      {
        if (reg (rp2350::SIO_FIFO_ST) & rp2350::FIFO_ST_VLD)
          {
            volatile uint32_t sink = reg (rp2350::SIO_FIFO_RD);
            (void)sink;
            break;
          }
      }

    const uint32_t seq[6] = { 0u, 0u, 1u, mtvec_val, sp_val, entry_val };
    unsigned       i      = 0u;
    while (i < 6u)
      {
        uint32_t cmd = seq[i];
        if (cmd == 0u)
          {
            while (reg (rp2350::SIO_FIFO_ST) & rp2350::FIFO_ST_VLD)
              {
                volatile uint32_t sink = reg (rp2350::SIO_FIFO_RD);
                (void)sink;
              }
            rp2350::h3_unblock ();
          }
        while ((reg (rp2350::SIO_FIFO_ST) & rp2350::FIFO_ST_RDY) == 0u)
          {
          }
        reg (rp2350::SIO_FIFO_WR) = cmd;
        rp2350::h3_unblock ();
        while ((reg (rp2350::SIO_FIFO_ST) & rp2350::FIFO_ST_VLD) == 0u)
          {
          }
        uint32_t rsp = reg (rp2350::SIO_FIFO_RD);
        i            = (rsp == cmd) ? (i + 1u) : 0u;
      }
  }
} // namespace

extern "C"
{
  extern uint8_t __vram_bss_start__[] __attribute__ ((weak));
  extern uint8_t __vram_bss_end__[] __attribute__ ((weak));
  extern uint8_t __vram_data_start__[] __attribute__ ((weak));
  extern uint8_t __vram_data_end__[] __attribute__ ((weak));
  extern uint8_t __vram_data_load__[] __attribute__ ((weak));

  uint32_t
  app_cycles (void)
  {
    uint32_t c;
    __asm__ volatile ("csrr %0, mcycle" : "=r"(c));
    return c;
  }

  uint32_t
  app_cpu_hz (void)
  {
    return clocks::current_khz () * 1000u;
  }

  uint32_t
  tlb_uos_core_cycles (void)
  {
    return app_cycles ();
  }

  void
  tlb_uos_set_semihosting (bool enable)
  {
    g_semi_enable = enable;
  }

  void
  tlb_uos_flush_core1_fault (void)
  {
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
  aprintf (const char* fmt, ...)
  {
    char    buf[256];
    va_list ap;
    va_start (ap, fmt);
    std::vsnprintf (buf, sizeof (buf), fmt, ap);
    va_end (ap);
    uart::write (buf);
    if (g_semi_enable)
      semihosting::write_str (buf);
  }

  void
  app_exit (int code)
  {
    if (g_semi_enable)
      {
        if (code == 0)
          semihosting::exit_success ();
        else
          semihosting::exit_failure ();
      }
    for (;;)
      __asm__ volatile ("wfi");
  }

  /* -------------------------------------------------------------------------
   * tlb_smmu port hooks (tlb_smmu/port.h)
   * ------------------------------------------------------------------------- */

  uint32_t
  tlb_port_lock (void)
  {
    uint32_t mstatus;
    __asm__ volatile ("csrrci %0, mstatus, 8" : "=r"(mstatus) :: "memory");
    while (reg (kSioSpinlock31) == 0u)
      {
      }
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
    return mstatus;
  }

  void
  tlb_port_unlock (uint32_t state)
  {
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
    reg (kSioSpinlock31) = 1u;
    if (state & 8u)
      __asm__ volatile ("csrsi mstatus, 8" ::: "memory");
  }

  static volatile uint32_t s_sd_owner; /* 1 + the core that holds the card's lock; 0: none */
  volatile uint32_t        tlb_sd_reset_req;

  uint32_t
  tlb_port_sd_lock (void)
  {
    uint32_t mstatus;
    __asm__ volatile ("csrrci %0, mstatus, 8" : "=r"(mstatus) :: "memory");
    while (reg (kSioSpinlock30) == 0u)
      {
      }
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
    s_sd_owner = tlb_port_cpu_id () + 1u;
    return mstatus;
  }

  bool
  tlb_port_sd_held (void)
  {
    return s_sd_owner == tlb_port_cpu_id () + 1u;
  }

  /* In a trap: its return turns the interrupts on (tlb_emulate_rv.c). */
  void
  tlb_port_sd_recover (void)
  {
    s_sd_owner       = 0u;
    tlb_sd_reset_req = 1u;
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
    reg (kSioSpinlock30) = 1u;
  }

  void
  tlb_port_sd_unlock (uint32_t saved)
  {
    s_sd_owner = 0u;
    __asm__ volatile ("fence iorw, iorw" ::: "memory");
    reg (kSioSpinlock30) = 1u;
    if (saved & 8u)
      __asm__ volatile ("csrsi mstatus, 8" ::: "memory");
  }

  unsigned
  tlb_port_cpu_id (void)
  {
    uint32_t id;
    __asm__ volatile ("csrr %0, mhartid" : "=r"(id));
    return static_cast<unsigned> (id & 1u);
  }

  tlb_space_t*
  tlb_port_current_space (void)
  {
    /* Interrupts off for the reads: preempted between them, the thread could
     * go on on the other core and get that core's thread (and space). */
    uint32_t s;
    __asm__ volatile ("csrrci %0, mstatus, 8" : "=r"(s)::"memory");
    const unsigned     cpu    = tlb_port_cpu_id ();
    void* const        cur    = os::rtos::scheduler::current_thread_[cpu];
    tlb_space_t* const active = (cpu < TLB_MAX_CPUS) ? tlb_g.active[cpu] : nullptr;
    __asm__ volatile ("csrs mstatus, %0" ::"r"(s & 8u) : "memory");
    if (cur)
      for (unsigned i = 0u; i < kMaxThreadBinds; ++i)
        if (g_binds[i].thread == cur)
          return g_binds[i].space;
    return active;
  }

  void
  tlb_port_panic (const tlb_fault_info_t* info, const char* msg)
  {
    aprintf ("\n[tlb_smmu_rv PANIC] %s (va=0x%08lx pc=0x%08lx reason=%u)\nRESULT: FAIL\n",
             msg ? msg : "?", info ? static_cast<unsigned long> (info->va) : 0ul,
             info ? static_cast<unsigned long> (info->pc) : 0ul,
             info ? static_cast<unsigned> (info->reason) : 0u);
    app_exit (1);
    for (;;)
      __asm__ volatile ("wfi");
  }

  /* -------------------------------------------------------------------------
   * One-call RP2350 RISC-V + µOS++ IIIe SMP init & Core 1 lifecycle
   * ------------------------------------------------------------------------- */

  int
  tlb_uos_smp_init (const tlb_uos_cfg_t* cfg, tlb_sd_info_t* sd_out)
  {
    if (!cfg || !cfg->frames || cfg->nframes == 0u)
      return TLB_E_INVAL;

    rv_counters_on (); /* hart 0 */
    led::init ();
    led::off ();
#if defined(PICO2_NO_PSRAM)
    g_psram_ok      = false;
    g_psram_hz      = 0u;
    g_psram_scratch = nullptr;
#else
    if (cfg->nframes < 2u)
      return TLB_E_INVAL; /* the PSRAM test borrows the first 8 KB */
    g_psram_scratch = static_cast<uint32_t*> (cfg->frames);
    psram_bringup ();
    g_psram_scratch = nullptr; /* the frames go to the TLB */
#endif

    tlb_config_t tc;
    std::memset (&tc, 0, sizeof (tc));
    tc.window_base = cfg->window_base ? cfg->window_base : 0x60000000u;
    tc.window_size = cfg->window_size ? cfg->window_size
                                      : (VRAM_WINDOW_MB * 1024u * 1024u);
    tc.frames      = cfg->frames;
    tc.nframes     = cfg->nframes;

    if (cfg->l2_pool && cfg->nl2_tables > 0u)
      {
        tc.l2_pool    = cfg->l2_pool;
        tc.nl2_tables = cfg->nl2_tables;
      }
#if defined(PICO2_NO_PSRAM)
    else
      {
        tc.l2_pool    = g_l2_sram;
        tc.nl2_tables = TLB_SRAM_L2_TABLES;
      }
#else
    else
      {
        if (!g_psram_ok)
          return TLB_E_NOMEM;
        tc.l2_pool = reinterpret_cast<tlb_l2_table_t*> (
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
    rc = tlb_mpu_install (); /* Installs Hazard3 locked PMP window on Hart 0! */
    if (rc != TLB_OK)
      return rc;

    /* Install locked PMP window on Hart 1 if already launched. */
    if (g_core1_launched && !g_core1_pmp_done)
      {
        g_core1_pmp_req = true;
        __asm__ volatile ("fence rw, rw" ::: "memory");
        uint32_t t0  = app_cycles ();
        uint32_t lim = app_cpu_hz () / 10u;
        while (!g_core1_pmp_done && (app_cycles () - t0) < lim)
          {
          }
      }

    /* Auto-map linker-script .vram_bss & .vram_data sections. */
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
    uint32_t s;
    __asm__ volatile ("csrrci %0, mstatus, 8" : "=r"(s)::"memory");
    g_flash_park_ack = 1u;
    __asm__ volatile ("fence rw, rw" ::: "memory");
    while (g_flash_park_req != 0u)
      __asm__ volatile ("fence r, r" ::: "memory");
    g_flash_park_ack = 0u;
    __asm__ volatile ("fence rw, rw" ::: "memory");
    if (s & 8u)
      __asm__ volatile ("csrsi mstatus, 8" ::: "memory");
  }

  static void*
  secondary_idle_rv_func (void*)
  {
    rv_counters_on (); /* hart 1, on every (re)launch */
    for (;;)
      {
        flash_park_poll ();
        if ((g_core1_pmp_req || tlb_g.ready) && !g_core1_pmp_done)
          {
            (void)tlb_mpu_install ();
            __asm__ volatile ("fence rw, rw" ::: "memory");
            g_core1_pmp_done = true;
          }
        __asm__ volatile ("wfi");
      }
    return nullptr;
  }

  struct idle1_rv_thread_t : public os::rtos::thread
  {
    idle1_rv_thread_t (const char* name, func_t fn, func_args_t args,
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

  static idle1_rv_thread_t* s_idle1_rv_obj = nullptr;

  void
  tlb_uos_smp_launch_core1 (void)
  {
    using namespace os::rtos;
    g_core1_pmp_done        = false;
    g_core1_pmp_req         = tlb_g.ready;
    thread::attributes attr = thread::initializer;
    attr.th_stack_address    = s_idle1_stack;
    attr.th_stack_size_bytes = sizeof (s_idle1_stack);
    s_idle1_rv_obj           = new idle1_rv_thread_t (
        "idle1", secondary_idle_rv_func, nullptr, attr);
    scheduler::os_idle_thread_core[1] = s_idle1_rv_obj;
    multicore::launch_core1 (port_smp_secondary_start, port_core1_stack_top ());
    port_smp_core0_ipi_enable ();
    g_core1_launched = true;
    if (tlb_g.ready)
      {
        uint32_t t0  = app_cycles ();
        uint32_t lim = app_cpu_hz () / 10u;
        while (!g_core1_pmp_done && (app_cycles () - t0) < lim)
          {
          }
      }
  }

  void
  tlb_uos_core1_park_request (void)
  {
    g_flash_park_req = 1u;
    __asm__ volatile ("fence rw, rw" ::: "memory");
    port_smp_ipi (1u);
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
    __asm__ volatile ("fence rw, rw" ::: "memory");
    port_smp_ipi (1u);
  }

  void
  tlb_uos_smp_relaunch_core1_rv (void)
  {
    constexpr uint32_t kOtpArchsel = 0x40120158u;
    reg (kOtpArchsel)              = 0x3u; /* Core 0 = RV32, Core 1 = RV32 */
    __asm__ volatile ("fence iorw, iorw" ::: "memory");

    if (s_idle1_rv_obj)
      s_idle1_rv_obj->reset_context (secondary_idle_rv_func);

    /* Core 1 may have been reset inside a trap (its tick): the kernel's
     * count of nested traps would stay, and its first switch be refused. */
    riscv_trap_nesting[1]        = 0;
    riscv_port_pending[1]        = false;
    riscv_port_yield_deferred[1] = false;

    g_core1_pmp_done        = false;
    g_core1_pmp_req         = true;
    riscv_secondary_c_entry = port_smp_secondary_start;
    __asm__ volatile ("fence rw, rw" ::: "memory");

    rv_reset_and_launch_core1 (
        static_cast<uint32_t> (reinterpret_cast<uintptr_t> (riscv_trap_entry)),
        static_cast<uint32_t> (port_core1_stack_top () & ~15u),
        static_cast<uint32_t> (
            reinterpret_cast<uintptr_t> (riscv_secondary_trampoline)));

    uint32_t t0  = app_cycles ();
    uint32_t lim = app_cpu_hz () / 10u; /* 100 ms safety timeout */
    while (!g_core1_pmp_done && (app_cycles () - t0) < lim)
      {
      }
  }

  int
  tlb_uos_smp_core1_init (void)
  {
    return tlb_mpu_install ();
  }

  int
  tlb_uos_bind_thread (void* uos_thread, tlb_space_t* sp)
  {
    if (!uos_thread)
      return TLB_E_INVAL;
    uint32_t s        = tlb_port_lock ();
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
}
