/*
 * tlb_core.c - 2-level L1/L2 page tables, 32-entry per-core ASID Software TLB,
 *              cross-core SMP shootdown, clock page replacement, and swap engine.
 */

#include "tlb_internal.h"

#include <string.h>

#define G tlb_g

tlb_state_t      tlb_g;
tlb_fault_info_t tlb_last_fault;

/* =========================================================================
 * Software TLB (per-core, 16 sets x 2 ways, 16-bit ASID + 16-bit VPN)
 * ========================================================================= */

tlb_entry_t*
tlb_lookup_l (unsigned cpu, uint16_t lookup_asid, uint32_t vpn)
{
  if (G.tlb_active_ways == 0u)
    return NULL;

  uint32_t   idx = tlb_set_index (lookup_asid, vpn);
  uint32_t   tag = tlb_make_tag (lookup_asid, vpn);
  tlb_set_t* set = &G.tlb[cpu][idx];

  if (set->way[0].tag == tag)
    {
      set->lru = 1u;
      G.st.tlb_hits++;
      return &set->way[0];
    }
  if (G.tlb_active_ways > 1u && set->way[1].tag == tag)
    {
      set->lru = 0u;
      G.st.tlb_hits++;
      return &set->way[1];
    }
  G.st.tlb_misses++;
  return NULL;
}

void
tlb_insert_l (unsigned cpu, uint16_t lookup_asid, uint16_t owner_asid,
              uint32_t vpn, tlb_pte_t* pte, uint8_t* base, uint8_t prot)
{
  if (G.tlb_active_ways == 0u)
    return;

  uint32_t   idx = tlb_set_index (lookup_asid, vpn);
  uint32_t   tag = tlb_make_tag (lookup_asid, vpn);
  tlb_set_t* set = &G.tlb[cpu][idx];

  /* Update in place if already cached in either way. */
  unsigned w;
  if (set->way[0].tag == tag)
    w = 0u;
  else if (G.tlb_active_ways > 1u && set->way[1].tag == tag)
    w = 1u;
  else if (G.tlb_active_ways == 1u)
    w = 0u;
  else if (set->way[0].tag == TLB_TAG_INVALID)
    w = 0u;
  else if (set->way[1].tag == TLB_TAG_INVALID)
    w = 1u;
  else
    w = set->lru & 1u;

  tlb_entry_t* e = &set->way[w];
  e->tag        = tag;
  e->vpn        = vpn;
  e->pte        = pte;
  e->base       = base;
  e->owner_asid = owner_asid;
  e->prot       = prot;

  set->lru = (G.tlb_active_ways > 1u) ? (uint8_t)(w ^ 1u) : 0u;
}

void
tlb_shootdown_page_l (uint16_t owner_asid, uint32_t vpn)
{
  bool hit = false;
  if (owner_asid != 0u)
    {
      /* Private ASID: entry can only live in set hash(owner_asid, vpn). */
      uint32_t idx = tlb_set_index (owner_asid, vpn);
      uint32_t tag = tlb_make_tag (owner_asid, vpn);
      for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
        {
          tlb_set_t* set = &G.tlb[c][idx];
          for (unsigned w = 0u; w < TLB_WAYS; ++w)
            {
              if (set->way[w].tag == tag)
                {
                  set->way[w].tag = TLB_TAG_INVALID;
                  hit             = true;
                }
            }
        }
    }
  else
    {
      /* Global kernel page (owner_asid == 0): may be cached under any thread's
       * lookup_asid, so scan all sets on all cores. */
      for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
        for (unsigned s = 0u; s < TLB_SETS; ++s)
          for (unsigned w = 0u; w < TLB_WAYS; ++w)
            {
              tlb_entry_t* e = &G.tlb[c][s].way[w];
              if (e->tag != TLB_TAG_INVALID && e->owner_asid == 0u
                  && e->vpn == vpn)
                {
                  e->tag = TLB_TAG_INVALID;
                  hit    = true;
                }
            }
    }
  if (hit)
    G.st.tlb_shootdowns++;
}

void
tlb_flush_asid_l (uint16_t asid)
{
  for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
    for (unsigned s = 0u; s < TLB_SETS; ++s)
      for (unsigned w = 0u; w < TLB_WAYS; ++w)
        {
          tlb_entry_t* e = &G.tlb[c][s].way[w];
          if (e->tag != TLB_TAG_INVALID
              && (e->owner_asid == asid || (uint16_t)(e->tag >> 16) == asid))
            e->tag = TLB_TAG_INVALID;
        }
  G.st.tlb_flushes++;
}

void
tlb_flush_all_l (void)
{
  for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
    for (unsigned s = 0u; s < TLB_SETS; ++s)
      {
        G.tlb[c][s].lru = 0u;
        for (unsigned w = 0u; w < TLB_WAYS; ++w)
          G.tlb[c][s].way[w].tag = TLB_TAG_INVALID;
      }
  G.st.tlb_flushes++;
}

/* =========================================================================
 * 2-Level Page Tables (L1 -> demand-allocated 2 KB L2 tables)
 * ========================================================================= */

static tlb_l2_table_t*
l2_alloc_l (void)
{
  uint32_t n = G.cfg.nl2_tables;
  for (uint32_t i = 0u; i < n; ++i)
    {
      uint32_t w = i >> 5;
      uint32_t b = 1u << (i & 31u);
      if ((G.l2_bitmap[w] & b) == 0u)
        {
          G.l2_bitmap[w] |= b;
          tlb_l2_table_t* tbl = &G.cfg.l2_pool[i];
          memset (tbl, 0, sizeof (*tbl));
          G.st.l2_allocs++;
          G.st.l2_in_use++;
          return tbl;
        }
    }
  return NULL;
}

static void
l2_free_l (tlb_l2_table_t* tbl)
{
  if (!tbl)
    return;
  uint32_t i = (uint32_t)(tbl - G.cfg.l2_pool);
  if (i < G.cfg.nl2_tables)
    {
      G.l2_bitmap[i >> 5] &= ~(1u << (i & 31u));
      G.st.l2_frees++;
      if (G.st.l2_in_use > 0u)
        G.st.l2_in_use--;
    }
}

tlb_pte_t*
tlb_pte_get_l (tlb_space_t* sp, uint32_t vpn, bool create)
{
  if (!sp || vpn >= G.npages)
    return NULL;
  uint32_t l1_i = vpn >> TLB_L2_BITS;
  uint32_t l2_i = vpn & TLB_L2_MASK;
  if (l1_i >= TLB_L1_ENTRIES)
    return NULL;

  if (!sp->l1t)
    {
      if (!create)
        return NULL;
      sp->l1t = (tlb_l1_t*)l2_alloc_l ();
      if (!sp->l1t)
        return NULL;
    }
  tlb_l2_table_t* l2 = sp->l1t->l2[l1_i];
  if (!l2)
    {
      if (!create)
        return NULL;
      l2 = l2_alloc_l ();
      if (!l2)
        return NULL;
      sp->l1t->l2[l1_i]    = l2;
      sp->l1t->valid[l1_i] = 0u;
    }
  return &l2->pte[l2_i];
}

_Static_assert (sizeof (tlb_l1_t) <= sizeof (tlb_l2_table_t),
                "a space's L1 table fits in one table of the PSRAM pool");
_Static_assert (TLB_MAX_VMAS <= 255u, "vma_hw is a uint8_t");

void*
tlb_table_alloc_l (void)
{
  return l2_alloc_l ();
}

void
tlb_table_free_l (void* t)
{
  l2_free_l ((tlb_l2_table_t*)t);
}

void
tlb_pte_release_l (tlb_space_t* sp, uint32_t vpn)
{
  uint32_t l1_i = vpn >> TLB_L2_BITS;
  if (l1_i >= TLB_L1_ENTRIES || !sp->l1t || !sp->l1t->l2[l1_i])
    return;
  if (sp->l1t->valid[l1_i] > 0u)
    sp->l1t->valid[l1_i]--;
  if (sp->l1t->valid[l1_i] == 0u)
    {
      l2_free_l (sp->l1t->l2[l1_i]);
      sp->l1t->l2[l1_i] = NULL;
    }
}

/* =========================================================================
 * Swap slot bitmap allocator (up to 262,144 slots = 1 GB, circular rover)
 * ========================================================================= */

