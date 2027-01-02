#include "sym_db.hpp"
#include "mem_mgr.hpp"
#include "sd_fat_cache.hpp"

#include <cstdio>
#include <cstring>

namespace agy::symdb {

namespace {

constexpr uint16_t kEtRel        = 1u;
constexpr uint16_t kMachineArm   = 40u;
constexpr uint16_t kMachineRiscv = 243u;
constexpr uint32_t kShtSymtab    = 2u;
constexpr uint16_t kShnUndef     = 0u;
constexpr uint8_t  kStbLocal     = 0u;
constexpr uint32_t kElfSymSize   = 16u;

constexpr uint8_t kRecDelModule  = 1u;
constexpr uint8_t kRecAddModule  = 2u;

struct log_rec_hdr {
    uint8_t  type;
    uint8_t  pad[3];
    uint32_t body_len;
};
static_assert(sizeof(log_rec_hdr) == 8);

struct log_sym_hdr {
    uint32_t hash1;
    uint32_t hash2;
    uint16_t name_len;
    uint8_t  sym_type;
    uint8_t  sym_bind;
};
static_assert(sizeof(log_sym_hdr) == 12);

inline uint16_t rd16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (uint16_t(p[1]) << 8));
}

inline uint32_t rd32_le(const uint8_t* p) noexcept {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline char to_lower_ascii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool name_eq_ci(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (to_lower_ascii(*a) != to_lower_ascii(*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool ends_with_ci(const char* s, const char* suf) noexcept {
    const size_t ns = std::strlen(s), nf = std::strlen(suf);
    if (ns <= nf) return false;
    for (size_t i = 0u; i < nf; ++i) {
        if (to_lower_ascii(s[ns - nf + i]) != to_lower_ascii(suf[i])) return false;
    }
    return true;
}

int key_cmp(uint32_t ah1, uint32_t ah2, uint16_t alen,
            uint32_t bh1, uint32_t bh2, uint16_t blen) noexcept {
    if (ah1 != bh1) return (ah1 < bh1) ? -1 : 1;
    if (ah2 != bh2) return (ah2 < bh2) ? -1 : 1;
    if (alen != blen) return (alen < blen) ? -1 : 1;
    return 0;
}

bool src_read(loader::byte_source& s, uint32_t off, void* dst, uint32_t len) noexcept {
    if (len == 0u) return true;
    auto r = s.read_at(off, std::span<std::byte>(static_cast<std::byte*>(dst), len));
    return static_cast<bool>(r);
}

bool read_exact(const sym_db_io& io, void* fh, uint32_t off, void* dst, uint32_t len) noexcept {
    if (len == 0u) return true;
    auto* p = static_cast<uint8_t*>(dst);
    uint32_t done = 0u;
    while (done < len) {
        const int32_t rc = io.read(io.ctx, fh, off + done, p + done, len - done);
        if (rc <= 0) return false;
        done += static_cast<uint32_t>(rc);
    }
    return true;
}

bool write_exact(const sym_db_io& io, void* fh, uint32_t off, const void* src, uint32_t len) noexcept {
    if (len == 0u) return true;
    const auto* p = static_cast<const uint8_t*>(src);
    uint32_t done = 0u;
    while (done < len) {
        const int32_t rc = io.write(io.ctx, fh, off + done, p + done, len - done);
        if (rc <= 0) return false;
        done += static_cast<uint32_t>(rc);
    }
    return true;
}

/// 512-byte buffered sequential writer with optional streaming CRC32 (avoids tiny SD writes).
struct buf_writer {
    const sym_db_io& io;
    void*            fh;
    uint32_t         pos;
    uint32_t         crc;
    bool             do_crc;
    uint32_t         fill;
    uint8_t          buf[512];

    buf_writer(const sym_db_io& io_, void* fh_, uint32_t start_pos, bool with_crc) noexcept
        : io(io_), fh(fh_), pos(start_pos), crc(0u), do_crc(with_crc), fill(0u) {}

    bool write(const void* data, uint32_t len) noexcept {
        const auto* p = static_cast<const uint8_t*>(data);
        if (do_crc && len > 0u) crc = crc32_ieee(p, len, crc);
        while (len > 0u) {
            uint32_t take = static_cast<uint32_t>(sizeof(buf)) - fill;
            if (take > len) take = len;
            std::memcpy(buf + fill, p, take);
            fill += take;
            p    += take;
            len  -= take;
            if (fill == sizeof(buf)) {
                if (!write_exact(io, fh, pos, buf, fill)) return false;
                pos += fill;
                fill = 0u;
            }
        }
        return true;
    }

    bool flush() noexcept {
        if (fill == 0u) return true;
        if (!write_exact(io, fh, pos, buf, fill)) return false;
        pos += fill;
        fill = 0u;
        return true;
    }

    uint32_t tell() const noexcept { return pos + fill; }
};

/// Buffered sequential reader backed by a caller-supplied window (eliminates tiny SD reads).
struct buf_reader {
    const sym_db_io& io;
    void*            fh;
    uint8_t*         buf;
    uint32_t         cap;
    uint32_t         win_off;
    uint32_t         win_len;

    buf_reader(const sym_db_io& io_, void* fh_, uint8_t* b, uint32_t c) noexcept
        : io(io_), fh(fh_), buf(b), cap(c), win_off(0u), win_len(0u) {}

    bool read(uint32_t off, void* dst, uint32_t len) noexcept {
        if (len == 0u) return true;
        if (!buf || cap == 0u) return read_exact(io, fh, off, dst, len);
        auto* out = static_cast<uint8_t*>(dst);
        while (len > 0u) {
            if (off >= win_off && off < win_off + win_len) {
                const uint32_t avail = (win_off + win_len) - off;
                const uint32_t take  = (len < avail) ? len : avail;
                std::memcpy(out, buf + (off - win_off), take);
                out += take;
                off += take;
                len -= take;
                continue;
            }
            if (len >= cap) {
                return read_exact(io, fh, off, out, len);
            }
            const int32_t got = io.read(io.ctx, fh, off, buf, cap);
            if (got <= 0) return false;
            win_off = off;
            win_len = static_cast<uint32_t>(got);
        }
        return true;
    }
};

/// Parse ELF32 ET_REL header and locate .symtab & .strtab.
struct elf_sym_loc {
    uint16_t machine{0};
    uint32_t sym_off{0}, sym_sz{0}, sym_stride{kElfSymSize};
    uint32_t str_off{0}, str_sz{0};
};

bool locate_elf_symtab(loader::byte_source& src, elf_sym_loc& out) noexcept {
    out = elf_sym_loc{};
    if (src.size() < 52u) return false;
    uint8_t eh[52];
    if (!src_read(src, 0u, eh, 52u)) return false;
    if (eh[0] != 0x7Fu || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F') return false;
    if (eh[4] != 1u /* ELFCLASS32 */ || eh[5] != 1u /* ELFDATA2LSB */) return false;
    const uint16_t type    = rd16_le(eh + 16);
    const uint16_t machine = rd16_le(eh + 18);
    if (type != kEtRel) return false;
    if (machine != kMachineArm && machine != kMachineRiscv) return false;

    const uint32_t shoff     = rd32_le(eh + 32);
    const uint16_t shentsize = rd16_le(eh + 46);
    const uint16_t shnum     = rd16_le(eh + 48);
    if (shnum == 0u || shentsize < 40u) return false;
    if (uint64_t(shoff) + uint64_t(shnum) * shentsize > src.size()) return false;

    uint16_t str_idx = 0xFFFFu;
    bool     found   = false;
    for (uint16_t i = 0u; i < shnum; ++i) {
        uint8_t sh[40];
        if (!src_read(src, shoff + uint32_t(i) * shentsize, sh, 40u)) return false;
        if (rd32_le(sh + 4) == kShtSymtab) {
            out.sym_off    = rd32_le(sh + 16);
            out.sym_sz     = rd32_le(sh + 20);
            const uint32_t link = rd32_le(sh + 24);
            const uint32_t esz  = rd32_le(sh + 36);
            out.sym_stride = (esz >= kElfSymSize) ? esz : kElfSymSize;
            if (link >= shnum) return false;
            str_idx = static_cast<uint16_t>(link);
            found   = true;
            break;
        }
    }
    if (!found) return false;

    uint8_t str_sh[40];
    if (!src_read(src, shoff + uint32_t(str_idx) * shentsize, str_sh, 40u)) return false;
    out.str_off = rd32_le(str_sh + 16);
    out.str_sz  = rd32_le(str_sh + 20);
    if (uint64_t(out.sym_off) + out.sym_sz > src.size()) return false;
    if (uint64_t(out.str_off) + out.str_sz > src.size()) return false;
    out.machine = machine;
    return true;
}

bool read_elf_name(loader::byte_source& src, const elf_sym_loc& loc, uint32_t no,
                   char* buf, uint32_t cap, std::string_view& out) noexcept {
    if (no == 0u || no >= loc.str_sz || cap == 0u) return false;
    uint32_t take = loc.str_sz - no;
    if (take > cap) take = cap;
    if (!src_read(src, loc.str_off + no, buf, take)) return false;
    for (uint32_t i = 0u; i < take; ++i) {
        if (buf[i] == '\0') {
            if (i == 0u) return false;
            out = std::string_view(buf, i);
            return true;
        }
    }
    return false;
}

/// Sort lookup_hit array in-place by (posting_tier, module_id), deduplicating by module_id.
void finalize_hits(lookup_hit* hits, uint32_t& nhits) noexcept {
    if (nhits < 2u) return;
    // Insertion sort (nhits is small: typically 1..16).
    for (uint32_t i = 1u; i < nhits; ++i) {
        const lookup_hit cur = hits[i];
        const uint8_t    ct  = posting_tier(cur.kind, cur.sym_bind);
        uint32_t         j   = i;
        while (j > 0u) {
            const uint8_t pt = posting_tier(hits[j - 1u].kind, hits[j - 1u].sym_bind);
            if (pt < ct || (pt == ct && hits[j - 1u].module_id <= cur.module_id)) break;
            hits[j] = hits[j - 1u];
            --j;
        }
        hits[j] = cur;
    }
    // Deduplicate identical module_id (keeping lowest tier / first seen).
    uint32_t out = 0u;
    for (uint32_t i = 0u; i < nhits; ++i) {
        bool dup = false;
        for (uint32_t k = 0u; k < out; ++k) {
            if (hits[k].module_id == hits[i].module_id) {
                dup = true;
                break;
            }
        }
        if (!dup) hits[out++] = hits[i];
    }
    nhits = out;
}

/// Compact raw entry used during compaction (20 bytes, strings stay on disk).
struct raw_entry {
    uint32_t hash1;
    uint32_t hash2;
    uint32_t src_off;   ///< Byte offset of name in old base file OR in SYM{A|R}.LOG
    uint16_t name_len;
    uint16_t module_id;
    uint8_t  sym_type;
    uint8_t  sym_bind;
    uint8_t  from_log;  ///< 0 = old base file, 1 = SYM{A|R}.LOG
    uint8_t  tier;      ///< posting_tier(kind, sym_bind)
};
static_assert(sizeof(raw_entry) == 20);

/// Iterative heapsort over raw_entry array (zero recursion, O(N log N)).
template <typename LessFn>
void sort_raw_entries(raw_entry* arr, uint32_t n, LessFn&& less) noexcept {
    if (n < 2u) return;
    auto sift = [&](uint32_t root, uint32_t end) {
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < end && less(arr[child], arr[child + 1u])) ++child;
            if (!less(arr[root], arr[child])) break;
            const raw_entry tmp = arr[root];
            arr[root]           = arr[child];
            arr[child]          = tmp;
            root                = child;
        }
    };
    for (uint32_t i = n / 2u; i > 0u;) {
        --i;
        sift(i, n);
    }
    for (uint32_t end = n; end > 1u;) {
        --end;
        const raw_entry tmp = arr[0];
        arr[0]              = arr[end];
        arr[end]            = tmp;
        sift(0u, end);
    }
}

/// Compute streaming IEEE CRC32 over [start .. end) of an open file.
bool file_crc32_range(const sym_db_io& io, void* fh, uint32_t start, uint32_t end,
                      uint32_t& out_crc) noexcept {
    uint8_t  buf[512];
    uint32_t crc = 0u;
    uint32_t pos = start;
    while (pos < end) {
        uint32_t take = end - pos;
        if (take > sizeof(buf)) take = sizeof(buf);
        if (!read_exact(io, fh, pos, buf, take)) return false;
        crc = crc32_ieee(buf, take, crc);
        pos += take;
    }
    out_crc = crc;
    return true;
}

} // namespace

mod_kind classify_module_name(const char* name) noexcept {
    if (!name || !name[0]) return mod_kind::unknown;
    if (name_eq_ci(name, kArmBaseFileA) || name_eq_ci(name, kArmBaseFileB) ||
        name_eq_ci(name, kArmLogFile) || name_eq_ci(name, kRiscvBaseFileA) ||
        name_eq_ci(name, kRiscvBaseFileB) || name_eq_ci(name, kRiscvLogFile)) {
        return mod_kind::unknown;
    }
    if (ends_with_ci(name, ".lib")) return mod_kind::lib;
    if (ends_with_ci(name, ".elf")) return mod_kind::app;
    return mod_kind::unknown;
}

/// Fast filename hint to skip opposite-architecture modules without opening them over SPI.
static bool is_other_arch_name(const char* name, uint16_t want_machine) noexcept {
    if (!name) return false;
    if (want_machine == kMachineArm) {
        return ends_with_ci(name, "-riscv.lib") || ends_with_ci(name, "-riscv.elf");
    }
    if (want_machine == kMachineRiscv) {
        return ends_with_ci(name, "-arm.lib") || ends_with_ci(name, "-arm.elf");
    }
    return false;
}

sym_db::~sym_db() { shutdown(); }

sym_db::mod_slot sym_db::mod_table::none_{};

sym_db::mod_slot* sym_db::mod_table::ensure(uint32_t i) noexcept {
    mod_slot*& c = chunk_[i / kModChunk];
    if (!c) {
        c = static_cast<mod_slot*>(global_mem().alloc(kModChunk * sizeof(mod_slot), alignof(mod_slot), mem_tier::any));
        if (!c) return nullptr;
        std::memset(static_cast<void*>(c), 0, kModChunk * sizeof(mod_slot));
    }
    return &c[i % kModChunk];
}

void sym_db::mod_table::clear() noexcept {
    for (auto& c : chunk_) {
        if (c) global_mem().free(c);
        c = nullptr;
    }
}

void sym_db::shutdown() noexcept {
    forget();
    ready_ = false;
}

/// Empties everything that is known about the card.
void sym_db::forget() noexcept {
    mods_.clear();
    complete_          = false;
    active_base_       = '-';
    base_hdr_          = db_header{};
    next_mod_id_       = 1u;
    log_end_           = 0u;
    delta_ops_         = 0u;
    pivot_count_       = 0u;
    log_had_torn_tail_ = false;
}

bool sym_db::init(const sym_db_io& io, uint16_t machine) noexcept {
    shutdown();
    if (!io.open_rw || !io.read || !io.write || !io.close || !io.open_elf) return false;
    if (machine != kMachineArm && machine != kMachineRiscv) return false;
    io_      = io;
    machine_ = machine;

    ready_ = true;
    (void)load_base();
    (void)load_log();

    // If a previous power cut left a torn trailing record in SYM{A|R}.LOG, compact cleanly now
    // so subsequent appends start from a pristine log file.
    if (log_had_torn_tail_) {
        (void)compact();
    }
    return true;
}

bool sym_db::validate_base_file(const char* fname, db_header& out_hdr) noexcept {
    void* fh = io_.open_rw(io_.ctx, fname, kOpenRead);
    if (!fh) return false;

    bool ok = false;
    db_header hdr{};
    if (read_exact(io_, fh, 0u, &hdr, sizeof(hdr))) {
        const uint32_t hcrc = crc32_ieee(&hdr, sizeof(hdr) - sizeof(uint32_t));
        const uint32_t fsz  = io_.file_size ? io_.file_size(io_.ctx, fh) : hdr.total_bytes;
        if (hdr.magic == kIdxMagic && hdr.version == kDbVersion &&
            hdr.machine == machine_ &&
            hdr.header_crc32 == hcrc && hdr.total_bytes >= sizeof(db_header) &&
            hdr.total_bytes <= fsz && hdr.modules_off == sizeof(db_header) &&
            hdr.module_count <= kMaxModules &&
            hdr.index_off <= hdr.postings_off && hdr.postings_off <= hdr.strings_off &&
            hdr.strings_off <= hdr.total_bytes) {
            uint32_t bcrc = 0u;
            if (file_crc32_range(io_, fh, hdr.modules_off, hdr.total_bytes, bcrc) &&
                bcrc == hdr.body_crc32) {
                out_hdr = hdr;
                ok      = true;
            }
        }
    }
    io_.close(io_.ctx, fh);
    return ok;
}

bool sym_db::load_coarse_pivots(void* fh) noexcept {
    pivot_count_ = 0u;
    if (base_hdr_.sym_count == 0u) return true;
    const uint32_t np = (base_hdr_.sym_count < kCoarsePivots) ? base_hdr_.sym_count : kCoarsePivots;
    for (uint32_t i = 0u; i < np; ++i) {
        const uint32_t idx = (i * base_hdr_.sym_count) / np;
        db_sym_rec rec{};
        if (!read_exact(io_, fh, base_hdr_.index_off + idx * sizeof(db_sym_rec),
                        &rec, sizeof(rec))) {
            pivot_count_ = 0u;
            return false;
        }
        pivots_[i] = pivot_key{rec.hash1, rec.hash2, idx, rec.name_len, 0u};
    }
    pivot_count_ = np;
    return true;
}

bool sym_db::load_base() noexcept {
    mods_.clear();
    active_base_ = '-';
    base_hdr_    = db_header{};
    next_mod_id_ = 1u;
    pivot_count_ = 0u;

    db_header ha{}, hb{};
    const bool ok_a = validate_base_file(base_file_a(machine_), ha);
    const bool ok_b = validate_base_file(base_file_b(machine_), hb);
    if (!ok_a && !ok_b) return false;

    if (ok_a && (!ok_b || ha.generation >= hb.generation)) {
        active_base_ = 'A';
        base_hdr_    = ha;
    } else {
        active_base_ = 'B';
        base_hdr_    = hb;
    }
    next_mod_id_ = base_hdr_.next_module_id ? base_hdr_.next_module_id : 1u;

    void* fh = io_.open_rw(io_.ctx, active_base_name(), kOpenRead);
    if (!fh) {
        active_base_ = '-';
        base_hdr_    = db_header{};
        return false;
    }

    for (uint32_t i = 0u; i < base_hdr_.module_count && i < kMaxModules; ++i) {
        db_module_rec m{};
        mod_slot* slot = mods_.ensure(i);
        if (!slot || !read_exact(io_, fh, base_hdr_.modules_off + i * sizeof(m), &m, sizeof(m))) {
            complete_ = false;
            break;
        }
        slot->rec    = m;
        slot->in_use = true;
        slot->in_log = false;
        slot->dead   = ((m.flags & 1u) == 0u);
        if (m.module_id >= next_mod_id_) next_mod_id_ = uint32_t(m.module_id) + 1u;
    }
    (void)load_coarse_pivots(fh);
    io_.close(io_.ctx, fh);
    return true;
}

bool sym_db::load_log() noexcept {
    log_end_           = 0u;
    delta_ops_         = 0u;
    log_had_torn_tail_ = false;

    void* fh = io_.open_rw(io_.ctx, log_name(), kOpenRead);
    if (!fh) return true;

    const uint32_t fsz = io_.file_size ? io_.file_size(io_.ctx, fh) : 0u;
    log_header lh{};
    if (fsz < sizeof(lh) || !read_exact(io_, fh, 0u, &lh, sizeof(lh)) ||
        lh.magic != kLogMagic || lh.version != kDbVersion ||
        lh.machine != machine_ ||
        lh.base_gen != base_hdr_.generation) {
        // Stale log belonging to an older base generation (e.g., power cut after A/B base
        // committed but before log reset) — safely ignore and mark for reset.
        io_.close(io_.ctx, fh);
        return true;
    }

    uint32_t pos = sizeof(lh);
    while (pos + sizeof(log_rec_hdr) <= fsz) {
        log_rec_hdr rh{};
        if (!read_exact(io_, fh, pos, &rh, sizeof(rh))) {
            log_had_torn_tail_ = true;
            break;
        }
        if (rh.type != kRecDelModule && rh.type != kRecAddModule) {
            log_had_torn_tail_ = true;
            break;
        }
        if (rh.body_len > fsz - pos - sizeof(rh) - sizeof(uint32_t)) {
            log_had_torn_tail_ = true;
            break;
        }
        const uint32_t body_off = pos + sizeof(rh);
        const uint32_t crc_off  = body_off + rh.body_len;
        uint32_t stored_crc = 0u;
        if (!read_exact(io_, fh, crc_off, &stored_crc, sizeof(stored_crc))) {
            log_had_torn_tail_ = true;
            break;
        }
        // Compute CRC over [pos .. crc_off).
        uint32_t calc_crc = 0u;
        if (!file_crc32_range(io_, fh, pos, crc_off, calc_crc) || calc_crc != stored_crc) {
            log_had_torn_tail_ = true;
            break;
        }

        if (rh.type == kRecDelModule && rh.body_len == 4u) {
            uint16_t mid[2]{};
            if (!read_exact(io_, fh, body_off, mid, 4u)) break;
            if (mod_slot* s = find_mod_by_id(mid[0])) s->dead = true;
            ++delta_ops_;
        } else if (rh.type == kRecAddModule && rh.body_len >= sizeof(db_module_rec) + 4u) {
            db_module_rec m{};
            uint32_t sym_cnt = 0u;
            if (!read_exact(io_, fh, body_off, &m, sizeof(m)) ||
                !read_exact(io_, fh, body_off + sizeof(m), &sym_cnt, sizeof(sym_cnt))) {
                log_had_torn_tail_ = true;
                break;
            }
            if (mod_slot* old = find_mod_by_name(m.name)) {
                old->dead = true;
            }
            mod_slot* slot = alloc_mod_slot();
            if (slot) {
                *slot              = mod_slot{};
                slot->rec          = m;
                slot->log_body_off = body_off + sizeof(m) + sizeof(sym_cnt);
                slot->log_sym_cnt  = sym_cnt;
                slot->in_use       = true;
                slot->in_log       = true;
                slot->dead         = false;
                if (m.module_id >= next_mod_id_) next_mod_id_ = uint32_t(m.module_id) + 1u;
            } else {
                complete_ = false;
            }
            ++delta_ops_;
        } else {
            log_had_torn_tail_ = true;
            break;
        }
        pos = crc_off + sizeof(uint32_t);
    }

    if (pos < fsz) log_had_torn_tail_ = true;
    log_end_ = pos;
    io_.close(io_.ctx, fh);
    return true;
}

bool sym_db::ensure_log_header(void*& out_fh) noexcept {
    out_fh = nullptr;
    if (log_end_ >= sizeof(log_header)) {
        out_fh = io_.open_rw(io_.ctx, log_name(), kOpenWrite | kOpenCreate);
        return out_fh != nullptr;
    }
    out_fh = io_.open_rw(io_.ctx, log_name(), kOpenWrite | kOpenCreate | kOpenTrunc);
    if (!out_fh) return false;
    log_header lh{};
    lh.magic    = kLogMagic;
    lh.version  = kDbVersion;
    lh.machine  = machine_;
    lh.base_gen = base_hdr_.generation;
    if (!write_exact(io_, out_fh, 0u, &lh, sizeof(lh))) {
        io_.close(io_.ctx, out_fh);
        out_fh = nullptr;
        return false;
    }
    log_end_   = sizeof(lh);
    delta_ops_ = 0u;
    return true;
}

bool sym_db::reset_log() noexcept {
    void* fh = io_.open_rw(io_.ctx, log_name(), kOpenWrite | kOpenCreate | kOpenTrunc);
    if (!fh) return false;
    log_header lh{};
    lh.magic    = kLogMagic;
    lh.version  = kDbVersion;
    lh.machine  = machine_;
    lh.base_gen = base_hdr_.generation;
    const bool ok = write_exact(io_, fh, 0u, &lh, sizeof(lh)) &&
                    (!io_.sync || io_.sync(io_.ctx, fh));
    io_.close(io_.ctx, fh);
    if (ok) {
        log_end_           = sizeof(lh);
        delta_ops_         = 0u;
        log_had_torn_tail_ = false;
    }
    return ok;
}

sym_db::mod_slot* sym_db::find_mod_by_name(const char* name) noexcept {
    if (!name) return nullptr;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use && !mods_[i].dead && name_eq_ci(mods_[i].rec.name, name)) {
            return &mods_[i];
        }
    }
    return nullptr;
}

