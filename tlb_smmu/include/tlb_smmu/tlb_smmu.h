/*
 * tlb_smmu.h - Linux-like Software MMU with 2-level page tables and
 *              per-core ASID-tagged Software TLB for Arm Cortex-M33 SMP.
 *
 * Architecture:
 *   - Virtual window: up to 256 MB (default 0x60000000 - 0x6FFFFFFF, 4 KB pages)
 *     trapped via two overlapping ARMv8-M PMSAv8 MPU regions (rule RLLLP).
 *   - 2-level hierarchical page tables (per address space):
 *       L1 directory (PGD): 256 entries x 4 B = 1 KB per space (1 MB per entry)
 *       L2 page tables (PTE): 256 entries x 8 B = 2 KB each, allocated on demand
 *         from a configurable pool (SRAM or external PSRAM).
 *   - Per-core Software TLB:
 *       16 sets x 2 ways = 32 entries per core, tagged with 16-bit ASID +
 *       16-bit VPN. Context switches between µOS++ threads never flush the TLB.
 *       Cross-core SMP shootdowns invalidate exact (asid, vpn) entries under
 *       the single hardware spinlock with zero IPI overhead.
 *   - Swap support: up to 1 GB (262,144 x 4 KB slots) on PSRAM or microSD.
 */

#ifndef TLB_SMMU_H_
#define TLB_SMMU_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Compile-time limits and geometry (4 KB pages, 256 MB max window)
 * ------------------------------------------------------------------------- */

#ifndef TLB_MAX_CPUS
#define TLB_MAX_CPUS 2u
#endif

#ifndef TLB_PAGE_SHIFT
#define TLB_PAGE_SHIFT 12u /* 4 KB pages */
#endif

#define TLB_PAGE_SIZE  (1u << TLB_PAGE_SHIFT)
#define TLB_PAGE_MASK  (TLB_PAGE_SIZE - 1u)

/* 2-level page table geometry:
 *   VPN = 16 bits (65,536 pages x 4 KB = 256 MB virtual space per process!)
 *   L1  = top 8 bits  (256 entries, 1 MB each -> 1 KB L1 directory per space)
 *   L2  = low 8 bits  (256 PTEs x 8 B = 2 KB per L2 table, demand-allocated)
 */
#define TLB_L1_BITS    8u
#define TLB_L2_BITS    8u
#define TLB_L1_ENTRIES (1u << TLB_L1_BITS)
#define TLB_L2_ENTRIES (1u << TLB_L2_BITS)
#define TLB_L2_MASK    (TLB_L2_ENTRIES - 1u)
#define TLB_MAX_WIN    ((uint32_t)TLB_L1_ENTRIES * TLB_L2_ENTRIES * TLB_PAGE_SIZE) /* 256 MB */

/* Software TLB geometry: 16 sets x 2 ways = 32 entries per CPU core. */
#ifndef TLB_SETS
#define TLB_SETS 16u
#endif
#define TLB_WAYS 2u
#define TLB_ENTRIES_PER_CPU (TLB_SETS * TLB_WAYS)

#ifndef TLB_MAX_FRAMES
#define TLB_MAX_FRAMES 512u
#endif

#ifndef TLB_MAX_SWAP_SLOTS
#define TLB_MAX_SWAP_SLOTS 262144u /* 262,144 x 4 KB = 1 GB */
#endif

#ifndef TLB_MAX_SPACES
#define TLB_MAX_SPACES 16u
#endif

/* -------------------------------------------------------------------------
 * Return codes
 * ------------------------------------------------------------------------- */

enum
{
  TLB_OK       =  0,
  TLB_E_INVAL  = -1,
  TLB_E_NOMEM  = -2,
  TLB_E_ACCESS = -3,
  TLB_E_FAULT  = -4,
  TLB_E_IO     = -5,
  TLB_E_BUSY   = -6,
  TLB_E_NOSPC  = -7,
  TLB_E_EXIST  = -8
};

/* -------------------------------------------------------------------------
 * Protections, mapping types, pin flags
 * ------------------------------------------------------------------------- */

#define TLB_PROT_NONE  0x0u
#define TLB_PROT_READ  0x1u
#define TLB_PROT_WRITE 0x2u
#define TLB_PROT_RW    (TLB_PROT_READ | TLB_PROT_WRITE)

typedef enum
{
  TLB_SRC_NONE    = 0,
  TLB_SRC_ANON    = 1, /* demand-zero anonymous memory (swappable) */
  TLB_SRC_DIRECT  = 2, /* direct ROM/Flash/RAM source (CoW on write) */
  TLB_SRC_BACKEND = 3  /* block/device backed (syncs back via msync/evict) */
} tlb_src_t;