static int
swap_alloc_l (uint32_t* out_slot)
{
  if (!G.cfg.swap || G.nslots == 0u)
    return TLB_E_NOSPC;
  uint32_t n      = G.nslots;
  uint32_t fast_n = G.cfg.fast_swap_slots;
  if (fast_n > n)
    fast_n = n;

  /* Fast tier (e.g. 6.5 MB PSRAM): always prefer slots [0 .. fast_n-1] first! */
  if (fast_n > 0u)
    {
      uint32_t fast_words = (fast_n + 31u) >> 5;
      for (uint32_t w = 0u; w < fast_words; ++w)
        {
          uint32_t inv = ~G.cfg.swap_bitmap[w];
          if (inv != 0u)
            {
              uint32_t s = (w << 5) + (uint32_t)__builtin_ctz (inv);
              if (s < fast_n)
                {
                  G.cfg.swap_bitmap[w] |= (1u << (s & 31u));
                  G.used_swap_slots++;
                  *out_slot = s;
                  return TLB_OK;
                }
            }
        }
    }

  /* Cold tier (or single-tier): circular rover over [fast_n .. n-1]. */
  uint32_t slow_n = n - fast_n;
  if (slow_n == 0u)
    return TLB_E_NOSPC;
  uint32_t s = G.swap_hand;
  if (s < fast_n || s >= n)
    s = fast_n;
  for (uint32_t k = 0u; k < slow_n; ++k)
    {
      uint32_t w = s >> 5;
      uint32_t b = 1u << (s & 31u);
      if ((G.cfg.swap_bitmap[w] & b) == 0u)
        {
          G.cfg.swap_bitmap[w] |= b;
          G.swap_hand = (s + 1u < n) ? (s + 1u) : fast_n;
          G.used_swap_slots++;
          *out_slot = s;
          return TLB_OK;
        }
      if (++s >= n)
        s = fast_n;
    }
  return TLB_E_NOSPC;
}

static void
swap_free_l (uint32_t slot)
{
  if (!G.cfg.swap_bitmap || slot >= G.nslots)
    return;
  uint32_t w = slot >> 5;
  uint32_t b = 1u << (slot & 31u);
  if (G.cfg.swap_bitmap[w] & b)
    {
      G.cfg.swap_bitmap[w] &= ~b;
      if (G.used_swap_slots > 0u)
        G.used_swap_slots--;
    }
}

/* =========================================================================
 * Swap I/O with the lock released (tlb_prepare_l)
 *
 * A core that must wait for the swap device gives up tlb_port_lock () for as
 * long, so the other core's accesses go on. It keeps its interrupts masked
 * (its thread does not move) and says in io[core] what it is doing:
 *   IO_IN   page vpn of space is being read from its slot into frame, which
 *           nobody else knows yet;
 *   IO_OUT  page vpn of space is resident in frame, its copy is being
 *           written to its slot; it stays usable (a write marks it dirty
 *           again, and it is then not evicted).
 * Only these pages are special. What would pull them away (unmap, discard,
 * msync, a new mapping, lending the frame) waits for the I/O to end:
 * io_relax_l () lets the lock go for a moment. The core that does the I/O
 * is running it, with its interrupts masked, so the wait is short and never
 * for a thread that has been switched out.
 * ========================================================================= */

enum { IO_NONE = 0, IO_IN, IO_OUT };

static struct
{
  uint8_t      kind;
  bool         stale; /* IO_IN: the page came in another way meanwhile */
  uint16_t     frame;
  tlb_space_t* space;
  uint32_t     vpn;
} s_io[TLB_MAX_CPUS];

/* Let the other core have the lock. The caller holds it, interrupts masked;
 * they stay so (1: no saved state has them on, on either ISA). */
static void
io_relax_l (void)
{
  tlb_port_unlock (1u);
  for (volatile unsigned i = 0u; i < 20u; ++i)
    {
    }
  (void)tlb_port_lock ();
}

static bool
io_frame_l (uint32_t first, uint32_t n)
{
  for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
    if (s_io[c].kind != IO_NONE && s_io[c].frame - first < n)
      return true;
  return false;
}

static bool
io_page_l (const tlb_space_t* sp, uint32_t vpn, uint32_t n)
{
  for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
    if (s_io[c].kind != IO_NONE && s_io[c].space == sp && s_io[c].vpn - vpn < n)
      return true;
  return false;
}

/* No I/O on these pages; none starts while the lock is held. The lock may
 * have been released: call it before anything is looked up. */
static void
io_quiesce_l (const tlb_space_t* sp, uint32_t vpn, uint32_t n)
{
  while (io_page_l (sp, vpn, n))
    io_relax_l ();
}

/* =========================================================================
 * Frame allocation & Clock eviction
 * ========================================================================= */

static int
writeback_page_l (tlb_space_t* sp, uint32_t vpn, tlb_pte_t* pte,
                  const uint8_t* src)
{
  uint32_t   va  = G.cfg.window_base + (vpn << TLB_PAGE_SHIFT);
  tlb_vma_t* vma = tlb_vma_find_l (sp, va);

  /* Shared backend mapping writes directly back to its storage backend. */
  if (pte->src_kind == TLB_SRC_BACKEND && vma && vma->shared && vma->backend
      && vma->backend->write_page)
    {
      uint32_t off = vma->be_off + (va - vma->start);
      int rc = vma->backend->write_page (vma->backend->ctx, off, src,
                                         TLB_PAGE_SIZE);
      if (rc != 0)
        return TLB_E_IO;
      pte->flags &= (uint8_t)~TLB_PTE_DIRTY;
      return TLB_OK;
    }

  /* Anonymous or private CoW dirty page spills to swap device. */
  if (!G.cfg.swap || !G.cfg.swap->write_page)
    return TLB_E_NOMEM;

  uint32_t slot;
  if (pte->flags & TLB_PTE_SWAPPED)
    slot = pte->backing;
  else
    {
      int rc = swap_alloc_l (&slot);
      if (rc != TLB_OK)
        return rc;
      pte->backing = slot;
      pte->flags |= TLB_PTE_SWAPPED;
    }

  int rc = G.cfg.swap->write_page (G.cfg.swap->ctx, slot << TLB_PAGE_SHIFT,
                                   src, TLB_PAGE_SIZE);
  if (rc != 0)
    return TLB_E_IO;

  G.st.swap_outs++;
  pte->flags &= (uint8_t)~TLB_PTE_DIRTY;
  return TLB_OK;
}

/* TLB_POISON_FREE: a free frame holds a pattern; one found changed when it
 * is taken again was written while free (a pool block or a page used after
 * it was given up). */
#ifndef TLB_POISON_FREE
#define TLB_POISON_FREE 1
#endif
#define TLB_POISON_WORD 0xF5EEF5EEu
#define TLB_POISON_HEAD 0xF5EE0000u /* word 0: | why; word 1: the tag */

static uint32_t s_free_tag;
static uint32_t s_poisoned[(TLB_MAX_FRAMES + 31u) / 32u]; /* frames holding the pattern */

void
tlb_frames_free_tag (uint32_t tag)
{
  s_free_tag = tag;
}

static void
frame_poison_l (uint32_t idx, uint8_t why, uint32_t tag)
{
#if TLB_POISON_FREE
  uint32_t* w = (uint32_t*)tlb_frame_ptr ((uint16_t)idx);
  s_poisoned[idx / 32u] |= 1u << (idx % 32u);
  w[0]        = TLB_POISON_HEAD | why;
  w[1]        = tag;
  for (uint32_t i = 2u; i < TLB_PAGE_SIZE / 4u; ++i)
    w[i] = TLB_POISON_WORD;
#else
  (void)idx;
  (void)why;
  (void)tag;
#endif
}

static void
frame_poison_check_l (uint32_t idx)
{
#if TLB_POISON_FREE
  const uint32_t bit = 1u << (idx % 32u);
  if (!(s_poisoned[idx / 32u] & bit))
    return; /* never poisoned (free since boot): nothing to compare */
  s_poisoned[idx / 32u] &= ~bit;
  const uint32_t* w  = (const uint32_t*)tlb_frame_ptr ((uint16_t)idx);
  const bool      hd = (w[0] & 0xFFFFFF00u) == TLB_POISON_HEAD;
  uint32_t        i  = hd ? 2u : 0u;
  for (; i < TLB_PAGE_SIZE / 4u; ++i)
    if (w[i] != TLB_POISON_WORD)
      break;
  if (i < TLB_PAGE_SIZE / 4u)
    {
      G.st.poison_bad++;
      G.st.poison_frame = idx;
      G.st.poison_off   = i * 4u;
      G.st.poison_val   = w[i];
      G.st.poison_why   = hd ? (w[0] & 0xFFu) : 0xFFu;
      G.st.poison_tag   = hd ? w[1] : 0u;
    }
#else
  (void)idx;
#endif
}

/* Clock replacement across up to 2 full sweeps (second chance): the page to
 * evict, its frame in *out; null: none. */
