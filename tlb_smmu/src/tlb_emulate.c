/*
 * tlb_emulate.c - Cortex-M33 Thumb-2 load/store/FP/atomic emulator with
 *                 inline 32-entry 2-way ASID Software TLB fast path.
 */

#include "tlb_internal.h"

#include <tlb_smmu/port.h>

#include <string.h>

#define G tlb_g

#define REG32(a)        (*(volatile uint32_t*)(a))
#define REG8(a)         (*(volatile uint8_t*)(a))
#define SCB_CFSR        0xE000ED28u
#define SCB_HFSR        0xE000ED2Cu
#define SCB_MMFAR       0xE000ED34u
#define MMFSR_DACCVIOL  (1u << 1)
#define MMFSR_MMARVALID (1u << 7)
#define HFSR_FORCED     (1u << 30)

typedef struct emu
{
  tlb_exc_t*        x;
  uint32_t*         f;
  uint32_t          sp_value;
  bool              fp_ext;
  bool              branched;
  bool              bad_reg;
  tlb_fault_info_t* info;
  int               reason;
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
      e->bad_reg = true;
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

#if defined(__ARM_FP)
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
#endif

static uint32_t
mem (emu_t* e, uint32_t va, unsigned size, bool write, uint32_t v)
{
  if (e->reason != 0)
    return 0u;
  int r = tlb_in_window (va)                           ? tlb_access_l (va, size, write, &v)
          : tlb_port_user_mem (va, size, write, &v) ? TLB_OK
                                                    : TLB_E_FAULT;
  if (r == TLB_OK)
    return v;

  tlb_fault_info_t* in = e->info;
  in->va               = va;
  in->write            = write ? 1u : 0u;
  in->size             = (uint8_t)size;
  in->reason           = (uint8_t)(r == TLB_E_ACCESS  ? TLB_FAULT_PROTECT
                                   : r == TLB_E_IO    ? TLB_FAULT_IO
                                   : r == TLB_E_NOMEM ? TLB_FAULT_NOMEM
                                                      : TLB_FAULT_UNMAPPED);
  if (G.cfg.segv_hook && G.cfg.segv_hook (in, G.cfg.segv_ctx) != 0)
    return 0u; /* hook requested skip */
  e->reason = in->reason;
  return 0u;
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
    set_reg (e, rt, extend (mem (e, addr, size, false, 0u), size, sign));
  else
    (void)mem (e, addr, size, true, get_reg (e, rt));
}

static void
multiple (emu_t* e, bool load, unsigned rn, uint32_t list, bool db, bool wb)
{
  unsigned n         = (unsigned)__builtin_popcount (list);
  uint32_t base      = get_reg (e, rn);
  uint32_t addr      = db ? base - 4u * n : base;
  uint32_t loaded_pc = 0u;
  bool     has_pc    = false;
  for (unsigned r = 0u; r < 16u; ++r)
    {
      if ((list & (1u << r)) == 0u)
        continue;
      if (load)
        {
          uint32_t v = mem (e, addr, 4u, false, 0u);
          if (r == 15u)
            {
              loaded_pc = v;
              has_pc    = true;
            }
          else
            set_reg (e, r, v);
        }
      else
        (void)mem (e, addr, 4u, true, get_reg (e, r));
      addr += 4u;
    }
  if (wb && !(load && (list & (1u << rn))))
    set_reg (e, rn, db ? base - 4u * n : base + 4u * n);
  if (has_pc)
    set_reg (e, 15u, loaded_pc);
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
      single (e, (top5 & 1u) != 0u, 4u, false, rt,
              get_reg (e, rn) + imm5 * 4u);
      return true;
    case 0x0E:
    case 0x0F:
      single (e, (top5 & 1u) != 0u, 1u, false, rt, get_reg (e, rn) + imm5);
      return true;
    case 0x10:
    case 0x11:
      single (e, (top5 & 1u) != 0u, 2u, false, rt,
              get_reg (e, rn) + imm5 * 2u);
      return true;
    case 0x12:
    case 0x13:
      single (e, (top5 & 1u) != 0u, 4u, false, (hw1 >> 8) & 7u,
              get_reg (e, 13u) + (hw1 & 0xFFu) * 4u);
      return true;
    case 0x18:
    case 0x19:
      multiple (e, (top5 & 1u) != 0u, (hw1 >> 8) & 7u, hw1 & 0xFFu, false,
                true);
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
        return true; /* PLD/PLI */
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
      unsigned cpu  = tlb_port_cpu_id ();

      if (p || w)
        {
          unsigned rt2  = (hw2 >> 8) & 15u;
          uint32_t imm  = (hw2 & 0xFFu) * 4u;
          uint32_t oa   = u ? base + imm : base - imm;
          uint32_t addr = p ? oa : base;
          if (l)
            {
              uint32_t v1 = mem (e, addr, 4u, false, 0u);
              uint32_t v2 = mem (e, addr + 4u, 4u, false, 0u);
              set_reg (e, rt, v1);
              set_reg (e, rt2, v2);
            }
          else
            {
              (void)mem (e, addr, 4u, true, get_reg (e, rt));
              (void)mem (e, addr + 4u, 4u, true, get_reg (e, rt2));
            }
          if (w)
            set_reg (e, rn, oa);
          return true;
        }

      if (!u)
        {
          uint32_t addr = base + (hw2 & 0xFFu) * 4u;
          if (l)
            {
              set_reg (e, rt, mem (e, addr, 4u, false, 0u));
              tlb_excl_set_l (cpu, addr, e->sp_value);
            }
          else
            {
              unsigned rd = (hw2 >> 8) & 15u;
              if (tlb_excl_check_l (cpu, addr, e->sp_value))
                {
                  (void)mem (e, addr, 4u, true, get_reg (e, rt));
                  set_reg (e, rd, 0u);
                }
              else
                set_reg (e, rd, 1u);
            }
          return true;
        }

      unsigned op3 = (hw2 >> 4) & 15u;
      unsigned size;
      bool     excl;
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
        default:  return false;
        }
      if (l)
        {
          set_reg (e, rt, mem (e, base, size, false, 0u));
          if (excl)
            tlb_excl_set_l (cpu, base, e->sp_value);
        }
      else if (!excl)
        (void)mem (e, base, size, true, get_reg (e, rt));
      else
        {
          unsigned rd = hw2 & 15u;
          if (tlb_excl_check_l (cpu, base, e->sp_value))
            {
              (void)mem (e, base, size, true, get_reg (e, rt));
              set_reg (e, rd, 0u);
            }
          else
            set_reg (e, rd, 1u);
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

#if defined(__ARM_FP)
  if ((hw1 & 0xFE00u) == 0xEC00u)
    {
      if ((hw2 & 0x0E00u) != 0x0A00u)
        return false;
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
                set_s (e, first + i, mem (e, addr + 4u * i, 4u, false, 0u));
              else
                (void)mem (e, addr + 4u * i, 4u, true, get_s (e, first + i));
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
                set_s (e, first + i, mem (e, addr + 4u * i, 4u, false, 0u));
              else
                (void)mem (e, addr + 4u * i, 4u, true, get_s (e, first + i));
            }
          if (w)
            set_reg (e, rn, p ? base - imm8 * 4u : base + imm8 * 4u);
          return true;
        }
      return false;
    }