const sym_db::mod_slot* sym_db::find_mod_by_name(const char* name) const noexcept {
    if (!name) return nullptr;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use && !mods_[i].dead && name_eq_ci(mods_[i].rec.name, name)) {
            return &mods_[i];
        }
    }
    return nullptr;
}

sym_db::mod_slot* sym_db::find_mod_by_id(uint16_t id) noexcept {
    if (id == 0u) return nullptr;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use && mods_[i].rec.module_id == id) return &mods_[i];
    }
    return nullptr;
}

const sym_db::mod_slot* sym_db::find_mod_by_id(uint16_t id) const noexcept {
    if (id == 0u) return nullptr;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use && mods_[i].rec.module_id == id) return &mods_[i];
    }
    return nullptr;
}

sym_db::mod_slot* sym_db::alloc_mod_slot() noexcept {
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use) continue;
        if (mod_slot* s = mods_.ensure(i)) return s;
        break; // No memory for one more block: a slot that is no longer used will do.
    }
    // Reuse a dead log-only slot (base dead slots stay until compact() so lookups filter their IDs).
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].dead && mods_[i].in_log) return &mods_[i];
    }
    return nullptr;
}

bool sym_db::append_del_record(uint16_t module_id) noexcept {
    void* fh = nullptr;
    if (!ensure_log_header(fh)) return false;

    uint8_t rec[sizeof(log_rec_hdr) + 4u + sizeof(uint32_t)]{};
    log_rec_hdr rh{kRecDelModule, {0, 0, 0}, 4u};
    uint16_t body[2]{module_id, 0u};
    std::memcpy(rec, &rh, sizeof(rh));
    std::memcpy(rec + sizeof(rh), body, sizeof(body));
    const uint32_t crc = crc32_ieee(rec, sizeof(rh) + sizeof(body));
    std::memcpy(rec + sizeof(rh) + sizeof(body), &crc, sizeof(crc));

    const bool ok = write_exact(io_, fh, log_end_, rec, sizeof(rec)) &&
                    (!io_.sync || io_.sync(io_.ctx, fh));
    io_.close(io_.ctx, fh);
    if (ok) {
        log_end_ += sizeof(rec);
        ++delta_ops_;
    }
    return ok;
}