static tlb_pte_t*
victim_pick_l (uint32_t* out)
{
  const uint32_t n = G.cfg.nframes;
  for (uint32_t sweep = 0u; sweep < 2u * n; ++sweep)
    {
      uint32_t          idx = G.clock_hand;
      tlb_frame_meta_t* fm  = &G.frames[idx];
      G.clock_hand          = (idx + 1u < n) ? (idx + 1u) : 0u;

      if (!fm->used || fm->pin_count > 0u || io_frame_l (idx, 1u))
        continue;

      tlb_pte_t* vpte = tlb_pte_get_l (fm->space, fm->vpn, false);
      if (!vpte || !(vpte->flags & TLB_PTE_PRESENT) || vpte->frame != idx)
        continue;

      if (vpte->flags & TLB_PTE_ACCESSED)
        {
          vpte->flags &= (uint8_t)~TLB_PTE_ACCESSED;
          continue;
        }

      /* If no swap exists, cannot evict a dirty anonymous/private page! */
      if ((vpte->flags & TLB_PTE_DIRTY) && !G.cfg.swap)
        {
          uint32_t   vva  = G.cfg.window_base + (fm->vpn << TLB_PAGE_SHIFT);
          tlb_vma_t* vvma = tlb_vma_find_l (fm->space, vva);
          if (!(vpte->src_kind == TLB_SRC_BACKEND && vvma && vvma->shared
                && vvma->backend && vvma->backend->write_page))
            continue;
        }
      *out = idx;
      return vpte;
    }
  return NULL;
}

/* The page has left frame idx, which the caller now owns. */
static void
victim_detach_l (uint32_t idx, tlb_pte_t* vpte)
{
  tlb_frame_meta_t* fm = &G.frames[idx];
  vpte->flags &= (uint8_t)~TLB_PTE_PRESENT;
  vpte->frame = 0u;
  G.st.evictions++;
  fm->space     = NULL;
  fm->vpn       = 0u;
  fm->pin_count = 0u;
  fm->used      = 1u;
}

static int
frame_alloc_l (uint16_t* out_fidx)
{
  uint32_t n = G.cfg.nframes;

  /* Fast scan for a free frame. */
  if (G.free_frames > 0u)
    {
      for (uint32_t i = 0u; i < n; ++i)
        {
          if (!G.frames[i].used && !G.frames[i].lent)
            {
              frame_poison_check_l (i);
              G.frames[i].used      = 1u;
              G.frames[i].pin_count = 0u;
              G.free_frames--;
              *out_fidx = (uint16_t)i;
              return TLB_OK;
            }
        }
    }

  uint32_t   idx;
  tlb_pte_t* vpte = victim_pick_l (&idx);
  if (!vpte)
    return TLB_E_NOMEM;
  tlb_frame_meta_t* fm = &G.frames[idx];

  /* Shoot down victim from ALL cores' Software TLBs before detaching. */
  tlb_shootdown_page_l (fm->space->asid, fm->vpn);

  if (vpte->flags & TLB_PTE_DIRTY)
    {
      int rc = writeback_page_l (fm->space, fm->vpn, vpte, tlb_frame_ptr ((uint16_t)idx));
      if (rc != TLB_OK)
        return rc;
    }
  victim_detach_l (idx, vpte);
  *out_fidx = (uint16_t)idx;
  return TLB_OK;
}

static void frame_release_l (uint16_t fidx);

/* Evict the page in frame idx (used, not pinned), as the clock does: shot
 * down from every core's TLB, written back if dirty; the frame is then
 * free. False if it cannot be (no owner yet, dirty without swap, I/O). */
static bool
evict_frame_l (uint32_t idx)
{
  tlb_frame_meta_t* fm = &G.frames[idx];
  if (fm->space == NULL || fm->pin_count > 0u || io_frame_l (idx, 1u))
    return false;
  tlb_pte_t* vpte = tlb_pte_get_l (fm->space, fm->vpn, false);
  /* Its page must point back to it: else the record is stale, and evicting
   * would take another frame's page away. Refused (and counted). */
  if (vpte == NULL || !(vpte->flags & TLB_PTE_PRESENT) || vpte->frame != idx)
    {
      G.st.stale_frames++;
      return false;
    }
  {
      if ((vpte->flags & TLB_PTE_DIRTY) && !G.cfg.swap)
        {
          uint32_t   vva  = G.cfg.window_base + (fm->vpn << TLB_PAGE_SHIFT);
          tlb_vma_t* vvma = tlb_vma_find_l (fm->space, vva);
          if (!(vpte->src_kind == TLB_SRC_BACKEND && vvma && vvma->shared
                && vvma->backend && vvma->backend->write_page))
            return false;
        }
      tlb_shootdown_page_l (fm->space->asid, fm->vpn);
      if ((vpte->flags & TLB_PTE_DIRTY)
          && writeback_page_l (fm->space, fm->vpn, vpte, tlb_frame_ptr ((uint16_t)idx)) != TLB_OK)
        return false;
      vpte->flags &= (uint8_t)~TLB_PTE_PRESENT;
      vpte->frame = 0u;
      G.st.evictions++;
    }
  frame_release_l ((uint16_t)idx);
  return true;
}

/* Undo one lend of frame i. */
static void
frame_unlend_l (uint32_t i)
{
  if (G.frames[i].lent == 0u)
    return;
  if (--G.frames[i].lent == 0u)
    {
      G.lent_frames--;
      G.free_frames++;
      frame_poison_l (i, 2u, s_free_tag);
    }
}

int
tlb_frames_lend (uint32_t first, uint32_t n)
{
  if (!G.ready || n == 0u)
    return TLB_OK;
  uint32_t s = tlb_port_lock ();
  if (first >= G.cfg.nframes || n > G.cfg.nframes - first)
    {
      tlb_port_unlock (s);
      return TLB_E_INVAL;
    }
  while (io_frame_l (first, n))
    io_relax_l ();
  uint32_t fresh = 0u;
  for (uint32_t i = first; i < first + n; ++i)
    fresh += (G.frames[i].lent == 0u) ? 1u : 0u;
  if (G.cfg.nframes - G.lent_frames < G.min_frames + fresh)
    {
      tlb_port_unlock (s);
      return TLB_E_NOMEM;
    }
  for (uint32_t i = first; i < first + n; ++i)
    {
      tlb_frame_meta_t* fm = &G.frames[i];
      if (fm->lent == 0u)
        {
          if (!fm->used)
            frame_poison_check_l (i);
          if (fm->used && !evict_frame_l (i))
            {
              while (i-- > first)
                frame_unlend_l (i);
              tlb_port_unlock (s);
              return TLB_E_NOMEM;
            }
          G.free_frames--;
          G.lent_frames++;
        }
      fm->lent++;
    }
  tlb_port_unlock (s);
  return TLB_OK;
}

void
tlb_frames_return (uint32_t first, uint32_t n)
{
  if (!G.ready)
    return;
  uint32_t s = tlb_port_lock ();
  for (uint32_t i = first; i < first + n && i < G.cfg.nframes; ++i)
    frame_unlend_l (i);
  tlb_port_unlock (s);
}

uint32_t
tlb_frames_check (void)
{
  uint32_t bad = 0u;
  uint32_t s   = tlb_port_lock ();
  for (uint32_t i = 0u; i < G.cfg.nframes; ++i)
    {
      const tlb_frame_meta_t* fm = &G.frames[i];
      if (fm->used && fm->lent)
        bad++;
      else if (fm->used && fm->space != NULL)
        {
          tlb_pte_t* p = tlb_pte_get_l (fm->space, fm->vpn, false);
          if (p == NULL || !(p->flags & TLB_PTE_PRESENT) || p->frame != i)
            bad++;
        }
    }
  tlb_port_unlock (s);
  return bad;
}

void
tlb_frames_set_min (uint32_t n)
{
  uint32_t s   = tlb_port_lock ();
  G.min_frames = n;
  tlb_port_unlock (s);
}

static void
frame_release_l (uint16_t fidx)
{
  if (fidx < G.cfg.nframes && G.frames[fidx].used)
    {
      const tlb_space_t* sp = G.frames[fidx].space;
      frame_poison_l (fidx, 1u,
                      ((uint32_t)(sp ? sp->asid : 0xFFFFu) << 16) | (G.frames[fidx].vpn & 0xFFFFu));
      G.frames[fidx].used      = 0u;
      G.frames[fidx].pin_count = 0u;
      G.frames[fidx].space     = NULL;
      G.frames[fidx].vpn       = 0u;
      G.free_frames++;
    }
}

/* =========================================================================
 * Page fault resolution (2-level walk + demand load / CoW + TLB refill)
 * ========================================================================= */

static uint8_t
effective_tlb_prot (const tlb_pte_t* pte)
{
  uint8_t p = 0u;
  if (pte->flags & TLB_PTE_READ)
    p |= TLB_PROT_READ;
  /* Hold back TLB write permission while CoW is pending so writes trap into
   * tlb_touch_l(write=true) and trigger the CoW break cleanly! */
  if ((pte->flags & TLB_PTE_WRITE) && !(pte->flags & TLB_PTE_COW))
    p |= TLB_PROT_WRITE;
  return p;
}