#endif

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

int
tlb_emulate_l (tlb_exc_t* x, uint32_t* frame, uint32_t sp_value, bool fp_ext,
               tlb_fault_info_t* info)
{
  emu_t e    = { 0 };
  e.x        = x;
  e.f        = frame;
  e.sp_value = sp_value;
  e.fp_ext   = fp_ext;
  e.info     = info;

  uint32_t pc   = frame[6];
  uint16_t hw1  = *(const uint16_t*)pc;
  bool     wide = (hw1 >> 11) >= 0x1Du;
  uint16_t hw2  = wide ? *(const uint16_t*)(pc + 2u) : 0u;
  info->pc      = pc;
  info->insn    = wide ? ((uint32_t)hw1 << 16) | hw2 : (uint32_t)hw1;

  bool ok = wide ? decode32 (&e, hw1, hw2) : decode16 (&e, hw1);
  if (!ok || e.bad_reg)
    return TLB_FAULT_UNSUPPORTED;
  if (e.reason != 0)
    return e.reason;

  if (e.branched)
    frame[7] &= ~(0x06000000u | 0x0000FC00u);
  else
    {
      frame[6] = pc + (wide ? 4u : 2u);
      it_advance (&frame[7]);
    }
  return 0;
}

/* Inline fast path backed by the calling core's 32-entry 2-way ASID Software
 * TLB. Avoids the 2-level L1->L2 page-table walk completely on TLB hits! */
