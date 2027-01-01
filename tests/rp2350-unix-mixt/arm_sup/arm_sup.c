/*
 * arm_sup.c - Cortex-M33 Core 1 Guest Supervisor for RP2350-UnixMixt (Option 1C).
 *
 * Runs on Core 1 ONLY when Core 0 is booted as Hazard3 RISC-V Root and one or
 * more ARM Cortex-M33 .ELF apps are launched (placed and linked by the root;
 * the supervisor starts each at its app_entry).
 *
 * Provides:
 *   1. Cortex-M33 dual-region MPU trap window blocking 0x60000000 - 0x6FFFFFFF
 *      with full Thumb-16 / Thumb-32 / VFP (FPv5-SP-D16) / LDREX / STREX
 *      emulation forwarding accesses via 0x2007F000 RPC to Core 0's
 *      libtlb_smmu_rv.a (255 MB private ASIDs + 1 GB SD swap + 1 MB POSIX SHM!)
 *   2. Cooperative round-robin scheduler for the configured guest task
 *      slots (guest_max_tasks; up to 11 in the 1 KB mailbox) on Core 1
 *   3. Native ARM unix_api_t syscall table (with hardware FPU enabled!)
 *   4. The C++ runtime of the apps (arm_rt.c, exported by arm_exports.c)
 */

#include "../../rp2350-unix-lite/unix_abi.h"
#include "../shared/guest_bridge.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

extern void arm_ctx_switch (uint32_t** old_sp, uint32_t* new_sp, uint32_t lim);
extern void arm_user_ret (void);
extern void arm_user_drop (void);
extern char arm_user_isb[], arm_user_go[];
extern char __arm_urt_start[], __arm_urt_limit[]; /* arm_sup.ld */
int         arm_rt_gate (uint32_t pc);           /* arm_rt.c */
uint32_t    arm_rt_rgn (uint32_t va, uint32_t* rlar); /* arm_rt.c */
void        arm_task_exit (uint32_t slot, int32_t rc); /* arm_rt.c: atexit, destructors, arm_task_finish */
extern const unix_api_t g_arm_api;
uint32_t    g_ulr[RV_MAX_TASKS]; /* user mode: where a gated call returns to */
extern void arm_task_trampoline (void);
void arm_task_finish (uint32_t slot, int32_t rc);

#define REG32(a)        (*(volatile uint32_t*)(uintptr_t)(a))
#define REG8(a)         (*(volatile uint8_t*)(uintptr_t)(a))
#define SCB_SHCSR       0xE000ED24u
#define SCB_CFSR        0xE000ED28u
#define SCB_HFSR        0xE000ED2Cu
#define SCB_MMFAR       0xE000ED34u
#define MPU_CTRL        0xE000ED94u
#define MPU_RNR         0xE000ED98u
#define MPU_RBAR        0xE000ED9Cu
#define MPU_RLAR        0xE000EDA0u
#define MPU_MAIR0       0xE000EDC0u

#define MMFSR_DACCVIOL  (1u << 1)
#define MMFSR_MMARVALID (1u << 7)
#define HFSR_FORCED     (1u << 30)

typedef struct arm_exc
{
  uint32_t s[32];
  uint32_t r4_r11[8];
  uint32_t msp;
  uint32_t psp;
  uint32_t kind;
  uint32_t exc_return;
} arm_exc_t;

static inline uint32_t
timer_us (void)
{
  return REG32 (0x400B0028u); /* RP2350 TIMER0_TIMELR (1 MHz) */
}

static uint32_t* g_sched_sp = 0;
static uint32_t* g_task_sp[RV_MAX_TASKS];
static uint32_t  g_task_wake_us[RV_MAX_TASKS];
static uint8_t   g_task_sleeping[RV_MAX_TASKS];
static uint8_t   g_task_live[RV_MAX_TASKS];
uint32_t         g_cur_slot = 0u; /* the running task (arm_rt.c) */

/* Synchronous RPC call from Core 1 (ARM Cortex-M33) to Core 0 (RISC-V proxy). */
static int32_t
arm_rpc (uint32_t op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
         uint32_t* out_val)
{
  rv_bridge_t* b = GUEST_BRIDGE;
  b->rpc_slot    = g_cur_slot;
  b->rpc_op      = op;
  b->rpc_a0      = a0;
  b->rpc_a1      = a1;
  b->rpc_a2      = a2;
  b->rpc_a3      = a3;
  __asm__ volatile ("dmb" ::: "memory");
  uint32_t seq   = b->rpc_req_seq + 1u;
  b->rpc_req_seq = seq;
  /* No way out on sup_halt_req: a flash write's park (a temporary halt)
   * waits for this call to end, and Core 0's proxy answers every request.
   * Failing the call here would fail the trapped access and kill the app.
   * (When Core 0 takes Core 1 back for good, it resets it.) */
  while (b->rpc_ack_seq != seq)
    {
      /* Park in the supervisor's SRAM loop when Core 0 needs XIP off for a
       * flash write requested by this RPC (for example flash_map). */
      if (b->sup_halt_req)
        {
          __asm__ volatile ("dmb" ::: "memory");
          b->sup_halted = 1u;
          while (b->sup_halt_req)
            __asm__ volatile ("dmb" ::: "memory");
          b->sup_halted = 0u;
          __asm__ volatile ("dmb" ::: "memory");
        }
    }
  __asm__ volatile ("dmb" ::: "memory");
  if (out_val)
    *out_val = b->rpc_out;
  return b->rpc_ret;
}

/* A new heap region for the current task (arm_rt.c's malloc, its heap
 * full): at least `need` bytes; null if Core 0 has none. */
uint8_t*
arm_heap_grow (uint32_t need, uint32_t* got)
{
  uint32_t      at = 0u;
  const int32_t n  = arm_rpc (RV_RPC_HEAP_GROW, need, 0u, 0u, 0u, &at);
  if (n <= 0 || at == 0u)
    return NULL;
  *got = (uint32_t)n;
  return (uint8_t*)(uintptr_t)at;
}