int
tlb_touch_l (tlb_space_t* sp_hint, uint32_t va, bool write,
             uint8_t** out_phys, tlb_pte_t** out_pte, tlb_space_t** out_owner)
{
  if (!tlb_in_window (va))
    return TLB_E_FAULT;

  uint32_t     vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  unsigned     cpu = tlb_port_cpu_id ();
  tlb_space_t* cur = sp_hint ? sp_hint : tlb_port_current_space ();
  uint16_t     lookup_asid = cur ? cur->asid : 0u;

  /* 1. Try the calling core's 32-entry ASID-tagged Software TLB first! */
  tlb_entry_t* te = tlb_lookup_l (cpu, lookup_asid, vpn);
  if (te)
    {
      uint8_t need = write ? TLB_PROT_WRITE : TLB_PROT_READ;
      if (te->prot & need)
        {
          te->pte->flags |= TLB_PTE_ACCESSED;
          if (write)
            te->pte->flags |= TLB_PTE_DIRTY;
          if (out_phys)
            *out_phys = te->base + (va & TLB_PAGE_MASK);
          if (out_pte)
            *out_pte = te->pte;
          if (out_owner)
            *out_owner = (te->owner_asid == 0u) ? &G.global : cur;
          return TLB_OK;
        }
      /* Permission mismatch (either true E_ACCESS or pending CoW write). */
    }

  /* 2. 2-level page-table walk: try private space first, fall back to global.
   *    If the L2 table or PTE has not been materialized yet (Linux-style lazy
   *    demand L2 allocation), check the space's VMA list and materialize ONLY
   *    this single PTE + its 2 KB L2 table on demand! */
  tlb_space_t* owner = cur;
  tlb_pte_t*   pte   = cur ? tlb_pte_get_l (cur, vpn, false) : NULL;
  if (!pte || !(pte->flags & TLB_PTE_VALID))
    {
      tlb_vma_t* vma = cur ? tlb_vma_find_l (cur, va) : NULL;
      if (vma)
        {
          owner = cur;
          pte   = tlb_pte_get_l (owner, vpn, true);
          if (!pte)
            return TLB_E_NOMEM;
          uint8_t fl = TLB_PTE_VALID;
          if (vma->prot & TLB_PROT_READ)
            fl |= TLB_PTE_READ;
          if (vma->prot & TLB_PROT_WRITE)
            fl |= TLB_PTE_WRITE;
          if ((vma->src_kind == TLB_SRC_DIRECT
               || (vma->src_kind == TLB_SRC_BACKEND && !vma->shared))
              && (vma->prot & TLB_PROT_WRITE))
            fl |= TLB_PTE_COW;
          pte->flags    = fl;
          pte->src_kind = vma->src_kind;
          pte->frame    = 0u;
          pte->backing  = 0u;
          owner->l1t->valid[vpn >> TLB_L2_BITS]++;
        }
      else
        {
          owner = &G.global;
          pte   = tlb_pte_get_l (&G.global, vpn, false);
          if (!pte || !(pte->flags & TLB_PTE_VALID))
            {
              tlb_vma_t* gvma = tlb_vma_find_l (&G.global, va);
              if (!gvma)
                return TLB_E_FAULT;
              pte = tlb_pte_get_l (&G.global, vpn, true);
              if (!pte)
                return TLB_E_NOMEM;
              uint8_t fl = TLB_PTE_VALID;
              if (gvma->prot & TLB_PROT_READ)
                fl |= TLB_PTE_READ;
              if (gvma->prot & TLB_PROT_WRITE)
                fl |= TLB_PTE_WRITE;
              if ((gvma->src_kind == TLB_SRC_DIRECT
                   || (gvma->src_kind == TLB_SRC_BACKEND && !gvma->shared))
                  && (gvma->prot & TLB_PROT_WRITE))
                fl |= TLB_PTE_COW;
              pte->flags    = fl;
              pte->src_kind = gvma->src_kind;
              pte->frame    = 0u;
              pte->backing  = 0u;
              G.global.l1t->valid[vpn >> TLB_L2_BITS]++;
            }
        }
    }

  /* Permission check against PTE. */
  if (write && !(pte->flags & TLB_PTE_WRITE))
    return TLB_E_ACCESS;
  if (!write && !(pte->flags & TLB_PTE_READ))
    return TLB_E_ACCESS;

  /* 3. Bring page into an SRAM frame if not resident. */
  if (!(pte->flags & TLB_PTE_PRESENT))
    {
      uint16_t fidx;
      int      rc = frame_alloc_l (&fidx);
      if (rc != TLB_OK)
        return rc;

      uint8_t* dst = tlb_frame_ptr (fidx);
      uint32_t page_va = G.cfg.window_base + (vpn << TLB_PAGE_SHIFT);
      tlb_vma_t* vma = tlb_vma_find_l (owner, page_va);

      if (pte->flags & TLB_PTE_SWAPPED)
        {
          if (!G.cfg.swap || !G.cfg.swap->read_page)
            {
              frame_release_l (fidx);
              return TLB_E_IO;
            }
          rc = G.cfg.swap->read_page (G.cfg.swap->ctx,
                                      pte->backing << TLB_PAGE_SHIFT,
                                      dst, TLB_PAGE_SIZE);
          if (rc != 0)
            {
              frame_release_l (fidx);
              return TLB_E_IO;
            }
          G.st.swap_ins++;
        }
      else if (pte->src_kind == TLB_SRC_ANON)
        {
          memset (dst, 0, TLB_PAGE_SIZE);
          G.st.zero_fills++;
        }
      else if (pte->src_kind == TLB_SRC_DIRECT)
        {
          if (!vma || !vma->direct)
            {
              frame_release_l (fidx);
              return TLB_E_FAULT;
            }
          const uint8_t* src
              = (const uint8_t*)vma->direct + (page_va - vma->start);
          memcpy (dst, src, TLB_PAGE_SIZE);
          G.st.page_ins++;
        }
      else if (pte->src_kind == TLB_SRC_BACKEND)
        {
          if (!vma || !vma->backend || !vma->backend->read_page)
            {
              frame_release_l (fidx);
              return TLB_E_IO;
            }
          uint32_t off = vma->be_off + (page_va - vma->start);
          rc = vma->backend->read_page (vma->backend->ctx, off, dst,
                                        TLB_PAGE_SIZE);
          if (rc != 0)
            {
              frame_release_l (fidx);
              return TLB_E_IO;
            }
          G.st.page_ins++;
        }
      else
        {
          frame_release_l (fidx);
          return TLB_E_FAULT;
        }

      G.frames[fidx].space = owner;
      G.frames[fidx].vpn   = vpn;
      pte->frame           = fidx;
      pte->flags |= TLB_PTE_PRESENT;
      /* The other core may be reading the same page (tlb_prepare_l): its
       * copy is not wanted any more. */
      for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
        if (s_io[c].kind == IO_IN && s_io[c].space == owner && s_io[c].vpn == vpn)
          s_io[c].stale = true;
    }

  /* 4. Handle Copy-on-Write break on first write. */
  if (write && (pte->flags & TLB_PTE_COW))
    {
      pte->flags &= (uint8_t)~TLB_PTE_COW;
      pte->src_kind = TLB_SRC_ANON;
      G.st.cow_copies++;
    }

  pte->flags |= TLB_PTE_ACCESSED;
  if (write)
    pte->flags |= TLB_PTE_DIRTY;

  uint8_t* base = tlb_frame_ptr (pte->frame);

  /* 5. Refill calling core's Software TLB! */
  tlb_insert_l (cpu, lookup_asid, owner->asid, vpn, pte, base,
                effective_tlb_prot (pte));

  if (out_phys)
    *out_phys = base + (va & TLB_PAGE_MASK);
  if (out_pte)
    *out_pte = pte;
  if (out_owner)
    *out_owner = owner;
  return TLB_OK;
}

/* Write the clock's next victim to the swap with the lock released, if it is
 * dirty and there is no free frame; its frame, which the caller then owns,
 * or -1: the ordinary way will do. */