bool sym_db::append_add_record(const db_module_rec& mod, loader::byte_source& src,
                               uint32_t& out_body_off, uint32_t& out_sym_cnt,
                               bool do_sync) noexcept {
    out_body_off = 0u;
    out_sym_cnt  = 0u;

    elf_sym_loc loc{};
    if (!locate_elf_symtab(src, loc)) return false;
    // Enforce strict per-architecture isolation: ignore binaries compiled for another ISA!
    if (loc.machine != machine_) return true;

    char* nb = static_cast<char*>(global_mem().alloc(kMaxSymName, 4u, mem_tier::any));
    if (!nb) return false;
    auto free_nb = [&]() { global_mem().free(nb); };

    const uint32_t nsyms = loc.sym_sz / loc.sym_stride;

    // Pass 1: measure exact payload length and symbol count.
    uint32_t sym_cnt    = 0u;
    uint32_t syms_bytes = 0u;
    for (uint32_t i = 1u; i < nsyms; ++i) {
        uint8_t se[kElfSymSize];
        if (!src_read(src, loc.sym_off + i * loc.sym_stride, se, kElfSymSize)) {
            free_nb();
            return false;
        }
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        if (bind == kStbLocal || shndx == kShnUndef || no == 0u) continue;
        std::string_view nm;
        if (!read_elf_name(src, loc, no, nb, kMaxSymName, nm)) continue;
        ++sym_cnt;
        syms_bytes += static_cast<uint32_t>(sizeof(log_sym_hdr) + nm.size());
    }

    void* fh = nullptr;
    if (!ensure_log_header(fh)) {
        free_nb();
        return false;
    }

    const uint32_t start_pos = log_end_;
    const uint32_t body_len  = static_cast<uint32_t>(sizeof(db_module_rec) + sizeof(uint32_t) + syms_bytes);
    log_rec_hdr rh{kRecAddModule, {0, 0, 0}, body_len};

    buf_writer bw(io_, fh, start_pos, true);
    bool ok = bw.write(&rh, sizeof(rh)) && bw.write(&mod, sizeof(mod)) && bw.write(&sym_cnt, sizeof(sym_cnt));
    const uint32_t syms_start = bw.tell();

    // Pass 2: stream all non-local exported symbols directly into SYM*.LOG via 512 B buffer.
    for (uint32_t i = 1u; ok && i < nsyms; ++i) {
        uint8_t se[kElfSymSize];
        if (!src_read(src, loc.sym_off + i * loc.sym_stride, se, kElfSymSize)) {
            ok = false;
            break;
        }
        const uint8_t  bind  = se[12] >> 4;
        const uint8_t  stype = se[12] & 0x0Fu;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        if (bind == kStbLocal || shndx == kShnUndef || no == 0u) continue;
        std::string_view nm;
        if (!read_elf_name(src, loc, no, nb, kMaxSymName, nm)) continue;

        log_sym_hdr sh{};
        sh.hash1    = fnv1a_32(nm.data(), nm.size());
        sh.hash2    = hash2_32(nm.data(), nm.size());
        sh.name_len = static_cast<uint16_t>(nm.size());
        sh.sym_type = stype;
        sh.sym_bind = bind;
        ok = bw.write(&sh, sizeof(sh)) && bw.write(nm.data(), static_cast<uint32_t>(nm.size()));
    }

    const uint32_t crc = bw.crc;
    if (ok) {
        bw.do_crc = false;
        ok = bw.write(&crc, sizeof(crc)) && bw.flush() &&
             (!do_sync || !io_.sync || io_.sync(io_.ctx, fh));
    }
    const uint32_t end_pos = bw.tell();

    io_.close(io_.ctx, fh);
    free_nb();

    if (!ok) return false;
    log_end_     = end_pos;
    ++delta_ops_;
    out_body_off = syms_start;
    out_sym_cnt  = sym_cnt;
    return true;
}

bool sym_db::maybe_auto_compact() noexcept {
    if (delta_ops_ == 0u) return true;
    const uint32_t log_payload = (log_end_ > sizeof(log_header)) ? (log_end_ - sizeof(log_header)) : 0u;
    if (log_payload >= compact_bytes_ || delta_ops_ >= compact_ops_) {
        return compact();
    }
    return true;
}

bool sym_db::index_file_internal(const char* name, uint32_t first_clus,
                                 loader::byte_source& src, uint32_t size,
                                 uint32_t crc, bool allow_compact) noexcept {
    if (!ready_ || !name || std::strlen(name) >= kNameMax) return false;
    const mod_kind kind = classify_module_name(name);
    if (kind == mod_kind::unknown) return true;

    // Until the new record is on the card, the database does not know all of this file.
    const bool was_complete = complete_;
    complete_               = false;

    elf_sym_loc loc{};
    if (!locate_elf_symtab(src, loc)) {
        // A file that can be read but is no module has no symbols: nothing is missing.
        uint32_t word = 0u;
        complete_     = was_complete && src_read(src, 0u, &word, sizeof(word));
        return false;
    }
    // Enforce strict per-architecture isolation: ignore binaries compiled for another ISA!
    if (loc.machine != machine_) {
        complete_ = was_complete;
        return true;
    }
    if (next_mod_id_ >= 65535u) return false; // No number left: the next sync_sd() starts again from 1.

    // Tombstone any existing active entry for this filename first. Its symbols are those of
    // the old file: it goes from the memory also when the card takes no more records.
    if (mod_slot* old = find_mod_by_name(name)) {
        old->dead = true;
        if (!append_del_record(old->rec.module_id)) return false;
    }

    // Ensure a free module slot (compact first if dead base slots filled the table).
    mod_slot* slot = alloc_mod_slot();
    if (!slot) {
        if (!compact()) return false;
        slot = alloc_mod_slot();
        if (!slot) return false;
    }

    db_module_rec m{};
    m.module_id  = static_cast<uint16_t>(next_mod_id_++);
    m.machine    = loc.machine;
    m.kind       = static_cast<uint8_t>(kind);
    m.flags      = 1u; // active
    m.file_size  = size;
    m.first_clus = first_clus;
    m.file_crc   = crc;
    std::snprintf(m.name, sizeof(m.name), "%s", name);

    uint32_t body_off = 0u, sym_cnt = 0u;
    if (!append_add_record(m, src, body_off, sym_cnt, allow_compact)) return false;

    *slot              = mod_slot{};
    slot->rec          = m;
    slot->log_body_off = body_off;
    slot->log_sym_cnt  = sym_cnt;
    slot->in_use       = true;
    slot->in_log       = true;
    slot->dead         = false;
    complete_          = was_complete;

    if (allow_compact) (void)maybe_auto_compact();
    return true;
}