static void
arm_yield_to_sched (void)
{
  arm_ctx_switch (&g_task_sp[g_cur_slot], g_sched_sp, 0u);
}

/* Install PMSAv8 dual-region overlapping MPU trap window (0x60000000..0x6FFFFFFF). */
static void
arm_mpu_install (void)
{
  const uint32_t base  = 0x60000000u;
  const uint32_t limit = (0x60000000u + (256u << 20) - 1u) & ~31u;
  const uint32_t rbar  = base | (0u << 3) | (1u << 1) | 1u; /* RW, XN */
  const uint32_t rlar  = limit | (0u << 1) | 1u;            /* attr 0, EN */

  __asm__ volatile ("dmb" ::: "memory");
  REG32 (MPU_CTRL) = 0u;
  REG32 (MPU_MAIR0) = (REG32 (MPU_MAIR0) & ~0xFFu) | 0x44u;
  REG32 (MPU_RNR)   = 6u;
  REG32 (MPU_RBAR)  = rbar;
  REG32 (MPU_RLAR)  = rlar;
  REG32 (MPU_RNR)   = 7u;
  REG32 (MPU_RBAR)  = rbar;
  REG32 (MPU_RLAR)  = rlar;
  REG32 (MPU_RNR)   = 0u; /* user mode: the app store (its code), read only */
  REG32 (MPU_RBAR)  = APP_STORE_BASE | (3u << 1);
  REG32 (MPU_RLAR)  = (APP_STORE_BASE + APP_STORE_MB * 0x100000u - 32u) | 1u;
  REG32 (MPU_RNR)   = 4u; /* the apps' C++ runtime (arm_sup.ld): run, read, never written */
  REG32 (MPU_RBAR)  = (uint32_t)(uintptr_t)__arm_urt_start | (3u << 1);
  REG32 (MPU_RLAR)  = (uint32_t)(uintptr_t)__arm_urt_limit | 1u;
  REG32 (SCB_SHCSR) |= (1u << 16); /* MEMFAULTENA */
  REG32 (MPU_CTRL)  = (1u << 2) | (1u << 0); /* PRIVDEFENA | ENABLE */
  __asm__ volatile ("dsb sy\n\tisb" ::: "memory");
}

/* -------------------------------------------------------------------------
 * Thumb-16 / Thumb-32 / VFP / LDREX / STREX RPC Emulator (0x60000000-0x6FFFFFFF)
 * ------------------------------------------------------------------------- */

typedef struct emu
{
  arm_exc_t* x;
  uint32_t*  f;
  uint32_t   sp_value;
  bool       fp_ext;
  bool       branched;
  bool       failed;
  uint32_t   fail_va;
} emu_t;

static uint32_t
get_reg (emu_t* e, unsigned r)
{
  switch (r)
    {
    case 0:
    case 1:
    case 2:
    case 3:
      return e->f[r];
    case 12:
      return e->f[4];
    case 13:
      return e->sp_value;
    case 14:
      return e->f[5];
    case 15:
      return e->f[6] + 4u;
    default:
      return e->x->r4_r11[r - 4u];
    }
}

static void
set_reg (emu_t* e, unsigned r, uint32_t v)
{
  switch (r)
    {
    case 0:
    case 1:
    case 2:
    case 3:
      e->f[r] = v;
      break;
    case 12:
      e->f[4] = v;
      break;
    case 13:
      e->failed = true;
      break;
    case 14:
      e->f[5] = v;
      break;
    case 15:
      e->f[6]     = v & ~1u;
      e->branched = true;
      break;
    default:
      e->x->r4_r11[r - 4u] = v;
      break;
    }
}

static uint32_t
get_s (emu_t* e, unsigned i)
{
  if (e->fp_ext && i < 16u)
    return e->f[8u + i];
  return e->x->s[i];
}

static void
set_s (emu_t* e, unsigned i, uint32_t v)
{
  e->x->s[i] = v;
  if (e->fp_ext && i < 16u)
    e->f[8u + i] = v;
}

/* One request to Core 0 for an access to the window. */
static __attribute__ ((noinline)) uint32_t
mem_rpc (emu_t* e, uint32_t op, uint32_t va, uint32_t a1, uint32_t a2)
{
  uint32_t out = 0u;
  if (e->failed)
    return out;
  if ((va - 0x60000000u) >= 0x10000000u || arm_rpc (op, va, a1, a2, 0u, &out) != 0)
    {
      e->failed  = true;
      e->fail_va = va;
    }
  return out;
}

static uint32_t
mem_op (emu_t* e, uint32_t va, unsigned size, bool write, uint32_t v)
{
  return mem_rpc (e, write ? RV_RPC_VMEM_WRITE : RV_RPC_VMEM_READ, va, size, v);
}

static uint32_t
mem_lr (emu_t* e, uint32_t va)
{
  return mem_rpc (e, RV_RPC_VMEM_LR, va, 0u, 0u);
}

static uint32_t
mem_sc (emu_t* e, uint32_t va, uint32_t v)
{
  return mem_rpc (e, RV_RPC_VMEM_SC, va, v, 0u);
}

static uint32_t
extend (uint32_t v, unsigned size, bool sign)
{
  if (!sign)
    return v;
  if (size == 1u)
    return (uint32_t)(int32_t)(int8_t)v;
  if (size == 2u)
    return (uint32_t)(int32_t)(int16_t)v;
  return v;
}

static void
single (emu_t* e, bool load, unsigned size, bool sign, unsigned rt,
        uint32_t addr)
{
  if (load)
    set_reg (e, rt, extend (mem_op (e, addr, size, false, 0u), size, sign));
  else
    (void)mem_op (e, addr, size, true, get_reg (e, rt));
}