static int
prepare_frame_l (unsigned cpu)
{
  for (unsigned tries = 0u; tries < 4u; ++tries)
    {
      uint16_t fidx;
      if (G.free_frames > 0u)
        return frame_alloc_l (&fidx) == TLB_OK ? (int)fidx : -1;
      uint32_t   idx;
      tlb_pte_t* vpte = victim_pick_l (&idx);
      if (!vpte)
        return -1;
      tlb_frame_meta_t* fm  = &G.frames[idx];
      tlb_space_t*      vsp = fm->space;
      const uint32_t    vpn = fm->vpn;
      if (!(vpte->flags & TLB_PTE_DIRTY))
        {
          tlb_shootdown_page_l (vsp->asid, vpn);
          victim_detach_l (idx, vpte);
          return (int)idx;
        }
      if (vpte->src_kind == TLB_SRC_BACKEND || !G.cfg.swap || !G.cfg.swap->write_page)
        {
          vpte->flags |= TLB_PTE_ACCESSED; /* a shared file's page: not here */
          return -1;
        }
      uint32_t slot;
      if (vpte->flags & TLB_PTE_SWAPPED)
        slot = vpte->backing;
      else
        {
          if (swap_alloc_l (&slot) != TLB_OK)
            return -1;
          vpte->backing = slot;
          vpte->flags |= TLB_PTE_SWAPPED;
        }
      vpte->flags &= (uint8_t)~TLB_PTE_DIRTY;
      s_io[cpu].space = vsp;
      s_io[cpu].vpn   = vpn;
      s_io[cpu].frame = (uint16_t)idx;
      s_io[cpu].kind  = IO_OUT;
      tlb_port_unlock (1u);
      const int rc = G.cfg.swap->write_page (G.cfg.swap->ctx, slot << TLB_PAGE_SHIFT,
                                             tlb_frame_ptr ((uint16_t)idx), TLB_PAGE_SIZE);
      (void)tlb_port_lock ();
      s_io[cpu].kind = IO_NONE;
      /* The page is still there: whoever takes pages away has waited. */
      vpte = tlb_pte_get_l (vsp, vpn, false);
      if (rc != 0)
        {
          vpte->flags |= TLB_PTE_DIRTY;
          return -1;
        }
      G.st.swap_outs++;
      if ((vpte->flags & TLB_PTE_DIRTY) || fm->pin_count > 0u)
        continue; /* used meanwhile: another victim */
      tlb_shootdown_page_l (vsp->asid, vpn);
      victim_detach_l (idx, vpte);
      return (int)idx;
    }
  return -1;
}

/* Before an access to va, with the lock held and interrupts masked: if the
 * page has to come from the swap, or a dirty one must leave to make room,
 * do that now, with the lock released meanwhile. Afterwards the access is
 * made as always (tlb_touch_l): it finds the page there, or does what is
 * left to do itself. The caller must not hold pointers into the tables. */
void
tlb_prepare_l (tlb_space_t* sp_hint, uint32_t va)
{
  if (!tlb_in_window (va))
    return;
  const uint32_t vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  const unsigned cpu = tlb_port_cpu_id ();
  tlb_space_t*   sp  = sp_hint ? sp_hint : tlb_port_current_space ();

  if (G.tlb_active_ways > 0u)
    {
      const uint16_t   asid = sp ? sp->asid : 0u;
      const tlb_set_t* set  = &G.tlb[cpu][tlb_set_index (asid, vpn)];
      const uint32_t   tag  = tlb_make_tag (asid, vpn);
      if (set->way[0].tag == tag || set->way[1].tag == tag)
        return;
    }

  int frame = -1;
  for (;;)
    {
      tlb_pte_t* pte = sp ? tlb_pte_get_l (sp, vpn, false) : NULL;
      if (!pte || !(pte->flags & TLB_PTE_VALID))
        {
          if (sp && tlb_vma_find_l (sp, va))
            pte = NULL; /* its first touch */
          else
            {
              sp  = &G.global;
              pte = tlb_pte_get_l (sp, vpn, false);
              if ((!pte || !(pte->flags & TLB_PTE_VALID)) && !tlb_vma_find_l (sp, va))
                break; /* nothing there: a fault */
            }
        }
      if (pte && (pte->flags & TLB_PTE_PRESENT))
        break;
      if (io_page_l (sp, vpn, 1u)) /* the other core is reading it */
        {
          if (frame >= 0) /* no frame without an owner while the lock is free */
            {
              frame_release_l ((uint16_t)frame);
              frame = -1;
            }
          io_relax_l ();
          continue;
        }
      if (frame < 0)
        {
          frame = prepare_frame_l (cpu);
          if (frame < 0)
            return;
          continue; /* the lock was released: look again */
        }
      if (!pte || !(pte->flags & TLB_PTE_SWAPPED) || !G.cfg.swap || !G.cfg.swap->read_page)
        break; /* zeros, or a copy: quick */

      const uint32_t slot = pte->backing;
      s_io[cpu].space     = sp;
      s_io[cpu].vpn       = vpn;
      s_io[cpu].frame     = (uint16_t)frame;
      s_io[cpu].stale     = false;
      s_io[cpu].kind      = IO_IN;
      tlb_port_unlock (1u);
      const int rc = G.cfg.swap->read_page (G.cfg.swap->ctx, slot << TLB_PAGE_SHIFT,
                                            tlb_frame_ptr ((uint16_t)frame), TLB_PAGE_SIZE);
      (void)tlb_port_lock ();
      s_io[cpu].kind = IO_NONE;
      if (rc != 0 || s_io[cpu].stale)
        break;
      pte                   = tlb_pte_get_l (sp, vpn, false);
      G.frames[frame].space = sp;
      G.frames[frame].vpn   = vpn;
      pte->frame            = (uint16_t)frame;
      pte->flags |= TLB_PTE_PRESENT;
      G.st.swap_ins++;
      G.st.unlocked_ins++;
      return;
    }
  if (frame >= 0)
    frame_release_l ((uint16_t)frame);
}

/* =========================================================================
 * Multi-byte emulated access (handles page-crossing unaligned accesses)
 * ========================================================================= */

static int
tlb_access_in_l (tlb_space_t* sp, uint32_t va, unsigned size, bool write,
                 uint32_t* val)
{
  uint8_t* p;
  if ((va & TLB_PAGE_MASK) + size <= TLB_PAGE_SIZE)
    {
      int rc = tlb_touch_l (sp, va, write, &p, NULL, NULL);
      if (rc != TLB_OK)
        return rc;
      if (write)
        {
          if (size == 4u)
            memcpy (p, val, 4u);
          else if (size == 2u)
            {
              uint16_t h = (uint16_t)*val;
              memcpy (p, &h, 2u);
            }
          else
            *p = (uint8_t)*val;
          tlb_excl_invalidate_l (va, size);
          G.st.writes++;
        }
      else
        {
          uint32_t v = 0u;
          if (size == 4u)
            memcpy (&v, p, 4u);
          else if (size == 2u)
            {
              uint16_t h;
              memcpy (&h, p, 2u);
              v = h;
            }
          else
            v = *p;
          *val = v;
          G.st.reads++;
        }
      return TLB_OK;
    }

  /* Page-crossing access: split byte-by-byte across the boundary. */
  uint32_t v = write ? *val : 0u;
  for (unsigned i = 0u; i < size; ++i)
    {
      int rc = tlb_touch_l (sp, va + i, write, &p, NULL, NULL);
      if (rc != TLB_OK)
        return rc;
      if (write)
        *p = (uint8_t)(v >> (8u * i));
      else
        v |= (uint32_t)(*p) << (8u * i);
    }
  if (write)
    {
      tlb_excl_invalidate_l (va, size);
      G.st.writes++;
    }
  else
    {
      *val = v;
      G.st.reads++;
    }
  return TLB_OK;
}

int
tlb_access_l (uint32_t va, unsigned size, bool write, uint32_t* val)
{
  return tlb_access_in_l (NULL, va, size, write, val);
}

int
tlb_space_access (tlb_space_t* sp, uint32_t va, unsigned size, bool write,
                  uint32_t* val)
{
  if (!G.ready || !val || (size != 1u && size != 2u && size != 4u))
    return TLB_E_INVAL;
  uint32_t s = tlb_port_lock ();
  tlb_prepare_l (sp, va);
  int rc = tlb_access_in_l (sp, va, size, write, val);
  tlb_port_unlock (s);
  return rc;
}

int
tlb_space_amo (tlb_space_t* sp, uint32_t va, uint32_t funct5, uint32_t operand,
               uint32_t* old_out)
{
  if (!G.ready || (va & 3u) != 0u)
    return TLB_E_INVAL;
  uint32_t s = tlb_port_lock ();
  tlb_prepare_l (sp, va);
  uint8_t* p;
  int      rc = tlb_touch_l (sp, va, true, &p, NULL, NULL);
  if (rc != TLB_OK)
    {
      tlb_port_unlock (s);
      return rc;
    }
  uint32_t old_v = 0u;
  memcpy (&old_v, p, 4u);
  uint32_t new_v = old_v;
  switch (funct5 & 0x1Fu)
    {
    case 0x01u: new_v = operand; break;                         /* AMOSWAP */
    case 0x00u: new_v = old_v + operand; break;                 /* AMOADD  */
    case 0x04u: new_v = old_v ^ operand; break;                 /* AMOXOR  */
    case 0x0Cu: new_v = old_v & operand; break;                 /* AMOAND  */
    case 0x08u: new_v = old_v | operand; break;                 /* AMOOR   */
    case 0x10u:                                                 /* AMOMIN  */
      new_v = ((int32_t)old_v < (int32_t)operand) ? old_v : operand;
      break;
    case 0x14u:                                                 /* AMOMAX  */
      new_v = ((int32_t)old_v > (int32_t)operand) ? old_v : operand;
      break;
    case 0x18u: new_v = (old_v < operand) ? old_v : operand; break; /* AMOMINU */
    case 0x1Cu: new_v = (old_v > operand) ? old_v : operand; break; /* AMOMAXU */
    default:
      tlb_port_unlock (s);
      return TLB_E_INVAL;
    }
  memcpy (p, &new_v, 4u);
  tlb_excl_invalidate_l (va, 4u);
  G.st.reads++;
  G.st.writes++;
  if (old_out)
    *old_out = old_v;
  tlb_port_unlock (s);
  return TLB_OK;
}

