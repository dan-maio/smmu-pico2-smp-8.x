/*
 * tlb_emulate_rv.c - Hazard3 RV32I, A, C and Zcb instruction emulator with
 *                    inline 32-entry 2-way ASID Software TLB fast path.
 *
 * Hooks directly into micro-os-plus-iii-riscv's weak riscv_trap_exception_hook()
 * (src/trap.cpp); apps in U-mode need patches/micro-os-plus-iii-riscv too.
 *
 * Note on ctx_t (micro-os-plus-iii-riscv/include/port_ctx.hpp):
 *   - frame[0]        = mepc (x0 is hardwired 0)
 *   - frame[1..31]    = x1..x31 ; for a trap from M-mode x2 (sp) is implicit:
 *                       frame + 144u (PORT_CTX_SIZE); from U-mode it is in its slot
 *   - Hazard3 hardwires mtval = 0 on RP2350, so VA is always decoded from mepc!
 */

#include "tlb_internal.h"

#include <tlb_smmu/port.h>
#include <tlb_smmu/rv_decode.h>

#include <string.h>

/* Matches ctx_t in micro-os-plus-iii-riscv/include/port_ctx.hpp on RV32 (no FPU). */
#define RV_CTX_SIZE_BYTES 144u
#define RV_CTX_MSTATUS    32u /* word index of the saved mstatus */

static inline uint32_t
rv_get_reg (const uint32_t* x, uint32_t sp_val, uint32_t r)
{
  if (r == 0u)
    return 0u;
  if (r == 2u)
    return sp_val;
  return x[r];
}

static inline void
rv_set_reg (uint32_t* x, uint32_t r, uint32_t v)
{
  if (r != 0u && r != 2u)
    x[r] = v;
}

/* Inline 32-entry 2-way ASID Software TLB fast path (called with lock held). */
static inline bool
fast_tlb_rv_l (uint32_t va, unsigned size, bool write, uint32_t* val)
{
  if (tlb_g.tlb_active_ways == 0u)
    return false;
  uint32_t off = va & TLB_PAGE_MASK;
  if (off + size > TLB_PAGE_SIZE)
    return false;

  unsigned     cpu = tlb_port_cpu_id ();
  tlb_space_t* cur = tlb_port_current_space ();
  uint16_t     asid = cur ? cur->asid : 0u;
  uint32_t     vpn  = (va - tlb_g.cfg.window_base) >> TLB_PAGE_SHIFT;

  tlb_entry_t* e = tlb_lookup_l (cpu, asid, vpn);
  if (!e)
    return false;
  if (write && !(e->prot & TLB_PROT_WRITE))
    return false;
  if (!write && !(e->prot & TLB_PROT_READ))
    return false;

  uint8_t* p = e->base + off;
  e->pte->flags |= TLB_PTE_ACCESSED;
  if (write)
    {
      e->pte->flags |= TLB_PTE_DIRTY;
      if (size == 4u)
        memcpy (p, val, 4u);
      else if (size == 2u)
        {
          uint16_t v16 = (uint16_t)*val;
          memcpy (p, &v16, 2u);
        }
      else
        *p = (uint8_t)*val;
      tlb_excl_invalidate_l (va, size);
      tlb_g.st.writes++;
    }
  else
    {
      if (size == 4u)
        {
          uint32_t v32 = 0u;
          memcpy (&v32, p, 4u);
          *val = v32;
        }
      else if (size == 2u)
        {
          uint16_t v16 = 0u;
          memcpy (&v16, p, 2u);
          *val = v16;
        }
      else
        *val = *p;
      tlb_g.st.reads++;
    }
  return true;
}

static inline int
rv_mem_op_l (uint32_t va, unsigned size, bool write, uint32_t* val)
{
  if (fast_tlb_rv_l (va, size, write, val))
    return TLB_OK;
  return tlb_access_l (va, size, write, val);
}

/* Memory outside the window that a trapped instruction may touch: SRAM and
 * the XIP bus (flash, PSRAM). Anything else would fault again, in here. */
static inline bool
rv_plain_mem (uint32_t va, unsigned size, bool write)
{
  if (va - 0x20000000u <= 0x82000u - size)
    return true;
  return va >= (write ? 0x11000000u : 0x10000000u) && va <= 0x12000000u - size;
}

/* One access of 1, 2 or 4 bytes at any alignment, byte by byte when it is
 * misaligned (the hart traps on those), in the window or in plain memory. */