static void
multiple (emu_t* e, bool load, unsigned rn, uint32_t list, bool db, bool wb)
{
  unsigned n    = (unsigned)__builtin_popcount (list);
  uint32_t base = get_reg (e, rn);
  uint32_t addr = db ? base - 4u * n : base;
  for (unsigned r = 0u; r < 16u; ++r)
    {
      if ((list & (1u << r)) == 0u)
        continue;
      if (load)
        set_reg (e, r, mem_op (e, addr, 4u, false, 0u));
      else
        (void)mem_op (e, addr, 4u, true, get_reg (e, r));
      addr += 4u;
    }
  if (wb && !(load && (list & (1u << rn))))
    set_reg (e, rn, db ? base - 4u * n : base + 4u * n);
}

static bool
decode16 (emu_t* e, uint16_t hw1)
{
  unsigned top5 = hw1 >> 11;
  unsigned rt   = hw1 & 7u;
  unsigned rn   = (hw1 >> 3) & 7u;
  unsigned imm5 = (hw1 >> 6) & 31u;

  switch (top5)
    {
    case 0x0C:
    case 0x0D:
      single (e, (top5 & 1u) != 0u, 4u, false, rt, get_reg (e, rn) + imm5 * 4u);
      return true;
    case 0x0E:
    case 0x0F:
      single (e, (top5 & 1u) != 0u, 1u, false, rt, get_reg (e, rn) + imm5);
      return true;
    case 0x10:
    case 0x11:
      single (e, (top5 & 1u) != 0u, 2u, false, rt, get_reg (e, rn) + imm5 * 2u);
      return true;
    case 0x12:
    case 0x13:
      single (e, (top5 & 1u) != 0u, 4u, false, (hw1 >> 8) & 7u,
              get_reg (e, 13u) + (hw1 & 0xFFu) * 4u);
      return true;
    case 0x18:
    case 0x19:
      multiple (e, (top5 & 1u) != 0u, (hw1 >> 8) & 7u, hw1 & 0xFFu, false, true);
      return true;
    default:
      break;
    }

  if ((hw1 & 0xF000u) == 0x5000u)
    {
      static const uint8_t size[8] = { 4, 2, 1, 1, 4, 2, 1, 2 };
      static const uint8_t load[8] = { 0, 0, 0, 1, 1, 1, 1, 1 };
      static const uint8_t sign[8] = { 0, 0, 0, 1, 0, 0, 0, 1 };
      unsigned             op      = (hw1 >> 9) & 7u;
      unsigned             rm      = (hw1 >> 6) & 7u;
      single (e, load[op] != 0u, size[op], sign[op] != 0u, rt,
              get_reg (e, rn) + get_reg (e, rm));
      return true;
    }
  return false;
}