bool sym_db::on_file_saved(const char* name) noexcept {
    if (!ready_ || !name) return false;
    if (classify_module_name(name) == mod_kind::unknown || is_other_arch_name(name, machine_)) return true;

    // Look up FAT32 first_clus if list_root is available.
    uint32_t first_clus = 0u;
    if (io_.list_root) {
        struct fctx { const char* target; uint32_t clus; } fc{name, 0u};
        (void)io_.list_root(
            io_.ctx,
            [](const char* nm, uint32_t, uint32_t clus, void* u) {
                auto* c = static_cast<fctx*>(u);
                if (name_eq_ci(nm, c->target)) c->clus = clus;
            },
            &fc);
        first_clus = fc.clus;
    }

    loader::byte_source* src  = nullptr;
    uint32_t             size = 0u, crc = 0u;
    void*                tok  = nullptr;
    if (!io_.open_elf(io_.ctx, name, src, size, crc, tok)) {
        complete_ = false;
        return false;
    }
    const bool ok = index_file_internal(name, first_clus, *src, size, crc, true);
    if (io_.close_elf && tok) io_.close_elf(io_.ctx, tok);
    return ok;
}

bool sym_db::on_file_removed(const char* name) noexcept {
    if (!ready_ || !name) return false;
    if (classify_module_name(name) == mod_kind::unknown) return true;
    mod_slot* old = find_mod_by_name(name);
    if (!old) return true;
    old->dead = true; // Also when the card takes no more records: the next sync writes it.
    if (!append_del_record(old->rec.module_id)) return false;
    (void)maybe_auto_compact();
    return true;
}

void sym_db::on_file_unreadable(const char* name) noexcept {
    (void)on_file_removed(name);
    complete_ = false;
}

bool sym_db::reindex_open_file(const char* name, uint32_t first_clus,
                               loader::byte_source& src, uint32_t size,
                               uint32_t crc) noexcept {
    if (!ready_ || !name) return false;
    if (first_clus == 0u) {
        if (const mod_slot* old = find_mod_by_name(name)) first_clus = old->rec.first_clus;
    }
    return index_file_internal(name, first_clus, src, size, crc, true);
}

bool sym_db::module_crc(const char* name, uint32_t& out_crc) const noexcept {
    const mod_slot* s = find_mod_by_name(name);
    if (!s) return false;
    out_crc = s->rec.file_crc;
    return true;
}

bool sym_db::sync_sd(bool verify_crc) noexcept {
    if (!ready_ || !io_.list_root) return false;
    complete_ = false;
    if (next_mod_id_ > 65535u - 2u * kMaxModules) wipe(); // The numbers of the modules are used up.

    struct sd_item {
        char     name[kNameMax];
        uint32_t size;
        uint32_t first_clus;
    };
    auto* items = static_cast<sd_item*>(
        global_mem().alloc(kMaxModules * sizeof(sd_item), alignof(sd_item), mem_tier::any));
    if (!items) return false;
    auto free_items = [&]() { global_mem().free(items); };

    struct lctx { sd_item* arr; uint32_t n; uint16_t mach; bool overflow; } lc{items, 0u, machine_, false};
    const bool listed = io_.list_root(
        io_.ctx,
        [](const char* nm, uint32_t sz, uint32_t clus, void* u) {
            auto* c = static_cast<lctx*>(u);
            if (std::strlen(nm) >= kNameMax) return;
            if (classify_module_name(nm) == mod_kind::unknown) return;
            if (is_other_arch_name(nm, c->mach)) return;
            if (c->n >= kMaxModules) { c->overflow = true; return; }
            sd_item& it = c->arr[c->n++];
            std::snprintf(it.name, sizeof(it.name), "%s", nm);
            it.size       = sz;
            it.first_clus = clus;
        },
        &lc);
    if (!listed) {
        free_items();
        return false;
    }
    const bool had_base = (active_base_ != '-');
    bool changed        = false;
    bool all            = !lc.overflow;

    // 1. Files that are in the database but no longer on the card (deleted on a PC).
    for (uint32_t i = 0u; i < kMaxModules && !lc.overflow; ++i) {
        if (!mods_[i].in_use || mods_[i].dead) continue;
        bool on_card = false;
        for (uint32_t j = 0u; j < lc.n && !on_card; ++j) on_card = name_eq_ci(mods_[i].rec.name, items[j].name);
        if (on_card) continue;
        mods_[i].dead = true;
        if (append_del_record(mods_[i].rec.module_id)) changed = true;
    }

    // 2. New and changed files. By name: a compaction in between changes the order of mods_.
    for (uint32_t j = 0u; j < lc.n; ++j) {
        const sd_item&  it   = items[j];
        const mod_slot* have = find_mod_by_name(it.name);
        const bool      same = have && have->rec.file_size == it.size && have->rec.first_clus == it.first_clus;
        if (same && !verify_crc) continue;

        loader::byte_source* src  = nullptr;
        uint32_t             size = 0u, crc = 0u;
        void*                tok  = nullptr;
        if (!io_.open_elf(io_.ctx, it.name, src, size, crc, tok)) {
            all = false;
            continue;
        }
        if (!same || crc != have->rec.file_crc) {
            complete_ = true; // index_file_internal() clears it if symbols of this file are missing.
            if (index_file_internal(it.name, it.first_clus, *src, size, crc, false)) changed = true;
            all = all && complete_;
        }
        if (io_.close_elf && tok) io_.close_elf(io_.ctx, tok);
    }

    free_items();

    // If this was an initial cold build (no base yet) or threshold exceeded, compact into A/B base.
    complete_ = all;
    if (changed && !had_base) {
        (void)compact();
    } else if (changed) {
        (void)maybe_auto_compact();
    }
    return true;
}

/// Deletes the files of the database on the card and starts from nothing.
void sym_db::wipe() noexcept {
    if (io_.remove) {
        (void)io_.remove(io_.ctx, base_file_a(machine_));
        (void)io_.remove(io_.ctx, base_file_b(machine_));
        (void)io_.remove(io_.ctx, log_name());
    }
    forget();
}

bool sym_db::rebuild() noexcept {
    if (!ready_) return false;
    wipe();
    return sync_sd(false);
}

bool sym_db::lookup_base(uint16_t machine, std::string_view sym_name,
                         uint32_t h1, uint32_t h2,
                         lookup_hit* hits, uint32_t& nhits, uint32_t max_hits) noexcept {
    if (active_base_ == '-' || base_hdr_.sym_count == 0u) return true;
    const uint16_t nlen = static_cast<uint16_t>(sym_name.size());

    // 1. Narrow [lo, hi) using the in-RAM 64-entry coarse pivot directory.
    uint32_t lo = 0u, hi = base_hdr_.sym_count;
    for (uint32_t i = 0u; i < pivot_count_; ++i) {
        const int c = key_cmp(pivots_[i].hash1, pivots_[i].hash2, pivots_[i].name_len,
                              h1, h2, nlen);
        if (c < 0) {
            lo = pivots_[i].idx;
        } else if (c > 0) {
            hi = pivots_[i].idx;
            break;
        } else {
            // Equal pivot: keep lo at previous pivot so we don't miss earlier equal-key collisions!
            hi = (i + 1u < pivot_count_) ? pivots_[i + 1u].idx : base_hdr_.sym_count;
            break;
        }
    }
    if (lo >= hi) return true;

    void* fh = io_.open_rw(io_.ctx, active_base_name(), kOpenRead);
    if (!fh) return false;

    // 2. Binary search until slice fits in a small stack buffer (8 recs = 160 B).
    constexpr uint32_t kSliceCap = 8u;
    while (hi - lo > kSliceCap) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        db_sym_rec rec{};
        if (!read_exact(io_, fh, base_hdr_.index_off + mid * sizeof(db_sym_rec),
                        &rec, sizeof(rec))) {
            io_.close(io_.ctx, fh);
            return false;
        }
        const int c = key_cmp(rec.hash1, rec.hash2, rec.name_len, h1, h2, nlen);
        if (c < 0) lo = mid + 1u;
        else hi = mid;
    }

    // Read the remaining small slice in one I/O and find lower_bound of (h1, h2, nlen).
    db_sym_rec slice[kSliceCap];
    const uint32_t cnt = hi - lo;
    if (!read_exact(io_, fh, base_hdr_.index_off + lo * sizeof(db_sym_rec),
                    slice, cnt * sizeof(db_sym_rec))) {
        io_.close(io_.ctx, fh);
        return false;
    }

    uint32_t pos = 0u;
    while (pos < cnt &&
           key_cmp(slice[pos].hash1, slice[pos].hash2, slice[pos].name_len, h1, h2, nlen) < 0) {
        ++pos;
    }

    // Scan forward across any matching (hash1, hash2, name_len) records (handles hash collisions).
    char* nb = nullptr;
    for (uint32_t cur_idx = lo + pos; cur_idx < base_hdr_.sym_count; ++cur_idx) {
        db_sym_rec rec{};
        if (cur_idx >= lo && cur_idx < hi) {
            rec = slice[cur_idx - lo];
        } else if (!read_exact(io_, fh, base_hdr_.index_off + cur_idx * sizeof(db_sym_rec),
                               &rec, sizeof(rec))) {
            break;
        }
        if (key_cmp(rec.hash1, rec.hash2, rec.name_len, h1, h2, nlen) != 0) break;

        if (!nb) {
            nb = static_cast<char*>(global_mem().alloc(kMaxSymName, 4u, mem_tier::any));
            if (!nb) break;
        }
        if (rec.name_len > kMaxSymName) continue;
        if (!read_exact(io_, fh, base_hdr_.strings_off + rec.name_off, nb, rec.name_len)) break;
        if (std::memcmp(nb, sym_name.data(), rec.name_len) != 0) continue;

        // Exact symbol match! Read its posting slice.
        for (uint32_t p = 0u; p < rec.posting_count && nhits < max_hits; ++p) {
            db_posting_rec pr{};
            if (!read_exact(io_, fh,
                            base_hdr_.postings_off + (rec.posting_off + p) * sizeof(db_posting_rec),
                            &pr, sizeof(pr))) {
                break;
            }
            const mod_slot* ms = find_mod_by_id(pr.module_id);
            if (!ms || ms->dead) continue;
            if (machine != 0u && ms->rec.machine != machine) continue;

            lookup_hit& h = hits[nhits++];
            std::snprintf(h.module_name, sizeof(h.module_name), "%s", ms->rec.name);
            h.module_id = ms->rec.module_id;
            h.machine   = ms->rec.machine;
            h.kind      = static_cast<mod_kind>(ms->rec.kind);
            h.sym_type  = pr.sym_type;
            h.sym_bind  = pr.sym_bind;
            h.file_crc  = ms->rec.file_crc;
        }
        break; // Unique symbol names are deduplicated in base index.
    }

    if (nb) global_mem().free(nb);
    io_.close(io_.ctx, fh);
    return true;
}

