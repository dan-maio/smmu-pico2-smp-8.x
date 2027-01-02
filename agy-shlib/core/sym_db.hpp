#pragma once
/**
 * @file sym_db.hpp
 * @brief Persistent SD-Card Exported Symbol Database (Mini-LSM: A/B Sorted Hash Index + Append Delta Log).
 *
 * Indexes ALL defined non-local ELF symbols (STB_GLOBAL & STB_WEAK; STT_FUNC,
 * STT_OBJECT, STT_NOTYPE, SHN_ABS, SHN_COMMON) from both shared libraries (*.lib)
 * and applications (*.elf) on FAT32 Partition 1 (ARM & RISC-V unified).
 *
 * On-SD files (plain 8.3 uppercase, 1 FAT32 root dir entry each, separated by ISA):
 *   - ARM (EM_ARM=40)     : SYMA_A.IDX / SYMA_B.IDX + SYMA.LOG
 *   - RISC-V (EM_RISCV=243): SYMR_A.IDX / SYMR_B.IDX + SYMR.LOG
 *
 * Power-cut safe without requiring FAT32 rename(); handles both firmware saves
 * and external PC card edits (mount-time (name, size, first_clus) sync + lazy
 * exact-CRC32 re-indexing on open).
 */

#include "loader/byte-source.hpp"
#include "flash_store.hpp"

#include <cstdint>
#include <string_view>