static bool
decode32 (emu_t* e, uint16_t hw1, uint16_t hw2)
{
  unsigned rn = hw1 & 15u;

  if ((hw1 & 0xFE00u) == 0xF800u)
    {
      unsigned s  = (hw1 >> 8) & 1u;
      unsigned a  = (hw1 >> 7) & 1u;
      unsigned sz = (hw1 >> 5) & 3u;
      unsigned l  = (hw1 >> 4) & 1u;
      unsigned rt = hw2 >> 12;
      if (sz == 3u || (s && (!l || sz == 2u)) || rn == 15u)
        return false;
      if (l && rt == 15u && sz < 2u)
        return true;
      unsigned size = 1u << sz;
      uint32_t base = get_reg (e, rn);
      if (a)
        {
          single (e, l != 0u, size, s != 0u, rt, base + (hw2 & 0x0FFFu));
          return true;
        }
      if (hw2 & 0x0800u)
        {
          uint32_t imm = hw2 & 0xFFu;
          bool     p   = (hw2 & 0x0400u) != 0u;
          bool     u   = (hw2 & 0x0200u) != 0u;
          bool     w   = (hw2 & 0x0100u) != 0u;
          uint32_t oa  = u ? base + imm : base - imm;
          single (e, l != 0u, size, s != 0u, rt, p ? oa : base);
          if (w)
            set_reg (e, rn, oa);
          return true;
        }
      if ((hw2 & 0x0FC0u) == 0u)
        {
          uint32_t off = get_reg (e, hw2 & 15u) << ((hw2 >> 4) & 3u);
          single (e, l != 0u, size, s != 0u, rt, base + off);
          return true;
        }
      return false;
    }

  if ((hw1 & 0xFE40u) == 0xE840u)
    {
      unsigned p    = (hw1 >> 8) & 1u;
      unsigned u    = (hw1 >> 7) & 1u;
      unsigned w    = (hw1 >> 5) & 1u;
      unsigned l    = (hw1 >> 4) & 1u;
      unsigned rt   = hw2 >> 12;
      uint32_t base = get_reg (e, rn);

      if (p || w)
        {
          unsigned rt2  = (hw2 >> 8) & 15u;
          uint32_t imm  = (hw2 & 0xFFu) * 4u;
          uint32_t oa   = u ? base + imm : base - imm;
          uint32_t addr = p ? oa : base;
          if (l)
            {
              set_reg (e, rt, mem_op (e, addr, 4u, false, 0u));
              set_reg (e, rt2, mem_op (e, addr + 4u, 4u, false, 0u));
            }
          else
            {
              (void)mem_op (e, addr, 4u, true, get_reg (e, rt));
              (void)mem_op (e, addr + 4u, 4u, true, get_reg (e, rt2));
            }
          if (w)
            set_reg (e, rn, oa);
          return true;
        }

      if (!u) /* LDREX / STREX word */
        {
          uint32_t addr = base + (hw2 & 0xFFu) * 4u;
          if (l)
            set_reg (e, rt, mem_lr (e, addr));
          else
            set_reg (e, (hw2 >> 8) & 15u, mem_sc (e, addr, get_reg (e, rt)));
          return true;
        }

      /* LDA / STL / LDAEX / STLEX */
      unsigned op3  = (hw2 >> 4) & 15u;
      unsigned size = 4u;
      bool     excl = false;
      switch (op3)
        {
        case 0x4: size = 1u; excl = true;  break;
        case 0x5: size = 2u; excl = true;  break;
        case 0x8: size = 1u; excl = false; break;
        case 0x9: size = 2u; excl = false; break;
        case 0xA: size = 4u; excl = false; break;
        case 0xC: size = 1u; excl = true;  break;
        case 0xD: size = 2u; excl = true;  break;
        case 0xE: size = 4u; excl = true;  break;
        default: return false;
        }
      if (l)
        set_reg (e, rt, (excl && size == 4u) ? mem_lr (e, base)
                                             : mem_op (e, base, size, false, 0u));
      else if (!excl)
        (void)mem_op (e, base, size, true, get_reg (e, rt));
      else
        {
          unsigned rd = hw2 & 15u;
          if (size == 4u)
            set_reg (e, rd, mem_sc (e, base, get_reg (e, rt)));
          else
            {
              (void)mem_op (e, base, size, true, get_reg (e, rt));
              set_reg (e, rd, 0u);
            }
        }
      return true;
    }

  if ((hw1 & 0xFE40u) == 0xE800u)
    {
      unsigned op = (hw1 >> 7) & 3u;
      if (op != 1u && op != 2u)
        return false;
      multiple (e, ((hw1 >> 4) & 1u) != 0u, rn, hw2 & 0xDFFFu, op == 2u,
                ((hw1 >> 5) & 1u) != 0u);
      return true;
    }

  if ((hw1 & 0xFE00u) == 0xEC00u && (hw2 & 0x0E00u) == 0x0A00u)
    {
      unsigned p     = (hw1 >> 8) & 1u;
      unsigned u     = (hw1 >> 7) & 1u;
      unsigned d     = (hw1 >> 6) & 1u;
      unsigned w     = (hw1 >> 5) & 1u;
      unsigned l     = (hw1 >> 4) & 1u;
      bool     dbl   = (hw2 & 0x0100u) != 0u;
      unsigned vd    = (hw2 >> 12) & 15u;
      unsigned first = dbl ? 2u * ((d << 4) | vd) : ((vd << 1) | d);
      uint32_t imm8  = hw2 & 0xFFu;
      uint32_t base  = rn == 15u ? (get_reg (e, 15u) & ~3u) : get_reg (e, rn);

      if (p && !w)
        {
          uint32_t addr  = u ? base + imm8 * 4u : base - imm8 * 4u;
          unsigned words = dbl ? 2u : 1u;
          if (first + words > 32u)
            return false;
          for (unsigned i = 0u; i < words; ++i)
            {
              if (l)
                set_s (e, first + i, mem_op (e, addr + 4u * i, 4u, false, 0u));
              else
                (void)mem_op (e, addr + 4u * i, 4u, true, get_s (e, first + i));
            }
          return true;
        }
      if ((!p && u) || (p && !u && w))
        {
          unsigned words = dbl ? (imm8 & ~1u) : imm8;
          if (words == 0u || first + words > 32u)
            return false;
          uint32_t addr = p ? base - imm8 * 4u : base;
          for (unsigned i = 0u; i < words; ++i)
            {
              if (l)
                set_s (e, first + i, mem_op (e, addr + 4u * i, 4u, false, 0u));
              else
                (void)mem_op (e, addr + 4u * i, 4u, true, get_s (e, first + i));
            }
          if (w)
            set_reg (e, rn, p ? base - imm8 * 4u : base + imm8 * 4u);
          return true;
        }
    }

  return false;
}

static void
it_advance (uint32_t* xpsr)
{
  uint32_t it = ((*xpsr >> 25) & 3u) | ((*xpsr >> 8) & 0xFCu);
  if (it == 0u)
    return;
  if ((it & 7u) == 0u)
    it = 0u;
  else
    it = (it & 0xE0u) | ((it << 1) & 0x1Fu);
  *xpsr = (*xpsr & ~(0x06000000u | 0x0000FC00u)) | ((it & 3u) << 25)
          | ((it & 0xFCu) << 8);
}

/* Thread mode privileged again (user mode). */
static __attribute__ ((noinline)) void
priv_on (void)
{
  uint32_t c;
  __asm__ volatile ("mrs %0, control" : "=r"(c));
  __asm__ volatile ("msr control, %0" ::"r"(c & ~1u));
}

/* Return from the exception into arm_task_finish (slot, rc). */
static __attribute__ ((noinline)) void
end_task_at (uint32_t* frame, uint32_t rc)
{
  priv_on ();
  frame[0] = g_cur_slot;
  frame[1] = rc;
  frame[5] = 0u; /* lr: arm_task_finish never returns */
  frame[6] = (uint32_t)(uintptr_t)arm_task_finish & ~1u;
  frame[7] = (frame[7] & (1u << 9)) | (1u << 24); /* keep the stack-align bit; Thumb, no IT */
}