bool sym_db::lookup_log(uint16_t machine, std::string_view sym_name,
                        uint32_t h1, uint32_t h2,
                        lookup_hit* hits, uint32_t& nhits, uint32_t max_hits) noexcept {
    if (log_end_ <= sizeof(log_header)) return true;

    bool any_live_log = false;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use && mods_[i].in_log && !mods_[i].dead &&
            (machine == 0u || mods_[i].rec.machine == machine)) {
            any_live_log = true;
            break;
        }
    }
    if (!any_live_log) return true;

    void* fh = io_.open_rw(io_.ctx, log_name(), kOpenRead);
    if (!fh) return false;

    char* nb = static_cast<char*>(global_mem().alloc(kMaxSymName, 4u, mem_tier::any));
    if (!nb) {
        io_.close(io_.ctx, fh);
        return false;
    }

    const uint16_t nlen = static_cast<uint16_t>(sym_name.size());
    for (uint32_t i = 0u; i < kMaxModules && nhits < max_hits; ++i) {
        const mod_slot& ms = mods_[i];
        if (!ms.in_use || !ms.in_log || ms.dead) continue;
        if (machine != 0u && ms.rec.machine != machine) continue;

        uint32_t pos = ms.log_body_off;
        for (uint32_t s = 0u; s < ms.log_sym_cnt; ++s) {
            log_sym_hdr sh{};
            if (!read_exact(io_, fh, pos, &sh, sizeof(sh))) break;
            pos += sizeof(sh);
            if (sh.hash1 == h1 && sh.hash2 == h2 && sh.name_len == nlen && nlen <= kMaxSymName) {
                if (read_exact(io_, fh, pos, nb, nlen) &&
                    std::memcmp(nb, sym_name.data(), nlen) == 0) {
                    lookup_hit& h = hits[nhits++];
                    std::snprintf(h.module_name, sizeof(h.module_name), "%s", ms.rec.name);
                    h.module_id = ms.rec.module_id;
                    h.machine   = ms.rec.machine;
                    h.kind      = static_cast<mod_kind>(ms.rec.kind);
                    h.sym_type  = sh.sym_type;
                    h.sym_bind  = sh.sym_bind;
                    h.file_crc  = ms.rec.file_crc;
                    break;
                }
            }
            pos += sh.name_len;
        }
    }

    global_mem().free(nb);
    io_.close(io_.ctx, fh);
    return true;
}

uint32_t sym_db::find(uint16_t machine, std::string_view sym_name,
                      lookup_hit* out_hits, uint32_t max_hits) noexcept {
    if (!ready_ || sym_name.empty() || sym_name.size() > kMaxSymName ||
        !out_hits || max_hits == 0u) {
        return 0u;
    }
    ++lookups_;
    const uint32_t h1 = fnv1a_32(sym_name.data(), sym_name.size());
    const uint32_t h2 = hash2_32(sym_name.data(), sym_name.size());

    uint32_t nhits = 0u;
    const bool base_ok = lookup_base(machine, sym_name, h1, h2, out_hits, nhits, max_hits);
    const bool log_ok  = lookup_log(machine, sym_name, h1, h2, out_hits, nhits, max_hits);
    if (!base_ok || !log_ok) complete_ = false; // The card did not answer: nothing is proven.
    finalize_hits(out_hits, nhits);
    if (nhits > 0u) ++hits_;
    return nhits;
}

bool sym_db::find_first(uint16_t machine, std::string_view sym_name,
                        const char* exclude_name, bool libs_only,
                        lookup_hit& out_hit) noexcept {
    constexpr uint32_t kCap = 16u;
    auto* buf = static_cast<lookup_hit*>(
        global_mem().alloc(kCap * sizeof(lookup_hit), alignof(lookup_hit), mem_tier::any));
    if (!buf) return false;
    const uint32_t n = find(machine, sym_name, buf, kCap);
    bool ok = false;
    for (uint32_t i = 0u; i < n; ++i) {
        if (libs_only && buf[i].kind != mod_kind::lib) continue;
        if (exclude_name && name_eq_ci(buf[i].module_name, exclude_name)) continue;
        out_hit = buf[i];
        ok      = true;
        break;
    }
    global_mem().free(buf);
    return ok;
}

// ============================================================================
// Compaction: Single-Pass (PSRAM / small DB) + 16-Bucket Streaming (low SRAM)
// ============================================================================

bool sym_db::compact() noexcept {
    if (!ready_) return false;
    const char*    dst_name = inactive_base_name();
    const uint32_t new_gen  = base_hdr_.generation + 1u;

    // Try fast in-RAM single-pass compaction first (zero random SD seeks, ~300x faster on SPI0!).
    // Automatically falls back to low-SRAM 16-bucket streaming merge if memory is tight.
    bool ok = false;
    if (!force_bucketed_) {
        ok = compact_single_pass(dst_name, new_gen);
    }
    if (!ok) {
        ok = compact_bucketed(dst_name, new_gen);
    }
    if (!ok) return false;

    // Switch active base & reload clean state, then truncate SYM{A|R}.LOG to new generation.
    if (!load_base()) {
        complete_ = false;
        return false;
    }
    (void)reset_log();
    ++compactions_;
    return true;
}