static int
rv_any_op_l (uint32_t va, unsigned size, bool write, uint32_t* val)
{
  const bool win = tlb_in_window (va);
  if (win && (va & (size - 1u)) == 0u)
    return rv_mem_op_l (va, size, write, val);
  uint32_t v = write ? *val : 0u;
  if (win && !write)
    {
      for (unsigned i = 0u; i < size; ++i)
        {
          uint32_t b  = 0u;
          int      rc = tlb_in_window (va + i) ? rv_mem_op_l (va + i, 1u, false, &b)
                                               : TLB_E_FAULT;
          if (rc != TLB_OK)
            return rc;
          v |= b << (8u * i);
        }
      *val = v;
      return TLB_OK;
    }
  if (win)
    {
      /* All of it must be writable before any byte is written. */
      if (!tlb_in_window (va + size - 1u))
        return TLB_E_FAULT;
      if (((va ^ (va + size - 1u)) & ~TLB_PAGE_MASK) != 0u)
        {
          uint32_t b  = 0u;
          int      rc = rv_mem_op_l (va + size - 1u, 1u, false, &b);
          if (rc == TLB_OK)
            rc = rv_mem_op_l (va + size - 1u, 1u, true, &b);
          if (rc != TLB_OK)
            return rc;
        }
      for (unsigned i = 0u; i < size; ++i)
        {
          uint32_t b  = (v >> (8u * i)) & 0xFFu;
          int      rc = rv_mem_op_l (va + i, 1u, true, &b);
          if (rc != TLB_OK)
            return rc;
        }
      return TLB_OK;
    }
  if (!rv_plain_mem (va, size, write))
    return TLB_E_FAULT;
  if ((va & (size - 1u)) == 0u)
    { /* aligned: one access, not torn */
      volatile void* q = (volatile void*)(uintptr_t)va;
      if (size == 4u)
        write ? (void)(*(volatile uint32_t*)q = v) : (void)(*val = *(volatile uint32_t*)q);
      else if (size == 2u)
        write ? (void)(*(volatile uint16_t*)q = (uint16_t)v) : (void)(*val = *(volatile uint16_t*)q);
      else
        write ? (void)(*(volatile uint8_t*)q = (uint8_t)v) : (void)(*val = *(volatile uint8_t*)q);
      return TLB_OK;
    }
  volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)va;
  for (unsigned i = 0u; i < size; ++i)
    if (write)
      p[i] = (uint8_t)(v >> (8u * i));
    else
      v |= (uint32_t)p[i] << (8u * i);
  if (!write)
    *val = v;
  return TLB_OK;
}

/* Was the trapped code in U-mode? (mstatus.MPP) */
static inline bool
rv_from_user (const uint32_t* x)
{
  return ((x[RV_CTX_MSTATUS] >> 11) & 3u) == 0u;
}

/* U-mode apps, if the system has them. An ecall: true if it was served. An
 * access outside the window: 0 it may not, 1 it may, 2 it may, and now the
 * PMP lets it: do it again; 3 it may, the OS's data: emulated; 4 a load
 * that reads 0 (what it would read outside the trap). A fetch it
 * may not make, an illegal instruction: true if the OS took it over. */
__attribute__ ((weak)) bool
tlb_port_user_ecall (uint32_t* x)
{
  (void)x;
  return false;
}

__attribute__ ((weak)) bool
tlb_port_user_call (uint32_t* x)
{
  (void)x;
  return false;
}

__attribute__ ((weak)) bool
tlb_port_user_csr (uint32_t* x)
{
  (void)x;
  return false;
}

__attribute__ ((weak)) int
tlb_port_user_access (uint32_t va, uint32_t size, bool write)
{
  (void)va;
  (void)size;
  (void)write;
  return 0;
}

/* The fault could not be served: end the app, if the system lets it (the
 * trap then returns into its ending), else report it as any other trap. */
static bool
rv_app_fault (uint32_t* x, uint32_t sp_val, uint64_t mcause, bool has_va, uint32_t va,
              bool write)
{
  static const char* const what[8]
      = { "misaligned jump", "execution at a bad address", "illegal instruction",
          "breakpoint",      "misaligned access",          "invalid read",
          "misaligned access", "invalid write" };
  tlb_app_fault_t f;
  memset (&f, 0, sizeof f);
  f.pc     = x[0];
  f.lr     = x[1];
  f.sp     = sp_val;
  f.va     = va;
  f.has_va = has_va;
  f.write  = write;
  f.what   = (mcause < 8u) ? what[mcause] : "exception";
  f.irq_on = (x[RV_CTX_MSTATUS] & (1u << 7)) != 0u; /* mstatus.MPIE */
  if (!tlb_port_app_fault (&f))
    return false;
  x[10] = f.arg[0];
  x[11] = f.arg[1];
  x[12] = f.arg[2];
  x[RV_CTX_MSTATUS] |= 1u << 7; /* MPIE: the app's end runs with interrupts on */
  if (rv_from_user (x))
    {
      /* To the OS: M-mode, on its OS stack just above this frame (the rest
       * above is no longer needed). sp = the frame's top keeps mscratch 0;
       * otherwise the traps would put their frames in the stack it runs on. */
      x[2] = x[10] = (uint32_t)(uintptr_t)x + RV_CTX_SIZE_BYTES;
      x[RV_CTX_MSTATUS] |= 3u << 11;
    }
  x[1]  = 0u;
  x[0]  = f.entry;
  return true;
}

