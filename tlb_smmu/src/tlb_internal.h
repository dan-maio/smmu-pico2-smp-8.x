/*
 * tlb_internal.h - internal state and locked (_l) helpers for tlb_smmu.
 */

#ifndef TLB_INTERNAL_H_
#define TLB_INTERNAL_H_

#include <tlb_smmu/port.h>
#include <tlb_smmu/posix.h>
#include <tlb_smmu/tlb_smmu.h>

#include <stdbool.h>

/* A 2 KB table of the PSRAM table pool (an L2 table, a space's L1 table or
 * its VMA table), zeroed; null when the pool is empty. Lock held. */
void* tlb_table_alloc_l (void);
void  tlb_table_free_l (void* t);

#define TLB_TAG_INVALID 0xFFFFFFFFu

/* Per-frame physical SRAM metadata. */
typedef struct tlb_frame_meta
{
  tlb_space_t* space;
  uint32_t     vpn;
  uint16_t     pin_count;
  uint8_t      used;
  uint8_t      lent; /* lent to the OS: the number of its blocks on this
                      * frame (tlb_frames_lend); never used while > 0 */
} tlb_frame_meta_t;

/* One entry in a core's 2-way set-associative ASID-tagged Software TLB. */
typedef struct tlb_entry
{
  uint32_t   tag;        /* ((uint32_t)lookup_asid << 16) | (vpn & 0xFFFF) */
  uint32_t   vpn;        /* 0..65535 (needed for global-space shootdown) */
  tlb_pte_t* pte;        /* direct pointer into L2 page table */
  uint8_t*   base;       /* 4 KB-aligned physical SRAM frame pointer */
  uint16_t   owner_asid; /* 0 = global space, >0 = private space ASID */
  uint8_t    prot;       /* effective TLB_PROT_READ | TLB_PROT_WRITE (0 on W if CoW) */
  uint8_t    reserved;
} tlb_entry_t;

typedef struct tlb_set
{
  tlb_entry_t way[TLB_WAYS];
  uint8_t     lru; /* next way to evict (0 or 1) */
} tlb_set_t;

typedef struct tlb_excl
{
  uint32_t va; /* 8-byte aligned reservation granule */
  uint32_t sp; /* of the thread that made it: another thread may not use it */
  uint8_t  valid;
} tlb_excl_t;

#define TLB_MAX_L2_TABLES 1024u
#define TLB_L2_BM_WORDS   (TLB_MAX_L2_TABLES / 32u)

typedef struct tlb_state
{
  tlb_config_t     cfg;
  uint32_t         npages;
  uint32_t         nslots;
  uint32_t         swap_hand;
  uint32_t         clock_hand;
  uint32_t         free_frames;  /* free and not lent */
  uint32_t         lent_frames;  /* lent to the OS (tlb_frames_lend) */
  uint32_t         min_frames;   /* the floor the TLB always keeps */
  uint32_t         used_swap_slots;
  uint16_t         next_asid;

  tlb_space_t      global;
  tlb_space_t*     active[TLB_MAX_CPUS];

  tlb_frame_meta_t frames[TLB_MAX_FRAMES];
  uint32_t         l2_bitmap[TLB_L2_BM_WORDS];

  /* Per-core 32-entry (16 sets x 2 ways) ASID-tagged Software TLB. */
  tlb_set_t        tlb[TLB_MAX_CPUS][TLB_SETS];
  uint32_t         tlb_set_mask;    /* default TLB_SETS - 1 (15) */
  uint32_t         tlb_active_ways; /* default TLB_WAYS (2); 0 = TLB bypass */

  tlb_excl_t       excl[TLB_MAX_CPUS];
  tlb_stats_t      st;
  bool             ready;
} tlb_state_t;

extern tlb_state_t tlb_g;

static inline bool
tlb_in_window (uint32_t va)
{
  return (va - tlb_g.cfg.window_base) < tlb_g.cfg.window_size;
}