int
tlb_space_lr (tlb_space_t* sp, unsigned cpu_tag, uint32_t va, uint32_t* val_out)
{
  if (!G.ready || !val_out || (va & 3u) != 0u)
    return TLB_E_INVAL;
  uint32_t s = tlb_port_lock ();
  tlb_prepare_l (sp, va);
  int rc = tlb_access_in_l (sp, va, 4u, false, val_out);
  if (rc == TLB_OK)
    tlb_excl_set_l (cpu_tag, va, 0u);
  tlb_port_unlock (s);
  return rc;
}

int
tlb_space_sc (tlb_space_t* sp, unsigned cpu_tag, uint32_t va, uint32_t val,
              uint32_t* status_out)
{
  if (!G.ready || !status_out || (va & 3u) != 0u)
    return TLB_E_INVAL;
  uint32_t s = tlb_port_lock ();
  if (!tlb_excl_check_l (cpu_tag, va, 0u))
    {
      *status_out = 1u; /* reservation lost -> retry */
      tlb_port_unlock (s);
      return TLB_OK;
    }
  int rc = tlb_access_in_l (sp, va, 4u, true, &val);
  *status_out = (rc == TLB_OK) ? 0u : 1u;
  tlb_port_unlock (s);
  return rc;
}

/* =========================================================================
 * Exclusive monitor emulation (LDREX/STREX coherent across both cores)
 * ========================================================================= */

void
tlb_excl_set_l (unsigned cpu, uint32_t va, uint32_t sp)
{
  if (cpu < TLB_MAX_CPUS)
    {
      G.excl[cpu].va    = va & ~7u;
      G.excl[cpu].sp    = sp;
      G.excl[cpu].valid = 1u;
    }
}

bool
tlb_excl_check_l (unsigned cpu, uint32_t va, uint32_t sp)
{
  if (cpu >= TLB_MAX_CPUS)
    return false;
  bool ok = G.excl[cpu].valid && G.excl[cpu].va == (va & ~7u) && G.excl[cpu].sp == sp;
  G.excl[cpu].valid = 0u;
  return ok;
}

void
tlb_excl_clear_l (unsigned cpu)
{
  if (cpu < TLB_MAX_CPUS)
    G.excl[cpu].valid = 0u;
}

void
tlb_excl_invalidate_l (uint32_t va, unsigned size)
{
  uint32_t end = va + size - 1u;
  for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
    {
      if (G.excl[c].valid && G.excl[c].va <= end && va <= G.excl[c].va + 7u)
        G.excl[c].valid = 0u;
    }
}

/* =========================================================================
 * Range mapping / unmapping / mprotect / msync / madvise (locked)
 * ========================================================================= */

int
tlb_map_range_l (tlb_space_t* sp, uint32_t va, uint32_t len, uint32_t prot,
                 tlb_src_t src, const void* direct,
                 const tlb_backend_t* backend, uint32_t be_off, bool shared)
{
  if (!sp || len == 0u || (va & TLB_PAGE_MASK) || (len & TLB_PAGE_MASK))
    return TLB_E_INVAL;
  if (!tlb_in_window (va) || va + len < va
      || (va - G.cfg.window_base) + len > G.cfg.window_size)
    return TLB_E_INVAL;
  if (src == TLB_SRC_DIRECT && !direct)
    return TLB_E_INVAL;
  if (src == TLB_SRC_BACKEND && !backend)
    return TLB_E_INVAL;
  io_quiesce_l (sp, (va - G.cfg.window_base) >> TLB_PAGE_SHIFT, len >> TLB_PAGE_SHIFT);

  /* Record VMA only — L2 page tables and PTEs are allocated lazily on first
   * fault (Linux demand paging), so mapping 128 MB is O(1) and uses 0 bytes
   * of L2 pool and 0 bytes of SRAM frames until pages are actually touched! */
  int rc = tlb_vma_add_l (sp, va, va + len, (uint8_t)prot, (uint8_t)src, shared,
                          direct, backend, be_off);
  if (rc != TLB_OK)
    return rc;

  /* Drop any stale pre-existing PTEs only in L1 slots that already exist. */
  uint32_t first_vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  uint32_t count     = len >> TLB_PAGE_SHIFT;
  uint32_t vpn       = first_vpn;
  uint32_t end_vpn   = first_vpn + count;
  while (vpn < end_vpn)
    {
      uint32_t l1_i = vpn >> TLB_L2_BITS;
      if (!sp->l1t || !sp->l1t->l2[l1_i])
        {
          vpn = (l1_i + 1u) << TLB_L2_BITS;
          continue;
        }
      tlb_pte_t* pte = &sp->l1t->l2[l1_i]->pte[vpn & TLB_L2_MASK];
      if (pte->flags & TLB_PTE_VALID)
        {
          tlb_shootdown_page_l (sp->asid, vpn);
          if (pte->flags & TLB_PTE_PRESENT)
            frame_release_l (pte->frame);
          if (pte->flags & TLB_PTE_SWAPPED)
            swap_free_l (pte->backing);
          memset (pte, 0, sizeof (*pte));
          tlb_pte_release_l (sp, vpn);
        }
      vpn++;
    }
  return TLB_OK;
}

int
tlb_unmap_range_l (tlb_space_t* sp, uint32_t va, uint32_t len)
{
  if (!sp || len == 0u || (va & TLB_PAGE_MASK) || (len & TLB_PAGE_MASK))
    return TLB_E_INVAL;
  if (!tlb_in_window (va) || (va - G.cfg.window_base) + len > G.cfg.window_size)
    return TLB_E_INVAL;

  /* Skip unallocated 1 MB L1 slots in O(1) so unmapping 128 MB is instant! */
  uint32_t vpn     = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  uint32_t end_vpn = vpn + (len >> TLB_PAGE_SHIFT);
  io_quiesce_l (sp, vpn, end_vpn - vpn);
  while (vpn < end_vpn)
    {
      uint32_t l1_i = vpn >> TLB_L2_BITS;
      if (!sp->l1t || !sp->l1t->l2[l1_i])
        {
          vpn = (l1_i + 1u) << TLB_L2_BITS;
          continue;
        }
      tlb_pte_t* pte = &sp->l1t->l2[l1_i]->pte[vpn & TLB_L2_MASK];
      if (pte->flags & TLB_PTE_VALID)
        {
          tlb_shootdown_page_l (sp->asid, vpn);
          if (pte->flags & TLB_PTE_PRESENT)
            {
              if (G.frames[pte->frame].pin_count > 0u)
                return TLB_E_BUSY;
              frame_release_l (pte->frame);
            }
          if (pte->flags & TLB_PTE_SWAPPED)
            swap_free_l (pte->backing);
          memset (pte, 0, sizeof (*pte));
          tlb_pte_release_l (sp, vpn);
        }
      vpn++;
    }

  tlb_vma_remove_l (sp, va, va + len);
  return TLB_OK;
}

int
tlb_protect_range_l (tlb_space_t* sp, uint32_t va, uint32_t len, uint32_t prot)
{
  if (!sp || len == 0u || (va & TLB_PAGE_MASK) || (len & TLB_PAGE_MASK))
    return TLB_E_INVAL;
  if (!tlb_in_window (va) || (va - G.cfg.window_base) + len > G.cfg.window_size)
    return TLB_E_INVAL;

  /* Update VMA protections for any untouched lazy pages in [va, va + len). */
  for (uint32_t i = 0u; i < sp->vma_hw; ++i)
    {
      tlb_vma_t* v = &sp->vmas[i];
      if (v->in_use && va <= v->start && (va + len) >= v->end)
        v->prot = (uint8_t)prot;
    }

  /* Update all already-materialized PTEs and shoot down across all cores! */
  uint32_t vpn     = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  uint32_t end_vpn = vpn + (len >> TLB_PAGE_SHIFT);
  while (vpn < end_vpn)
    {
      uint32_t l1_i = vpn >> TLB_L2_BITS;
      if (!sp->l1t || !sp->l1t->l2[l1_i])
        {
          vpn = (l1_i + 1u) << TLB_L2_BITS;
          continue;
        }
      tlb_pte_t* pte = &sp->l1t->l2[l1_i]->pte[vpn & TLB_L2_MASK];
      if (pte->flags & TLB_PTE_VALID)
        {
          pte->flags &= (uint8_t)~(TLB_PTE_READ | TLB_PTE_WRITE);
          if (prot & TLB_PROT_READ)
            pte->flags |= TLB_PTE_READ;
          if (prot & TLB_PROT_WRITE)
            pte->flags |= TLB_PTE_WRITE;
          tlb_shootdown_page_l (sp->asid, vpn);
        }
      vpn++;
    }
  return TLB_OK;
}

