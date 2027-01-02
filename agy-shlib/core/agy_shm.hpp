#pragma once
/**
 * @file agy_shm.hpp
 * @brief Direct physical Inter-App Shared RAM (2 KB SRAM on non-PSRAM,
 *        0.5 MB / 512 KB QMI PSRAM on PSRAM) with both raw flat access and
 *        POSIX-like 32-byte-aligned named sub-segments.
 */

#include <cstddef>
#include <cstdint>

namespace agy::shm {

inline constexpr uint32_t kNonPsramBytes = 2u * 1024u;        ///< 2 KB in Tier 0 SRAM
inline constexpr uint32_t kPsramBytes    = 512u * 1024u;      ///< 0.5 MB in QMI PSRAM
inline constexpr uint32_t kMaxSegments   = 16u;
inline constexpr uint32_t kNameMax       = 24u;
inline constexpr uint32_t kAlign         = 32u;

inline constexpr uint32_t kFlagCreat     = (1u << 0);
inline constexpr uint32_t kFlagExcl      = (1u << 1);
inline constexpr uint32_t kFlagTrunc     = (1u << 2);

struct seg_info {
    char      name[kNameMax];
    uintptr_t addr;
    uint32_t  size;
    uint32_t  ref_count;
    bool      removed;   ///< Unlinked, but still open somewhere: freed at the last close.
};

struct region_stats {
    uintptr_t base_addr;
    uint32_t  total_bytes;
    uint32_t  used_bytes;
    uint32_t  seg_count;
    bool      is_psram;
};

/// Initialize the Direct Shared RAM region.
/// If `base == nullptr`, uses the built-in 2 KB static SRAM buffer (`kNonPsramBytes`).
bool init(void* base, uint32_t bytes, bool is_psram,
          void (*lock_fn)() = nullptr, void (*unlock_fn)() = nullptr) noexcept;

/// Who opens and closes: the space of the app that calls, nullptr for the system.
void set_owner_hook(const void* (*current)()) noexcept;

/// An app has ended: closes all that it still had open. Call it before its space is destroyed.
void release_owner(const void* who) noexcept;

/// Return built-in 2 KB static SRAM buffer (used on non-PSRAM boards).
void* default_sram_buffer() noexcept;

/// Query region metadata (`base`, `total_bytes`, `used_bytes`, `is_psram`).
void region_info(uintptr_t& out_base, uint32_t& out_size,
                 uint32_t& out_used, bool& out_is_psram) noexcept;

/// Convenience overload returning region stats struct.
region_stats region_info() noexcept;

/// Enumerate active named segments (returns count written to `out`).
uint32_t list(seg_info* out, uint32_t max_out) noexcept;

/// Lookup one named segment by exact name.
bool stat(const char* name, seg_info& out) noexcept;

/// Unlink all named segments. As for one: the memory of a segment that is still open stays
/// until its last user closes it or ends. Returns how many names went.
uint32_t clear() noexcept;

} // namespace agy::shm

#ifndef AGY_SHM_CREAT
#define AGY_SHM_CREAT (1u << 0)
#define AGY_SHM_EXCL  (1u << 1)
#define AGY_SHM_TRUNC (1u << 2)
#endif

extern "C" {
void*  agy_shm_base(void);
size_t agy_shm_size(void);
void*  agy_shm_open(const char* name, size_t bytes, uint32_t flags);
int    agy_shm_close(const char* name);
int    agy_shm_unlink(const char* name);
}