bool sym_db::compact_single_pass(const char* dst_name, uint32_t new_gen) noexcept {
    // Collect live modules (preserving original module_ids).
    uint32_t live_mod_cnt = 0u;
    uint32_t est_entries  = base_hdr_.posting_count;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (!mods_[i].in_use || mods_[i].dead) continue;
        ++live_mod_cnt;
        if (mods_[i].in_log) est_entries += mods_[i].log_sym_cnt;
    }

    raw_entry* arr = nullptr;
    if (est_entries > 0u) {
        arr = static_cast<raw_entry*>(
            global_mem().alloc(est_entries * sizeof(raw_entry), alignof(raw_entry), mem_tier::any));
        if (!arr) return false;
    }
    char* na = static_cast<char*>(global_mem().alloc(kMaxSymName, 4u, mem_tier::any));
    char* nb = static_cast<char*>(global_mem().alloc(kMaxSymName, 4u, mem_tier::any));
    if (!na || !nb) {
        if (arr) global_mem().free(arr);
        if (na) global_mem().free(na);
        if (nb) global_mem().free(nb);
        return false;
    }

    void* base_fh = (active_base_ != '-') ? io_.open_rw(io_.ctx, active_base_name(), kOpenRead) : nullptr;
    void* log_fh  = (log_end_ > sizeof(log_header)) ? io_.open_rw(io_.ctx, log_name(), kOpenRead) : nullptr;
    void* dst_fh  = nullptr;

    // Pre-read base [index_off .. total_bytes) and delta log into RAM if they fit
    // (eliminates ALL random SD seeks and FAT32 cluster-chain re-walks!).
    const uint32_t base_tail_sz = (base_fh && base_hdr_.total_bytes > base_hdr_.index_off)
                                      ? (base_hdr_.total_bytes - base_hdr_.index_off)
                                      : 0u;
    const uint32_t log_sz       = (log_fh && log_end_ > sizeof(log_header)) ? log_end_ : 0u;
    uint8_t*       base_buf     = nullptr;
    uint8_t*       log_buf      = nullptr;
    if (base_tail_sz > 0u) {
        base_buf = static_cast<uint8_t*>(global_mem().alloc(base_tail_sz, 4u, mem_tier::any));
        if (base_buf && !read_exact(io_, base_fh, base_hdr_.index_off, base_buf, base_tail_sz)) {
            global_mem().free(base_buf);
            base_buf = nullptr;
        }
    }
    if (log_sz > 0u) {
        log_buf = static_cast<uint8_t*>(global_mem().alloc(log_sz, 4u, mem_tier::any));
        if (log_buf && !read_exact(io_, log_fh, 0u, log_buf, log_sz)) {
            global_mem().free(log_buf);
            log_buf = nullptr;
        }
    }

    auto cleanup = [&]() {
        if (dst_fh) io_.close(io_.ctx, dst_fh);
        if (log_fh) io_.close(io_.ctx, log_fh);
        if (base_fh) io_.close(io_.ctx, base_fh);
        if (log_buf) global_mem().free(log_buf);
        if (base_buf) global_mem().free(base_buf);
        global_mem().free(nb);
        global_mem().free(na);
        if (arr) global_mem().free(arr);
    };

    // For large DBs on SRAM-only boards where base/log didn't fit in RAM, fall back to
    // our buffered bucketed merge instead of doing thousands of random FAT32 seeks.
    if (est_entries > 256u &&
        ((base_tail_sz > 0u && !base_buf) || (log_sz > 0u && !log_buf))) {
        cleanup();
        return false;
    }

    auto read_base = [&](uint32_t off, void* dst, uint32_t len) -> bool {
        if (base_buf && off >= base_hdr_.index_off &&
            (off - base_hdr_.index_off) + len <= base_tail_sz) {
            std::memcpy(dst, base_buf + (off - base_hdr_.index_off), len);
            return true;
        }
        return base_fh && read_exact(io_, base_fh, off, dst, len);
    };

    // 1. Gather all live entries sequentially from old base + SYM*.LOG.
    uint32_t n = 0u;
    if (base_fh && base_hdr_.sym_count > 0u) {
        for (uint32_t s = 0u; s < base_hdr_.sym_count; ++s) {
            db_sym_rec sr{};
            if (!read_base(base_hdr_.index_off + s * sizeof(sr), &sr, sizeof(sr))) {
                cleanup();
                return false;
            }
            for (uint32_t p = 0u; p < sr.posting_count; ++p) {
                db_posting_rec pr{};
                if (!read_base(base_hdr_.postings_off + (sr.posting_off + p) * sizeof(pr),
                               &pr, sizeof(pr))) {
                    cleanup();
                    return false;
                }
                const mod_slot* ms = find_mod_by_id(pr.module_id);
                if (!ms || ms->dead) continue;
                if (n < est_entries) {
                    arr[n++] = raw_entry{
                        sr.hash1, sr.hash2, base_hdr_.strings_off + sr.name_off,
                        sr.name_len, pr.module_id, pr.sym_type, pr.sym_bind, 0u,
                        posting_tier(static_cast<mod_kind>(ms->rec.kind), pr.sym_bind),
                    };
                }
            }
        }
    }
    if (log_fh) {
        for (uint32_t i = 0u; i < kMaxModules; ++i) {
            const mod_slot& ms = mods_[i];
            if (!ms.in_use || !ms.in_log || ms.dead) continue;
            uint32_t pos = ms.log_body_off;
            for (uint32_t s = 0u; s < ms.log_sym_cnt; ++s) {
                log_sym_hdr sh{};
                if (log_buf && pos + sizeof(sh) <= log_sz) {
                    std::memcpy(&sh, log_buf + pos, sizeof(sh));
                } else if (!read_exact(io_, log_fh, pos, &sh, sizeof(sh))) {
                    cleanup();
                    return false;
                }
                pos += sizeof(sh);
                if (n < est_entries) {
                    arr[n++] = raw_entry{
                        sh.hash1, sh.hash2, pos, sh.name_len, ms.rec.module_id,
                        sh.sym_type, sh.sym_bind, 1u,
                        posting_tier(static_cast<mod_kind>(ms.rec.kind), sh.sym_bind),
                    };
                }
                pos += sh.name_len;
            }
        }
    }

    auto read_raw_name = [&](const raw_entry& e, char* dst) -> bool {
        if (e.name_len > kMaxSymName) return false;
        if (e.from_log) {
            if (log_buf && e.src_off + e.name_len <= log_sz) {
                std::memcpy(dst, log_buf + e.src_off, e.name_len);
                return true;
            }
            return log_fh && read_exact(io_, log_fh, e.src_off, dst, e.name_len);
        }
        return read_base(e.src_off, dst, e.name_len);
    };

    auto same_name = [&](const raw_entry& a, const raw_entry& b) -> bool {
        if (a.hash1 != b.hash1 || a.hash2 != b.hash2 || a.name_len != b.name_len) return false;
        if (a.from_log == b.from_log && a.src_off == b.src_off) return true;
        return read_raw_name(a, na) && read_raw_name(b, nb) &&
               std::memcmp(na, nb, a.name_len) == 0;
    };

    // 2. Sort by (hash1, hash2, name_len, exact_name, tier, module_id).
    sort_raw_entries(arr, n, [&](const raw_entry& a, const raw_entry& b) -> bool {
        const int kc = key_cmp(a.hash1, a.hash2, a.name_len, b.hash1, b.hash2, b.name_len);
        if (kc != 0) return kc < 0;
        if (!(a.from_log == b.from_log && a.src_off == b.src_off)) {
            if (read_raw_name(a, na) && read_raw_name(b, nb)) {
                const int sc = std::memcmp(na, nb, a.name_len);
                if (sc != 0) return sc < 0;
            }
        }
        if (a.tier != b.tier) return a.tier < b.tier;
        return a.module_id < b.module_id;
    });

    // 3. Deduplicate duplicate (symbol, module_id) entries and count unique symbols/postings/strings.
    uint32_t uniq_syms = 0u, tot_postings = 0u, tot_str_bytes = 0u;
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < n;) {
        uint32_t j = i + 1u;
        while (j < n && same_name(arr[i], arr[j])) ++j;
        ++uniq_syms;
        tot_str_bytes += uint32_t(arr[i].name_len) + 1u;
        // Deduplicate module_id within [i, j) (already sorted by tier then module_id).
        const uint32_t group_start = w;
        for (uint32_t k = i; k < j; ++k) {
            bool dup = false;
            for (uint32_t q = group_start; q < w; ++q) {
                if (arr[q].module_id == arr[k].module_id) { dup = true; break; }
            }
            if (!dup) {
                arr[w++] = arr[k];
                ++tot_postings;
            }
        }
        i = j;
    }
    n = w;

    // 4. Compute exact section offsets and stream sequentially to inactive A/B base file.
    db_header hdr{};
    hdr.magic          = kIdxMagic;
    hdr.version        = kDbVersion;
    hdr.machine        = machine_;
    hdr.generation     = new_gen;
    hdr.next_module_id = next_mod_id_;
    hdr.module_count   = live_mod_cnt;
    hdr.sym_count      = uniq_syms;
    hdr.posting_count  = tot_postings;
    hdr.modules_off    = sizeof(db_header);
    hdr.index_off      = hdr.modules_off + live_mod_cnt * sizeof(db_module_rec);
    hdr.postings_off   = hdr.index_off + uniq_syms * sizeof(db_sym_rec);
    hdr.strings_off    = hdr.postings_off + tot_postings * sizeof(db_posting_rec);
    hdr.total_bytes    = hdr.strings_off + tot_str_bytes;

    dst_fh = io_.open_rw(io_.ctx, dst_name, kOpenWrite | kOpenCreate | kOpenTrunc);
    if (!dst_fh) {
        cleanup();
        return false;
    }

    // Write placeholder header (0x00) first so magic is invalid if power cuts mid-write.
    uint8_t zero_hdr[sizeof(db_header)]{};
    if (!write_exact(io_, dst_fh, 0u, zero_hdr, sizeof(zero_hdr))) {
        cleanup();
        return false;
    }

    buf_writer bw(io_, dst_fh, sizeof(db_header), true);
    auto emit_body = [&](const void* p, uint32_t len) -> bool { return bw.write(p, len); };

    // Section 1: live modules.
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (!mods_[i].in_use || mods_[i].dead) continue;
        db_module_rec m = mods_[i].rec;
        m.flags |= 1u;
        if (!emit_body(&m, sizeof(m))) {
            cleanup();
            return false;
        }
    }

    // Section 2: sorted hash index.
    uint32_t post_cursor = 0u;
    uint32_t str_cursor  = 0u;
    for (uint32_t i = 0u; i < n;) {
        uint32_t j = i + 1u;
        while (j < n && same_name(arr[i], arr[j])) ++j;
        db_sym_rec sr{};
        sr.hash1         = arr[i].hash1;
        sr.hash2         = arr[i].hash2;
        sr.name_off      = str_cursor;
        sr.posting_off   = post_cursor;
        sr.name_len      = arr[i].name_len;
        sr.posting_count = static_cast<uint16_t>(j - i);
        if (!emit_body(&sr, sizeof(sr))) {
            cleanup();
            return false;
        }
        post_cursor += (j - i);
        str_cursor  += uint32_t(arr[i].name_len) + 1u;
        i = j;
    }

    // Section 3: posting lists.
    for (uint32_t i = 0u; i < n; ++i) {
        db_posting_rec pr{arr[i].module_id, arr[i].sym_type, arr[i].sym_bind};
        if (!emit_body(&pr, sizeof(pr))) {
            cleanup();
            return false;
        }
    }

    // Section 4: string pool.
    const uint8_t nul = 0u;
    for (uint32_t i = 0u; i < n;) {
        uint32_t j = i + 1u;
        while (j < n && same_name(arr[i], arr[j])) ++j;
        if (!read_raw_name(arr[i], na) || !emit_body(na, arr[i].name_len) || !emit_body(&nul, 1u)) {
            cleanup();
            return false;
        }
        i = j;
    }

    if (!bw.flush()) {
        cleanup();
        return false;
    }

    // Finalize header with body_crc32 + header_crc32 and sync atomically!
    hdr.body_crc32   = bw.crc;
    hdr.header_crc32 = crc32_ieee(&hdr, sizeof(hdr) - sizeof(uint32_t));
    if (!write_exact(io_, dst_fh, 0u, &hdr, sizeof(hdr)) ||
        (io_.sync && !io_.sync(io_.ctx, dst_fh))) {
        cleanup();
        return false;
    }

    cleanup();
    return true;
}