static inline __attribute__ ((always_inline)) bool
fast_tlb_l (tlb_exc_t* x, uint32_t* f, unsigned cpu, uint16_t lookup_asid)
{
  if (G.tlb_active_ways == 0u)
    return false;

  uint32_t  pc    = f[6];
  uint32_t  hw1   = *(const uint16_t*)pc;
  uint32_t* r4_11 = x->r4_r11;
  uint32_t  addr, rt, size, load, sign = 0u, len;

#define LOWREG(n) ((n) < 4u ? f[(n)] : r4_11[(n) - 4u])
#define ANYREG(n) ((n) < 4u ? f[(n)] : (n) == 12u ? f[4] : r4_11[(n) - 4u])
  if ((hw1 >> 11) < 0x1Du)
    {
      uint32_t top5 = hw1 >> 11, rn = (hw1 >> 3) & 7u;
      rt = hw1 & 7u;
      if (top5 >= 0x0Cu && top5 <= 0x11u)
        {
          size = (top5 < 0x0Eu) ? 4u : (top5 < 0x10u) ? 1u : 2u;
          load = top5 & 1u;
          addr = LOWREG (rn) + ((hw1 >> 6) & 31u) * size;
        }
      else if ((hw1 & 0xF000u) == 0x5000u)
        {
          uint32_t op = (hw1 >> 9) & 7u, rm = (hw1 >> 6) & 7u;
          size = (0x9858u >> (op * 2u)) & 3u;
          if (size == 0u)
            size = 4u;
          load = op >= 3u;
          sign = op == 3u || op == 7u;
          addr = LOWREG (rn) + LOWREG (rm);
        }
      else
        return false;
      len = 2u;
    }
  else
    {
      if ((hw1 & 0xFE00u) != 0xF800u)
        return false;
      uint32_t hw2 = *(const uint16_t*)(pc + 2u);
      uint32_t rn  = hw1 & 15u;
      uint32_t sz  = (hw1 >> 5) & 3u;
      load         = (hw1 >> 4) & 1u;
      sign         = (hw1 >> 8) & 1u;
      rt           = hw2 >> 12;
      if (sz == 3u || (sign && (!load || sz == 2u)) || rn >= 13u || rt >= 13u)
        return false;
      uint32_t base = ANYREG (rn);
      if (hw1 & 0x80u)
        addr = base + (hw2 & 0x0FFFu);
      else if ((hw2 & 0x0F00u) == 0x0C00u)
        addr = base - (hw2 & 0xFFu);
      else if ((hw2 & 0x0F00u) == 0x0E00u)
        addr = base + (hw2 & 0xFFu);
      else if ((hw2 & 0x0FC0u) == 0u && (hw2 & 15u) < 13u)
        {
          uint32_t rm = hw2 & 15u;
          addr        = base + (ANYREG (rm) << ((hw2 >> 4) & 3u));
        }
      else
        return false;
      size = 1u << sz;
      len  = 4u;
    }
#undef LOWREG

  uint32_t rel = addr - G.cfg.window_base;
  if (rel >= G.cfg.window_size || (addr & TLB_PAGE_MASK) + size > TLB_PAGE_SIZE)
    return false;

  uint32_t   vpn = rel >> TLB_PAGE_SHIFT;
  uint32_t   idx = tlb_set_index (lookup_asid, vpn);
  uint32_t   tag = tlb_make_tag (lookup_asid, vpn);
  tlb_set_t* set = &G.tlb[cpu][idx];

  tlb_entry_t* t;
  if (set->way[0].tag == tag)
    {
      t        = &set->way[0];
      set->lru = 1u;
    }
  else if (G.tlb_active_ways > 1u && set->way[1].tag == tag)
    {
      t        = &set->way[1];
      set->lru = 0u;
    }
  else
    return false; /* TLB miss -> let tlb_emulate_l -> tlb_touch_l count & refill */

  if ((t->prot & (load ? TLB_PROT_READ : TLB_PROT_WRITE)) == 0u)
    return false; /* CoW pending or protection violation */

  G.st.tlb_hits++;
  uint8_t* p = t->base + (addr & TLB_PAGE_MASK);
  if (load)
    {
      uint32_t v;
      if (size == 4u)
        memcpy (&v, p, 4u);
      else if (size == 2u)
        {
          uint16_t h;
          memcpy (&h, p, 2u);
          v = sign ? (uint32_t)(int32_t)(int16_t)h : h;
        }
      else
        v = sign ? (uint32_t)(int32_t)(int8_t)*p : *p;
      if (rt < 4u)
        f[rt] = v;
      else if (rt == 12u)
        f[4] = v;
      else
        r4_11[rt - 4u] = v;
      t->pte->flags |= TLB_PTE_ACCESSED;
      G.st.reads++;
    }
  else
    {
      uint32_t v = ANYREG (rt);
      if (size == 4u)
        memcpy (p, &v, 4u);
      else if (size == 2u)
        {
          uint16_t h = (uint16_t)v;
          memcpy (p, &h, 2u);
        }
      else
        *p = (uint8_t)v;
      t->pte->flags |= TLB_PTE_ACCESSED | TLB_PTE_DIRTY;
      tlb_excl_invalidate_l (addr, size);
      G.st.writes++;
    }
#undef ANYREG
  f[6] = pc + len;
  it_advance (&f[7]);
  return true;
}

