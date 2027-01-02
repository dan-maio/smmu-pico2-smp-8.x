#pragma once
/**
 * @file sd_fat_cache.hpp
 * @brief C4 Cache: FAT32 / SD Sector LRU Cache & loader::byte_source adapter.
 *
 * Wraps raw 512-byte sector reads behind a small dynamic SRAM LRU cache
 * (default 8 sectors = 4 KB) so repeated ELF header, .symtab, .strtab, and
 * relocation reads during streaming link avoid redundant SPI0 SD transactions.
 */

#include "loader/byte-source.hpp"
#include <cstddef>
#include <cstdint>
#include <span>

namespace agy {

/// Abstract file-backing interface (FAT32 on RP2350 HW, host directory on Linux).
struct file_reader_ops {
    bool (*read_sector)(void* ctx, uint32_t file_sector, uint8_t dst[512]) noexcept = nullptr;
    uint32_t file_size{0};
    void*    ctx{nullptr};
};

struct cache_stats_t {
    uint32_t hits{0};
    uint32_t misses{0};
    uint32_t bytes_read{0};
};

/**
 * @brief Random-access loader::byte_source with an N-entry 512-byte LRU sector cache.
 */
class cached_byte_source final : public loader::byte_source {
public:
    static constexpr uint32_t kSectorSize = 512u;
    static constexpr uint32_t kDefaultSlots = 8u; // 4 KB dynamic SRAM

    cached_byte_source() = default;
    ~cached_byte_source();

    cached_byte_source(const cached_byte_source&) = delete;
    cached_byte_source& operator=(const cached_byte_source&) = delete;

    /// Bind to a file reader and allocate `slots * 512 B` cache buffer from mem_mgr (or caller buffer).
    bool init(const file_reader_ops& ops, uint8_t* external_buf = nullptr,
              uint32_t slots = kDefaultSlots) noexcept;
    void reset() noexcept;

    std::size_t size() const noexcept override { return ops_.file_size; }
    loader::result<void> read_at(std::size_t offset, std::span<std::byte> out) noexcept override;

    cache_stats_t stats() const noexcept { return stats_; }

    /// Of all files since the start, and the memory of the last cache that was made.
    struct totals_t { uint32_t hits, misses, bytes; bool ext; };
    static totals_t totals() noexcept { return totals_; }

    /// Compute IEEE CRC32 across the entire file through the cache.
    bool compute_crc32(uint32_t& out_crc) noexcept;

private:
    static constexpr uint32_t kMaxSlots = 16u;
    struct slot_meta {
        uint32_t sector;
        uint32_t stamp;
        bool     valid;
    };

    const uint8_t* fetch_sector(uint32_t sector) noexcept;

    file_reader_ops ops_{};
    uint8_t*        buf_{nullptr};
    bool            owns_buf_{false};
    uint32_t        slots_{0};
    uint32_t        clock_{0};
    slot_meta       meta_[kMaxSlots]{};
    cache_stats_t   stats_{};
    static inline totals_t totals_{};
};

/// IEEE 802.3 CRC32 helper (shared by sd_fat_cache, flash_store, and agy_reloc).
uint32_t crc32_ieee(const void* data, size_t len, uint32_t seed = 0u) noexcept;

/// FNV-1a 32-bit hash (never returns 0 so 0 can mark empty hash slots).
uint32_t fnv1a_32(const char* s, size_t len) noexcept;

/// Independent secondary 32-bit hash (Murmur3-style avalanche mix) paired with fnv1a_32.
uint32_t hash2_32(const char* s, size_t len) noexcept;

/// Case-insensitive FNV-1a 32-bit hash for FAT32 filenames.
uint32_t fnv1a_32_ci(const char* s) noexcept;

} // namespace agy