void
arm_fault_handler (arm_exc_t* x)
{
  uint32_t cfsr  = REG32 (SCB_CFSR);
  uint8_t  mmfsr = (uint8_t)(cfsr & 0xFFu);
  uint32_t hfsr  = REG32 (SCB_HFSR);
  uint32_t mmfar = REG32 (SCB_MMFAR);

  uint32_t* frame   = (uint32_t*)(uintptr_t)((x->exc_return & 4u) ? x->psp : x->msp);
  bool      fp_ext  = ((x->exc_return & 0x10u) == 0u);
  uint32_t  fwords  = fp_ext ? 26u : 8u;
  uint32_t  sp_val  = (uint32_t)(uintptr_t)(frame + fwords)
                      + ((frame[7] & (1u << 9)) ? 4u : 0u);

  /* User mode: a fetch from the supervisor. Its return from app_entry ends
   * it; a call of its API runs privileged, back through arm_user_drop. */
  if ((mmfsr & 1u) && GUEST_BRIDGE->tasks[g_cur_slot].user[1])
    {
      const uint32_t  pc  = frame[6] | 1u;
      const uint32_t* api = (const uint32_t*)&g_arm_api;
      unsigned        i   = 0u;
      /* Its branch into the app, or the isb before it (an interrupt came
       * between the two: the return from it fetches without privilege). */
      if (pc == ((uint32_t)(uintptr_t)arm_user_go | 1u)
          || pc == ((uint32_t)(uintptr_t)arm_user_isb | 1u))
        {
          REG32 (SCB_CFSR) = 1u;
          frame[6]         = frame[4] & ~1u;
          return;
        }
      while (i < sizeof (g_arm_api) / 4u && api[i] != pc)
        i++;
      if (pc == (uint32_t)(uintptr_t)arm_user_ret)
        {
          REG32 (SCB_CFSR) = 1u;
          end_task_at (frame, frame[0]);
          frame[6] = (uint32_t)(uintptr_t)arm_task_exit & ~1u; /* its atexit functions, destructors */
          return;
        }
      if (i < sizeof (g_arm_api) / 4u || arm_rt_gate (pc))
        {
          REG32 (SCB_CFSR) = 1u;
          g_ulr[g_cur_slot] = frame[5];
          frame[5]          = (uint32_t)(uintptr_t)arm_user_drop;
          priv_on ();
          return;
        }
    }

  /* User mode: a load or store in its libraries' window or in a region its
   * heap grew by: MPU region 5 is that one now, and it goes on. */
  const uint32_t* u = GUEST_BRIDGE->tasks[g_cur_slot].user;
  if ((mmfsr & (MMFSR_DACCVIOL | MMFSR_MMARVALID)) == (MMFSR_DACCVIOL | MMFSR_MMARVALID) && u[1])
    {
      uint32_t rlar = u[7];
      uint32_t rbar = rlar && mmfar - (u[6] & ~31u) <= (rlar | 31u) - (u[6] & ~31u) ? u[6] : arm_rt_rgn (mmfar, &rlar);
      if (rbar)
        {
          REG8 (SCB_CFSR)  = mmfsr;
          REG32 (MPU_RNR)  = 5u;
          REG32 (MPU_RBAR) = rbar;
          REG32 (MPU_RLAR) = rlar;
          __asm__ volatile ("dsb");
          return;
        }
    }

  if ((mmfsr & (MMFSR_DACCVIOL | MMFSR_MMARVALID))
          == (MMFSR_DACCVIOL | MMFSR_MMARVALID)
      && (mmfar - 0x60000000u) < 0x10000000u)
    {
      REG8 (SCB_CFSR) = mmfsr;
      if (x->kind == 1u && (hfsr & HFSR_FORCED))
        REG32 (SCB_HFSR) = HFSR_FORCED;

      emu_t e    = { 0 };
      e.x        = x;
      e.f        = frame;
      e.sp_value = sp_val;
      e.fp_ext   = fp_ext;

      uint32_t pc   = frame[6];
      uint16_t hw1  = *(const uint16_t*)(uintptr_t)pc;
      uint16_t top5 = hw1 >> 11;
      bool     is32 = (top5 == 0x1Du || top5 == 0x1Eu || top5 == 0x1Fu);
      uint16_t hw2  = is32 ? *(const uint16_t*)(uintptr_t)(pc + 2u) : 0u;
      bool     ok   = is32 ? decode32 (&e, hw1, hw2) : decode16 (&e, hw1);

      if (ok && !e.failed)
        {
          if (!e.branched)
            frame[6] = pc + (is32 ? 4u : 2u);
          it_advance (&frame[7]);
          GUEST_BRIDGE->fault_count++;
          return;
        }
      GUEST_BRIDGE->bad_insn = is32 ? (((uint32_t)hw1 << 16) | hw2) : hw1;
      GUEST_BRIDGE->bad_va   = e.fail_va ? e.fail_va : mmfar;
    }
  else
    {
      GUEST_BRIDGE->bad_va   = mmfar;
      GUEST_BRIDGE->bad_insn = REG32 (SCB_CFSR);
    }

  GUEST_BRIDGE->bad_mcause = (x->kind << 16) | mmfsr | 0x8000u;
  GUEST_BRIDGE->bad_mepc   = frame[6];

  /* End the task, not the supervisor: return from the exception into
   * arm_task_finish (slot, -99) on the task's own stack, which marks it
   * done and switches back to the scheduler loop (as rv_sup's
   * rv_abort_task does). The other guests and Core 0's requests (a flash
   * park, a kill) go on being served. */
  if (cfsr & (1u << 20)) /* STKOF: no frame was stacked; a new one at its stack's top */
    {
      frame = (uint32_t*)(uintptr_t)(((GUEST_BRIDGE->tasks[g_cur_slot].stack_top & ~7u) - 32u));
      frame[7] = 0u;
      __asm__ volatile ("msr psp, %0" ::"r"(frame));
      x->exc_return |= 1u << 4;         /* a frame without FP registers */
      REG32 (0xE000EF34u) &= ~1u;       /* FPCCR.LSPACT: no lazy save into the old frame */
    }
  REG32 (SCB_CFSR) = REG32 (SCB_CFSR); /* write-1-to-clear */
  if (x->kind == 1u)
    REG32 (SCB_HFSR) = HFSR_FORCED;
  end_task_at (frame, (uint32_t)-99);
}

/* SysTick, 50 Hz: end the running task if it must (stop_req 2, kill -9) and
 * is in its own code, not in the supervisor. */
void
arm_tick_handler (uint32_t* frame)
{
  if (GUEST_BRIDGE->tasks[g_cur_slot].stop_req != 2u || !g_task_live[g_cur_slot]
      || frame[6] - APP_STORE_BASE >= APP_STORE_MB * 0x100000u)
    return;
  end_task_at (frame, (uint32_t)-9);
}

