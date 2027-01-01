#pragma once
/**
 * @file flash_store.hpp
 * @brief C5 Cache: Persistent Single-Copy QSPI Flash XIP Store (FK_SHLIB & FK_APP).
 *
 * Manages a 4 KB-aligned persistent region in QSPI Flash with two alternating
 * 4 KB directory sectors (power-cut safe: generation counter + CRC32).
 * Only two object kinds exist:
 *   - FK_SHLIB (1): single-copy shared library linked ONCE in Flash XIP
 *   - FK_APP   (2): cached linked app referencing FK_SHLIB entries
 */

#include <cstddef>
#include <cstdint>

namespace agy {

/// Longest file name of a module, with its final 0. It is what the FAT32 driver gives.
inline constexpr uint32_t kNameMax = 64u;

/// A file name as two different hashes (upper and lower case are the same): the
/// directory and the tables in the SRAM hold these 8 bytes, the name is in the object itself.
struct name_key {
    uint32_t h1{0u}, h2{0u};
    bool operator==(const name_key&) const = default;
};
name_key key_of(const char* name) noexcept;

enum class flash_kind : uint8_t {
    empty = 0,
    shlib = 1, ///< Single-copy shared library (code XIP + hash exports + imports + CoW template)
    app   = 2, ///< Cached main application (code XIP + exports + initial globals template)
};

/// Abstract NOR Flash hardware hooks (mu_flash_run on RP2350; simulated NOR on Host Linux).
struct flash_ops {
    const uint8_t* (*xip_ptr)(void* ctx, uint32_t store_off) noexcept = nullptr;
    uint32_t       (*xip_run_addr)(void* ctx, uint32_t store_off) noexcept = nullptr;
    bool           (*erase_sector)(void* ctx, uint32_t store_off) noexcept = nullptr;
    bool           (*program_page)(void* ctx, uint32_t store_off, const uint8_t* src, uint32_t len) noexcept = nullptr;
    void           (*flush_xip)(void* ctx) noexcept = nullptr;
    void*          ctx{nullptr};
};

/// Directory entry (91 fit in one 4 KB sector). The name is in the header of the object.
struct flash_dir_entry {
    name_key name;
    uint32_t key_size;      ///< Source .lib / .elf file size
    uint32_t key_crc;       ///< Composite CRC (file CRC + dep generations + build ID)
    uint32_t build_id;      ///< Firmware runtime build ID
    uint32_t extent_off;    ///< 4 KB-aligned byte offset from store start (after 8 KB dir)
    uint32_t extent_bytes;  ///< 4 KB-aligned byte length
    uint32_t generation;    ///< Monotonic allocation generation (for LRU & dependency keys)
    uint32_t share_va;      ///< FK_SHLIB: fixed VA in 0x61B01000+. FK_APP: address of its globals
    uint32_t share_bytes;   ///< Page-aligned CoW template size (FK_SHLIB only)
    uint16_t machine;       ///< 40 = EM_ARM, 243 = EM_RISCV
    uint8_t  kind;          ///< flash_kind
    uint8_t  flags;
};
static_assert(sizeof(flash_dir_entry) == 44, "flash_dir_entry must be 44 bytes");

/// On-flash superblock occupying slot 0 (64 bytes) of each 4 KB directory copy.
struct flash_superblock {
    uint32_t magic;         ///< 0x41475953 ("AGYS")
    uint32_t version;       ///< 2
    uint32_t generation;    ///< Monotonic commit counter; highest valid copy wins
    uint32_t entry_count;   ///< Number of slots following superblock (91)
    uint32_t dir_crc;       ///< CRC32 over all entries
    uint32_t store_bytes;   ///< Total store size in bytes
    uint32_t reserved[10];
};
static_assert(sizeof(flash_superblock) == 64, "flash_superblock must be 64 bytes");

struct flash_store_stats {
    uint32_t store_bytes;
    uint32_t used_bytes;
    uint32_t shlib_count;
    uint32_t app_count;
    uint32_t sector_erases;
    uint32_t page_programs;
    uint32_t commit_count;
};

class flash_store {
public:
    static constexpr uint32_t kSectorBytes = 4096u;
    static constexpr uint32_t kPageBytes   = 256u;
    static constexpr uint32_t kDirBytes    = 2u * kSectorBytes; // Copy 0 @ 0x0, Copy 1 @ 0x1000
    static constexpr uint32_t kMaxEntries  = 91u;
    static constexpr uint32_t kMagic       = 0x41475953u;
    static constexpr uint32_t kMaxReserved = 16u; // places given to objects before their commit
    static constexpr uint32_t kIdleAppCopies = 2u; // of one app, each for another address of its globals

    static_assert(sizeof(flash_superblock) + kMaxEntries * sizeof(flash_dir_entry) <= kSectorBytes);

    bool init(const flash_ops& ops, uint32_t store_bytes, uint32_t build_id) noexcept;
    bool format() noexcept;