#define TLB_PIN_READ  0x1u
#define TLB_PIN_WRITE 0x2u

/* -------------------------------------------------------------------------
 * Page Table Entry (8 bytes, identical compact layout to smmu)
 * ------------------------------------------------------------------------- */

#define TLB_PTE_VALID    (1u << 0)
#define TLB_PTE_PRESENT  (1u << 1)
#define TLB_PTE_READ     (1u << 2)
#define TLB_PTE_WRITE    (1u << 3)
#define TLB_PTE_DIRTY    (1u << 4)
#define TLB_PTE_ACCESSED (1u << 5)
#define TLB_PTE_SWAPPED  (1u << 6)
#define TLB_PTE_COW      (1u << 7)

typedef struct tlb_pte
{
  uint8_t  flags;
  uint8_t  src_kind;
  uint16_t frame;    /* physical frame index when PRESENT */
  uint32_t backing;  /* swap slot (0..262143) when SWAPPED, or source page/offset */
} tlb_pte_t;

/* One L2 page table: 256 PTEs x 8 B = 2,048 bytes (covers 1 MB virtual). */
typedef struct tlb_l2_table
{
  tlb_pte_t pte[TLB_L2_ENTRIES];
} tlb_l2_table_t;

/* -------------------------------------------------------------------------
 * Storage / Swap Backend interface
 * ------------------------------------------------------------------------- */

#define TLB_BE_SLOW (1u << 0)

typedef struct tlb_backend
{
  int (*read_page) (void* ctx, uint32_t offset, void* dst, uint32_t size);
  int (*write_page) (void* ctx, uint32_t offset, const void* src, uint32_t size);
  void*    ctx;
  uint32_t size;
  uint32_t flags;
} tlb_backend_t;

/* -------------------------------------------------------------------------
 * VMA (Virtual Memory Area) descriptor for Linux-style mmap/munmap/mprotect
 * ------------------------------------------------------------------------- */

typedef struct tlb_vma
{
  uint32_t             start;    /* page-aligned virtual start */
  uint32_t             end;      /* page-aligned virtual end (exclusive) */
  uint8_t              prot;
  uint8_t              src_kind;
  uint8_t              shared;   /* 1 = writes sync back to backend */
  uint8_t              in_use;
  const void*          direct;   /* base pointer when TLB_SRC_DIRECT */
  const tlb_backend_t* backend;  /* backend when TLB_SRC_BACKEND */
  uint32_t             be_off;   /* byte offset in backend at start */
} tlb_vma_t;

/* VMAs per address space: as many as fit in one 2 KB table of the PSRAM
 * table pool (85), taken at the space's first mapping. */
#define TLB_MAX_VMAS ((uint32_t) (sizeof (tlb_l2_table_t) / sizeof (tlb_vma_t)))

/* A space's L1 table (1.5 KB): taken from the PSRAM table pool (one 2 KB
 * L2-table slot) at its first page-table entry; a space that never maps
 * VRAM has none. */
typedef struct tlb_l1
{
  tlb_l2_table_t* l2[TLB_L1_ENTRIES];    /* 256 x 4 B pointers -> 256 MB */
  uint16_t        valid[TLB_L1_ENTRIES]; /* count of valid PTEs per L2 */
} tlb_l1_t;

/* -------------------------------------------------------------------------
 * Address Space (1 KB L1 directory + VMA table + unique ASID)
 * ------------------------------------------------------------------------- */

typedef struct tlb_space
{
  /* Both in the PSRAM table pool, taken on first use (docs/dynamic_design.md
   * 5.5): a space costs 16 B of SRAM, not 2.3 KB. */
  tlb_l1_t*       l1t;                 /* null: no page-table entry yet */
  tlb_vma_t*      vmas;                /* TLB_MAX_VMAS entries; null: no VMA yet */
  uint16_t        asid;                /* 0 = global kernel space; 1..65535 = private */
  uint8_t         in_use;
  uint8_t         vma_hw;              /* 1 + the highest VMA index in use: scans stop there */
  const char*     name;
  uint32_t        next_mmap_va;        /* bump hint for addr==NULL tlb_mmap */
} tlb_space_t;

/* -------------------------------------------------------------------------
 * Exception frame and fault reporting
 * ------------------------------------------------------------------------- */

typedef struct tlb_exc
{
#if defined(__ARM_FP)
  uint32_t s[32];
#endif
  uint32_t r4_r11[8];
  uint32_t msp;
  uint32_t psp;
  uint32_t kind;       /* 0 = MemManage, 1 = escalated HardFault */
  uint32_t exc_return;
} tlb_exc_t;