/* cm.push, cm.pop, cm.popret, cm.popretz of a U-mode app (Zcmp: up to 13
 * registers at sp). Not emulated: the PMP entries for them are loaded and the
 * instruction starts again, as it may (sp changes last). False: not one of
 * these, or not its memory; *va is then the address. */
static bool
rv_user_push_pop (uint32_t pc, uint32_t sp, uint32_t* va)
{
  const uint32_t in = *(const volatile uint16_t*)(uintptr_t)pc;
  const uint32_t rl = (in >> 4) & 15u;
  if ((in & 0xE003u) != 0xA002u || (in & 0x1900u) != 0x1800u || rl < 4u)
    return false;
  const bool     push = (in & 0x0600u) == 0u;
  const uint32_t len  = 4u * (rl == 15u ? 13u : rl - 3u);
  const uint32_t base = rl == 15u ? 64u : (rl < 8u ? 16u : (rl < 12u ? 32u : 48u));
  const uint32_t lo   = push ? sp - len : sp + base + 16u * ((in >> 2) & 3u) - len;
  bool           more = false;
  for (uint32_t i = 0u; i < len; i += 4u)
    {
      const int may = tlb_port_user_access (lo + i, 4u, push);
      if (may == 0)
        {
          *va = lo + i;
          return false;
        }
      more = more || may == 2;
    }
  return more;
}

/* Exception hook called by micro-os-plus-iii-riscv/src/trap.cpp: loads,
 * stores and atomics in the window (access faults: the PMP denies it),
 * misaligned ones anywhere, and AMOs on PSRAM, which has no exclusive
 * access. What cannot be served ends the app that did it. */