namespace agy::symdb {

inline constexpr uint32_t kIdxMagic      = 0x444D5953u; ///< "SYMD"
inline constexpr uint32_t kLogMagic      = 0x4C4D5953u; ///< "SYML"
inline constexpr uint16_t kDbVersion     = 1u;
inline constexpr uint32_t kMaxSymName    = 384u;
inline constexpr uint32_t kMaxModules    = 256u;
inline constexpr uint32_t kCoarsePivots  = 64u;
inline constexpr uint32_t kCompactBytes  = 48u * 1024u; ///< Auto-compact threshold (bytes)
inline constexpr uint32_t kCompactOps    = 8u;          ///< Auto-compact threshold (log ops)

inline constexpr const char* kArmBaseFileA   = "SYMA_A.IDX";
inline constexpr const char* kArmBaseFileB   = "SYMA_B.IDX";
inline constexpr const char* kArmLogFile     = "SYMA.LOG";
inline constexpr const char* kRiscvBaseFileA = "SYMR_A.IDX";
inline constexpr const char* kRiscvBaseFileB = "SYMR_B.IDX";
inline constexpr const char* kRiscvLogFile   = "SYMR.LOG";

inline constexpr const char* base_file_a(uint16_t machine) noexcept {
    return (machine == 243u /* EM_RISCV */) ? kRiscvBaseFileA : kArmBaseFileA;
}
inline constexpr const char* base_file_b(uint16_t machine) noexcept {
    return (machine == 243u /* EM_RISCV */) ? kRiscvBaseFileB : kArmBaseFileB;
}
inline constexpr const char* log_file_name(uint16_t machine) noexcept {
    return (machine == 243u /* EM_RISCV */) ? kRiscvLogFile : kArmLogFile;
}

/// File open mode flags (matching FAT32_O_* bits in fat32.h).
inline constexpr unsigned kOpenRead   = 0u;
inline constexpr unsigned kOpenWrite  = 1u;
inline constexpr unsigned kOpenCreate = 2u;
inline constexpr unsigned kOpenTrunc  = 4u;

enum class mod_kind : uint8_t {
    unknown = 0,
    lib     = 1, ///< *.lib shared library
    app     = 2, ///< *.elf application
};

/// 64-byte header of SYM{A|R}_A.IDX / SYM{A|R}_B.IDX.
struct db_header {
    uint32_t magic;          ///< kIdxMagic
    uint16_t version;        ///< kDbVersion
    uint16_t machine;        ///< Target ELF e_machine (EM_ARM=40 or EM_RISCV=243)
    uint32_t generation;     ///< Monotonic commit counter (higher valid copy wins)
    uint32_t next_module_id; ///< Monotonic module_id allocator
    uint32_t module_count;
    uint32_t sym_count;
    uint32_t posting_count;
    uint32_t modules_off;
    uint32_t index_off;
    uint32_t postings_off;
    uint32_t strings_off;
    uint32_t total_bytes;
    uint32_t body_crc32;     ///< IEEE CRC32 over [modules_off .. total_bytes)
    uint32_t reserved[2];
    uint32_t header_crc32;   ///< IEEE CRC32 over bytes [0 .. 60)
};
static_assert(sizeof(db_header) == 64, "db_header must be 64 bytes");

/// 84-byte module registry entry (Section 1).
struct db_module_rec {
    uint16_t module_id;      ///< 1..65535 (0 = invalid)
    uint16_t machine;        ///< EM_ARM (40) or EM_RISCV (243)
    uint8_t  kind;           ///< mod_kind::lib or mod_kind::app
    uint8_t  flags;          ///< bit 0 = active
    uint16_t reserved;
    uint32_t file_size;
    uint32_t first_clus;     ///< FAT32 start cluster (fast external-edit detector)
    uint32_t file_crc;       ///< IEEE CRC32 of entire ELF file
    char     name[kNameMax]; ///< NUL-terminated filename (64 bytes)
};
static_assert(sizeof(db_module_rec) == 84, "db_module_rec must be 84 bytes");

/// 20-byte sorted hash index entry (Section 2), sorted by (hash1, hash2, name_len).
struct db_sym_rec {
    uint32_t hash1;          ///< fnv1a_32(name)
    uint32_t hash2;          ///< hash2_32(name)
    uint32_t name_off;       ///< Byte offset inside Section 4 (String Pool)
    uint32_t posting_off;    ///< Element index inside Section 3 (Posting Lists)
    uint16_t name_len;       ///< Exact byte length (excluding NUL)
    uint16_t posting_count;  ///< Number of modules exporting this symbol
};
static_assert(sizeof(db_sym_rec) == 20, "db_sym_rec must be 20 bytes");

/// 4-byte posting entry (Section 3), pre-sorted by priority tier then module_id.
struct db_posting_rec {
    uint16_t module_id;      ///< References db_module_rec::module_id
    uint8_t  sym_type;       ///< ELF st_info & 0x0F (STT_FUNC, STT_OBJECT, ...)
    uint8_t  sym_bind;       ///< ELF st_info >> 4   (STB_GLOBAL, STB_WEAK, ...)
};
static_assert(sizeof(db_posting_rec) == 4, "db_posting_rec must be 4 bytes");

/// 32-byte header of SYM{A|R}.LOG.
struct log_header {
    uint32_t magic;          ///< kLogMagic
    uint16_t version;        ///< kDbVersion
    uint16_t machine;        ///< Target ELF e_machine (EM_ARM=40 or EM_RISCV=243)
    uint32_t base_gen;       ///< Active base generation this log applies to
    uint32_t reserved[5];
};
static_assert(sizeof(log_header) == 32, "log_header must be 32 bytes");

/// Storage abstraction connecting sym_db to FAT32 (RP2350/QEMU) or simulated SD (Host).
struct sym_db_io {
    bool    (*list_root)(void* ctx,
                         void (*cb)(const char* name, uint32_t size,
                                    uint32_t first_clus, void* u),
                         void* u) noexcept = nullptr;
    void*   (*open_rw)(void* ctx, const char* name, unsigned mode) noexcept = nullptr;
    int32_t (*read)(void* ctx, void* fh, uint32_t off, void* dst, uint32_t len) noexcept = nullptr;
    int32_t (*write)(void* ctx, void* fh, uint32_t off,
                     const void* src, uint32_t len) noexcept = nullptr;
    bool    (*sync)(void* ctx, void* fh) noexcept = nullptr;
    void    (*close)(void* ctx, void* fh) noexcept = nullptr;
    bool    (*remove)(void* ctx, const char* name) noexcept = nullptr;
    uint32_t (*file_size)(void* ctx, void* fh) noexcept = nullptr;
    bool    (*open_elf)(void* ctx, const char* name, loader::byte_source*& out_src,
                        uint32_t& out_size, uint32_t& out_crc, void*& out_tok) noexcept = nullptr;
    void    (*close_elf)(void* ctx, void* tok) noexcept = nullptr;
    void*   ctx{nullptr};
};

/// One provider hit returned by sym_db::find().
struct lookup_hit {
    char     module_name[kNameMax];
    uint16_t module_id;
    uint16_t machine;
    mod_kind kind;
    uint8_t  sym_type;
    uint8_t  sym_bind;
    uint32_t file_crc;
};

struct db_stats {
    uint16_t machine;         ///< Target ELF e_machine (40=ARM, 243=RISC-V)
    uint32_t base_gen;
    char     active_base;     ///< 'A', 'B', or '-'
    uint32_t module_count;
    uint32_t lib_count;
    uint32_t app_count;
    uint32_t base_symbols;
    uint32_t delta_bytes;
    uint32_t delta_ops;
    uint32_t lookups;
    uint32_t hits;
    uint32_t compactions;
};

/// Classify a filename as .lib, .elf, or ignored (non-module / DB file).
mod_kind classify_module_name(const char* name) noexcept;

/// Posting priority tier: LIB+GLOBAL(0) < LIB+WEAK(1) < APP+GLOBAL(2) < APP+WEAK(3).
inline constexpr uint8_t posting_tier(mod_kind kind, uint8_t bind) noexcept {
    const bool is_lib  = (kind == mod_kind::lib);
    const bool is_weak = (bind == 2u /* STB_WEAK */);
    if (is_lib && !is_weak) return 0u;
    if (is_lib && is_weak)  return 1u;
    if (!is_lib && !is_weak) return 2u;
    return 3u;
}

/**
 * @brief Persistent Mini-LSM Symbol Database on FAT32 microSD.
 */
class sym_db {
public:
    sym_db() = default;
    ~sym_db();

