#pragma once
#include <tlb_smmu/tlb_smmu.h>

#include <cstdint>

namespace agy {

/// A page table is given to an address space at the first access to its megabyte. Does that
/// now, for the whole range: with too few tables the app is refused while it is loaded, and
/// does not stop the system when it runs.
inline bool tlb_take_tables(tlb_space_t* sp, uint32_t va, uint32_t bytes) noexcept {
    constexpr uint32_t kMega = 1u << 20; // what one table maps
    uint8_t            b     = 0u;
    for (uint32_t at = va; at < va + bytes; at = (at & ~(kMega - 1u)) + kMega) {
        if (tlb_read(sp, at, &b, 1u) != TLB_OK) return false;
    }
    return true;
}

} // namespace agy