/* -------------------------------------------------------------------------
 * Native ARM unix_api_t Syscall Table (forwards over 0x2007F000 to RV32 Root)
 * ------------------------------------------------------------------------- */

static void arm_sys_sleep_ms (uint32_t ms);
static int  arm_sys_should_stop (void);

/* Files and pipes: the other core never waits, this task does. */
static int32_t
arm_sys_call (uint32_t op, uint32_t a, uint32_t b, uint32_t c)
{
  uint32_t done = 0u; /* a write: the bytes that are out */
  for (;;)
    {
      int32_t r = arm_rpc (RV_RPC_CALL, op, a, b, c, 0);
      if (r == -U_EAGAIN)
        {
          r = -U_EINTR;
          if (!arm_sys_should_stop ())
            {
              arm_sys_sleep_ms (2u);
              continue;
            }
        }
      else if (op == U_CALL_WRITE && r > 0)
        {
          done += (uint32_t)r;
          b += (uint32_t)r;
          c -= (uint32_t)r;
          if (c != 0u)
            continue;
        }
      return done ? (int32_t)done : r;
    }
}

/* A task in user mode passed p (len 0: a string): may it use it itself?
 * Its MPU regions 1..3 and window (user pairs), the regions its heap grew
 * by, the flash to read. Not: it ends with -99, as for an access of its own. */
static int
arm_str_end (const char* c, uint32_t hi)
{
  while ((uint32_t)(uintptr_t)c < hi && *c)
    c++;
  return (uint32_t)(uintptr_t)c < hi;
}

static void
arm_user_ptr (const void* p, uint32_t len, int write)
{
  const uint32_t* u  = GUEST_BRIDGE->tasks[g_cur_slot].user;
  const uint32_t  va = (uint32_t)(uintptr_t)p;
  uint32_t        rlar, hi = !write && va - 0x10000000u < 0x01000000u ? 0x11000000u : 0u;
  if (u[1] == 0u)
    return;
  for (unsigned r = 0u; r < 8u && hi == 0u; r += 2u)
    if ((u[r + 1u] & 1u) && va - (u[r] & ~31u) <= (u[r + 1u] | 31u) - (u[r] & ~31u))
      hi = (u[r + 1u] | 31u) + 1u;
  if (hi == 0u && arm_rt_rgn (va, &rlar))
    hi = (rlar | 31u) + 1u;
  if (hi != 0u && (len ? va + len - 1u >= va && va + len - 1u < hi : arm_str_end (p, hi)))
    return;
  GUEST_BRIDGE->bad_mcause = 0u;
  GUEST_BRIDGE->bad_mepc   = 0u;
  GUEST_BRIDGE->bad_va     = va;
  arm_task_finish (g_cur_slot, -99);
}

static void
arm_sys_puts (const char* s)
{
  if (s)
    {
      arm_user_ptr (s, 0u, 0);
      (void)arm_sys_call (U_CALL_WRITE, 1u, (uint32_t)(uintptr_t)s, strlen (s));
    }
}

static void
arm_sys_put_hex (const char* p, uint32_t v)
{
  (void)arm_sys_call (GUEST_CALL_PUT_HEX, (uint32_t)(uintptr_t)p, v, 0u);
}

static void
arm_sys_put_dec (const char* p, uint32_t v)
{
  (void)arm_sys_call (GUEST_CALL_PUT_DEC, (uint32_t)(uintptr_t)p, v, 0u);
}

/* A call whose answer is rpc_out. */
static __attribute__ ((noinline)) uint32_t
rpc_out (uint32_t op, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
  uint32_t out = 0u;
  (void)arm_rpc (op, a, b, c, d, &out);
  return out;
}

static void*
arm_sys_mmap (void* addr, size_t len, uint32_t prot, uint32_t flags)
{
  return (void*)(uintptr_t)rpc_out (RV_RPC_MMAP, (uint32_t)(uintptr_t)addr, (uint32_t)len, prot,
                                    flags);
}

static int
arm_sys_munmap (void* addr, size_t len)
{
  return (int)arm_rpc (RV_RPC_MUNMAP, (uint32_t)(uintptr_t)addr, (uint32_t)len,
                       0u, 0u, 0);
}

static int
arm_sys_mprotect (void* addr, size_t len, uint32_t prot)
{
  return (int)arm_rpc (RV_RPC_MPROTECT, (uint32_t)(uintptr_t)addr,
                       (uint32_t)len, prot, 0u, 0);
}

static void*
arm_sys_vmalloc (size_t bytes)
{
  return (void*)(uintptr_t)rpc_out (RV_RPC_VMALLOC, (uint32_t)bytes, 0u, 0u, 0u);
}

static void
arm_sys_vfree (void* ptr)
{
  (void)arm_rpc (RV_RPC_VFREE, (uint32_t)(uintptr_t)ptr, 0u, 0u, 0u, 0);
}

static uint32_t
arm_sys_getpid (void)
{
  return rpc_out (RV_RPC_GETPID, 0u, 0u, 0u, 0u);
}

static uint32_t
arm_sys_getcpu (void)
{
  return 1u; /* ARM Cortex-M33 guest runs on Core 1! */
}

static uint32_t
arm_sys_getasid (void)
{
  return rpc_out (RV_RPC_GETASID, 0u, 0u, 0u, 0u);
}

static uint32_t
arm_sys_cycles (void)
{
  return REG32 (0xE0001004u); /* DWT->CYCCNT */
}

static int
arm_sys_write_file (const char* name, const void* data, uint32_t len)
{
  return (int)arm_rpc (RV_RPC_WRITE_FILE, (uint32_t)(uintptr_t)name,
                       (uint32_t)(uintptr_t)data, len, 0u, 0);
}