    /// Look up an existing entry by kind, machine, name, size, and composite key CRC.
    const flash_dir_entry* find(flash_kind kind, uint16_t machine, const char* name,
                                uint32_t key_size, uint32_t key_crc) const noexcept;

    /// Look up an active FK_SHLIB by name + machine (regardless of CRC).
    const flash_dir_entry* find_by_name(flash_kind kind, uint16_t machine,
                                        const char* name) const noexcept;

    /// Find an entry by index (0..kMaxEntries-1); returns nullptr if empty.
    const flash_dir_entry* entry_at(uint32_t idx) const noexcept;

    /// Allocate a 4 KB-aligned free extent in Flash (evicts unpinned idle entries if needed).
    bool alloc_extent(uint32_t bytes, uint32_t& out_off) noexcept;

    /// Write raw bytes into an allocated extent (erases each 4 KB sector on first write).
    bool write_extent(uint32_t extent_off, uint32_t rel_off,
                      const void* data, uint32_t len) noexcept;

    /// Erase a single 4 KB sector at `store_off` and program it (helper for streamed writes).
    bool erase_and_program_sector(uint32_t store_off, const uint8_t sector_buf[kSectorBytes]) noexcept;

    /// Commit a new or updated directory entry atomically to the alternate directory copy.
    /// It replaces the one with the same name. An app: a copy that runs stays, and an idle
    /// one if it is for another globals address (the oldest of kIdleAppCopies goes).
    bool commit_entry(const flash_dir_entry& ent) noexcept { return commit_entries(&ent, 1u); }
    /// Several entries with one write of the directory: after a power loss all or none are there.
    /// The first one gets next_generation(), the others the numbers after it.
    bool commit_entries(const flash_dir_entry* ents, uint32_t n) noexcept;
    uint32_t next_generation() const noexcept { return next_ent_gen_; }

    /// Keep an extent and the addresses of its variables free for an object that is not yet
    /// committed (libraries that need each other get their places before one is linked).
    bool reserve(uint32_t extent_off, uint32_t bytes, uint32_t share_va, uint32_t share_bytes) noexcept;
    uint32_t reserved_bytes(uint32_t extent_off) const noexcept;
    void release_reserved() noexcept { reserved_count_ = 0u; }

    /// Remove an entry by name+kind and commit atomically.
    bool remove_entry(flash_kind kind, uint16_t machine, const char* name) noexcept;

    /// Pin/unpin an extent offset so eviction cannot drop it while running. There is
    /// a place for every entry of the directory: it fails only for an extent without one.
    bool pin_extent(uint32_t extent_off) noexcept;
    void unpin_extent(uint32_t extent_off) noexcept;
    bool is_pinned(uint32_t extent_off) const noexcept;

    /// Drop the oldest library that nothing holds; false = there is none.
    bool evict_shlib() noexcept { return evict_one(flash_kind::shlib); }

    /// Allocate a non-overlapping page-aligned fixed VA inside [va_base, va_end).
    bool alloc_share_va(uint32_t va_base, uint32_t va_end, uint32_t bytes,
                        uint32_t& out_va) const noexcept;

    const uint8_t* xip_ptr(uint32_t store_off) const noexcept {
        return ops_.xip_ptr ? ops_.xip_ptr(ops_.ctx, store_off) : nullptr;
    }
    uint32_t xip_run_addr(uint32_t store_off) const noexcept {
        return ops_.xip_run_addr ? ops_.xip_run_addr(ops_.ctx, store_off) : 0u;
    }
    uint32_t build_id() const noexcept { return build_id_; }
    flash_store_stats stats() const noexcept;

private:
    bool load_directory() noexcept;
    bool flush_directory() noexcept;
    bool evict_one() noexcept { return evict_one(flash_kind::app) || evict_one(flash_kind::shlib); }
    bool evict_one(flash_kind kind) noexcept;
    bool place_entry(const flash_dir_entry& ent) noexcept;

    flash_ops        ops_{};
    uint32_t         store_bytes_{0};
    uint32_t         build_id_{0};
    uint32_t         active_copy_{0};
    uint32_t         dir_gen_{0};
    uint32_t         next_ent_gen_{1};
    flash_dir_entry  entries_[kMaxEntries]{};
    /// One sector, built here and not on the caller's stack (the loader calls
    /// this from deep inside a link). In SRAM: read while the flash is off.
    alignas(4) uint8_t sector_[kSectorBytes]{};
    uint32_t         pins_[kMaxEntries]{};
    uint16_t         pin_counts_[kMaxEntries]{};
    struct reserved_t { uint32_t off, bytes, va, va_bytes; };
    reserved_t       reserved_[kMaxReserved]{};
    uint32_t         reserved_count_{0};
    uint32_t         sector_erases_{0};
    uint32_t         page_programs_{0};
    uint32_t         commit_count_{0};
};

} // namespace agy