bool sym_db::compact_bucketed(const char* dst_name, uint32_t new_gen) noexcept {
    // Streaming bucketed merge partitioned by top 4 bits of hash1 (hash1 >> 28).
    // Uses 2 KB sequential read buffers, per-bucket in-RAM string pools (zero random SD reads),
    // dynamic 4/8/16 bucket grouping (auto-tunes to free SRAM), and 512 B buffered section writes.
    constexpr uint32_t kSubBuckets = 16u;
    constexpr uint32_t kRdWinSz    = 2048u;

    uint32_t live_mod_cnt = 0u;
    for (uint32_t i = 0u; i < kMaxModules; ++i) {
        if (mods_[i].in_use && !mods_[i].dead) ++live_mod_cnt;
    }

    auto* rd_log_mem  = static_cast<uint8_t*>(global_mem().alloc(kRdWinSz, 4u, mem_tier::any));
    auto* rd_base_mem = static_cast<uint8_t*>(global_mem().alloc(kRdWinSz, 4u, mem_tier::any));
    auto* rd_str_mem  = static_cast<uint8_t*>(global_mem().alloc(kRdWinSz, 4u, mem_tier::any));
    if (!rd_log_mem || !rd_base_mem || !rd_str_mem) {
        if (rd_str_mem) global_mem().free(rd_str_mem);
        if (rd_base_mem) global_mem().free(rd_base_mem);
        if (rd_log_mem) global_mem().free(rd_log_mem);
        return false;
    }

    void* base_fh = (active_base_ != '-') ? io_.open_rw(io_.ctx, active_base_name(), kOpenRead) : nullptr;
    void* log_fh  = (log_end_ > sizeof(log_header)) ? io_.open_rw(io_.ctx, log_name(), kOpenRead) : nullptr;
    void* dst_fh  = nullptr;

    auto cleanup = [&]() {
        if (dst_fh) io_.close(io_.ctx, dst_fh);
        if (log_fh) io_.close(io_.ctx, log_fh);
        if (base_fh) io_.close(io_.ctx, base_fh);
        global_mem().free(rd_str_mem);
        global_mem().free(rd_base_mem);
        global_mem().free(rd_log_mem);
    };

    // 1. One-time sequential pre-scan into 16 fine sub-buckets (exact counts + string bytes).
    uint32_t sub_base_first[kSubBuckets];
    uint32_t sub_base_end[kSubBuckets];
    uint32_t sub_base_posts[kSubBuckets]{};
    uint32_t sub_base_strs[kSubBuckets]{};
    uint32_t sub_log_cnt[kSubBuckets]{};
    uint32_t sub_log_strs[kSubBuckets]{};
    for (uint32_t s = 0u; s < kSubBuckets; ++s) {
        sub_base_first[s] = base_hdr_.sym_count;
        sub_base_end[s]   = base_hdr_.sym_count;
    }

    if (base_fh && base_hdr_.sym_count > 0u) {
        buf_reader rbase(io_, base_fh, rd_base_mem, kRdWinSz);
        for (uint32_t s = 0u; s < base_hdr_.sym_count; ++s) {
            db_sym_rec sr{};
            if (!rbase.read(base_hdr_.index_off + s * sizeof(sr), &sr, sizeof(sr))) {
                cleanup();
                return false;
            }
            const uint32_t sb = sr.hash1 >> 28;
            if (sub_base_first[sb] == base_hdr_.sym_count) sub_base_first[sb] = s;
            sub_base_end[sb]    = s + 1u;
            sub_base_posts[sb] += sr.posting_count;
            sub_base_strs[sb]  += sr.name_len;
        }
    }
    if (log_fh) {
        buf_reader rlog(io_, log_fh, rd_log_mem, kRdWinSz);
        for (uint32_t i = 0u; i < kMaxModules; ++i) {
            const mod_slot& ms = mods_[i];
            if (!ms.in_use || !ms.in_log || ms.dead) continue;
            uint32_t pos = ms.log_body_off;
            for (uint32_t s = 0u; s < ms.log_sym_cnt; ++s) {
                log_sym_hdr sh{};
                if (!rlog.read(pos, &sh, sizeof(sh))) {
                    cleanup();
                    return false;
                }
                pos += sizeof(sh) + sh.name_len;
                const uint32_t sb = sh.hash1 >> 28;
                ++sub_log_cnt[sb];
                sub_log_strs[sb] += sh.name_len;
            }
        }
    }

    // 2. Pick the largest grouping factor (4 -> 4 buckets, 2 -> 8 buckets, 1 -> 16 buckets)
    //    whose worst-case bucket (raw_entry[] + string pool) fits cleanly in free RAM.
    uint32_t group = 1u;
    if (!force_bucketed_) {
        for (uint32_t cand : {4u, 2u}) {
            uint32_t max_cnt = 0u, max_str = 0u;
            const uint32_t nbk = kSubBuckets / cand;
            for (uint32_t b = 0u; b < nbk; ++b) {
                uint32_t c = 0u, st = 0u;
                for (uint32_t k = 0u; k < cand; ++k) {
                    const uint32_t sb = b * cand + k;
                    c  += sub_base_posts[sb] + sub_log_cnt[sb];
                    st += sub_base_strs[sb] + sub_log_strs[sb];
                }
                if (c > max_cnt) max_cnt = c;
                if (st > max_str) max_str = st;
            }
            void* p1 = (max_cnt > 0u) ? global_mem().alloc(max_cnt * sizeof(raw_entry), alignof(raw_entry), mem_tier::any) : nullptr;
            void* p2 = (max_str > 0u) ? global_mem().alloc(max_str, 4u, mem_tier::any) : nullptr;
            const bool fits = (max_cnt == 0u || p1 != nullptr) && (max_str == 0u || p2 != nullptr);
            if (p2) global_mem().free(p2);
            if (p1) global_mem().free(p1);
            if (fits) {
                group = cand;
                break;
            }
        }
    }
    const uint32_t num_buckets = kSubBuckets / group;

    // Helper: gather bucket `b` sequentially into RAM (entries + strings), sort & dedup in RAM.
    auto process_bucket = [&](uint32_t b, auto&& cb) -> bool {
        const uint32_t sb_lo = b * group;
        const uint32_t sb_hi = sb_lo + group;
        uint32_t cnt = 0u, str_cap = 0u;
        for (uint32_t sb = sb_lo; sb < sb_hi; ++sb) {
            cnt     += sub_base_posts[sb] + sub_log_cnt[sb];
            str_cap += sub_base_strs[sb] + sub_log_strs[sb];
        }
        if (cnt == 0u) {
            return cb(static_cast<raw_entry*>(nullptr), 0u, static_cast<const char*>(nullptr));
        }

        auto* arr = static_cast<raw_entry*>(
            global_mem().alloc(cnt * sizeof(raw_entry), alignof(raw_entry), mem_tier::any));
        char* bstrs = (str_cap > 0u)
                          ? static_cast<char*>(global_mem().alloc(str_cap, 4u, mem_tier::any))
                          : nullptr;
        if (!arr || (str_cap > 0u && !bstrs)) {
            if (bstrs) global_mem().free(bstrs);
            if (arr) global_mem().free(arr);
            return false;
        }

        uint32_t n       = 0u;
        uint32_t str_pos = 0u;

        // Gather from old base sequentially for sub-buckets [sb_lo .. sb_hi).
        if (base_fh && base_hdr_.sym_count > 0u) {
            uint32_t first_s = base_hdr_.sym_count;
            uint32_t last_s  = 0u;
            for (uint32_t sb = sb_lo; sb < sb_hi; ++sb) {
                if (sub_base_first[sb] < first_s) first_s = sub_base_first[sb];
                if (sub_base_first[sb] < base_hdr_.sym_count && sub_base_end[sb] > last_s) {
                    last_s = sub_base_end[sb];
                }
            }
            if (first_s < last_s) {
                buf_reader ridx(io_, base_fh, rd_base_mem, kRdWinSz);
                buf_reader rstr(io_, base_fh, rd_str_mem, kRdWinSz);
                buf_reader rpost(io_, base_fh, rd_log_mem, kRdWinSz);
                for (uint32_t s = first_s; s < last_s; ++s) {
                    db_sym_rec sr{};
                    if (!ridx.read(base_hdr_.index_off + s * sizeof(sr), &sr, sizeof(sr))) {
                        if (bstrs) global_mem().free(bstrs);
                        global_mem().free(arr);
                        return false;
                    }
                    const uint32_t sb = sr.hash1 >> 28;
                    if (sb < sb_lo || sb >= sb_hi) continue;
                    if (sr.name_len > kMaxSymName || str_pos + sr.name_len > str_cap) {
                        if (bstrs) global_mem().free(bstrs);
                        global_mem().free(arr);
                        return false;
                    }
                    const uint32_t name_off = str_pos;
                    if (!rstr.read(base_hdr_.strings_off + sr.name_off, bstrs + name_off, sr.name_len)) {
                        if (bstrs) global_mem().free(bstrs);
                        global_mem().free(arr);
                        return false;
                    }
                    bool any_live = false;
                    for (uint32_t p = 0u; p < sr.posting_count; ++p) {
                        db_posting_rec pr{};
                        if (!rpost.read(base_hdr_.postings_off + (sr.posting_off + p) * sizeof(pr),
                                        &pr, sizeof(pr))) {
                            if (bstrs) global_mem().free(bstrs);
                            global_mem().free(arr);
                            return false;
                        }
                        const mod_slot* ms = find_mod_by_id(pr.module_id);
                        if (!ms || ms->dead) continue;
                        any_live = true;
                        arr[n++] = raw_entry{
                            sr.hash1, sr.hash2, name_off,
                            sr.name_len, pr.module_id, pr.sym_type, pr.sym_bind, 0u,
                            posting_tier(static_cast<mod_kind>(ms->rec.kind), pr.sym_bind),
                        };
                    }
                    if (any_live) str_pos += sr.name_len;
                }
            }
        }

        // Gather from delta log sequentially via 2 KB buffered reader.
        if (log_fh) {
            buf_reader rlog(io_, log_fh, rd_log_mem, kRdWinSz);
            for (uint32_t i = 0u; i < kMaxModules; ++i) {
                const mod_slot& ms = mods_[i];
                if (!ms.in_use || !ms.in_log || ms.dead) continue;
                uint32_t pos = ms.log_body_off;
                for (uint32_t s = 0u; s < ms.log_sym_cnt; ++s) {
                    log_sym_hdr sh{};
                    if (!rlog.read(pos, &sh, sizeof(sh))) {
                        if (bstrs) global_mem().free(bstrs);
                        global_mem().free(arr);
                        return false;
                    }
                    pos += sizeof(sh);
                    const uint32_t sb = sh.hash1 >> 28;
                    if (sb >= sb_lo && sb < sb_hi) {
                        if (sh.name_len > kMaxSymName || str_pos + sh.name_len > str_cap ||
                            !rlog.read(pos, bstrs + str_pos, sh.name_len)) {
                            if (bstrs) global_mem().free(bstrs);
                            global_mem().free(arr);
                            return false;
                        }
                        arr[n++] = raw_entry{
                            sh.hash1, sh.hash2, str_pos, sh.name_len, ms.rec.module_id,
                            sh.sym_type, sh.sym_bind, 1u,
                            posting_tier(static_cast<mod_kind>(ms.rec.kind), sh.sym_bind),
                        };
                        str_pos += sh.name_len;
                    }
                    pos += sh.name_len;
                }
            }
        }

        auto same_in_ram = [&](const raw_entry& a, const raw_entry& b_e) -> bool {
            if (a.hash1 != b_e.hash1 || a.hash2 != b_e.hash2 || a.name_len != b_e.name_len) return false;
            if (a.src_off == b_e.src_off) return true;
            return std::memcmp(bstrs + a.src_off, bstrs + b_e.src_off, a.name_len) == 0;
        };

        sort_raw_entries(arr, n, [&](const raw_entry& a, const raw_entry& b_e) -> bool {
            const int kc = key_cmp(a.hash1, a.hash2, a.name_len, b_e.hash1, b_e.hash2, b_e.name_len);
            if (kc != 0) return kc < 0;
            if (a.src_off != b_e.src_off) {
                const int sc = std::memcmp(bstrs + a.src_off, bstrs + b_e.src_off, a.name_len);
                if (sc != 0) return sc < 0;
            }
            if (a.tier != b_e.tier) return a.tier < b_e.tier;
            return a.module_id < b_e.module_id;
        });

        // Deduplicate (symbol, module_id) pairs in RAM.
        uint32_t w = 0u;
        for (uint32_t i = 0u; i < n;) {
            uint32_t j = i + 1u;
            while (j < n && same_in_ram(arr[i], arr[j])) ++j;
            const uint32_t gs = w;
            for (uint32_t k = i; k < j; ++k) {
                bool dup = false;
                for (uint32_t q = gs; q < w; ++q) {
                    if (arr[q].module_id == arr[k].module_id) { dup = true; break; }
                }
                if (!dup) arr[w++] = arr[k];
            }
            i = j;
        }

        const bool ok = cb(arr, w, bstrs);
        if (bstrs) global_mem().free(bstrs);
        global_mem().free(arr);
        return ok;
    };

    // Pass 1: measure exact unique symbol count, posting count, and string bytes across buckets.
    uint32_t uniq_syms = 0u, tot_postings = 0u, tot_str_bytes = 0u;
    for (uint32_t b = 0u; b < num_buckets; ++b) {
        const bool ok = process_bucket(b, [&](raw_entry* arr, uint32_t n, const char* bstrs) -> bool {
            auto same = [&](const raw_entry& a, const raw_entry& b_e) {
                return a.hash1 == b_e.hash1 && a.hash2 == b_e.hash2 && a.name_len == b_e.name_len &&
                       (a.src_off == b_e.src_off ||
                        std::memcmp(bstrs + a.src_off, bstrs + b_e.src_off, a.name_len) == 0);
            };
            for (uint32_t i = 0u; i < n;) {
                uint32_t j = i + 1u;
                while (j < n && same(arr[i], arr[j])) ++j;
                ++uniq_syms;
                tot_postings  += (j - i);
                tot_str_bytes += uint32_t(arr[i].name_len) + 1u;
                i = j;
            }
            return true;
        });
        if (!ok) { cleanup(); return false; }
    }

    db_header hdr{};
    hdr.magic          = kIdxMagic;
    hdr.version        = kDbVersion;
    hdr.machine        = machine_;
    hdr.generation     = new_gen;
    hdr.next_module_id = next_mod_id_;
    hdr.module_count   = live_mod_cnt;
    hdr.sym_count      = uniq_syms;
    hdr.posting_count  = tot_postings;
    hdr.modules_off    = sizeof(db_header);
    hdr.index_off      = hdr.modules_off + live_mod_cnt * sizeof(db_module_rec);
    hdr.postings_off   = hdr.index_off + uniq_syms * sizeof(db_sym_rec);
    hdr.strings_off    = hdr.postings_off + tot_postings * sizeof(db_posting_rec);
    hdr.total_bytes    = hdr.strings_off + tot_str_bytes;

    dst_fh = io_.open_rw(io_.ctx, dst_name, kOpenWrite | kOpenCreate | kOpenTrunc);
    if (!dst_fh) { cleanup(); return false; }

    // Pre-size file sequentially with zeros so contiguous bucket bursts never seek past EOF.
    {
        uint8_t z[512]{};
        uint32_t pos = 0u;
        while (pos < hdr.total_bytes) {
            uint32_t take = hdr.total_bytes - pos;
            if (take > sizeof(z)) take = sizeof(z);
            if (!write_exact(io_, dst_fh, pos, z, take)) { cleanup(); return false; }
            pos += take;
        }
    }

    // Write Section 1: Module Table via 512 B buffered writer.
    {
        buf_writer bw_mod(io_, dst_fh, hdr.modules_off, false);
        for (uint32_t i = 0u; i < kMaxModules; ++i) {
            if (!mods_[i].in_use || mods_[i].dead) continue;
            db_module_rec m = mods_[i].rec;
            m.flags |= 1u;
            if (!bw_mod.write(&m, sizeof(m))) { cleanup(); return false; }
        }
        if (!bw_mod.flush()) { cleanup(); return false; }
    }

    // Pass 2: stream each bucket's index, postings, and strings in 3 contiguous 512 B bursts!
    uint32_t idx_cur  = hdr.index_off;
    uint32_t post_idx = 0u;
    uint32_t str_off  = 0u;
    const uint8_t nul = 0u;

    for (uint32_t b = 0u; b < num_buckets; ++b) {
        const bool ok = process_bucket(b, [&](raw_entry* arr, uint32_t n, const char* bstrs) -> bool {
            if (n == 0u) return true;
            auto same = [&](const raw_entry& a, const raw_entry& b_e) {
                return a.hash1 == b_e.hash1 && a.hash2 == b_e.hash2 && a.name_len == b_e.name_len &&
                       (a.src_off == b_e.src_off ||
                        std::memcmp(bstrs + a.src_off, bstrs + b_e.src_off, a.name_len) == 0);
            };

            // Burst 2a: contiguous db_sym_rec slice for this bucket.
            uint32_t b_post = post_idx;
            uint32_t b_str  = str_off;
            {
                buf_writer bw(io_, dst_fh, idx_cur, false);
                for (uint32_t i = 0u; i < n;) {
                    uint32_t j = i + 1u;
                    while (j < n && same(arr[i], arr[j])) ++j;
                    const uint32_t pcnt = j - i;
                    db_sym_rec sr{};
                    sr.hash1         = arr[i].hash1;
                    sr.hash2         = arr[i].hash2;
                    sr.name_off      = b_str;
                    sr.posting_off   = b_post;
                    sr.name_len      = arr[i].name_len;
                    sr.posting_count = static_cast<uint16_t>(pcnt);
                    if (!bw.write(&sr, sizeof(sr))) return false;
                    b_post += pcnt;
                    b_str  += uint32_t(arr[i].name_len) + 1u;
                    i = j;
                }
                if (!bw.flush()) return false;
                idx_cur = bw.tell();
            }

            // Burst 2b: contiguous db_posting_rec slice for this bucket.
            {
                buf_writer bw(io_, dst_fh, hdr.postings_off + post_idx * sizeof(db_posting_rec), false);
                for (uint32_t i = 0u; i < n; ++i) {
                    db_posting_rec pr{arr[i].module_id, arr[i].sym_type, arr[i].sym_bind};
                    if (!bw.write(&pr, sizeof(pr))) return false;
                }
                if (!bw.flush()) return false;
            }

            // Burst 2c: contiguous string pool slice for this bucket (read directly from RAM!).
            {
                buf_writer bw(io_, dst_fh, hdr.strings_off + str_off, false);
                for (uint32_t i = 0u; i < n;) {
                    uint32_t j = i + 1u;
                    while (j < n && same(arr[i], arr[j])) ++j;
                    if (!bw.write(bstrs + arr[i].src_off, arr[i].name_len) ||
                        !bw.write(&nul, 1u)) {
                        return false;
                    }
                    i = j;
                }
                if (!bw.flush()) return false;
            }

            post_idx = b_post;
            str_off  = b_str;
            return true;
        });
        if (!ok) { cleanup(); return false; }
    }

    // Compute exact body_crc32 over [modules_off .. total_bytes) and commit header!
    uint32_t bcrc = 0u;
    if (!file_crc32_range(io_, dst_fh, hdr.modules_off, hdr.total_bytes, bcrc)) {
        cleanup();
        return false;
    }
    hdr.body_crc32   = bcrc;
    hdr.header_crc32 = crc32_ieee(&hdr, sizeof(hdr) - sizeof(uint32_t));
    if (!write_exact(io_, dst_fh, 0u, &hdr, sizeof(hdr)) ||
        (io_.sync && !io_.sync(io_.ctx, dst_fh))) {
        cleanup();
        return false;
    }

    cleanup();
    return true;
}