static int
arm_sys_read_file (const char* name, void* dst, uint32_t max_len,
                   uint32_t* out_len)
{
  uint32_t got = 0u;
  int      r   = (int)arm_rpc (RV_RPC_READ_FILE, (uint32_t)(uintptr_t)name,
                               (uint32_t)(uintptr_t)dst, max_len, 0u, &got);
  if (out_len)
    {
      arm_user_ptr (out_len, 4u, 1);
      *out_len = got;
    }
  return r;
}

static void
arm_sys_yield (void)
{
  arm_yield_to_sched ();
}

static int
arm_sys_thread_create (upic_thread_fn fn, uint32_t arg)
{
  (void)fn;
  (void)arg;
  return -1; /* Core 1 ARM guest uses cooperative multi-process slots */
}

static int
arm_sys_thread_join (int tid)
{
  (void)tid;
  return -1;
}

static void
arm_sys_sleep_ms (uint32_t ms)
{
  g_task_wake_us[g_cur_slot]  = timer_us () + ms * 1000u;
  g_task_sleeping[g_cur_slot] = 1u;
  arm_yield_to_sched ();
}

static int
arm_sys_should_stop (void)
{
  return GUEST_BRIDGE->tasks[g_cur_slot].stop_req ? 1 : 0;
}

static void*
arm_sys_shm_open (const char* name, size_t bytes, uint32_t flags)
{
  return (void*)(uintptr_t)rpc_out (RV_RPC_SHM_OPEN, (uint32_t)(uintptr_t)name, (uint32_t)bytes,
                 flags, 0u);
}

static int
arm_sys_shm_close (const char* name)
{
  return (int)arm_rpc (RV_RPC_SHM_CLOSE, (uint32_t)(uintptr_t)name, 0u, 0u, 0u,
                       0);
}

static int
arm_sys_shm_unlink (const char* name)
{
  return (int)arm_rpc (RV_RPC_SHM_UNLINK, (uint32_t)(uintptr_t)name, 0u, 0u, 0u,
                       0);
}

static int
arm_sys_getc_nonblock (void)
{
  int c = (int)arm_rpc (RV_RPC_GETC_NONBLOCK, 0u, 0u, 0u, 0u, 0);
  return c >= 0 ? c : -1;
}

static int
arm_sys_getc (void)
{
  while (!GUEST_BRIDGE->tasks[g_cur_slot].stop_req)
    {
      int c = (int)arm_rpc (RV_RPC_GETC_NONBLOCK, 0u, 0u, 0u, 0u, 0);
      if (c >= 0)
        return c;
      if (c == -2) /* the end of the file or pipe it reads */
        break;
      arm_sys_sleep_ms (5u);
    }
  return -1;
}

static uint32_t
arm_sys_atomic_add (volatile uint32_t* addr, uint32_t delta)
{
  uint32_t va = (uint32_t)(uintptr_t)addr;
  if ((va - 0x60000000u) < 0x10000000u)
    return rpc_out (RV_RPC_VMEM_AMO, va, 0x00u, delta, 0u);
  arm_user_ptr ((const void*)addr, 4u, 1);
  if (va - 0x20000000u >= 0x82000u)
    {
      /* Not in SRAM: exclusive access does not work there (PSRAM); SIO
       * spinlock 31, tlb_smmu's. */
      while (REG32 (0xD000017Cu) == 0u)
        ;
      __asm__ volatile ("dmb" ::: "memory");
      const uint32_t old = *addr;
      *addr              = old + delta;
      __asm__ volatile ("dmb" ::: "memory");
      REG32 (0xD000017Cu) = 1u;
      return old;
    }
  return __atomic_fetch_add (addr, delta, __ATOMIC_SEQ_CST);
}

static int
arm_sys_vread (const void* va, void* dst, uint32_t len)
{
  return (int)arm_rpc (RV_RPC_VREAD, (uint32_t)(uintptr_t)va,
                       (uint32_t)(uintptr_t)dst, len, 0u, 0);
}

static int
arm_sys_vwrite (void* va, const void* src, uint32_t len)
{
  return (int)arm_rpc (RV_RPC_VWRITE, (uint32_t)(uintptr_t)va,
                       (uint32_t)(uintptr_t)src, len, 0u, 0);
}

static __attribute__ ((noinline)) void*
flash_view (uint32_t op, const char* name, uint32_t* size, uint32_t rw)
{
  uint32_t out = 0u;
  int32_t  sz  = arm_rpc (op, (uint32_t)(uintptr_t)name, rw, 0u, 0u, &out);
  if (sz < 0)
    return 0;
  if (size)
    {
      arm_user_ptr (size, 4u, 1);
      *size = (uint32_t)sz;
    }
  return (void*)(uintptr_t)out;
}

static const void*
arm_sys_flash_map (const char* name, uint32_t* size)
{
  return flash_view (RV_RPC_FLASH_MAP, name, size, 0u);
}

static void*
arm_sys_flash_mmap (const char* name, uint32_t* size)
{
  return flash_view (RV_RPC_FLASH_MMAP, name, size, 0u);
}

static void*
arm_sys_flash_mmap_rw (const char* name, uint32_t* size)
{
  return flash_view (RV_RPC_FLASH_MMAP, name, size, 1u);
}

const unix_api_t g_arm_api = { /* also vector word 8 (Core 0 reads it) */
  arm_sys_puts,          arm_sys_put_hex,       arm_sys_put_dec,
  arm_sys_mmap,          arm_sys_munmap,        arm_sys_mprotect,
  arm_sys_vmalloc,       arm_sys_vfree,         arm_sys_getpid,
  arm_sys_getcpu,        arm_sys_getasid,       arm_sys_cycles,
  arm_sys_write_file,    arm_sys_read_file,     arm_sys_yield,
  arm_sys_thread_create, arm_sys_thread_join,   arm_sys_sleep_ms,
  arm_sys_should_stop,   arm_sys_shm_open,      arm_sys_shm_close,
  arm_sys_shm_unlink,    arm_sys_getc,          arm_sys_getc_nonblock,
  arm_sys_atomic_add,    arm_sys_vread,         arm_sys_vwrite,
  arm_sys_flash_map,     arm_sys_flash_mmap,    arm_sys_flash_mmap_rw,
  arm_sys_call
};