    sym_db(const sym_db&) = delete;
    sym_db& operator=(const sym_db&) = delete;

    /// Attach storage hooks for a specific architecture (EM_ARM=40 or EM_RISCV=243)
    /// and mount its existing A/B base + delta log (no full scan).
    bool init(const sym_db_io& io, uint16_t machine) noexcept;
    void shutdown() noexcept;
    bool ready() const noexcept { return ready_; }
    /// True while every library on the card is known to be in the database. False before the
    /// first sync_sd(), with more than kMaxModules files, or when something could not be written
    /// (card full) or read: then "not found" here proves nothing, and the loader searches the card.
    bool complete() const noexcept { return complete_; }
    /// The memory of the table of modules. It grows by one block when more files come on the card.
    uint32_t table_bytes() const noexcept { return mods_.bytes(); }
    uint16_t machine() const noexcept { return machine_; }
    const char* active_base_filename() const noexcept {
        return (active_base_ == 'A') ? base_file_a(machine_)
             : (active_base_ == 'B') ? base_file_b(machine_)
                                      : "(none)";
    }

    /// Mount-time / manual sync against FAT32 root.
    /// Compares (name, size, first_clus); if verify_crc is true, also checks full CRC32.
    bool sync_sd(bool verify_crc = false) noexcept;

    /// Firmware hook: called right after a .lib or .elf is written to the SD card.
    bool on_file_saved(const char* name) noexcept;

    /// Firmware hook: called right after a .lib or .elf is removed from the SD card.
    bool on_file_removed(const char* name) noexcept;

    /// The loader could not open a file that the database names: it is gone, or the card did not
    /// answer. It is not offered again, and the database is not complete until the next sync_sd().
    void on_file_unreadable(const char* name) noexcept;

    /// Lazy exact-CRC re-index when the loader opens a file whose CRC changed externally.
    bool reindex_open_file(const char* name, uint32_t first_clus,
                           loader::byte_source& src, uint32_t size, uint32_t crc) noexcept;

    /// Look up ALL providers of `sym_name`, sorted by priority tier then module_id.
    /// Pass machine == 0 to return hits across all architectures (e.g. `symdb find`).
    uint32_t find(uint16_t machine, std::string_view sym_name,
                  lookup_hit* out_hits, uint32_t max_hits) noexcept;

    /// Pick the first eligible provider (skipping `exclude_name` if non-null).
    /// When `libs_only` is true, skips APP modules.
    bool find_first(uint16_t machine, std::string_view sym_name,
                    const char* exclude_name, bool libs_only,
                    lookup_hit& out_hit) noexcept;

    /// Stream every live symbol and its priority-sorted posting list (base + delta).
    /// Returning false from `cb` stops iteration early (e.g. pager 'q').
    using dump_cb_t = bool (*)(std::string_view sym_name,
                               const lookup_hit* hits, uint32_t nhits,
                               void* user) noexcept;
    bool for_each_symbol(dump_cb_t cb, void* user) noexcept;

    /// Inspect live indexed modules (0 .. kMaxModules-1; returns false if slot empty/dead).
    bool module_at(uint32_t slot, db_module_rec& out) const noexcept;

    /// Query cached CRC of an indexed module (returns false if not in DB).
    bool module_crc(const char* name, uint32_t& out_crc) const noexcept;

    /// Compact SYM{A|R}.LOG into the alternate SYM{A|R}_{A|B}.IDX atomically.
    bool compact() noexcept;

    /// Discard existing DB files and rebuild cleanly from all .lib/.elf on SD card.
    bool rebuild() noexcept;

    /// Override compaction thresholds (primarily for testing).
    void set_compact_thresholds(uint32_t max_bytes, uint32_t max_ops) noexcept {
        compact_bytes_ = max_bytes;
        compact_ops_   = max_ops;
    }

    /// Force 16-bucket low-SRAM compaction path (primarily for testing).
    void set_force_bucketed(bool force) noexcept { force_bucketed_ = force; }

    db_stats stats() const noexcept;

private:
    static constexpr uint32_t kModChunk = 32u;

