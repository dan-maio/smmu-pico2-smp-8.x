#include "mem_mgr.hpp"

#include <cstring>

namespace agy {

namespace {

inline uintptr_t align_up(uintptr_t v, size_t a) noexcept {
    if (a <= 1) return v;
    return (v + (a - 1u)) & ~uintptr_t(a - 1u);
}

mem_mgr g_mem_singleton;

} // namespace

mem_mgr& global_mem() noexcept { return g_mem_singleton; }

bool mem_mgr::init(void* sram_base, uint32_t sram_bytes, uint32_t tlb_floor_kb,
                   void* ext_base, uint32_t ext_bytes,
                   const mem_tlb_hooks& hooks) noexcept {
    if (!sram_base || sram_bytes < kPageSize * 4u) return false;
    const uintptr_t raw = reinterpret_cast<uintptr_t>(sram_base);
    if ((raw & (kPageSize - 1u)) != 0u) return false;

    sram_base_        = raw;
    sram_bytes_       = sram_bytes & ~(kPageSize - 1u);
    sram_total_pages_ = sram_bytes_ / kPageSize;
    sram_floor_pages_ = (tlb_floor_kb * 1024u) / kPageSize;
    if (sram_floor_pages_ > sram_total_pages_) sram_floor_pages_ = sram_total_pages_;
    sram_lent_pages_  = 0u;
    hooks_            = hooks;

    std::memset(sram_blks_, 0, sizeof(sram_blks_));
    std::memset(ext_blks_, 0, sizeof(ext_blks_));
    sram_nblks_  = 0u;
    ext_nblks_   = 0u;
    alloc_count_ = 0u;
    free_count_  = 0u;

    ext_ = ext_ram_layout{};
    if (ext_base != nullptr && ext_bytes >= (1024u * 1024u)) {
        const uintptr_t eb = reinterpret_cast<uintptr_t>(ext_base);
        // Exact non-overlapping 8 MB QMI PSRAM layout matching rp2350_uos_smp.cpp:
        //   0x000000 .. +512 KB  : 256 x 2 KB L2 page tables (256 MB VRAM window, 0 B SRAM!)
        //   +512 KB  .. +1536 KB : 1,024 KB Tier 1 dynamic PSRAM pool (linker sym_index,
        //                          16-sector FAT32 LRU cache, streaming buffers, app spill heaps)
        //   +1536 KB .. +2048 KB :   512 KB (0.5 MB) Direct Inter-App Shared RAM (0x11180000)
        //   +2048 KB .. end-32KB : 6,112 KB (~5.97 MB) Tier-1 Fast Swap (TLB_PSRAM_SWAP_OFF = 0x200000,
        //                          accessed via uncached DMA alias 0x15200000, ~130 us/page!)
        //   end-32KB .. end      : 32 KB swap bitmap (1 GB max combined PSRAM + SD swap)
        ext_.available      = true;
        ext_.l2_pool_addr   = eb;
        ext_.l2_table_count = (ext_bytes >= 2u * 1024u * 1024u) ? 256u : 64u;
        const uint32_t l2_sz = ext_.l2_table_count * 2048u;

        const uint32_t bm_sz = 32u * 1024u;
        ext_.swap_bitmap_bytes = bm_sz;
        ext_.swap_bitmap_addr  = eb + ext_bytes - bm_sz;

        const uint32_t dyn_sz = (ext_bytes >= 4u * 1024u * 1024u) ? (1024u * 1024u) : (256u * 1024u);
        ext_.dyn_heap_addr  = eb + l2_sz;
        ext_.dyn_heap_bytes = dyn_sz;

        const uint32_t shm_sz = (ext_bytes >= 4u * 1024u * 1024u) ? (512u * 1024u) : 0u;
        ext_.ipc_shm_addr   = (shm_sz > 0u) ? (eb + l2_sz + dyn_sz) : 0u;
        ext_.ipc_shm_bytes  = shm_sz;

        const uint32_t swap_off = (l2_sz + dyn_sz + shm_sz + kPageSize - 1u) & ~(kPageSize - 1u);
        if (ext_bytes > swap_off + bm_sz) {
            ext_.swap_addr  = eb + swap_off;
            ext_.swap_bytes = (ext_bytes - bm_sz - swap_off) & ~(kPageSize - 1u);
        }
    }
    return true;
}

void mem_mgr::set_tlb_hooks(const mem_tlb_hooks& hooks) noexcept {
    lock();
    hooks_ = hooks;
    // Inform newly-attached TLB of any pages already lent during early boot.
    if (hooks_.lend_frames && sram_lent_pages_ > 0u) {
        (void)hooks_.lend_frames(0u, sram_lent_pages_);
    }
    unlock();
}

bool mem_mgr::ensure_sram_pages(uint32_t needed_pages) noexcept {
    if (needed_pages <= sram_lent_pages_) return true;
    const uint32_t max_lend = (sram_total_pages_ > sram_floor_pages_)
                                  ? (sram_total_pages_ - sram_floor_pages_)
                                  : 0u;
    if (needed_pages > max_lend) return false;
    const uint32_t delta = needed_pages - sram_lent_pages_;
    if (hooks_.lend_frames) {
        if (hooks_.lend_frames(sram_lent_pages_, delta) != 0) return false;
    }
    sram_lent_pages_ = needed_pages;
    return true;
}

void mem_mgr::reclaim_trailing_sram_pages() noexcept {
    uintptr_t hi = sram_base_;
    for (uint32_t i = 0; i < sram_nblks_; ++i) {
        if (sram_blks_[i].used) {
            const uintptr_t e = sram_blks_[i].addr + sram_blks_[i].size;
            if (e > hi) hi = e;
        }
    }
    const uint32_t need_pages = static_cast<uint32_t>((hi - sram_base_ + kPageSize - 1u) / kPageSize);
    if (need_pages < sram_lent_pages_) {
        const uint32_t ret = sram_lent_pages_ - need_pages;
        if (hooks_.return_frames) {
            hooks_.return_frames(need_pages, ret);
        }
        sram_lent_pages_ = need_pages;
    }
}

void* mem_mgr::alloc_in_pool(block_t* tbl, uint32_t& count, uintptr_t base, uint32_t cap,
                             bool is_ext, size_t bytes, size_t align) noexcept {
    if (bytes == 0u || cap == 0u) return nullptr;
    if (align < 8u) align = 8u;
    const uint32_t req = static_cast<uint32_t>((bytes + 7u) & ~size_t(7u));

    // Keep blocks sorted by address; find first fitting gap.
    uintptr_t cursor = base;
    uint32_t  ins_at = count;
    for (uint32_t i = 0u; i < count; ++i) {
        if (!tbl[i].used) continue;
        const uintptr_t cand = align_up(cursor, align);
        if (cand + req <= tbl[i].addr) {
            ins_at = i;
            break;
        }
        cursor = tbl[i].addr + tbl[i].size;
    }
    const uintptr_t placed = align_up(cursor, align);
    if (placed < base || placed - base + req > cap) return nullptr;

    if (!is_ext) {
        const uint32_t need_pages = static_cast<uint32_t>((placed - base + req + kPageSize - 1u) / kPageSize);
        if (!ensure_sram_pages(need_pages)) return nullptr;
    }

    if (count >= kMaxBlocks) return nullptr;
    for (uint32_t j = count; j > ins_at; --j) tbl[j] = tbl[j - 1u];
    tbl[ins_at] = block_t{placed, req, 1u, static_cast<uint8_t>(is_ext ? 1u : 0u)};
    ++count;
    ++alloc_count_;
    return reinterpret_cast<void*>(placed);
}

bool mem_mgr::free_in_pool(block_t* tbl, uint32_t& count, uintptr_t ptr) noexcept {
    for (uint32_t i = 0u; i < count; ++i) {
        if (tbl[i].used && tbl[i].addr == ptr) {
            for (uint32_t j = i; j + 1u < count; ++j) tbl[j] = tbl[j + 1u];
            --count;
            ++free_count_;
            return true;
        }
    }
    return false;
}

void* mem_mgr::alloc(size_t bytes, size_t align, mem_tier tier) noexcept {
    lock();
    void* p = nullptr;
    const uint32_t max_sram_pool = (sram_total_pages_ > sram_floor_pages_)
                                       ? (sram_total_pages_ - sram_floor_pages_) * kPageSize
                                       : 0u;

    if (tier == mem_tier::ext_pref && ext_.available) {
        p = alloc_in_pool(ext_blks_, ext_nblks_, ext_.dyn_heap_addr, ext_.dyn_heap_bytes,
                          true, bytes, align);
        if (!p) {
            p = alloc_in_pool(sram_blks_, sram_nblks_, sram_base_, max_sram_pool,
                              false, bytes, align);
        }
    } else if (tier == mem_tier::sram_only) {
        p = alloc_in_pool(sram_blks_, sram_nblks_, sram_base_, max_sram_pool,
                          false, bytes, align);
    } else {
        // mem_tier::any: prefer fast Tier 0 SRAM, spill to Tier 1 PSRAM/SDRAM
        p = alloc_in_pool(sram_blks_, sram_nblks_, sram_base_, max_sram_pool,
                          false, bytes, align);
        if (!p && ext_.available) {
            p = alloc_in_pool(ext_blks_, ext_nblks_, ext_.dyn_heap_addr, ext_.dyn_heap_bytes,
                              true, bytes, align);
        }
    }
    unlock();
    return p;
}

void mem_mgr::free(void* ptr) noexcept {
    if (!ptr) return;
    const uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
    lock();
    if (free_in_pool(sram_blks_, sram_nblks_, a)) {
        reclaim_trailing_sram_pages();
    } else if (ext_.available) {
        (void)free_in_pool(ext_blks_, ext_nblks_, a);
    }
    unlock();
}

mem_stats_t mem_mgr::stats() const noexcept {
    lock();
    mem_stats_t st{};
    st.sram_total_bytes     = sram_bytes_;
    st.sram_lent_pages      = sram_lent_pages_;
    st.sram_total_pages     = sram_total_pages_;
    st.sram_tlb_floor_pages = sram_floor_pages_;
    for (uint32_t i = 0; i < sram_nblks_; ++i) {
        if (sram_blks_[i].used) st.sram_used_bytes += sram_blks_[i].size;
    }
    if (ext_.available) {
        st.ext_total_bytes   = ext_.dyn_heap_bytes;
        st.ext_l2_bytes      = ext_.l2_table_count * 2048u;
        st.ext_ipc_shm_bytes = ext_.ipc_shm_bytes;
        st.ext_bitmap_bytes  = ext_.swap_bitmap_bytes;
        st.ext_swap_bytes    = ext_.swap_bytes;
        for (uint32_t i = 0; i < ext_nblks_; ++i) {
            if (ext_blks_[i].used) st.ext_used_bytes += ext_blks_[i].size;
        }
    }
    st.alloc_count = alloc_count_;
    st.free_count  = free_count_;
    unlock();
    return st;
}

} // namespace agy