bool sym_db::module_at(uint32_t slot, db_module_rec& out) const noexcept {
    if (slot >= kMaxModules || !mods_[slot].in_use || mods_[slot].dead) return false;
    out = mods_[slot].rec;
    return true;
}

bool sym_db::for_each_symbol(dump_cb_t cb, void* user) noexcept {
    if (!ready_ || !cb) return false;

    struct dump_scratch {
        char       nb[kMaxSymName + 1u];
        lookup_hit hits[16];
        lookup_hit bhits[1];
    };
    auto* scr = static_cast<dump_scratch*>(
        global_mem().alloc(sizeof(dump_scratch), alignof(dump_scratch), mem_tier::any));
    if (!scr) return false;
    char* const nb = scr->nb;

    bool cont = true;

    // 1. Stream all symbols from active base index, merging any live delta postings.
    if (active_base_ != '-' && base_hdr_.sym_count > 0u) {
        void* bfh = io_.open_rw(io_.ctx, active_base_name(), kOpenRead);
        if (bfh) {
            for (uint32_t s = 0u; cont && s < base_hdr_.sym_count; ++s) {
                db_sym_rec sr{};
                if (!read_exact(io_, bfh, base_hdr_.index_off + s * sizeof(sr), &sr, sizeof(sr))) {
                    break;
                }
                if (sr.name_len == 0u || sr.name_len > kMaxSymName) continue;
                if (!read_exact(io_, bfh, base_hdr_.strings_off + sr.name_off, nb, sr.name_len)) {
                    break;
                }
                nb[sr.name_len] = '\0';
                const std::string_view nm(nb, sr.name_len);

                uint32_t nhits = 0u;
                for (uint32_t p = 0u; p < sr.posting_count && nhits < 16u; ++p) {
                    db_posting_rec pr{};
                    if (!read_exact(io_, bfh,
                                    base_hdr_.postings_off + (sr.posting_off + p) * sizeof(pr),
                                    &pr, sizeof(pr))) {
                        break;
                    }
                    const mod_slot* ms = find_mod_by_id(pr.module_id);
                    if (!ms || ms->dead) continue;
                    lookup_hit& h = scr->hits[nhits++];
                    std::snprintf(h.module_name, sizeof(h.module_name), "%s", ms->rec.name);
                    h.module_id = ms->rec.module_id;
                    h.machine   = ms->rec.machine;
                    h.kind      = static_cast<mod_kind>(ms->rec.kind);
                    h.sym_type  = pr.sym_type;
                    h.sym_bind  = pr.sym_bind;
                    h.file_crc  = ms->rec.file_crc;
                }
                (void)lookup_log(machine_, nm, sr.hash1, sr.hash2, scr->hits, nhits, 16u);
                finalize_hits(scr->hits, nhits);
                if (nhits > 0u) cont = cb(nm, scr->hits, nhits, user);
            }
            io_.close(io_.ctx, bfh);
        }
    }

    // 2. Stream any log-only symbols (present in SYM*.LOG but absent from active base).
    if (cont && log_end_ > sizeof(log_header)) {
        void* lfh = io_.open_rw(io_.ctx, log_name(), kOpenRead);
        if (lfh) {
            for (uint32_t i = 0u; cont && i < kMaxModules; ++i) {
                const mod_slot& ms = mods_[i];
                if (!ms.in_use || !ms.in_log || ms.dead) continue;
                uint32_t pos = ms.log_body_off;
                for (uint32_t s = 0u; cont && s < ms.log_sym_cnt; ++s) {
                    log_sym_hdr sh{};
                    if (!read_exact(io_, lfh, pos, &sh, sizeof(sh))) break;
                    pos += sizeof(sh);
                    if (sh.name_len > 0u && sh.name_len <= kMaxSymName &&
                        read_exact(io_, lfh, pos, nb, sh.name_len)) {
                        nb[sh.name_len] = '\0';
                        const std::string_view nm(nb, sh.name_len);
                        uint32_t nbh = 0u;
                        (void)lookup_base(machine_, nm, sh.hash1, sh.hash2, scr->bhits, nbh, 1u);
                        if (nbh == 0u) {
                            uint32_t nlh = 0u;
                            (void)lookup_log(machine_, nm, sh.hash1, sh.hash2, scr->hits, nlh, 16u);
                            finalize_hits(scr->hits, nlh);
                            bool is_first = true;
                            for (uint32_t k = 0u; k < nlh; ++k) {
                                if (scr->hits[k].module_id < ms.rec.module_id) { is_first = false; break; }
                            }
                            if (is_first && nlh > 0u) cont = cb(nm, scr->hits, nlh, user);
                        }
                    }
                    pos += sh.name_len;
                }
            }
            io_.close(io_.ctx, lfh);
        }
    }

    global_mem().free(scr);
    return true;
}

db_stats sym_db::stats() const noexcept {
    db_stats st{};
    st.machine      = machine_;
    st.base_gen     = base_hdr_.generation;
    st.active_base  = active_base_;
    st.base_symbols = base_hdr_.sym_count;
    st.delta_bytes  = (log_end_ > sizeof(log_header)) ? (log_end_ - sizeof(log_header)) : 0u;
    st.delta_ops    = delta_ops_;
    st.lookups      = lookups_;
    st.hits         = hits_;
    st.compactions  = compactions_;
    {
        for (uint32_t i = 0u; i < kMaxModules; ++i) {
            if (!mods_[i].in_use || mods_[i].dead) continue;
            ++st.module_count;
            if (mods_[i].rec.kind == static_cast<uint8_t>(mod_kind::lib)) ++st.lib_count;
            else if (mods_[i].rec.kind == static_cast<uint8_t>(mod_kind::app)) ++st.app_count;
        }
    }
    return st;
}

} // namespace agy::symdb