int
tlb_fault_dispatch (tlb_exc_t* x)
{
  uint32_t mmfsr = REG32 (SCB_CFSR) & 0xFFu;
  if ((mmfsr & (MMFSR_MMARVALID | MMFSR_DACCVIOL))
      != (MMFSR_MMARVALID | MMFSR_DACCVIOL))
    return 1;

  uint32_t   mmfar = REG32 (SCB_MMFAR);
  const bool win   = tlb_in_window (mmfar);
  if (!G.ready || (!win && !tlb_port_user_mem (mmfar, 0u, false, NULL)))
    return 1;
  if (x->kind != 0u && (REG32 (SCB_HFSR) & HFSR_FORCED) == 0u)
    return 1;

  uint32_t er = x->exc_return;
  if ((er & (1u << 5)) == 0u)
    return 1;
  uint32_t* frame = (uint32_t*)((er & (1u << 2)) ? x->psp : x->msp);
  uint32_t  ipsr  = frame[7] & 0x1FFu;
  if (ipsr == 3u || ipsr == 4u)
    return 1;

  uint32_t s = tlb_port_lock ();
  G.st.faults++;
  if (x->kind != 0u)
    G.st.escalated++;

  unsigned     cpu         = tlb_port_cpu_id ();
  tlb_space_t* cur         = tlb_port_current_space ();
  uint16_t     lookup_asid = cur ? cur->asid : 0u;

  if (win && fast_tlb_l (x, frame, cpu, lookup_asid))
    {
      tlb_port_unlock (s);
    }
  else
    {
      bool     fp_ext = (er & (1u << 4)) == 0u;
      uint32_t fsize  = fp_ext ? 0x68u : 0x20u;
      if (frame[7] & (1u << 9))
        fsize += 4u;
      tlb_fault_info_t info = { 0 };
      info.cpu              = (uint8_t)cpu;
      info.asid             = lookup_asid;
      if (win)
        tlb_prepare_l (cur, mmfar);
      int reason
          = tlb_emulate_l (x, frame, (uint32_t)frame + fsize, fp_ext, &info);
      tlb_port_unlock (s);
      if (reason != 0)
        {
          info.reason = (uint8_t)reason;
          if (info.va == 0u)
            info.va = mmfar;
          tlb_last_fault = info;
          if (tlb_port_arm_app_fault (frame, &x->exc_return,
                                      info.write ? "invalid write" : "invalid read",
                                      true, info.va, info.write != 0u))
            return 0; /* returns into the app's ending */
          tlb_port_panic (&info, reason == TLB_FAULT_UNSUPPORTED
                                     ? "tlb_smmu: instruction not emulated"
                                     : "tlb_smmu: unresolved fault");
        }
    }

  REG8 (SCB_CFSR) = 0xFFu;
  if (x->kind != 0u)
    REG32 (SCB_HFSR) = HFSR_FORCED;
  return 0;
}

__attribute__ ((weak)) bool
tlb_port_user_mem (uint32_t va, uint32_t size, bool write, uint32_t* v)
{
  (void)va;
  (void)size;
  (void)write;
  (void)v;
  return false;
}

/* No system above to end an app (posix tests, other ports): not handled. */
__attribute__ ((weak)) bool
tlb_port_arm_app_fault (uint32_t* frame, uint32_t* exc_return, const char* what,
                        bool has_va, uint32_t va, bool write)
{
  (void)frame;
  (void)exc_return;
  (void)what;
  (void)has_va;
  (void)va;
  (void)write;
  return false;
}