    struct mod_slot {
        db_module_rec rec;
        uint32_t      log_body_off; ///< Offset of REC_ADD_MODULE payload in SYM{A|R}.LOG (0 = in base)
        uint32_t      log_sym_cnt;  ///< Number of symbols in that log record
        bool          in_use;       ///< Slot occupied
        bool          in_log;       ///< True if module's symbols live in SYM{A|R}.LOG
        bool          dead;         ///< True if tombstoned in SYM{A|R}.LOG
    };

    /// The modules, in blocks of kModChunk that are allocated when they are needed. A slot never
    /// moves while the table lives; clear() gives all blocks back.
    class mod_table {
    public:
        mod_slot&       operator[](uint32_t i) noexcept { return chunk_[i / kModChunk] ? chunk_[i / kModChunk][i % kModChunk] : none_; }
        uint32_t        bytes() const noexcept {
            uint32_t n = 0u;
            for (const mod_slot* c : chunk_) n += c ? kModChunk * static_cast<uint32_t>(sizeof(mod_slot)) : 0u;
            return n;
        }
        const mod_slot& operator[](uint32_t i) const noexcept { return chunk_[i / kModChunk] ? chunk_[i / kModChunk][i % kModChunk] : none_; }
        mod_slot*       ensure(uint32_t i) noexcept; ///< The slot, with memory behind it; nullptr without memory.
        void            clear() noexcept;
    private:
        static mod_slot none_; ///< Read for a block that is not there: never in use, never written.
        mod_slot*       chunk_[kMaxModules / kModChunk]{};
    };

    struct pivot_key {
        uint32_t hash1;
        uint32_t hash2;
        uint32_t idx;
        uint16_t name_len;
        uint16_t pad;
    };

    const char* active_base_name() const noexcept {
        return (active_base_ == 'A') ? base_file_a(machine_) : base_file_b(machine_);
    }
    const char* inactive_base_name() const noexcept {
        return (active_base_ == 'A') ? base_file_b(machine_) : base_file_a(machine_);
    }
    const char* log_name() const noexcept { return log_file_name(machine_); }

    bool        validate_base_file(const char* fname, db_header& out_hdr) noexcept;
    void        forget() noexcept;
    void        wipe() noexcept;
    bool        load_base() noexcept;
    bool        load_coarse_pivots(void* fh) noexcept;
    bool        load_log() noexcept;
    bool        ensure_log_header(void*& out_fh) noexcept;
    bool        reset_log() noexcept;
    mod_slot*   find_mod_by_name(const char* name) noexcept;
    const mod_slot* find_mod_by_name(const char* name) const noexcept;
    mod_slot*   find_mod_by_id(uint16_t id) noexcept;
    const mod_slot* find_mod_by_id(uint16_t id) const noexcept;
    mod_slot*   alloc_mod_slot() noexcept;

    bool        append_del_record(uint16_t module_id) noexcept;
    bool        append_add_record(const db_module_rec& mod, loader::byte_source& src,
                                  uint32_t& out_body_off, uint32_t& out_sym_cnt,
                                  bool do_sync = true) noexcept;
    bool        index_file_internal(const char* name, uint32_t first_clus,
                                    loader::byte_source& src, uint32_t size,
                                    uint32_t crc, bool allow_compact) noexcept;
    bool        maybe_auto_compact() noexcept;

    bool        lookup_base(uint16_t machine, std::string_view sym_name,
                            uint32_t h1, uint32_t h2,
                            lookup_hit* hits, uint32_t& nhits, uint32_t max_hits) noexcept;
    bool        lookup_log(uint16_t machine, std::string_view sym_name,
                           uint32_t h1, uint32_t h2,
                           lookup_hit* hits, uint32_t& nhits, uint32_t max_hits) noexcept;

    bool        compact_single_pass(const char* dst_name, uint32_t new_gen) noexcept;
    bool        compact_bucketed(const char* dst_name, uint32_t new_gen) noexcept;

    sym_db_io   io_{};
    uint16_t    machine_{40u};
    bool        ready_{false};
    char        active_base_{'-'};
    db_header   base_hdr_{};
    uint32_t    next_mod_id_{1u};
    uint32_t    log_end_{0u};
    uint32_t    delta_ops_{0u};
    uint32_t    compact_bytes_{kCompactBytes};
    uint32_t    compact_ops_{kCompactOps};
    bool        force_bucketed_{false};
    bool        log_had_torn_tail_{false};
    bool        complete_{false};

    mod_table   mods_;
    pivot_key   pivots_[kCoarsePivots]{};
    uint32_t    pivot_count_{0u};

    uint32_t    lookups_{0u};
    uint32_t    hits_{0u};
    uint32_t    compactions_{0u};
};

} // namespace agy::symdb