typedef enum
{
  TLB_FAULT_NONE        = 0,
  TLB_FAULT_UNMAPPED    = 1,
  TLB_FAULT_PROTECT     = 2,
  TLB_FAULT_NOMEM       = 3,
  TLB_FAULT_IO          = 4,
  TLB_FAULT_UNSUPPORTED = 5,
  TLB_FAULT_BAD_REG     = 6
} tlb_fault_reason_t;

typedef struct tlb_fault_info
{
  uint32_t va;
  uint32_t pc;
  uint32_t insn;
  uint16_t asid;
  uint8_t  cpu;
  uint8_t  reason;
  uint8_t  write;
  uint8_t  size;
} tlb_fault_info_t;

typedef int (*tlb_segv_hook_t) (const tlb_fault_info_t* info, void* ctx);

/* -------------------------------------------------------------------------
 * Configuration & Statistics
 * ------------------------------------------------------------------------- */

typedef struct tlb_config
{
  uint32_t             window_base;    /* e.g. 0x60000000 (32-byte aligned) */
  uint32_t             window_size;    /* up to 256 MB (power-of-page multiple) */
  uint32_t             mpu_region;     /* uses mpu_region and mpu_region + 1 */
  uint32_t             shared_base;    /* Armv8-M: RAM of all cores, marked shareable in mpu_region + 2: */
  uint32_t             shared_size;    /* else LDREX/STREX see only their own core. 0: none */

  void*                frames;         /* physical SRAM frame pool (4 KB aligned) */
  uint32_t             nframes;        /* number of 4 KB frames in pool */

  tlb_l2_table_t*      l2_pool;        /* pool of 2 KB L2 page tables (SRAM or PSRAM) */
  uint32_t             nl2_tables;     /* number of L2 tables in pool (1 per mapped MB) */

  const tlb_backend_t* swap;           /* optional swap device (PSRAM, SD, or tiered) */
  uint32_t*            swap_bitmap;    /* caller buffer: ceil(nslots/32) uint32_t */
  uint32_t             swap_bitmap_words;
  uint32_t             fast_swap_slots; /* >0: allocate [0..fast_swap_slots-1] first (PSRAM tier) */

  tlb_segv_hook_t      segv_hook;
  void*                segv_ctx;
} tlb_config_t;

typedef struct tlb_stats
{
  uint32_t faults;
  uint32_t escalated;
  uint32_t reads;
  uint32_t writes;
  uint32_t tlb_hits;
  uint32_t tlb_misses;
  uint32_t tlb_shootdowns;
  uint32_t tlb_flushes;
  uint32_t page_ins;
  uint32_t zero_fills;
  uint32_t cow_copies;
  uint32_t evictions;
  uint32_t swap_outs;
  uint32_t swap_ins;
  uint32_t unlocked_ins; /* of those, read with the lock released */
  uint32_t l2_allocs;
  uint32_t l2_frees;
  uint32_t l2_in_use;
  uint32_t free_frames; /* free and not lent */
  uint32_t used_swap_slots;
  uint32_t max_swap_slots;
  uint32_t lent_frames; /* lent to the OS (tlb_frames_lend) */
  /* Frame checks (the SRAM arena): */
  uint32_t stale_frames;  /* evictions refused: the frame's page does not point back to it */
  uint32_t poison_bad;    /* free frames found written while free (TLB_POISON_FREE) */
  uint32_t poison_frame;  /* the last such frame, its first changed byte, */
  uint32_t poison_val;    /* what is there now, */
  uint32_t poison_off;    /* and how it became free: 1 a page released, */
  uint32_t poison_why;    /* 2 the pool gave it back, 0xFF unknown (tag overwritten) */
  uint32_t poison_tag;    /* why 1: ASID << 16 | vpn & 0xFFFF; why 2: the
                           * tlb_frames_free_tag set when it was returned */
} tlb_stats_t;

/* -------------------------------------------------------------------------
 * Core API
 * ------------------------------------------------------------------------- */

int          tlb_init (const tlb_config_t* cfg);

/* Frames lent to the OS: the frames may share their SRAM with an allocator
 * of the OS (docs/dynamic_design.md 5.1). tlb_frames_lend takes frames
 * [first, first + n) out of the TLB for one more block of the OS (a frame
 * in use is evicted first, as a fault would); TLB_E_NOMEM, and nothing
 * lent, if one is pinned or cannot be evicted, or if the TLB would keep
 * fewer than its floor. tlb_frames_return gives them back when the OS's
 * last block on them is freed. Both may be called before tlb_init (no-op:
 * the OS lends what it holds once the TLB is up). */