static inline uint32_t
tlb_make_tag (uint16_t lookup_asid, uint32_t vpn)
{
  return ((uint32_t)lookup_asid << 16) | (vpn & 0xFFFFu);
}

static inline uint32_t
tlb_set_index (uint16_t lookup_asid, uint32_t vpn)
{
  return (vpn ^ (vpn >> 4) ^ (uint32_t)lookup_asid) & tlb_g.tlb_set_mask;
}

static inline uint8_t*
tlb_frame_ptr (uint16_t fidx)
{
  return (uint8_t*)tlb_g.cfg.frames + ((uint32_t)fidx << TLB_PAGE_SHIFT);
}

/* Software TLB operations (all called with tlb_port_lock() held). */
tlb_entry_t* tlb_lookup_l (unsigned cpu, uint16_t lookup_asid, uint32_t vpn);
void         tlb_insert_l (unsigned cpu, uint16_t lookup_asid,
                           uint16_t owner_asid, uint32_t vpn,
                           tlb_pte_t* pte, uint8_t* base, uint8_t prot);
void         tlb_shootdown_page_l (uint16_t owner_asid, uint32_t vpn);
void         tlb_flush_asid_l (uint16_t asid);
void         tlb_flush_all_l (void);

/* 2-level page table helpers (locked). */
tlb_pte_t* tlb_pte_get_l (tlb_space_t* sp, uint32_t vpn, bool create);
void       tlb_pte_release_l (tlb_space_t* sp, uint32_t vpn);

/* VMA lookup (locked). */
tlb_vma_t* tlb_vma_find_l (tlb_space_t* sp, uint32_t va);
int        tlb_vma_add_l (tlb_space_t* sp, uint32_t start, uint32_t end,
                          uint8_t prot, uint8_t src_kind, bool shared,
                          const void* direct, const tlb_backend_t* backend,
                          uint32_t be_off);
void       tlb_vma_remove_l (tlb_space_t* sp, uint32_t start, uint32_t end);

/* Core fault resolution & memory access (locked). */
int  tlb_touch_l (tlb_space_t* sp_hint, uint32_t va, bool write,
                  uint8_t** out_phys, tlb_pte_t** out_pte,
                  tlb_space_t** out_owner);
/* Before an access from the outside: the slow part (swap I/O), with the lock
 * released meanwhile. No pointers into the tables across it. */
void tlb_prepare_l (tlb_space_t* sp_hint, uint32_t va);
int  tlb_access_l (uint32_t va, unsigned size, bool write, uint32_t* val);
int  tlb_map_range_l (tlb_space_t* sp, uint32_t va, uint32_t len,
                      uint32_t prot, tlb_src_t src, const void* direct,
                      const tlb_backend_t* backend, uint32_t be_off,
                      bool shared);
int  tlb_unmap_range_l (tlb_space_t* sp, uint32_t va, uint32_t len);
int  tlb_protect_range_l (tlb_space_t* sp, uint32_t va, uint32_t len,
                          uint32_t prot);
int  tlb_sync_range_l (tlb_space_t* sp, uint32_t va, uint32_t len);
int  tlb_discard_range_l (tlb_space_t* sp, uint32_t va, uint32_t len);

/* Exclusive monitor helpers (locked). */
void tlb_excl_set_l (unsigned cpu, uint32_t va, uint32_t sp);
bool tlb_excl_check_l (unsigned cpu, uint32_t va, uint32_t sp);
void tlb_excl_clear_l (unsigned cpu);
void tlb_excl_invalidate_l (uint32_t va, unsigned size);

/* Thumb-2 instruction emulator (locked). */
int tlb_emulate_l (tlb_exc_t* x, uint32_t* frame, uint32_t sp_value,
                   bool fp_ext, tlb_fault_info_t* info);

/* POSIX Named Shared Memory reset (called during tlb_init). */
void tlb_shm_reset_l (void);

#endif /* TLB_INTERNAL_H_ */
