#pragma once
/**
 * @file mem_mgr.hpp
 * @brief Unified Dynamic SRAM Manager (Tier 0) + Optional PSRAM/SDRAM Extension (Tier 1).
 *
 * Eliminates rigid static SRAM partitions by managing one contiguous dynamic
 * SRAM arena in 4 KB page runs:
 *   - Top-down elastic TLB frames (floor configurable, e.g. 16 frames = 64 KB)
 *   - Bottom-up dynamic app/veneer/cache pool (borrows/returns frames via TLB hooks)
 * When external PSRAM (or SDRAM) is detected at boot, Tier 1 automatically
 * provides L2 page tables (256 MB VRAM), swap bitmap, Tier-1 fast swap region,
 * and spill allocation for MEM_TIER_ANY / MEM_TIER_EXT_PREF.
 */

#include <cstddef>
#include <cstdint>

namespace agy {

enum class mem_tier : uint8_t {
    sram_only = 0, ///< Must live in Tier 0 SRAM (stacks, veneers, hot objects)
    any       = 1, ///< Prefer Tier 0 SRAM; spill to Tier 1 PSRAM/SDRAM when available
    ext_pref  = 2, ///< Prefer Tier 1 PSRAM/SDRAM (large linker buffers, caches, big heaps)
};

/// Optional hooks into libtlb_smmu for elastic 4 KB frame lending/returning.
struct mem_tlb_hooks {
    int  (*lend_frames)(uint32_t first, uint32_t n) = nullptr;
    void (*return_frames)(uint32_t first, uint32_t n) = nullptr;
    void (*lock)() = nullptr;
    void (*unlock)() = nullptr;
};

struct mem_stats_t {
    uint32_t sram_total_bytes;
    uint32_t sram_used_bytes;
    uint32_t sram_lent_pages;     ///< 4 KB pages currently lent from TLB to dynamic pool
    uint32_t sram_total_pages;    ///< Total 4 KB pages in unified SRAM arena
    uint32_t sram_tlb_floor_pages;
    uint32_t ext_total_bytes;     ///< Tier 1 PSRAM/SDRAM dynamic heap total (0 if absent)
    uint32_t ext_used_bytes;
    uint32_t ext_l2_bytes;        ///< PSRAM reserved for 256 x 2 KB L2 tables
    uint32_t ext_ipc_shm_bytes;   ///< PSRAM reserved for 0.5 MB Direct Inter-App Shared RAM
    uint32_t ext_bitmap_bytes;    ///< PSRAM reserved for 32 KB swap bitmap
    uint32_t ext_swap_bytes;      ///< PSRAM reserved for Tier-1 fast swap
    uint32_t alloc_count;
    uint32_t free_count;
};

/// Partition layout computed automatically inside Tier 1 PSRAM/SDRAM (if present).
struct ext_ram_layout {
    bool      available{false};
    uintptr_t l2_pool_addr{0};
    uint32_t  l2_table_count{0};
    uintptr_t swap_bitmap_addr{0};
    uint32_t  swap_bitmap_bytes{0};
    uintptr_t dyn_heap_addr{0};
    uint32_t  dyn_heap_bytes{0};
    uintptr_t ipc_shm_addr{0};
    uint32_t  ipc_shm_bytes{0};
    uintptr_t lib_win_addr{0};
    uint32_t  lib_win_bytes{0};
    uintptr_t swap_addr{0};
    uint32_t  swap_bytes{0};
};

class mem_mgr {
public:
    static constexpr uint32_t kPageSize   = 4096u;
    static constexpr uint32_t kMaxBlocks  = 256u;

    /**
     * Initialize unified dynamic memory manager.
     * @param sram_base     4 KB-aligned base of unified SRAM arena (shared with TLB frames)
     * @param sram_bytes    Total bytes of unified SRAM arena (multiple of 4 KB)
     * @param tlb_floor_kb  Minimum KB guaranteed to TLB frames (default 64 KB = 16 frames)
     * @param ext_base      Base address of optional Tier 1 PSRAM/SDRAM (0 if absent)
     * @param ext_bytes     Total bytes of optional Tier 1 PSRAM/SDRAM (0 if absent)
     * @param hooks         Optional TLB lend/return + mutex lock hooks
     */
    bool init(void* sram_base, uint32_t sram_bytes, uint32_t tlb_floor_kb,
              void* ext_base, uint32_t ext_bytes,
              const mem_tlb_hooks& hooks = {}) noexcept;

    /// Attach or update TLB hooks once tlb_init() is ready.
    void set_tlb_hooks(const mem_tlb_hooks& hooks) noexcept;

    void* alloc(size_t bytes, size_t align = 8, mem_tier tier = mem_tier::any) noexcept;
    void  free(void* ptr) noexcept;

    bool                  has_ext_ram() const noexcept { return ext_.available; }
    /// Is it a block of the PSRAM?
    bool                  is_ext(const void* p) const noexcept {
        return ext_.available && reinterpret_cast<uintptr_t>(p) - ext_.dyn_heap_addr < ext_.dyn_heap_bytes;
    }
    const ext_ram_layout& ext_layout()  const noexcept { return ext_; }
    mem_stats_t           stats()       const noexcept;

private:
    struct block_t {
        uintptr_t addr;
        uint32_t  size;
        uint8_t   used;
        uint8_t   is_ext;
    };

    void* alloc_in_pool(block_t* tbl, uint32_t& count, uintptr_t base, uint32_t cap,
                        bool is_ext, size_t bytes, size_t align) noexcept;
    bool  free_in_pool(block_t* tbl, uint32_t& count, uintptr_t ptr) noexcept;
    bool  ensure_sram_pages(uint32_t needed_pages) noexcept;
    void  reclaim_trailing_sram_pages() noexcept;
    void  lock() const noexcept   { if (hooks_.lock) hooks_.lock(); }
    void  unlock() const noexcept { if (hooks_.unlock) hooks_.unlock(); }

    uintptr_t      sram_base_{0};
    uint32_t       sram_bytes_{0};
    uint32_t       sram_total_pages_{0};
    uint32_t       sram_floor_pages_{16};
    uint32_t       sram_lent_pages_{0};   ///< Pages [0 .. sram_lent_pages_) owned by dynamic pool
    ext_ram_layout ext_{};
    mem_tlb_hooks  hooks_{};

    block_t        sram_blks_[kMaxBlocks]{};
    uint32_t       sram_nblks_{0};
    block_t        ext_blks_[kMaxBlocks]{};
    uint32_t       ext_nblks_{0};
    uint32_t       alloc_count_{0};
    uint32_t       free_count_{0};
};

/// Global singleton instance used by runtime & loader.
mem_mgr& global_mem() noexcept;

} // namespace agy
