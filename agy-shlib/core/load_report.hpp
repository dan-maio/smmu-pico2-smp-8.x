#pragma once
/**
 * @file load_report.hpp
 * @brief Where an app and its libraries are after a load, and what the caches did.
 *
 * Printed by the option -p of `run`, `spawn` and `demo`. The same code serves
 * the board, QEMU and the PC tests.
 */
#include "../loader/agy_reloc.hpp"

#include <cstdint>

namespace agy {

/// Where a virtual page of 4 KB is now.
struct page_place {
    enum where_t : uint8_t { unmapped = 0, not_read, sram, swap_fast, swap_slow };
    where_t  where{unmapped};
    uint32_t real{0u}; ///< Its address, if `sram`
};

struct load_report_env {
    /// Looks the page up, and changes nothing.
    page_place (*page_of)(void* space, uint32_t va) noexcept = nullptr;
    /// One piece of text.
    void       (*write)(void* ctx, const char* s) noexcept = nullptr;
    void*      ctx{nullptr};
    uint32_t   tlb_entries{0u}; ///< Of the software TLB, for each core
    uint32_t   xip_cache_kb{0u}; ///< Cache of the chip for Flash and PSRAM; 0: there is none
};

/// Directly after the load of `app`: `load` is loader_engine::last_load().
void print_load_report(const flash_store& flash, const reloc::app_instance& app,
                       const reloc::load_info& load, const load_report_env& env) noexcept;

/// The warning for a name that several libraries have. Made for loader_config::ambiguous.
void print_ambiguous(const reloc::ambiguity& what) noexcept;

} // namespace agy