int
tlb_sync_range_l (tlb_space_t* sp, uint32_t va, uint32_t len)
{
  if (!sp || len == 0u || (va & TLB_PAGE_MASK) || (len & TLB_PAGE_MASK))
    return TLB_E_INVAL;
  if (!tlb_in_window (va) || (va - G.cfg.window_base) + len > G.cfg.window_size)
    return TLB_E_INVAL;

  uint32_t first_vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  uint32_t count     = len >> TLB_PAGE_SHIFT;
  io_quiesce_l (sp, first_vpn, count);

  for (uint32_t i = 0u; i < count; ++i)
    {
      uint32_t   vpn = first_vpn + i;
      tlb_pte_t* pte = tlb_pte_get_l (sp, vpn, false);
      if (!pte || !(pte->flags & TLB_PTE_PRESENT)
          || !(pte->flags & TLB_PTE_DIRTY))
        continue;
      int rc = writeback_page_l (sp, vpn, pte, tlb_frame_ptr (pte->frame));
      if (rc != TLB_OK)
        return rc;
    }
  return TLB_OK;
}

int
tlb_discard_range_l (tlb_space_t* sp, uint32_t va, uint32_t len)
{
  if (!sp || len == 0u || (va & TLB_PAGE_MASK) || (len & TLB_PAGE_MASK))
    return TLB_E_INVAL;
  if (!tlb_in_window (va) || (va - G.cfg.window_base) + len > G.cfg.window_size)
    return TLB_E_INVAL;

  uint32_t first_vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  uint32_t count     = len >> TLB_PAGE_SHIFT;
  io_quiesce_l (sp, first_vpn, count);

  for (uint32_t i = 0u; i < count; ++i)
    {
      uint32_t   vpn = first_vpn + i;
      tlb_pte_t* pte = tlb_pte_get_l (sp, vpn, false);
      if (!pte || !(pte->flags & TLB_PTE_VALID))
        continue;

      tlb_shootdown_page_l (sp->asid, vpn);
      if (pte->flags & TLB_PTE_PRESENT)
        {
          if (G.frames[pte->frame].pin_count > 0u)
            continue;
          frame_release_l (pte->frame);
          pte->flags &= (uint8_t)~(TLB_PTE_PRESENT | TLB_PTE_DIRTY);
          pte->frame = 0u;
        }
      if (pte->flags & TLB_PTE_SWAPPED)
        {
          swap_free_l (pte->backing);
          pte->flags &= (uint8_t)~TLB_PTE_SWAPPED;
          pte->backing = 0u;
        }
    }
  return TLB_OK;
}

/* =========================================================================
 * Public core API
 * ========================================================================= */

int
tlb_init (const tlb_config_t* cfg)
{
  if (!cfg || !cfg->frames || cfg->nframes == 0u || cfg->nframes > TLB_MAX_FRAMES)
    return TLB_E_INVAL;
  if (!cfg->l2_pool || cfg->nl2_tables == 0u
      || cfg->nl2_tables > TLB_MAX_L2_TABLES)
    return TLB_E_INVAL;
  if (cfg->window_size == 0u || cfg->window_size > TLB_MAX_WIN
      || (cfg->window_base & 31u) || (cfg->window_size & TLB_PAGE_MASK))
    return TLB_E_INVAL;
  if (cfg->swap && (cfg->swap->flags & TLB_BE_SLOW))
    return TLB_E_INVAL;

  memset (&G, 0, sizeof (G));
  memset (s_io, 0, sizeof (s_io));
  G.cfg             = *cfg;
  G.npages          = cfg->window_size >> TLB_PAGE_SHIFT;
  G.free_frames     = cfg->nframes;
  G.next_asid       = 1u;
  G.tlb_set_mask    = TLB_SETS - 1u;
  G.tlb_active_ways = TLB_WAYS;

  if (cfg->swap && cfg->swap->size >= TLB_PAGE_SIZE && cfg->swap_bitmap)
    {
      uint32_t max_slots = cfg->swap->size >> TLB_PAGE_SHIFT;
      if (max_slots > TLB_MAX_SWAP_SLOTS)
        max_slots = TLB_MAX_SWAP_SLOTS;
      uint32_t cap = cfg->swap_bitmap_words * 32u;
      if (max_slots > cap)
        max_slots = cap;
      G.nslots = max_slots;
      memset (cfg->swap_bitmap, 0, cfg->swap_bitmap_words * sizeof (uint32_t));
    }

  G.global.asid         = 0u;
  G.global.in_use       = 1u;
  G.global.name         = "global";
  G.global.next_mmap_va = cfg->window_base;

  tlb_shm_reset_l ();
  tlb_flush_all_l ();
  G.st.tlb_flushes = 0u;
  G.ready          = true;
  return TLB_OK;
}

tlb_space_t*
tlb_global_space (void)
{
  return &G.global;
}

int
tlb_space_init (tlb_space_t* sp, const char* name)
{
  if (!sp || !G.ready)
    return TLB_E_INVAL;
  uint32_t s = tlb_port_lock ();
  memset (sp, 0, sizeof (*sp));
  uint16_t asid = G.next_asid++;
  if (G.next_asid >= 0xFFFEu)
    {
      G.next_asid = 1u;
      tlb_flush_all_l ();
    }
  sp->asid         = asid;
  sp->in_use       = 1u;
  sp->name         = name ? name : "space";
  sp->next_mmap_va = G.cfg.window_base;
  tlb_port_unlock (s);
  return TLB_OK;
}

void
tlb_space_destroy (tlb_space_t* sp)
{
  if (!sp || sp == &G.global || !G.ready)
    return;
  uint32_t s = tlb_port_lock ();
  for (uint32_t l1 = 0u; sp->l1t && l1 < TLB_L1_ENTRIES; ++l1)
    {
      if (!sp->l1t->l2[l1])
        continue;
      uint32_t base_va = G.cfg.window_base
                         + ((l1 << TLB_L2_BITS) << TLB_PAGE_SHIFT);
      tlb_unmap_range_l (sp, base_va, TLB_L2_ENTRIES << TLB_PAGE_SHIFT);
    }
  /* Its tables back to the PSRAM pool: an L2 table left without a counted
   * entry, the L1 table, the VMA table. */
  if (sp->l1t)
    {
      for (uint32_t l1 = 0u; l1 < TLB_L1_ENTRIES; ++l1)
        if (sp->l1t->l2[l1])
          l2_free_l (sp->l1t->l2[l1]);
      l2_free_l ((tlb_l2_table_t*)sp->l1t);
      sp->l1t = NULL;
    }
  if (sp->vmas)
    {
      l2_free_l ((tlb_l2_table_t*)sp->vmas);
      sp->vmas   = NULL;
      sp->vma_hw = 0u;
    }
  tlb_flush_asid_l (sp->asid);
  for (unsigned c = 0u; c < TLB_MAX_CPUS; ++c)
    if (G.active[c] == sp)
      G.active[c] = NULL;
  sp->in_use = 0u;
  tlb_port_unlock (s);
}

void
tlb_activate (tlb_space_t* sp)
{
  uint32_t s   = tlb_port_lock ();
  unsigned cpu = tlb_port_cpu_id ();
  if (cpu < TLB_MAX_CPUS)
    G.active[cpu] = (sp == &G.global) ? NULL : sp;
  /* NOTE: NO TLB flush needed on space switch because entries are ASID-tagged! */
  tlb_port_unlock (s);
}

tlb_space_t*
tlb_current_space (void)
{
  uint32_t     s  = tlb_port_lock ();
  tlb_space_t* sp = tlb_port_current_space ();
  tlb_port_unlock (s);
  return sp ? sp : &G.global;
}

int
tlb_map_range (tlb_space_t* sp, uint32_t va, uint32_t len, uint32_t prot,
               tlb_src_t src, const void* direct,
               const tlb_backend_t* backend, uint32_t be_off, bool shared)
{
  uint32_t s = tlb_port_lock ();
  int      r = tlb_map_range_l (sp ? sp : &G.global, va, len, prot, src, direct,
                                backend, be_off, shared);
  tlb_port_unlock (s);
  return r;
}

int
tlb_unmap_range (tlb_space_t* sp, uint32_t va, uint32_t len)
{
  uint32_t s = tlb_port_lock ();
  int      r = tlb_unmap_range_l (sp ? sp : &G.global, va, len);
  tlb_port_unlock (s);
  return r;
}

int
tlb_protect_range (tlb_space_t* sp, uint32_t va, uint32_t len, uint32_t prot)
{
  uint32_t s = tlb_port_lock ();
  int      r = tlb_protect_range_l (sp ? sp : &G.global, va, len, prot);
  tlb_port_unlock (s);
  return r;
}