bool
riscv_trap_exception_hook (void* frame_void, uint64_t mcause, uint64_t mtval)
{
  (void)mtval;
  uint32_t* x      = (uint32_t*)frame_void;
  const bool user  = rv_from_user (x);
#if defined(RISCV_USER_MODE)
  /* x2 holds the sp it had: the frame may be off its stack (trap.S). */
  uint32_t sp_val = x[2];
#else
  uint32_t sp_val = user ? x[2] : (uint32_t)(uintptr_t)frame_void + RV_CTX_SIZE_BYTES;
#endif

  if (mcause == 8u)
    return tlb_port_user_ecall (x);
  if (user && ((mcause == 1u && tlb_port_user_call (x)) || (mcause == 2u && tlb_port_user_csr (x))))
    return true;
  if (mcause < 4u || mcause > 7u || !tlb_g.ready)
    return (mcause < 4u) ? rv_app_fault (x, sp_val, mcause, false, 0u, false) : false;

  const uint32_t mepc = x[0];
  rv_mem_insn_t  d;
  if (!rv_decode_mem (mepc, x, sp_val, &d))
    {
      uint32_t va = 0u;
      if (user && (mcause == 5u || mcause == 7u) && rv_user_push_pop (mepc, sp_val, &va))
        return true;
      return rv_app_fault (x, sp_val, mcause, va != 0u, va, mcause >= 6u);
    }

  const bool win   = tlb_in_window (d.va);
  const bool write = d.op != RV_OP_LOAD && d.op != RV_OP_LR;
  bool       os    = false;
  if (user && !win)
    {
      /* What follows is done with the OS's rights: only what it may use. */
      const int may = tlb_port_user_access (d.va, d.size, write);
      if (may == 0)
        return rv_app_fault (x, sp_val, mcause, true, d.va, write);
      if (may == 2 && (d.va & (d.size - 1u)) == 0u)
        return true;
      if (may == 4 && d.op == RV_OP_LOAD)
        {
          rv_set_reg (x, d.rd, 0u);
          x[0] = mepc + d.len;
          return true;
        }
      os = may == 3;
    }
  if (!win && !os && (d.op == RV_OP_LOAD || d.op == RV_OP_STORE)
      && (d.va & (d.size - 1u)) == 0u)
    return rv_app_fault (x, sp_val, mcause, true, d.va, write); /* a real bus fault */

  uint32_t s = tlb_port_lock ();
  if (win)
    {
      tlb_g.st.faults++;
      tlb_prepare_l (NULL, d.va);
    }
  int rc = TLB_E_FAULT;

  switch (d.op)
    {
    case RV_OP_LOAD:
      {
        uint32_t v = 0u;
        rc         = rv_any_op_l (d.va, d.size, false, &v);
        if (rc == TLB_OK)
          rv_set_reg (x, d.rd, rv_load_ext (&d, v));
        break;
      }
    case RV_OP_STORE:
      {
        uint32_t v = rv_get_reg (x, sp_val, d.rs2);
        rc         = rv_any_op_l (d.va, d.size, true, &v);
        break;
      }
    case RV_OP_LR:
      if (win && (d.va & 3u) == 0u)
        {
          uint32_t v = 0u;
          rc         = rv_mem_op_l (d.va, 4u, false, &v);
          if (rc == TLB_OK)
            {
              tlb_excl_set_l (tlb_port_cpu_id (), d.va, sp_val);
              rv_set_reg (x, d.rd, v);
            }
        }
      break;
    case RV_OP_SC:
      if (win && (d.va & 3u) == 0u)
        {
          rc = TLB_OK;
          if (tlb_excl_check_l (tlb_port_cpu_id (), d.va, sp_val))
            {
              uint32_t v = rv_get_reg (x, sp_val, d.rs2);
              rc         = rv_mem_op_l (d.va, 4u, true, &v);
              if (rc == TLB_OK)
                rv_set_reg (x, d.rd, 0u);
            }
          else
            rv_set_reg (x, d.rd, 1u);
        }
      break;
    default: /* RV_OP_AMO */
      if ((d.va & 3u) != 0u)
        break;
      if (win)
        {
          tlb_space_t* sp  = tlb_port_current_space ();
          uint32_t     old = 0u, opv = rv_get_reg (x, sp_val, d.rs2);
          tlb_port_unlock (s);
          rc = tlb_space_amo (sp, d.va, d.f5, opv, &old);
          s  = tlb_port_lock ();
          if (rc == TLB_OK)
            rv_set_reg (x, d.rd, old);
        }
      else if (d.va - 0x11000000u < 0x01000000u)
        {
          volatile uint32_t* p   = (volatile uint32_t*)(uintptr_t)d.va;
          const uint32_t     old = *p;
          *p                     = rv_amo_op (d.f5, old, rv_get_reg (x, sp_val, d.rs2));
          rv_set_reg (x, d.rd, old);
          rc = TLB_OK;
        }
      break;
    }

  if (rc == TLB_OK)
    {
      x[0] = mepc + d.len;
      tlb_port_unlock (s);
      return true;
    }
  if (!win)
    {
      tlb_port_unlock (s);
      return rv_app_fault (x, sp_val, mcause, true, d.va, write);
    }

  /* Fault (unmapped / guard / protect): record info & invoke segv_hook if set. */
  tlb_space_t* cur    = tlb_port_current_space ();
  tlb_last_fault.va   = d.va;
  tlb_last_fault.pc   = mepc;
  tlb_last_fault.insn = d.insn;
  tlb_last_fault.asid = cur ? cur->asid : 0u;
  tlb_last_fault.cpu  = (uint8_t)tlb_port_cpu_id ();
  tlb_last_fault.reason
      = (uint8_t)((rc == TLB_E_ACCESS)
                      ? TLB_FAULT_PROTECT
                      : ((rc == TLB_E_NOMEM) ? TLB_FAULT_NOMEM
                                             : TLB_FAULT_UNMAPPED));
  tlb_last_fault.write = write ? 1u : 0u;
  tlb_last_fault.size  = d.size;

  tlb_segv_hook_t hook = tlb_g.cfg.segv_hook;
  void*           hctx = tlb_g.cfg.segv_ctx;
  tlb_port_unlock (s);

  if (hook && hook (&tlb_last_fault, hctx) != 0)
    {
      x[0] = mepc + d.len;
      return true;
    }
  return rv_app_fault (x, sp_val, mcause, true, d.va, write);
}

/* Stub for tlb_core.c (only called by ARM MemManage tlb_fault_dispatch). */
int
tlb_emulate_l (tlb_exc_t* x, uint32_t* frame, uint32_t sp_value, bool fp_ext,
               tlb_fault_info_t* info)
{
  (void)x;
  (void)frame;
  (void)sp_value;
  (void)fp_ext;
  (void)info;
  return TLB_E_FAULT;
}

/* No system above to end an app (posix tests, other ports): not handled. */
__attribute__ ((weak)) bool
tlb_port_app_fault (tlb_app_fault_t* f)
{
  (void)f;
  return false;
}