static __attribute__ ((noinline)) void
arm_task_end (uint32_t slot, int32_t rc)
{
  g_task_live[slot]                 = 0u;
  g_task_sleeping[slot]             = 0u;
  GUEST_BRIDGE->tasks[slot].exit_code = rc;
  __asm__ volatile ("dmb" ::: "memory");
  GUEST_BRIDGE->tasks[slot].state   = RV_TASK_DONE;
}

void
arm_task_finish (uint32_t slot, int32_t rc)
{
  arm_task_end (slot, rc);
  arm_ctx_switch (&g_task_sp[slot], g_sched_sp, 0u);
}

static void
arm_prepare_task (uint32_t slot)
{
  rv_task_slot_t* t  = &GUEST_BRIDGE->tasks[slot];
  uint32_t*       sp = (uint32_t*)(uintptr_t)(t->stack_top & ~7u);
  /* Match arm_ctx_switch frame: 16 words s16-s31 (low) + 9 words r4-r11,pc (high) */
  sp -= 25u;
  for (unsigned i = 0u; i < 25u; ++i)
    sp[i] = 0u;
  sp[19] = slot;                                            /* r7 = slot */
  sp[24] = ((uint32_t)(uintptr_t)arm_task_trampoline) | 1u; /* pc */

  g_task_sp[slot]       = sp;
  g_task_sleeping[slot] = 0u;
  g_task_live[slot]     = 1u;
  t->state              = RV_TASK_RUNNING;
  __asm__ volatile ("dsb sy\n\tisb" ::: "memory");
  t->cmd                = 0u;
}

void
arm_sup_main (void)
{
  arm_mpu_install ();
  REG32 (0xE000EDFCu) |= 1u << 24; /* DEMCR.TRCENA, then DWT CYCCNTENA: sys_cycles */
  REG32 (0xE0001000u) |= 1u;

  rv_bridge_t* b = GUEST_BRIDGE;
  for (unsigned i = 0u; i < RV_MAX_TASKS; ++i)
    {
      g_task_live[i]     = 0u;
      g_task_sleeping[i] = 0u;
    }

  __asm__ volatile ("dmb" ::: "memory");
  b->sup_alive = ARM_SUP_ALIVE_MAGIC;

  /* SysTick every 20 ms at 250 MHz, lowest priority. A prime number of
   * cycles: against a loop of any length it moves on at each tick, and so
   * finds the task in its own code at some time. */
  REG32 (0xE000ED20u) |= 0xFF000000u;
  REG32 (0xE000E014u) = 4999999u - 1u;
  REG32 (0xE000E018u) = 0u;
  REG32 (0xE000E010u) = 7u;
  __asm__ volatile ("cpsie i");

  uint32_t rr = 0u;
  for (;;)
    {
      if (b->sup_halt_req)
        {
          /* Parked for a flash write on Core 0 (XIP is off): stay in this
           * SRAM loop until Core 0 clears sup_halt_req, then resume. */
          __asm__ volatile ("dmb" ::: "memory");
          b->sup_halted = 1u;
          /* Busy-wait: a temporary park must notice the release (WFI
           * would sleep forever with interrupts off). */
          while (b->sup_halt_req)
            __asm__ volatile ("dmb" ::: "memory");
          b->sup_halted = 0u;
          __asm__ volatile ("dmb" ::: "memory");
        }

      for (unsigned i = 0u; i < RV_MAX_TASKS; ++i)
        if (b->tasks[i].cmd == 1u && !g_task_live[i])
          arm_prepare_task (i);

      uint32_t now = timer_us ();
      for (unsigned step = 0u; step < RV_MAX_TASKS; ++step)
        {
          uint32_t idx = (rr + step) % RV_MAX_TASKS;
          if (!g_task_live[idx])
            continue;
          /* kill -9: a task that is switched out is at a safe point, so it
           * just does not run again. The interrupt alone will not do: it must
           * find the task in its own code, where one that sleeps hardly is. */
          if (b->tasks[idx].stop_req == 2u)
            {
              arm_task_end (idx, -9);
              continue;
            }
          if (g_task_sleeping[idx])
            {
              if (b->tasks[idx].stop_req
                  || (int32_t)(now - g_task_wake_us[idx]) >= 0)
                g_task_sleeping[idx] = 0u;
              else
                continue;
            }
          g_cur_slot = idx;
          rr         = (idx + 1u) % RV_MAX_TASKS;
          /* The task runs on PSP, with its stack's bottom as the limit. In
           * user mode the MPU lets it reach the app store (region 0, its
           * code), its block, its stack, its globals block; nothing else,
           * but region 5, loaded at its faults (arm_fault_handler). */
          const uint32_t* u = b->tasks[idx].user;
          if (u[1])
            {
              /* RBAR_An, RLAR_An: region (RNR & ~3) + n, so RNR 0 for 1..3 */
              REG32 (MPU_RNR)         = 0u;
              REG32 (MPU_RBAR + 8u)   = u[0]; /* region 1: its block */
              REG32 (MPU_RLAR + 8u)   = u[1];
              REG32 (MPU_RBAR + 16u)  = u[2]; /* region 2: its stack */
              REG32 (MPU_RLAR + 16u)  = u[3];
              REG32 (MPU_RBAR + 24u)  = u[4]; /* region 3: its globals block */
              REG32 (MPU_RLAR + 24u)  = u[5];
              REG32 (MPU_RNR)         = 5u;
              REG32 (MPU_RLAR)        = 0u;
              __asm__ volatile ("dsb");
            }
          arm_ctx_switch (&g_sched_sp, g_task_sp[idx], (b->tasks[idx].stack_lo + 7u) & ~7u);
          break;
        }
    }
}