int          tlb_frames_lend (uint32_t first, uint32_t n);
void         tlb_frames_return (uint32_t first, uint32_t n);
void         tlb_frames_set_min (uint32_t n);
/* Every used frame's page points back to it, and no frame is both used
 * and lent: the number of frames that break that (0: consistent). */
uint32_t     tlb_frames_check (void);

/* Mapping i (0, 1, ...) of a space, and its pages: how many are in an SRAM
 * frame, how many have a copy in the swap (a page can be both). False: there
 * are not so many. */
typedef struct tlb_map_info
{
  uint32_t start, end;
  uint8_t  prot, src_kind, shared;
  uint32_t resident, swapped;
} tlb_map_info_t;
bool         tlb_map_info (tlb_space_t* sp, uint32_t i, tlb_map_info_t* out);
/* Where the page of va is now: looks it up in the tables of sp and changes
 * nothing (no fault, no page read in). */
typedef enum
{
  TLB_PAGE_UNMAPPED  = 0,
  TLB_PAGE_NOT_READ  = 1, /* mapped, not used yet */
  TLB_PAGE_SRAM      = 2, /* in a frame: *out_phys is the address of va */
  TLB_PAGE_SWAP_FAST = 3, /* only in the swap: PSRAM part */
  TLB_PAGE_SWAP_SLOW = 4  /* only in the swap: the rest (SD card) */
} tlb_page_where_t;
tlb_page_where_t tlb_page_where (tlb_space_t* sp, uint32_t va, uint32_t* out_phys);
/* The tag the next tlb_frames_return records in the frames it frees (for
 * the written-while-free report). */
void         tlb_frames_free_tag (uint32_t tag);
int          tlb_mpu_install (void); /* call on EACH core! */
tlb_space_t* tlb_global_space (void);

/* Address space lifecycle (each gets a unique 16-bit ASID). */
int          tlb_space_init (tlb_space_t* sp, const char* name);
void         tlb_space_destroy (tlb_space_t* sp);
void         tlb_activate (tlb_space_t* sp); /* sets active space on this core */
tlb_space_t* tlb_current_space (void);

/* Low-level explicit page mapping (also used internally by posix.h). */
int tlb_map_range (tlb_space_t* sp, uint32_t va, uint32_t len, uint32_t prot,
                   tlb_src_t src, const void* direct,
                   const tlb_backend_t* backend, uint32_t be_off, bool shared);
int tlb_unmap_range (tlb_space_t* sp, uint32_t va, uint32_t len);
int tlb_protect_range (tlb_space_t* sp, uint32_t va, uint32_t len, uint32_t prot);
int tlb_sync_range (tlb_space_t* sp, uint32_t va, uint32_t len);
int tlb_discard_range (tlb_space_t* sp, uint32_t va, uint32_t len);

/* Tier B fast path: pin page into SRAM for native-speed / DMA access. */
int tlb_pin (tlb_space_t* sp, uint32_t va, uint32_t pin_flags, void** out_phys);
int tlb_unpin (tlb_space_t* sp, uint32_t va);

/* Kernel-side fault-free copy across virtual addresses. */
int tlb_read (tlb_space_t* sp, uint32_t va, void* dst, uint32_t len);
int tlb_write (tlb_space_t* sp, uint32_t va, const void* src, uint32_t len);

/* Explicit-space single load/store & RISC-V RV32A atomic (AMO) helpers
 * (used by heterogeneous Hazard3 RISC-V Core 1 trap RPC!). */
int tlb_space_access (tlb_space_t* sp, uint32_t va, unsigned size, bool write,
                      uint32_t* val);
int tlb_space_amo (tlb_space_t* sp, uint32_t va, uint32_t funct5,
                   uint32_t operand, uint32_t* old_out);
int tlb_space_lr (tlb_space_t* sp, unsigned cpu_tag, uint32_t va,
                  uint32_t* val_out);
int tlb_space_sc (tlb_space_t* sp, unsigned cpu_tag, uint32_t va, uint32_t val,
                  uint32_t* status_out);

/* Software TLB management & benchmarking controls. */
void tlb_flush_all (void);
void tlb_flush_asid (uint16_t asid);
void tlb_set_mode (uint32_t active_sets, uint32_t active_ways); /* 1..TLB_SETS, 1..2; 0=bypass */

/* Diagnostics & fault hook. */
void tlb_stats_get (tlb_stats_t* out);
void tlb_stats_reset (void);
void tlb_set_segv_hook (tlb_segv_hook_t hook, void* ctx);
extern tlb_fault_info_t tlb_last_fault;

/* Entry point called from tlb_fault_m33.S. */
int tlb_fault_dispatch (tlb_exc_t* exc);

#ifdef __cplusplus
}
#endif

#endif /* TLB_SMMU_H_ */