int
tlb_sync_range (tlb_space_t* sp, uint32_t va, uint32_t len)
{
  uint32_t s = tlb_port_lock ();
  int      r = tlb_sync_range_l (sp ? sp : &G.global, va, len);
  tlb_port_unlock (s);
  return r;
}

int
tlb_discard_range (tlb_space_t* sp, uint32_t va, uint32_t len)
{
  uint32_t s = tlb_port_lock ();
  int      r = tlb_discard_range_l (sp ? sp : &G.global, va, len);
  tlb_port_unlock (s);
  return r;
}

int
tlb_pin (tlb_space_t* sp, uint32_t va, uint32_t pin_flags, void** out_phys)
{
  if (!out_phys)
    return TLB_E_INVAL;
  uint32_t   s = tlb_port_lock ();
  uint8_t*   p = NULL;
  tlb_pte_t* pte = NULL;
  int        r = tlb_touch_l (sp, va, (pin_flags & TLB_PIN_WRITE) != 0u, &p,
                              &pte, NULL);
  if (r == TLB_OK)
    {
      G.frames[pte->frame].pin_count++;
      *out_phys = p;
    }
  tlb_port_unlock (s);
  return r;
}

int
tlb_unpin (tlb_space_t* sp, uint32_t va)
{
  uint32_t s = tlb_port_lock ();
  if (!tlb_in_window (va))
    {
      tlb_port_unlock (s);
      return TLB_E_INVAL;
    }
  uint32_t     vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  tlb_space_t* cur = sp ? sp : tlb_port_current_space ();
  tlb_pte_t*   pte = cur ? tlb_pte_get_l (cur, vpn, false) : NULL;
  if (!pte || !(pte->flags & TLB_PTE_VALID))
    pte = tlb_pte_get_l (&G.global, vpn, false);

  int r = TLB_E_FAULT;
  if (pte && (pte->flags & TLB_PTE_PRESENT)
      && G.frames[pte->frame].pin_count > 0u)
    {
      G.frames[pte->frame].pin_count--;
      r = TLB_OK;
    }
  tlb_port_unlock (s);
  return r;
}

int
tlb_read (tlb_space_t* sp, uint32_t va, void* dst, uint32_t len)
{
  uint8_t* out = (uint8_t*)dst;
  uint32_t s   = tlb_port_lock ();
  while (len > 0u)
    {
      uint8_t* p;
      tlb_prepare_l (sp, va);
      int      r = tlb_touch_l (sp, va, false, &p, NULL, NULL);
      if (r != TLB_OK)
        {
          tlb_port_unlock (s);
          return r;
        }
      uint32_t chunk = TLB_PAGE_SIZE - (va & TLB_PAGE_MASK);
      if (chunk > len)
        chunk = len;
      memcpy (out, p, chunk);
      out += chunk;
      va += chunk;
      len -= chunk;
    }
  tlb_port_unlock (s);
  return TLB_OK;
}

int
tlb_write (tlb_space_t* sp, uint32_t va, const void* src, uint32_t len)
{
  const uint8_t* in = (const uint8_t*)src;
  uint32_t       s  = tlb_port_lock ();
  while (len > 0u)
    {
      uint8_t* p;
      tlb_prepare_l (sp, va);
      int      r = tlb_touch_l (sp, va, true, &p, NULL, NULL);
      if (r != TLB_OK)
        {
          tlb_port_unlock (s);
          return r;
        }
      uint32_t chunk = TLB_PAGE_SIZE - (va & TLB_PAGE_MASK);
      if (chunk > len)
        chunk = len;
      memcpy (p, in, chunk);
      tlb_excl_invalidate_l (va, chunk);
      in += chunk;
      va += chunk;
      len -= chunk;
    }
  tlb_port_unlock (s);
  return TLB_OK;
}

void
tlb_flush_all (void)
{
  uint32_t s = tlb_port_lock ();
  tlb_flush_all_l ();
  tlb_port_unlock (s);
}

void
tlb_flush_asid (uint16_t asid)
{
  uint32_t s = tlb_port_lock ();
  tlb_flush_asid_l (asid);
  tlb_port_unlock (s);
}

void
tlb_set_mode (uint32_t active_sets, uint32_t active_ways)
{
  uint32_t s = tlb_port_lock ();
  if (active_sets == 0u || active_ways == 0u)
    {
      G.tlb_set_mask    = 0u;
      G.tlb_active_ways = 0u;
    }
  else
    {
      if (active_sets > TLB_SETS)
        active_sets = TLB_SETS;
      /* Clamp to largest power-of-two <= active_sets. */
      uint32_t p = 1u;
      while ((p << 1) <= active_sets)
        p <<= 1;
      G.tlb_set_mask    = p - 1u;
      G.tlb_active_ways = (active_ways > TLB_WAYS) ? TLB_WAYS : active_ways;
    }
  tlb_flush_all_l ();
  tlb_port_unlock (s);
}

void
tlb_stats_get (tlb_stats_t* out)
{
  if (!out)
    return;
  uint32_t s = tlb_port_lock ();
  *out                 = G.st;
  out->free_frames     = G.free_frames;
  out->lent_frames     = G.lent_frames;
  out->used_swap_slots = G.used_swap_slots;
  out->max_swap_slots  = G.nslots;
  tlb_port_unlock (s);
}

void
tlb_stats_reset (void)
{
  uint32_t s = tlb_port_lock ();
  uint32_t l2_in_use = G.st.l2_in_use;
  memset (&G.st, 0, sizeof (G.st));
  G.st.l2_in_use = l2_in_use;
  tlb_port_unlock (s);
}

bool
tlb_map_info (tlb_space_t* sp, uint32_t i, tlb_map_info_t* out)
{
  uint32_t s  = tlb_port_lock ();
  bool     ok = false;
  for (uint32_t k = 0u; sp && sp->vmas && k < sp->vma_hw; ++k)
    {
      const tlb_vma_t* v = &sp->vmas[k];
      if (!v->in_use || i-- != 0u)
        continue;
      memset (out, 0, sizeof (*out));
      out->start    = v->start;
      out->end      = v->end;
      out->prot     = v->prot;
      out->src_kind = v->src_kind;
      out->shared   = v->shared;
      uint32_t       vpn = (v->start - G.cfg.window_base) >> TLB_PAGE_SHIFT;
      const uint32_t end = (v->end - G.cfg.window_base) >> TLB_PAGE_SHIFT;
      while (vpn < end)
        {
          const tlb_l2_table_t* l2 = sp->l1t ? sp->l1t->l2[vpn >> TLB_L2_BITS] : NULL;
          if (!l2)
            {
              vpn = ((vpn >> TLB_L2_BITS) + 1u) << TLB_L2_BITS;
              continue;
            }
          const uint8_t fl = l2->pte[vpn & TLB_L2_MASK].flags;
          if (fl & TLB_PTE_VALID)
            {
              out->resident += (fl & TLB_PTE_PRESENT) ? 1u : 0u;
              out->swapped += (fl & TLB_PTE_SWAPPED) ? 1u : 0u;
            }
          vpn++;
        }
      ok = true;
      break;
    }
  tlb_port_unlock (s);
  return ok;
}

tlb_page_where_t
tlb_page_where (tlb_space_t* sp, uint32_t va, uint32_t* out_phys)
{
  if (!sp || !tlb_in_window (va))
    return TLB_PAGE_UNMAPPED;
  uint32_t         s   = tlb_port_lock ();
  tlb_page_where_t w   = TLB_PAGE_UNMAPPED;
  const uint32_t   vpn = (va - G.cfg.window_base) >> TLB_PAGE_SHIFT;
  for (uint32_t k = 0u; sp->vmas && k < sp->vma_hw; ++k)
    if (sp->vmas[k].in_use && va >= sp->vmas[k].start && va < sp->vmas[k].end)
      w = TLB_PAGE_NOT_READ;
  const tlb_l2_table_t* l2 = sp->l1t ? sp->l1t->l2[vpn >> TLB_L2_BITS] : NULL;
  if (l2)
    {
      const tlb_pte_t* pte = &l2->pte[vpn & TLB_L2_MASK];
      if (!(pte->flags & TLB_PTE_VALID))
        ;
      else if (pte->flags & TLB_PTE_PRESENT)
        {
          w = TLB_PAGE_SRAM;
          if (out_phys)
            *out_phys = (uint32_t)(uintptr_t)tlb_frame_ptr (pte->frame) + (va & TLB_PAGE_MASK);
        }
      else if (pte->flags & TLB_PTE_SWAPPED)
        w = pte->backing < G.cfg.fast_swap_slots ? TLB_PAGE_SWAP_FAST : TLB_PAGE_SWAP_SLOW;
    }
  tlb_port_unlock (s);
  return w;
}

void
tlb_set_segv_hook (tlb_segv_hook_t hook, void* ctx)
{
  uint32_t s       = tlb_port_lock ();
  G.cfg.segv_hook  = hook;
  G.cfg.segv_ctx   = ctx;
  tlb_port_unlock (s);
}
