// For the tests on QEMU and on the boards.
#pragma once
#include "../../core/flash_store.hpp"

/// How many linked copies of a module the Flash has.
inline uint32_t flash_copies(const agy::flash_store& fl, agy::flash_kind kind, uint16_t machine, const char* name) noexcept {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < agy::flash_store::kMaxEntries; ++i) {
        const agy::flash_dir_entry* e = fl.entry_at(i);
        if (e && e->kind == static_cast<uint8_t>(kind) && e->machine == machine && e->name == agy::key_of(name)) {
            ++n;
        }
    }
    return n;
}
