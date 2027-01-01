#include "agy_reloc.hpp"
#include "../core/app_heap.hpp"
#include "../core/mem_mgr.hpp"
#include "../core/sd_fat_cache.hpp"

#include "loader/arm-reloc.hpp"
#include "reloc/riscv-reloc.hpp"

#include <cstdio>
#include <cstring>

namespace agy::reloc {

namespace {

constexpr uint16_t kEtRel         = 1u;
constexpr uint32_t kShtSymtab     = 2u;
constexpr uint32_t kShtRela       = 4u;
constexpr uint32_t kShtNobits     = 8u;
constexpr uint32_t kShtRel        = 9u;
constexpr uint32_t kShtInitArray  = 14u;
constexpr uint32_t kShtFiniArray  = 15u;
constexpr uint32_t kShtArmExidx   = 0x70000001u;
constexpr uint32_t kShfWrite      = 1u;
constexpr uint32_t kShfAlloc      = 2u;
constexpr uint16_t kShnUndef      = 0u;
constexpr uint16_t kShnAbs        = 0xFFF1u;
constexpr uint8_t  kStbLocal      = 0u;
constexpr uint8_t  kSttObject = 1u; // a variable, a vtable, type information
constexpr uint8_t  kStbGlobal     = 1u;
constexpr uint8_t  kStbWeak       = 2u;

constexpr uint32_t kSymSize  = 16u;
constexpr uint32_t kRelSize  = 8u;
constexpr uint32_t kRelaSize = 12u;

inline uint32_t align_up(uint32_t v, uint32_t a) noexcept {
    return (a <= 1u) ? v : (v + a - 1u) & ~(a - 1u);
}

inline uint32_t round_up_sector(uint32_t v) noexcept {
    return align_up(v, flash_store::kSectorBytes);
}

bool name_eq_ci(const char* a, const char* b) noexcept {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

struct shdr_t {
    uint32_t name, type, flags, offset, size, link, info, addralign, entsize;
};

struct elf_meta_t {
    uint16_t machine{0};
    uint32_t shoff{0};
    uint16_t shentsize{0};
    uint16_t shnum{0};
    uint16_t shstrndx{0};
    uint16_t symtab_idx{0};
    uint16_t eh_frame_sec{0xFFFFu};
    shdr_t   sh[kMaxSections]{};
    uint32_t sec_base[kMaxSections]{};
    uint32_t pin_va[kMaxSections]{};
    bool     in_data[kMaxSections]{};
    bool     in_pin[kMaxSections]{};
    uint32_t code_bytes{0};
    uint32_t data_bytes{0};
    uint32_t exidx_entries{0};
    uint32_t exidx_off{0};
    uint32_t eh_frame_off{0};
    uint32_t eh_frame_bytes{0};
    uint32_t init_base{0}, init_count{0};
    uint32_t fini_base{0}, fini_count{0};
};

struct elf_meta_box {
    elf_meta_t* ptr{nullptr};
    elf_meta_box() noexcept {
        ptr = static_cast<elf_meta_t*>(
            global_mem().alloc(sizeof(elf_meta_t), 8u, mem_tier::any));
        if (ptr) *ptr = elf_meta_t{};
    }
    ~elf_meta_box() noexcept {
        if (ptr) global_mem().free(ptr);
    }
    elf_meta_box(const elf_meta_box&) = delete;
    elf_meta_box& operator=(const elf_meta_box&) = delete;
    explicit operator bool() const noexcept { return ptr != nullptr; }
    elf_meta_t& operator*() noexcept { return *ptr; }
    elf_meta_t* operator->() noexcept { return ptr; }
};

struct lib_cand { char name[24]; uint32_t size; };

/// Libraries of one ISA looked at on the card (16 was too few for a real card).
constexpr uint32_t kMaxCardLibs = 64u;

/// Work areas of the library search: too big for the stack, since a library
/// that needs another one is linked from inside the first one's search.
// Label differences of variable length, in the exception tables of the compiler's
// own library (libcxx.lib): SET, then SUB at the same place. The field keeps its
// length, which the assembler chose.
constexpr uint8_t kRvSetUleb128 = 60u;
constexpr uint8_t kRvSubUleb128 = 61u;

bool apply_rv_uleb128(bool sub, uint8_t* p, uint32_t v) noexcept {
    uint32_t n = 1u, old = p[0] & 0x7Fu;
    while ((p[n - 1u] & 0x80u) != 0u) {
        if (n == 5u) return false; // Longer than 32 bits.
        old |= static_cast<uint32_t>(p[n] & 0x7Fu) << (7u * n);
        ++n;
    }
    v = sub ? old - v : v;
    for (uint32_t i = 0u; i < n; ++i, v >>= 7u) {
        p[i] = static_cast<uint8_t>((p[i] & 0x80u) | (v & 0x7Fu));
    }
    return true;
}

struct search_scratch {
    lib_cand         cands[kMaxCardLibs];
    char             nb[384];
    char             lnb[384];
    flash_obj_header hdr;
};

struct search_box {
    search_scratch* ptr{nullptr};
    search_box() noexcept {
        ptr = static_cast<search_scratch*>(
            global_mem().alloc(sizeof(search_scratch), 8u, mem_tier::any));
        if (ptr) *ptr = search_scratch{};
    }
    ~search_box() noexcept { if (ptr) global_mem().free(ptr); }
    search_box(const search_box&) = delete;
    search_box& operator=(const search_box&) = delete;
};

/// Keeps extents from being evicted until the end of the scope.
struct pin_scope {
    flash_store& store;
    uint32_t     off[kMaxAttachedLibs + 1u]{};
    uint32_t     n{0};
    explicit pin_scope(flash_store& s) noexcept : store(s) {}
    ~pin_scope() noexcept { while (n > 0u) store.unpin_extent(off[--n]); }
    pin_scope(const pin_scope&) = delete;
    pin_scope& operator=(const pin_scope&) = delete;
    void add(uint32_t extent_off) noexcept {
        if (n >= kMaxAttachedLibs + 1u) return;
        store.pin_extent(extent_off);
        off[n++] = extent_off;
    }
};

bool src_read(loader::byte_source& s, uint32_t off, void* dst, uint32_t len) noexcept {
    if (len == 0u) return true;
    auto r = s.read_at(off, std::span<std::byte>(static_cast<std::byte*>(dst), len));
    return static_cast<bool>(r);
}

status parse_elf_sections(loader::byte_source& src, uint16_t want_machine,
                          elf_meta_t& out) noexcept {
    out = elf_meta_t{};
    if (src.size() < 52u) return status::not_elf;
    uint8_t eh[52];
    if (!src_read(src, 0u, eh, 52u)) return status::io_error;
    if (eh[0] != 0x7Fu || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F') return status::not_elf;
    const uint16_t type    = rd16_le(eh + 16);
    const uint16_t machine = rd16_le(eh + 18);
    if (type != kEtRel) return status::bad_section;
    if (want_machine != 0u && machine != want_machine) return status::bad_machine;
    if (machine != kMachineArm && machine != kMachineRiscv) return status::bad_machine;

    out.machine   = machine;
    out.shoff     = rd32_le(eh + 32);
    out.shentsize = rd16_le(eh + 46);
    out.shnum     = rd16_le(eh + 48);
    out.shstrndx  = rd16_le(eh + 50);
    if (out.shnum == 0u || out.shnum > kMaxSections || out.shentsize < 40u) {
        return status::bad_section;
    }
    if (uint64_t(out.shoff) + uint64_t(out.shnum) * out.shentsize > src.size()) {
        return status::bad_section;
    }

    for (uint16_t i = 0u; i < out.shnum; ++i) {
        uint8_t b[40];
        if (!src_read(src, out.shoff + uint32_t(i) * out.shentsize, b, 40u)) {
            return status::io_error;
        }
        shdr_t& s = out.sh[i];
        s.name      = rd32_le(b + 0);
        s.type      = rd32_le(b + 4);
        s.flags     = rd32_le(b + 8);
        s.offset    = rd32_le(b + 16);
        s.size      = rd32_le(b + 20);
        s.link      = rd32_le(b + 24);
        s.info      = rd32_le(b + 28);
        s.addralign = rd32_le(b + 32);
        s.entsize   = rd32_le(b + 36);
        if (s.type == kShtSymtab) out.symtab_idx = i;
    }
    // Locate .eh_frame (RISC-V DWARF unwind tables) via section header string table.
    if (out.shstrndx < out.shnum && out.sh[out.shstrndx].size > 0u) {
        const shdr_t& shstr = out.sh[out.shstrndx];
        for (uint16_t i = 0u; i < out.shnum; ++i) {
            const shdr_t& s = out.sh[i];
            if (!(s.flags & kShfAlloc) || (s.flags & kShfWrite) || s.size == 0u) continue;
            if (s.name >= shstr.size) continue;
            char sn[32]{};
            uint32_t take = shstr.size - s.name;
            if (take > sizeof(sn) - 1u) take = sizeof(sn) - 1u;
            if (src_read(src, shstr.offset + s.name, sn, take) &&
                std::strcmp(sn, ".eh_frame") == 0) {
                out.eh_frame_sec = i;
                break;
            }
        }
    }
    return out.symtab_idx ? status::ok : status::bad_section;
}

bool read_strtab_name(loader::byte_source& src, const shdr_t& strtab, uint32_t no,
                      char* buf, uint32_t cap, std::string_view& out) noexcept {
    if (no >= strtab.size || cap == 0u) return false;
    uint32_t take = strtab.size - no;
    if (take > cap) take = cap;
    if (!src_read(src, strtab.offset + no, buf, take)) return false;
    for (uint32_t i = 0u; i < take; ++i) {
        if (buf[i] == '\0') {
            out = std::string_view(buf, i);
            return true;
        }
    }
    return false;
}

void place_sections(elf_meta_t& em, uint32_t code_run, uint32_t data_run) noexcept {
    uint32_t cu = 0u, du = 0u, ex = 0u;
    std::memset(em.in_data, 0, sizeof(em.in_data));
    em.init_base = em.init_count = em.fini_base = em.fini_count = 0u;
    em.eh_frame_off = em.eh_frame_bytes = 0u;
    for (uint16_t i = 0u; i < em.shnum; ++i) {
        const shdr_t& s = em.sh[i];
        em.sec_base[i] = 0u;
        if (!(s.flags & kShfAlloc)) continue;
        if (em.in_pin[i]) {
            em.sec_base[i] = em.pin_va[i];
            continue;
        }
        const bool to_data = (s.flags & kShfWrite) != 0u;
        uint32_t&  used    = to_data ? du : cu;
        const uint32_t al  = s.addralign ? s.addralign : 4u;
        used = align_up(used, al);
        em.sec_base[i] = (to_data ? data_run : code_run) + used;
        if (to_data) em.in_data[i] = true;
        if (!to_data && s.type == kShtArmExidx) ex += s.size / 8u;
        if (s.type == kShtInitArray && s.size >= 4u) {
            em.init_base  = em.sec_base[i];
            em.init_count = s.size / 4u;
        }
        if (s.type == kShtFiniArray && s.size >= 4u) {
            em.fini_base  = em.sec_base[i];
            em.fini_count = s.size / 4u;
        }
        if (!to_data && i == em.eh_frame_sec && s.size > 0u) {
            // Reserve a 4-byte zero FDE terminator right after .eh_frame in Flash XIP!
            em.eh_frame_off   = em.sec_base[i] - code_run;
            em.eh_frame_bytes = s.size + 4u;
            used += s.size + 4u;
        } else {
            used += s.size;
        }
    }
    em.exidx_off     = align_up(cu, 8u);
    em.exidx_entries = ex;
    em.code_bytes    = em.exidx_off + ex * 8u;
    em.data_bytes    = du;
}

inline uint32_t prel31_target(uint32_t where, uint32_t w) noexcept {
    const uint32_t a = (w & 0x40000000u) ? (w | 0x80000000u) : (w & 0x7FFFFFFFu);
    return where + a;
}

struct exidx_pair { uint32_t fn, tab; };

void sort_exidx(exidx_pair* arr, uint32_t n) noexcept {
    if (n < 2u) return;
    // Iterative in-place heapsort (O(n log n), zero stack growth).
    auto sift = [&](uint32_t root, uint32_t end) {
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            if (child + 1u < end && arr[child + 1u].fn > arr[child].fn) ++child;
            if (arr[root].fn >= arr[child].fn) break;
            exidx_pair tmp = arr[root];
            arr[root]      = arr[child];
            arr[child]     = tmp;
            root           = child;
        }
    };
    for (uint32_t i = n / 2u; i > 0u; ) { --i; sift(i, n); }
    for (uint32_t end = n; end > 1u; ) {
        --end;
        exidx_pair tmp = arr[0];
        arr[0]         = arr[end];
        arr[end]       = tmp;
        sift(0u, end);
    }
}

struct hi20_cache {
    uint32_t site[16]{};
    uint32_t val[16]{};
    uint32_t n{0};
    void push(uint32_t s, uint32_t v) noexcept {
        const uint32_t i = n % 16u;
        site[i] = s;
        val[i]  = v;
        if (n < 16u) ++n;
    }
    bool find(uint32_t s, uint32_t& out) const noexcept {
        for (uint32_t i = 0u; i < n; ++i) {
            if (site[i] == s) { out = val[i]; return true; }
        }
        return false;
    }
};

struct sector_writer {
    flash_store* store;
    uint32_t     extent_off;
    uint32_t     cur_off;   ///< Relative byte offset from extent_off
    uint32_t     fill;
    uint8_t*     buf;       ///< 4 KB staging buffer

    bool append(const void* data, uint32_t len) noexcept {
        const auto* p = static_cast<const uint8_t*>(data);
        while (len > 0u) {
            uint32_t take = flash_store::kSectorBytes - fill;
            if (take > len) take = len;
            std::memcpy(buf + fill, p, take);
            fill += take;
            p    += take;
            len  -= take;
            if (fill == flash_store::kSectorBytes) {
                if (!store->erase_and_program_sector(extent_off + cur_off, buf)) return false;
                cur_off += flash_store::kSectorBytes;
                fill     = 0u;
            }
        }
        return true;
    }

    bool append_zeros(uint32_t len) noexcept {
        uint8_t z[64]{};
        while (len > 0u) {
            uint32_t take = (len < sizeof(z)) ? len : static_cast<uint32_t>(sizeof(z));
            if (!append(z, take)) return false;
            len -= take;
        }
        return true;
    }

    bool flush_padded() noexcept {
        if (fill == 0u) return true;
        std::memset(buf + fill, 0xFF, flash_store::kSectorBytes - fill);
        if (!store->erase_and_program_sector(extent_off + cur_off, buf)) return false;
        cur_off += flash_store::kSectorBytes;
        fill     = 0u;
        return true;
    }
};

} // namespace

const char* status_name(status s) noexcept {
    switch (s) {
        case status::ok:                return "ok";
        case status::not_elf:           return "not_elf";
        case status::bad_machine:       return "bad_machine";
        case status::bad_section:       return "bad_section";
        case status::out_of_memory:     return "out_of_memory";
        case status::duplicate_symbol:  return "duplicate_symbol";
        case status::symbol_not_found:  return "symbol_not_found";
        case status::unsupported_reloc: return "unsupported_reloc";
        case status::flash_error:       return "flash_error";
        case status::io_error:          return "io_error";
        case status::too_many_libs:     return "too_many_libs";
        case status::too_many_veneers:  return "too_many_veneers";
        case status::bad_header:        return "bad_header";
        case status::data_import:       return "data_import";
    }
    return "unknown";
}

// ============================================================================
// sym_index: O(1) FNV-1a open-addressed symbol table with ELF ODR precedence
// ============================================================================

/// Another kind of hash than FNV-1a (Murmur3's steps), so that the two do not fail together.
static uint32_t second_hash(std::string_view s) noexcept {
    uint32_t h = 0x9747B28Cu;
    for (const char c : s) {
        uint32_t k = static_cast<uint8_t>(c) * 0xCC9E2D51u;
        k = (k << 15 | k >> 17) * 0x1B873593u;
        h ^= k;
        h = (h << 13 | h >> 19) * 5u + 0xE6546B64u;
    }
    return h;
}

sym_index::~sym_index() { destroy(); }

void sym_index::destroy() noexcept {
    if (slots_) global_mem().free(slots_);
    slots_ = nullptr;
    cap_ = count_ = 0u;
}

bool sym_index::init(uint32_t capacity_pow2) noexcept {
    destroy();
    if (capacity_pow2 < 32u || (capacity_pow2 & (capacity_pow2 - 1u)) != 0u) return false;
    slots_ = static_cast<slot_t*>(global_mem().alloc(capacity_pow2 * sizeof(slot_t), 8u, mem_tier::any));
    if (!slots_) return false;
    std::memset(slots_, 0, capacity_pow2 * sizeof(slot_t));
    cap_       = capacity_pow2;
    count_     = 0u;
    lookups_   = 0u;
    probes_    = 0u;
    weak_overrides_ = 0u;
    return true;
}

status sym_index::insert(std::string_view name, uint32_t addr, bind_t bind,
                         bool allow_override) noexcept {
    if (!slots_ || name.empty() || count_ * 4u >= cap_ * 3u) return status::out_of_memory;
    const uint32_t h    = fnv1a_32(name.data(), name.size());
    const uint32_t h2   = second_hash(name);
    const uint32_t mask = cap_ - 1u;
    uint32_t       idx  = h & mask;

    for (uint32_t step = 0u; step < cap_; ++step) {
        slot_t& sl = slots_[idx];
        if (!sl.used) {
            sl = slot_t{h, addr, h2, static_cast<uint16_t>(name.size()),
                        static_cast<uint8_t>(bind), 1u};
            ++count_;
            return status::ok;
        }
        if (sl.hash == h && sl.hash2 == h2 && sl.name_len == name.size()) {
            const auto existing = static_cast<bind_t>(sl.bind);
            if (bind == bind_t::global && existing == bind_t::weak) {
                // ELF ODR rule: strong STB_GLOBAL overrides STB_WEAK!
                sl.addr = addr;
                sl.bind = static_cast<uint8_t>(bind_t::global);
                ++weak_overrides_;
                return status::ok;
            }
            if (bind == bind_t::weak) {
                // Canonical ODR: keep first weak or strong definition.
                return status::ok;
            }
            if (allow_override || sl.addr == addr) {
                sl.addr = addr;
                sl.bind = static_cast<uint8_t>(bind);
                return status::ok;
            }
            return status::duplicate_symbol;
        }
        idx = (idx + 1u) & mask;
    }
    return status::out_of_memory;
}

bool sym_index::find(std::string_view name, uint32_t& out_addr, bind_t* out_bind) const noexcept {
    if (!slots_ || name.empty()) return false;
    ++lookups_;
    const uint32_t h    = fnv1a_32(name.data(), name.size());
    const uint32_t h2   = second_hash(name);
    const uint32_t mask = cap_ - 1u;
    uint32_t       idx  = h & mask;
    for (uint32_t step = 0u; step < cap_; ++step) {
        ++probes_;
        const slot_t& sl = slots_[idx];
        if (!sl.used) return false;
        if (sl.hash == h && sl.hash2 == h2 && sl.name_len == name.size()) {
            out_addr = sl.addr;
            if (out_bind) *out_bind = static_cast<bind_t>(sl.bind);
            return true;
        }
        idx = (idx + 1u) & mask;
    }
    return false;
}

// ============================================================================
// loader_engine
// ============================================================================

bool loader_engine::init(const loader_config& cfg) noexcept {
    if (!cfg.flash) return false;
    cfg_ = cfg;
    std::memset(veneers_, 0, sizeof(veneers_));
    std::memset(data_slots_, 0, sizeof(data_slots_));
    std::memset(shlibs_, 0, sizeof(shlibs_));
    std::memset(apps_, 0, sizeof(apps_));
    veneer_count_     = 0u;
    data_slot_count_  = 0u;
    data_page_count_  = 0u;
    sym_lookups_      = 0u;
    sym_probes_       = 0u;
    weak_overrides_   = 0u;
    shlib_links_      = 0u;
    shlib_cache_hits_ = 0u;
    app_links_        = 0u;
    app_cache_hits_   = 0u;

    if (cfg.veneer_sram_buf) {
        veneer_mem_      = cfg.veneer_sram_buf;
        owns_veneer_mem_ = false;
    } else {
        veneer_mem_ = static_cast<uint8_t*>(
            global_mem().alloc(kMaxVeneerSlots * kVeneerStride, 16u, mem_tier::sram_only));
        if (!veneer_mem_) return false;
        owns_veneer_mem_ = true;
    }
    std::memset(veneer_mem_, 0, kMaxVeneerSlots * kVeneerStride);
    veneer_run_base_ = cfg.veneer_run_base
                           ? cfg.veneer_run_base
                           : static_cast<uint32_t>(reinterpret_cast<uintptr_t>(veneer_mem_));

    // Rehydrate already-cached FK_SHLIB handles from persistent Flash directory
    // so warm boots immediately know existing single-copy libraries & veneers!
    for (uint32_t i = 0u; i < flash_store::kMaxEntries; ++i) {
        const flash_dir_entry* e = cfg_.flash->entry_at(i);
        // An entry of another firmware holds that firmware's addresses: not used.
        if (!e || e->kind != static_cast<uint8_t>(flash_kind::shlib) || e->machine != cfg_.machine ||
            e->build_id != cfg_.flash->build_id()) {
            continue;
        }
        const uint8_t* raw = cfg_.flash->xip_ptr(e->extent_off);
        if (!raw) continue;
        flash_obj_header hdr{};
        std::memcpy(&hdr, raw, sizeof(hdr));
        if (hdr.magic != kObjMagic || hdr.kind != static_cast<uint32_t>(flash_kind::shlib)) {
            continue;
        }
        // Re-register any late-bound veneer & data slots persisted by this FK_SHLIB.
        if (hdr.import_count > 0u) {
            const uint8_t* iblob = cfg_.flash->xip_ptr(e->extent_off + hdr.import_off);
            if (iblob) {
                for (uint32_t j = 0u; j < hdr.import_count; ++j) {
                    flash_import_rec rec{};
                    std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
                    if (rec.name_off >= hdr.import_bytes) continue;
                    const char* nm = reinterpret_cast<const char*>(iblob + rec.name_off);
                    if (rec.veneer_slot & kImportIsData) {
                        const data_ref r = data_ref::unpack(rec.veneer_slot);
                        if (!r.valid()) continue;
                        auto& ds = data_slots_[r.slot];
                        if (r.page + 1u > data_page_count_) data_page_count_ = r.page + 1u;
                        if (r.slot + 1u > data_slot_count_) data_slot_count_ = r.slot + 1u;
                        if (ds.in_use && ds.pages >= r.pages) continue; // Two libraries: the larger place.
                        ds.in_use = true;
                        ds.hash   = rec.hash;
                        ds.page   = static_cast<uint16_t>(r.page);
                        ds.pages  = static_cast<uint16_t>(r.pages);
                        std::snprintf(ds.name, sizeof(ds.name), "%s", nm);
                        continue;
                    }
                    if (rec.veneer_slot < kMaxVeneerSlots) {
                        auto& vs       = veneers_[rec.veneer_slot];
                        vs.in_use      = true;
                        vs.hash        = rec.hash;
                        vs.machine     = cfg_.machine;
                        std::snprintf(vs.name, sizeof(vs.name), "%s", nm);
                        if (rec.veneer_slot + 1u > veneer_count_) {
                            veneer_count_ = rec.veneer_slot + 1u;
                        }
                        if (cfg_.unresolved_trap_addr) {
                            emit_veneer_direct(cfg_.machine,
                                               veneer_mem_ + rec.veneer_slot * kVeneerStride,
                                               cfg_.unresolved_trap_addr);
                            vs.mode          = veneer_mode::direct_fast;
                            vs.direct_target = cfg_.unresolved_trap_addr;
                        }
                    }
                }
            }
        }
    }
    return true;
}

void loader_engine::shutdown() noexcept {
    for (uint32_t i = 0u; i < kMaxActiveApps; ++i) {
        if (apps_[i].active) unload_app(&apps_[i]);
    }
    if (owns_veneer_mem_ && veneer_mem_) {
        global_mem().free(veneer_mem_);
    }
    veneer_mem_      = nullptr;
    owns_veneer_mem_ = false;
}

bool loader_engine::get_or_alloc_veneer(std::string_view name, uint32_t& out_slot,
                                        uint32_t& out_exec_addr) noexcept {
    const uint32_t h = fnv1a_32(name.data(), name.size());
    for (uint32_t k = 0u; k < veneer_count_; ++k) {
        if (veneers_[k].in_use && veneers_[k].hash == h &&
            std::strlen(veneers_[k].name) == name.size() &&
            std::memcmp(veneers_[k].name, name.data(), name.size()) == 0) {
            out_slot      = k;
            out_exec_addr = veneer_exec_addr(cfg_.machine, veneer_run_base_ + k * kVeneerStride);
            return true;
        }
    }
    if (veneer_count_ >= kMaxVeneerSlots) return false;
    const uint32_t k = veneer_count_++;
    veneer_slot_t& vs = veneers_[k];
    vs          = veneer_slot_t{};
    vs.in_use   = true;
    vs.hash     = h;
    vs.machine  = cfg_.machine;
    const size_t cp = (name.size() < sizeof(vs.name) - 1u) ? name.size() : (sizeof(vs.name) - 1u);
    std::memcpy(vs.name, name.data(), cp);
    vs.name[cp] = '\0';

    const uint32_t init_target = cfg_.unresolved_trap_addr;
    emit_veneer_direct(cfg_.machine, veneer_mem_ + k * kVeneerStride, init_target);
    veneer_sync_icache(veneer_mem_ + k * kVeneerStride, kVeneerStride);
    vs.mode          = veneer_mode::direct_fast;
    vs.direct_target = init_target;

    out_slot      = k;
    out_exec_addr = veneer_exec_addr(cfg_.machine, veneer_run_base_ + k * kVeneerStride);
    return true;
}

bool loader_engine::find_data_slot(std::string_view name, data_ref& out) const noexcept {
    const uint32_t h = fnv1a_32(name.data(), name.size());
    for (uint32_t k = 0u; k < data_slot_count_; ++k) {
        const data_slot_t& ds = data_slots_[k];
        if (ds.in_use && ds.hash == h && name == ds.name) {
            out = data_ref{k, ds.page, ds.pages};
            return true;
        }
    }
    return false;
}

bool loader_engine::get_or_alloc_data_slot(std::string_view name, uint32_t bytes, data_ref& out) noexcept {
    uint32_t pages = round_up_sector(bytes ? bytes : 1u) / flash_store::kSectorBytes;
    const bool known = find_data_slot(name, out);
    if (known && out.pages >= pages) return true;
    if (name.size() >= sizeof(data_slots_[0].name) || pages > kMaxDataPages - data_page_count_ ||
        (!known && data_slot_count_ >= kMaxDataSlots) ||
        cfg_.share_va_end < cfg_.share_va_base + (kMaxDataPages + 1u) * flash_store::kSectorBytes) {
        return false;
    }
    // A slot that grows leaves its old pages unused: an idle library may still
    // have their address. It is linked again before an app uses it.
    const uint32_t k = known ? out.slot : data_slot_count_++;
    data_page_count_ += pages;
    data_slot_t& ds = data_slots_[k];
    ds              = data_slot_t{};
    ds.in_use       = true;
    ds.hash         = fnv1a_32(name.data(), name.size());
    ds.page         = static_cast<uint16_t>(data_page_count_ - 1u);
    ds.pages        = static_cast<uint16_t>(pages);
    std::memcpy(ds.name, name.data(), name.size());
    out = data_ref{k, ds.page, ds.pages};
    return true;
}

void loader_engine::recompute_veneer(uint32_t k) noexcept {
    if (k >= veneer_count_ || !veneers_[k].in_use) return;
    veneer_slot_t& vs = veneers_[k];

    uint32_t first_target = 0u;
    bool     have_first   = false;
    bool     conflict     = false;

    for (uint32_t a = 0u; a < kMaxActiveApps; ++a) {
        if (!vs.app_bound[a]) continue;
        if (!have_first) {
            first_target = vs.app_targets[a];
            have_first   = true;
        } else if (vs.app_targets[a] != first_target) {
            conflict = true;
            break;
        }
    }

    uint8_t* slot_ptr = veneer_mem_ + k * kVeneerStride;
    if (conflict) {
        // Mode B: multiple concurrent apps define DIFFERENT targets -> per-ASID dispatch!
        const uint32_t asid_va = cfg_.asid_veneer_va + k * 4u;
        emit_veneer_asid(cfg_.machine, slot_ptr, asid_va);
        vs.mode          = veneer_mode::asid_indirect;
        vs.direct_target = 0u;
    } else {
        // Mode A: single active target (or identical targets) -> ~12 ns direct fast path!
        const uint32_t tgt = have_first ? first_target : cfg_.unresolved_trap_addr;
        emit_veneer_direct(cfg_.machine, slot_ptr, tgt);
        vs.mode          = veneer_mode::direct_fast;
        vs.direct_target = tgt;
    }
    veneer_sync_icache(slot_ptr, kVeneerStride);
}

bool loader_engine::find_obj_export(const flash_obj_header& hdr, uint32_t extent_off,
                                    std::string_view name, uint32_t& out_addr,
                                    bool* out_is_data) const noexcept {
    if (hdr.export_count == 0u) return false;
    const uint8_t* blob = cfg_.flash->xip_ptr(extent_off + hdr.export_off);
    if (!blob) return false;
    const uint32_t h = fnv1a_32(name.data(), name.size());
    for (uint32_t i = 0u; i < hdr.export_count; ++i) {
        flash_export_rec rec{};
        std::memcpy(&rec, blob + i * sizeof(rec), sizeof(rec));
        const uint32_t noff = rec.name_off & ~kExportIsData;
        if (rec.hash != h || noff >= hdr.export_bytes) continue;
        const char* s = reinterpret_cast<const char*>(blob + noff);
        if (std::strlen(s) == name.size() && std::memcmp(s, name.data(), name.size()) == 0) {
            out_addr = rec.addr;
            if (out_is_data) *out_is_data = (rec.name_off & kExportIsData) != 0u;
            return true;
        }
    }
    return false;
}

status loader_engine::bind_app_veneers(app_instance& app) noexcept {
    const uint16_t slot_id = app.asid_slot;
    for (uint32_t li = 0u; li < app.nlibs; ++li) {
        const shlib_handle* sh = app.libs[li];
        if (!sh || sh->hdr.import_count == 0u) continue;
        const uint8_t* iblob = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr.import_off);
        if (!iblob) return status::flash_error;
        for (uint32_t j = 0u; j < sh->hdr.import_count; ++j) {
            flash_import_rec rec{};
            std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
            if (rec.veneer_slot & kImportIsData) {
                continue; // Bound per-ASID via app.hdr.data_map_* in tlb-smmu.
            }
            if (rec.veneer_slot >= kMaxVeneerSlots || rec.name_off >= sh->hdr.import_bytes) {
                return status::flash_error;
            }
            const char*      sym_name = reinterpret_cast<const char*>(iblob + rec.name_off);
            uint32_t         resolved = cfg_.unresolved_trap_addr; // Guarded fallback for subset apps!
            bool             is_data  = false;
            (void)find_obj_export(app.hdr, app.extent_off, sym_name, resolved, &is_data);

            // Also check other attached libraries (in case LibB satisfies LibA's late import).
            if (resolved == cfg_.unresolved_trap_addr) {
                for (uint32_t lj = 0u; lj < app.nlibs; ++lj) {
                    if (lj != li && find_obj_export(app.libs[lj]->hdr, app.libs[lj]->extent_off,
                                                    sym_name, resolved, &is_data)) {
                        break;
                    }
                }
            }

            // The library holds the address of a jump. That serves a call, but
            // reading a variable or type information there would read code.
            if (is_data) {
                std::snprintf(last_symbol_, sizeof(last_symbol_), "%s", sym_name);
                return status::data_import;
            }

            // Write per-ASID slot in the app's tlb-smmu space (0x61B00000 + k*4).
            if (cfg_.tlb.write_asid_slot) {
                if (!cfg_.tlb.write_asid_slot(cfg_.tlb.ctx, app.tlb_space,
                                              cfg_.asid_veneer_va, rec.veneer_slot, resolved)) {
                    return status::flash_error;
                }
            }

            auto& vs                = veneers_[rec.veneer_slot];
            vs.app_targets[slot_id] = resolved;
            vs.app_bound[slot_id]   = true;
            recompute_veneer(rec.veneer_slot);
        }
    }
    return status::ok;
}

void loader_engine::unbind_app_veneers(app_instance& app) noexcept {
    const uint16_t slot_id = app.asid_slot;
    for (uint32_t k = 0u; k < veneer_count_; ++k) {
        if (veneers_[k].in_use && veneers_[k].app_bound[slot_id]) {
            veneers_[k].app_bound[slot_id]   = false;
            veneers_[k].app_targets[slot_id] = 0u;
            recompute_veneer(k);
        }
    }
}

shlib_handle* loader_engine::find_shlib(const char* lib_name) noexcept {
    for (auto& sh : shlibs_) {
        if (sh.in_use && sh.machine == cfg_.machine && name_eq_ci(sh.name, lib_name)) {
            return &sh;
        }
    }
    return nullptr;
}

status loader_engine::link_single_object(const char* name, flash_kind kind,
                                         loader::byte_source& src, uint32_t file_size,
                                         uint32_t key_crc, shlib_handle* const* deps,
                                         uint32_t ndep, uint32_t data_run_override,
                                         uint8_t* data_stage_buf, uint32_t data_stage_cap,
                                         uint32_t& out_extent_off,
                                         flash_obj_header& out_hdr, link_step step,
                                         flash_dir_entry* out_entry) noexcept {
    elf_meta_box em_box;
    if (!em_box) return status::out_of_memory;
    elf_meta_t& em = *em_box;
    if (auto st = parse_elf_sections(src, cfg_.machine, em); st != status::ok) return st;

    const shdr_t& symtab = em.sh[em.symtab_idx];
    if (symtab.link >= em.shnum) return status::bad_section;
    const shdr_t& strtab = em.sh[symtab.link];
    const uint32_t sym_stride = (symtab.entsize >= kSymSize) ? symtab.entsize : kSymSize;
    const uint32_t nsyms      = symtab.size / sym_stride;

    // For FK_APP: pin any App variable / RTTI section imported as data by a .lib
    // onto its reserved per-ASID tlb-smmu page before placing sections.
    uint32_t pin_bytes = 0u; // all of them, each in whole pages
    if (kind == flash_kind::app && ndep > 0u) {
        struct req_t { uint32_t hash; uint32_t va; uint32_t bytes; const char* name; };
        req_t    reqs[kMaxAppDataMaps]{};
        uint32_t nreq = 0u;
        for (uint32_t d = 0u; d < ndep; ++d) {
            const shlib_handle* sh = deps[d];
            if (!sh || sh->hdr.import_count == 0u) continue;
            const uint8_t* iblob = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr.import_off);
            if (!iblob) return status::flash_error;
            for (uint32_t j = 0u; j < sh->hdr.import_count; ++j) {
                flash_import_rec rec{};
                std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
                if (!(rec.veneer_slot & kImportIsData) || rec.name_off >= sh->hdr.import_bytes) continue;
                const data_ref dref = data_ref::unpack(rec.veneer_slot);
                if (!dref.valid()) return status::flash_error;
                const uint32_t va = data_va(dref);
                bool dup = false;
                for (uint32_t r = 0u; r < nreq; ++r) {
                    if (reqs[r].va == va) { dup = true; break; }
                }
                if (!dup) {
                    if (nreq >= kMaxAppDataMaps) return status::too_many_veneers;
                    reqs[nreq++] = req_t{rec.hash, va, dref.pages * flash_store::kSectorBytes,
                                         reinterpret_cast<const char*>(iblob + rec.name_off)};
                }
            }
        }
        if (nreq > 0u) {
            for (uint32_t si = 1u; si < nsyms; ++si) {
                uint8_t se[kSymSize];
                if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) return status::io_error;
                const uint8_t  bind  = se[12] >> 4;
                const uint8_t  stype = se[12] & 0xFu;
                const uint16_t shndx = rd16_le(se + 14);
                const uint32_t no    = rd32_le(se + 0);
                const uint32_t val   = rd32_le(se + 4);
                if (bind == kStbLocal || stype != kSttObject || shndx == kShnUndef ||
                    shndx == kShnAbs || shndx >= em.shnum || no == 0u) {
                    continue;
                }
                char nb[384];
                std::string_view nm;
                if (!read_strtab_name(src, strtab, no, nb, sizeof(nb), nm)) continue;
                const uint32_t h = fnv1a_32(nm.data(), nm.size());
                for (uint32_t r = 0u; r < nreq; ++r) {
                    if (reqs[r].hash != h || nm != reqs[r].name) continue;
                    // Must sit at offset 0 of its own section (-fdata-sections).
                    if (val != 0u || em.sh[shndx].size > reqs[r].bytes ||
                        (em.in_pin[shndx] && em.pin_va[shndx] != reqs[r].va)) {
                        std::snprintf(last_symbol_, sizeof(last_symbol_), "%s", reqs[r].name);
                        return status::data_import;
                    }
                    if (!em.in_pin[shndx]) {
                        em.in_pin[shndx]  = true;
                        em.pin_va[shndx]  = reqs[r].va;
                        pin_bytes += round_up_sector(em.sh[shndx].size);
                    }
                }
            }
        }
    }

    // Measure pass (code_run = 0, data_run = 0) to know exact code/data/exidx sizes.
    place_sections(em, 0u, 0u);

    // Count exports and late-bound imports (for Flash layout sizing).
    uint32_t nexp = 0u, exp_str_bytes = 0u;
    uint32_t nimp = 0u, imp_str_bytes = 0u;

    // Pre-populate temporary symbol index with attached deps first to tell what is external.
    // Count first: this module's names, and of the libraries only the names that
    // this module has too (by a filter on the hash; a few more may pass).
    uint32_t idx_n = 0u;
    uint32_t filter[64]{};
    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t se[kSymSize];
        if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) return status::io_error;
        if ((se[12] >> 4) == kStbLocal || rd32_le(se + 0) == 0u) continue;
        char             nb[384];
        std::string_view nm;
        if (!read_strtab_name(src, strtab, rd32_le(se + 0), nb, sizeof(nb), nm)) continue;
        const uint32_t h = fnv1a_32(nm.data(), nm.size());
        filter[(h >> 5) & 63u] |= 1u << (h & 31u);
        ++idx_n;
    }
    auto each_lib_name = [&](auto&& fn) -> bool {
        for (uint32_t d = 0u; d < ndep; ++d) {
            const shlib_handle* sh = deps[d];
            if (!sh || sh->hdr.export_count == 0u) continue;
            const uint8_t* eblob = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr.export_off);
            if (!eblob) return false;
            for (uint32_t i = 0u; i < sh->hdr.export_count; ++i) {
                flash_export_rec rec{};
                std::memcpy(&rec, eblob + i * sizeof(rec), sizeof(rec));
                const uint32_t noff = rec.name_off & ~kExportIsData;
                if (noff >= sh->hdr.export_bytes) continue;
                if (!(filter[(rec.hash >> 5) & 63u] & (1u << (rec.hash & 31u)))) continue;
                fn(std::string_view(reinterpret_cast<const char*>(eblob + noff)), rec.addr);
            }
        }
        return true;
    };
    if (!each_lib_name([&](std::string_view, uint32_t) { ++idx_n; })) {
        return status::flash_error;
    }
    uint32_t idx_cap = 128u;
    while (idx_cap * 3u <= (idx_n + 1u) * 4u) idx_cap <<= 1u;
    sym_index symidx;
    if (!symidx.init(idx_cap)) return status::out_of_memory;

    // Insert all attached FK_SHLIB exports into sym_index in O(E).
    status idx_st = status::ok;
    (void)each_lib_name([&](std::string_view sn, uint32_t addr) {
        const auto st = symidx.insert(sn, addr, sym_index::bind_t::global, true);
        if (st != status::ok) idx_st = st;
    });
    if (idx_st != status::ok) return idx_st;

    // Scan this module's .symtab to count exports and (for FK_SHLIB) late-bound app imports.
    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t se[kSymSize];
        if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) return status::io_error;
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        if (bind == kStbLocal || no == 0u) continue;
        char nb[384];
        std::string_view nm;
        if (!read_strtab_name(src, strtab, no, nb, sizeof(nb), nm)) continue;
        if (shndx != kShnUndef) {
            ++nexp;
            exp_str_bytes += static_cast<uint32_t>(nm.size() + 1u);
        } else if (kind == flash_kind::shlib) {
            uint32_t dummy = 0u;
            bool known = symidx.find(nm, dummy);
            if (!known && cfg_.runtime.find) known = cfg_.runtime.find(cfg_.runtime.ctx, nm, dummy);
            if (!known) {
                ++nimp;
                imp_str_bytes += static_cast<uint32_t>(nm.size() + 1u);
            }
        }
    }

    const uint32_t exp_bytes  = nexp * sizeof(flash_export_rec) + exp_str_bytes;
    const uint32_t imp_bytes  = nimp * sizeof(flash_import_rec) + imp_str_bytes;
    const uint32_t share_sz   = (kind == flash_kind::shlib)
                                    ? round_up_sector(em.data_bytes ? em.data_bytes : flash_store::kSectorBytes)
                                    : em.data_bytes;
    const uint32_t code_off   = flash_store::kSectorBytes;
    const uint32_t exp_off    = round_up_sector(code_off + em.code_bytes);
    const uint32_t imp_off    = round_up_sector(exp_off + exp_bytes);
    const uint32_t tpl_off    = round_up_sector(imp_off + imp_bytes);
    const uint32_t dmap_off   = round_up_sector(tpl_off + share_sz);
    const uint32_t total_ext  = dmap_off + pin_bytes;

    uint32_t extent_off = out_extent_off;
    uint32_t data_run   = data_run_override;
    if (step == link_step::finish) {
        // The plan knew fewer of the others, so it counted at least as many imports.
        if (total_ext > cfg_.flash->reserved_bytes(extent_off)) return status::flash_error;
    } else if (!cfg_.flash->alloc_extent(total_ext, extent_off)) {
        return status::flash_error;
    }
    if (kind == flash_kind::shlib && step != link_step::finish) {
        const uint32_t shlib_va_end =
            (cfg_.share_va_end > kMaxDataPages * flash_store::kSectorBytes)
                ? (cfg_.share_va_end - kMaxDataPages * flash_store::kSectorBytes)
                : cfg_.share_va_end;
        if (!cfg_.flash->alloc_share_va(cfg_.share_va_base, shlib_va_end, share_sz, data_run)) {
            return status::out_of_memory;
        }
    }
    if (step == link_step::plan && !cfg_.flash->reserve(extent_off, total_ext, data_run, share_sz)) {
        return status::too_many_libs;
    }

    const uint32_t code_run = cfg_.flash->xip_run_addr(extent_off + code_off);
    place_sections(em, code_run, data_run);

    // Stage writable sections into data_stage_buf (or temp SRAM buffer for FK_SHLIB template).
    uint8_t* dbuf      = data_stage_buf;
    bool     owns_dbuf = false;
    const uint32_t dcap = (step == link_step::plan)    ? 0u
                          : (kind == flash_kind::shlib) ? share_sz
                                                        : em.data_bytes;
    if (dcap > 0u) {
        if (!dbuf || data_stage_cap < dcap) {
            dbuf = static_cast<uint8_t*>(global_mem().alloc(dcap, 16u, mem_tier::any));
            if (!dbuf) return status::out_of_memory;
            owns_dbuf = true;
        }
        std::memset(dbuf, 0, dcap);
        for (uint16_t i = 0u; i < em.shnum; ++i) {
            if (!em.in_data[i] || em.sh[i].size == 0u) continue;
            const uint32_t rel = em.sec_base[i] - data_run;
            if (em.sh[i].type != kShtNobits) {
                if (!src_read(src, em.sh[i].offset, dbuf + rel, em.sh[i].size)) {
                    if (owns_dbuf) global_mem().free(dbuf);
                    return status::io_error;
                }
            }
        }
    }

    auto cleanup_dbuf = [&]() {
        if (owns_dbuf && dbuf) global_mem().free(dbuf);
    };

    // Populate sym_index with this module's defined symbols (STB_GLOBAL > STB_WEAK)
    // and reserve Adaptive SRAM Veneers for unresolved FK_SHLIB App imports!
    struct pending_imp {
        uint32_t hash;
        uint32_t slot;
        uint32_t sym_idx;
    };
    pending_imp* imp_list = nullptr;
    uint32_t     imp_cnt  = 0u;
    if (nimp > 0u && step != link_step::plan) {
        imp_list = static_cast<pending_imp*>(
            global_mem().alloc(nimp * sizeof(pending_imp), 8u, mem_tier::any));
        if (!imp_list) { cleanup_dbuf(); return status::out_of_memory; }
    }
    auto cleanup_all = [&]() {
        if (imp_list) global_mem().free(imp_list);
        cleanup_dbuf();
    };

    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t se[kSymSize];
        if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) {
            cleanup_all();
            return status::io_error;
        }
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        const uint32_t val   = rd32_le(se + 4);
        if (bind == kStbLocal || no == 0u) continue;
        char nb[384];
        std::string_view nm;
        if (!read_strtab_name(src, strtab, no, nb, sizeof(nb), nm)) continue;
        if (shndx != kShnUndef) {
            const uint32_t addr = (shndx == kShnAbs) ? val
                                                     : (shndx < em.shnum ? em.sec_base[shndx] + val : 0u);
            if (addr == 0u && shndx != kShnAbs) continue;
            const auto b = (bind == kStbWeak) ? sym_index::bind_t::weak : sym_index::bind_t::global;
            const auto st = symidx.insert(nm, addr, b, false);
            if (st != status::ok) { cleanup_all(); return st; }
        }
    }

    // Resolve any remaining UND symbols in FK_SHLIB -> Adaptive SRAM Veneer slots!
    if (kind == flash_kind::shlib && step != link_step::plan) {
        for (uint32_t si = 1u; si < nsyms; ++si) {
            uint8_t se[kSymSize];
            if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) {
                cleanup_all();
                return status::io_error;
            }
            const uint8_t  bind  = se[12] >> 4;
            const uint16_t shndx = rd16_le(se + 14);
            const uint32_t no    = rd32_le(se + 0);
            if (bind == kStbLocal || shndx != kShnUndef || no == 0u) continue;
            char nb[384];
            std::string_view nm;
            if (!read_strtab_name(src, strtab, no, nb, sizeof(nb), nm)) continue;
            uint32_t existing = 0u;
            if (symidx.find(nm, existing)) continue;
            if (cfg_.runtime.find && cfg_.runtime.find(cfg_.runtime.ctx, nm, existing)) {
                (void)symidx.insert(nm, existing, sym_index::bind_t::global, true);
                continue;
            }
            // External App symbol! Data/RTTI -> per-ASID tlb-smmu slot; function -> SRAM veneer.
            uint32_t slot = 0u, addr = 0u;
            data_ref       dref{};
            const uint32_t dbytes = cur_app_data_size_ ? cur_app_data_size_(cur_app_data_ctx_, nm) : 0u;
            if (dbytes != 0u || find_data_slot(nm, dref)) {
                if (!get_or_alloc_data_slot(nm, dbytes, dref)) {
                    std::snprintf(last_symbol_, sizeof(last_symbol_), "%.*s", static_cast<int>(nm.size()), nm.data());
                    cleanup_all();
                    return status::too_many_veneers;
                }
                (void)symidx.insert(nm, data_va(dref), sym_index::bind_t::veneer, true);
                if (imp_list && imp_cnt < nimp) {
                    imp_list[imp_cnt++] =
                        pending_imp{fnv1a_32(nm.data(), nm.size()), dref.pack(), si};
                }
            } else {
                if (!get_or_alloc_veneer(nm, slot, addr)) {
                    cleanup_all();
                    return status::too_many_veneers;
                }
                (void)symidx.insert(nm, addr, sym_index::bind_t::veneer, true);
                if (imp_list && imp_cnt < nimp) {
                    imp_list[imp_cnt++] = pending_imp{fnv1a_32(nm.data(), nm.size()), slot, si};
                }
            }
        }
    }

    // Helper: resolve symbol index `si` in O(1) via sym_index + runtime.
    auto resolve_sym = [&](uint32_t si, uint32_t& out_addr) -> status {
        if (si >= nsyms) return status::bad_section;
        if (si == 0u) { out_addr = 0u; return status::ok; } // No symbol: an absolute value.
        uint8_t se[kSymSize];
        if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) return status::io_error;
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t val   = rd32_le(se + 4);
        if (shndx == kShnUndef) {
            char nb[384];
            std::string_view nm;
            if (!read_strtab_name(src, strtab, rd32_le(se + 0), nb, sizeof(nb), nm)) {
                return status::bad_section;
            }
            if (symidx.find(nm, out_addr)) return status::ok;
            if (cfg_.runtime.find && cfg_.runtime.find(cfg_.runtime.ctx, nm, out_addr)) {
                (void)symidx.insert(nm, out_addr, sym_index::bind_t::global, true);
                return status::ok;
            }
            std::snprintf(last_symbol_, sizeof(last_symbol_), "%.*s", static_cast<int>(nm.size()), nm.data());
            return status::symbol_not_found;
        }
        // For weak symbols defined here, look up canonical ODR address in sym_index!
        if (bind == kStbWeak) {
            char nb[384];
            std::string_view nm;
            if (read_strtab_name(src, strtab, rd32_le(se + 0), nb, sizeof(nb), nm)) {
                if (symidx.find(nm, out_addr)) return status::ok;
            }
        }
        if (shndx == kShnAbs) { out_addr = val; return status::ok; }
        if (shndx >= em.shnum) return status::bad_section;
        out_addr = em.sec_base[shndx] + val;
        return status::ok;
    };

    // The hashed export table @ exp_off.
    auto write_exports = [&](uint8_t* sector, char (&nb)[384]) -> status {
        if (nexp == 0u) return status::ok;
        sector_writer ew{cfg_.flash, extent_off, exp_off, 0u, sector};
        uint32_t str_cursor = nexp * sizeof(flash_export_rec);
        for (uint32_t si = 1u; si < nsyms; ++si) {
            uint8_t se[kSymSize];
            if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) return status::io_error;
            const uint8_t  bind  = se[12] >> 4;
            const uint16_t shndx = rd16_le(se + 14);
            const uint32_t no    = rd32_le(se + 0);
            if (bind == kStbLocal || shndx == kShnUndef || no == 0u) continue;
            std::string_view nm;
            if (!read_strtab_name(src, strtab, no, nb, sizeof(nb), nm)) continue;
            uint32_t resolved = 0u;
            (void)resolve_sym(si, resolved);
            const uint32_t data_bit = ((se[12] & 0xFu) == kSttObject) ? kExportIsData : 0u;
            flash_export_rec rec{fnv1a_32(nm.data(), nm.size()), resolved, str_cursor | data_bit};
            if (!ew.append(&rec, sizeof(rec))) return status::flash_error;
            str_cursor += static_cast<uint32_t>(nm.size() + 1u);
        }
        for (uint32_t si = 1u; si < nsyms; ++si) {
            uint8_t se[kSymSize];
            if (!src_read(src, symtab.offset + si * sym_stride, se, kSymSize)) return status::io_error;
            const uint8_t  bind  = se[12] >> 4;
            const uint16_t shndx = rd16_le(se + 14);
            const uint32_t no    = rd32_le(se + 0);
            if (bind == kStbLocal || shndx == kShnUndef || no == 0u) continue;
            std::string_view nm;
            if (!read_strtab_name(src, strtab, no, nb, sizeof(nb), nm)) continue;
            if (!ew.append(nm.data(), static_cast<uint32_t>(nm.size())) ||
                !ew.append_zeros(1u)) return status::flash_error;
        }
        if (!ew.flush_padded()) return status::flash_error;
        return status::ok;
    };

    if (step == link_step::plan) {
        cleanup_all();
        struct work_t { uint8_t sector[flash_store::kSectorBytes]; char nb[384]; };
        auto* sector = static_cast<work_t*>(global_mem().alloc(sizeof(work_t), 8u, mem_tier::sram_only));
        if (!sector) return status::out_of_memory;
        const auto st = write_exports(sector->sector, sector->nb);
        global_mem().free(sector);
        // Only what a library that uses this one reads; out_hdr keeps its list of dependencies.
        out_extent_off       = extent_off;
        out_hdr.code_run     = code_run;
        out_hdr.data_run     = data_run;
        out_hdr.export_off   = exp_off;
        out_hdr.export_count = nexp;
        out_hdr.export_bytes = exp_bytes;
        return st;
    }

    auto find_rv_hi20 = [&](const shdr_t& rsh, uint32_t tbase, uint32_t auipc,
                            uint32_t& hi_out) -> status {
        for (uint32_t q = 0u; q + kRelaSize <= rsh.size; q += kRelaSize) {
            uint8_t rb[kRelaSize];
            if (!src_read(src, rsh.offset + q, rb, kRelaSize)) return status::io_error;
            const uint32_t qi = rd32_le(rb + 4);
            if ((qi & 0xFFu) != loader::riscv::R_PCREL_HI20) continue;
            const uint32_t qp = tbase + rd32_le(rb + 0);
            if (qp != auipc) continue;
            uint32_t qs = 0u;
            if (auto st = resolve_sym(qi >> 8, qs); st != status::ok) return st;
            hi_out = qs + rd32_le(rb + 8) - qp;
            return status::ok;
        }
        return status::bad_section;
    };

    auto apply_one_reloc = [&](bool rela, const shdr_t& rsh, uint32_t tbase, uint32_t r_off,
                               uint32_t r_info, uint32_t r_add, std::byte* pp,
                               hi20_cache& hic) -> status {
        const uint8_t type = static_cast<uint8_t>(r_info & 0xFFu);
        const uint32_t P   = tbase + r_off;
        if (rela) {
            if (type == 0u /* R_RISCV_NONE */ || type == loader::riscv::R_ALIGN ||
                type == loader::riscv::R_RELAX) {
                return status::ok;
            }
            uint32_t S = 0u;
            if (auto st = resolve_sym(r_info >> 8, S); st != status::ok) return st;
            if (type == kRvSetUleb128 || type == kRvSubUleb128) {
                return apply_rv_uleb128(type == kRvSubUleb128, reinterpret_cast<uint8_t*>(pp), S + r_add)
                           ? status::ok : status::unsupported_reloc;
            }
            loader::riscv::context ctx{S, r_add, P, 0u};
            if (type == loader::riscv::R_PCREL_HI20) {
                hic.push(P, S + r_add - P);
            } else if (type == loader::riscv::R_PCREL_LO12_I ||
                       type == loader::riscv::R_PCREL_LO12_S) {
                const uint32_t auipc = S + r_add;
                if (!hic.find(auipc, ctx.hi_value)) {
                    if (auto st = find_rv_hi20(rsh, tbase, auipc, ctx.hi_value); st != status::ok) {
                        return st;
                    }
                }
            }
            auto e = loader::riscv::apply(type, pp, ctx);
            return (e == loader::error::OK) ? status::ok : status::unsupported_reloc;
        } else {
            if (type == 0u || type == 40u) return status::ok; // R_ARM_NONE / R_ARM_V4BX
            uint32_t S = 0u;
            if (auto st = resolve_sym(r_info >> 8, S); st != status::ok) return st;
            uint32_t A = 0u;
            if (!loader::arm::decode_addend(type, pp, A)) return status::unsupported_reloc;
            const auto isa = loader::arm::is_thumb_branch(type) ? loader::arm::isa::thumb
                                                                : loader::arm::isa::arm;
            const loader::arm::context ctx{S, A, P, isa};
            auto e = loader::arm::apply(type, pp, ctx);
            return (e == loader::error::OK) ? status::ok : status::unsupported_reloc;
        }
    };

    // 1. Apply relocations to writable sections (in RAM staging buffer).
    const bool is_rela = (em.machine == kMachineRiscv);
    const uint32_t rel_entsz = is_rela ? kRelaSize : kRelSize;
    for (uint16_t i = 0u; i < em.shnum; ++i) {
        const shdr_t& rsh = em.sh[i];
        if (rsh.type != (is_rela ? kShtRela : kShtRel)) continue;
        const uint16_t tgt = static_cast<uint16_t>(rsh.info);
        if (tgt >= em.shnum || !em.in_data[tgt]) continue;
        hi20_cache hic{};
        for (uint32_t o = 0u; o + rel_entsz <= rsh.size; o += rel_entsz) {
            uint8_t rb[12]{};
            if (!src_read(src, rsh.offset + o, rb, rel_entsz)) {
                cleanup_all();
                return status::io_error;
            }
            const uint32_t ro  = rd32_le(rb + 0);
            const uint32_t ri  = rd32_le(rb + 4);
            const uint32_t ra  = is_rela ? rd32_le(rb + 8) : 0u;
            const uint32_t P   = em.sec_base[tgt] + ro;
            if (P < data_run || P - data_run >= em.data_bytes) {
                cleanup_all();
                return status::bad_section;
            }
            auto* pp = reinterpret_cast<std::byte*>(dbuf + (P - data_run));
            if (auto st = apply_one_reloc(is_rela, rsh, em.sec_base[tgt], ro, ri, ra, pp, hic);
                st != status::ok) {
                cleanup_all();
                return st;
            }
        }
    }

    // 2. Stream non-writable code + .rodata + sorted .ARM.exidx to Flash (4 KB chunks!).
    // sector_buf is read while the flash is being programmed, when PSRAM (same
    // QMI controller) cannot be reached: internal SRAM only.
    auto* sector_buf = static_cast<uint8_t*>(
        global_mem().alloc(flash_store::kSectorBytes, 8u, mem_tier::sram_only));
    auto* chunk_buf = static_cast<uint8_t*>(
        global_mem().alloc(flash_store::kSectorBytes + 8u, 8u, mem_tier::any));
    exidx_pair* exidx_arr = nullptr;
    if (em.exidx_entries > 0u) {
        exidx_arr = static_cast<exidx_pair*>(
            global_mem().alloc(em.exidx_entries * sizeof(exidx_pair), 8u, mem_tier::any));
    }
    if (!sector_buf || !chunk_buf || (em.exidx_entries > 0u && !exidx_arr)) {
        if (exidx_arr) global_mem().free(exidx_arr);
        if (chunk_buf) global_mem().free(chunk_buf);
        if (sector_buf) global_mem().free(sector_buf);
        cleanup_all();
        return status::out_of_memory;
    }

    auto cleanup_stream = [&]() {
        if (exidx_arr) global_mem().free(exidx_arr);
        global_mem().free(chunk_buf);
        global_mem().free(sector_buf);
        cleanup_all();
    };

    sector_writer sw{cfg_.flash, extent_off, code_off, 0u, sector_buf};
    uint32_t emitted       = 0u;
    uint32_t exidx_written = 0u;

    for (uint16_t i = 0u; i < em.shnum; ++i) {
        const shdr_t& tsh = em.sh[i];
        if (!(tsh.flags & kShfAlloc) || (tsh.flags & kShfWrite) ||
            em.in_pin[i] || tsh.size == 0u) {
            continue;
        }
        const uint32_t base_rel = em.sec_base[i] - code_run;
        if (base_rel > emitted) {
            if (!sw.append_zeros(base_rel - emitted)) { cleanup_stream(); return status::flash_error; }
            emitted = base_rel;
        }
        // Gather relocation sections targeting section i.
        uint16_t rsecs[8];
        uint32_t rcur[8]{};
        uint32_t nr = 0u;
        for (uint16_t j = 0u; j < em.shnum && nr < 8u; ++j) {
            if (em.sh[j].type == (is_rela ? kShtRela : kShtRel) && em.sh[j].info == i &&
                em.sh[j].size > 0u) {
                rsecs[nr++] = j;
            }
        }
        hi20_cache hic{};
        uint8_t    carry[8]{};
        uint32_t   carry_len = 0u;
        const uint32_t chunk = flash_store::kSectorBytes;

        for (uint32_t s = 0u; s < tsh.size; s += chunk) {
            const uint32_t c_end   = (s + chunk < tsh.size) ? (s + chunk) : tsh.size;
            const uint32_t cp_end  = (c_end + 8u < tsh.size) ? (c_end + 8u) : tsh.size;
            const uint32_t cp_len  = cp_end - s;
            if (tsh.type == kShtNobits) {
                std::memset(chunk_buf, 0, cp_len);
            } else if (!src_read(src, tsh.offset + s, chunk_buf, cp_len)) {
                cleanup_stream();
                return status::io_error;
            }
            if (carry_len > 0u) std::memcpy(chunk_buf, carry, carry_len);

            for (uint32_t q = 0u; q < nr; ++q) {
                const shdr_t& rsh = em.sh[rsecs[q]];
                while (rcur[q] + rel_entsz <= rsh.size) {
                    uint8_t rb[12]{};
                    if (!src_read(src, rsh.offset + rcur[q], rb, rel_entsz)) {
                        cleanup_stream();
                        return status::io_error;
                    }
                    const uint32_t ro = rd32_le(rb + 0);
                    if (ro < s) { rcur[q] += rel_entsz; continue; }
                    if (ro >= c_end) break;
                    const uint32_t ri = rd32_le(rb + 4);
                    const uint32_t ra = is_rela ? rd32_le(rb + 8) : 0u;
                    auto* pp = reinterpret_cast<std::byte*>(chunk_buf + (ro - s));
                    if (auto st = apply_one_reloc(is_rela, rsh, em.sec_base[i], ro, ri, ra, pp, hic);
                        st != status::ok) {
                        cleanup_stream();
                        return st;
                    }
                    rcur[q] += rel_entsz;
                }
            }

            if (tsh.type == kShtArmExidx) {
                for (uint32_t o = s; o + 8u <= c_end; o += 8u) {
                    const uint32_t w0  = rd32_le(chunk_buf + (o - s));
                    const uint32_t w1  = rd32_le(chunk_buf + (o - s) + 4u);
                    uint32_t       fn  = prel31_target(em.sec_base[i] + o, w0);
                    uint32_t       tab = w1;
                    if (tab != 1u && !(tab & 0x80000000u)) {
                        tab = prel31_target(em.sec_base[i] + o + 4u, tab);
                    }
                    if (exidx_written < em.exidx_entries) {
                        exidx_arr[exidx_written++] = exidx_pair{fn, tab};
                    }
                }
            }

            const uint32_t next_c = (c_end < tsh.size)
                                        ? ((tsh.size - c_end < 8u) ? (tsh.size - c_end) : 8u)
                                        : 0u;
            if (next_c > 0u) std::memcpy(carry, chunk_buf + (c_end - s), next_c);
            carry_len = next_c;

            if (!sw.append(chunk_buf, c_end - s)) { cleanup_stream(); return status::flash_error; }
            emitted += (c_end - s);
        }
        if (i == em.eh_frame_sec && tsh.size > 0u) {
            if (!sw.append_zeros(4u)) { cleanup_stream(); return status::flash_error; }
            emitted += 4u;
        }
    }

    // Append sorted .ARM.exidx table at end of code area.
    if (em.exidx_off > emitted) {
        if (!sw.append_zeros(em.exidx_off - emitted)) { cleanup_stream(); return status::flash_error; }
        emitted = em.exidx_off;
    }
    if (exidx_written > 0u) {
        sort_exidx(exidx_arr, exidx_written);
        const uint32_t trun = code_run + em.exidx_off;
        for (uint32_t i = 0u; i < exidx_written; ++i) {
            const uint32_t at = trun + i * 8u;
            const uint32_t fn = (exidx_arr[i].fn - at) & 0x7FFFFFFFu;
            const uint32_t tb = (exidx_arr[i].tab != 1u && !(exidx_arr[i].tab & 0x80000000u))
                                    ? ((exidx_arr[i].tab - (at + 4u)) & 0x7FFFFFFFu)
                                    : exidx_arr[i].tab;
            uint8_t pair[8];
            wr32_le(pair + 0, fn);
            wr32_le(pair + 4, tb);
            if (!sw.append(pair, 8u)) { cleanup_stream(); return status::flash_error; }
            emitted += 8u;
        }
    }
    if (!sw.flush_padded()) { cleanup_stream(); return status::flash_error; }

    // 3. Export table, with the final addresses.
    if (const auto st = write_exports(sector_buf, reinterpret_cast<char(&)[384]>(*chunk_buf)); st != status::ok) { cleanup_stream(); return st; }

    // 4. Stream late-bound external import table to Flash @ imp_off (FK_SHLIB only).
    if (imp_cnt > 0u) {
        sector_writer iw{cfg_.flash, extent_off, imp_off, 0u, sector_buf};
        uint32_t str_cursor = imp_cnt * sizeof(flash_import_rec);
        for (uint32_t j = 0u; j < imp_cnt; ++j) {
            uint8_t se[kSymSize];
            if (!src_read(src, symtab.offset + imp_list[j].sym_idx * sym_stride, se, kSymSize)) {
                cleanup_stream();
                return status::io_error;
            }
            char nb[384];
            std::string_view nm;
            if (!read_strtab_name(src, strtab, rd32_le(se + 0), nb, sizeof(nb), nm)) {
                cleanup_stream();
                return status::io_error;
            }
            flash_import_rec rec{imp_list[j].hash, imp_list[j].slot, str_cursor};
            if (!iw.append(&rec, sizeof(rec))) { cleanup_stream(); return status::flash_error; }
            str_cursor += static_cast<uint32_t>(nm.size() + 1u);
        }
        for (uint32_t j = 0u; j < imp_cnt; ++j) {
            uint8_t se[kSymSize];
            if (!src_read(src, symtab.offset + imp_list[j].sym_idx * sym_stride, se, kSymSize)) {
                cleanup_stream();
                return status::io_error;
            }
            char nb[384];
            std::string_view nm;
            if (!read_strtab_name(src, strtab, rd32_le(se + 0), nb, sizeof(nb), nm)) {
                cleanup_stream();
                return status::io_error;
            }
            if (!iw.append(nm.data(), static_cast<uint32_t>(nm.size())) ||
                !iw.append_zeros(1u)) {
                cleanup_stream();
                return status::flash_error;
            }
        }
        if (!iw.flush_padded()) { cleanup_stream(); return status::flash_error; }
    }

    // 5. Write initial data template to Flash @ tpl_off.
    if (dcap > 0u && dbuf) {
        sector_writer dw{cfg_.flash, extent_off, tpl_off, 0u, sector_buf};
        if (!dw.append(dbuf, dcap) || !dw.flush_padded()) {
            cleanup_stream();
            return status::flash_error;
        }
    }

    // 5b. Relocate and write per-ASID Lib->App data/RTTI pages @ dmap_off (FK_APP).
    uint32_t dmap_va[kMaxAppDataMaps]{};
    uint32_t dmap_rel[kMaxAppDataMaps]{};
    uint32_t dmap_len[kMaxAppDataMaps]{};
    uint32_t dmap_cnt = 0u;
    if (pin_bytes > 0u) {
        uint32_t page_off = dmap_off;
        for (uint16_t i = 0u; i < em.shnum; ++i) {
            if (!em.in_pin[i]) continue;
            const shdr_t&  tsh   = em.sh[i];
            const uint32_t bytes = round_up_sector(tsh.size);
            if (dmap_cnt >= kMaxAppDataMaps || page_off + bytes > dmap_off + pin_bytes) {
                cleanup_stream();
                return status::too_many_veneers;
            }
            for (uint32_t at = 0u; at < bytes; at += flash_store::kSectorBytes) { // page by page
                std::memset(sector_buf, 0, flash_store::kSectorBytes);
                const uint32_t left = tsh.size - at;
                const uint32_t part = left < flash_store::kSectorBytes ? left : flash_store::kSectorBytes;
                if (tsh.type != kShtNobits && !src_read(src, tsh.offset + at, sector_buf, part)) {
                    cleanup_stream();
                    return status::io_error;
                }
                hi20_cache hic{};
                for (uint16_t j = 0u; j < em.shnum && tsh.type != kShtNobits; ++j) {
                    const shdr_t& rsh = em.sh[j];
                    if (rsh.type != (is_rela ? kShtRela : kShtRel) || rsh.info != i) continue;
                    for (uint32_t o = 0u; o + rel_entsz <= rsh.size; o += rel_entsz) {
                        uint8_t rb[12]{};
                        if (!src_read(src, rsh.offset + o, rb, rel_entsz)) {
                            cleanup_stream();
                            return status::io_error;
                        }
                        const uint32_t ro = rd32_le(rb + 0);
                        const uint32_t ri = rd32_le(rb + 4);
                        const uint32_t ra = is_rela ? rd32_le(rb + 8) : 0u;
                        if (ro + 4u <= at || ro >= at + flash_store::kSectorBytes) continue;
                        if (ro < at || ro + 4u > at + flash_store::kSectorBytes) { // in two pages: packed data
                            cleanup_stream();
                            return status::unsupported_reloc;
                        }
                        auto* pp = reinterpret_cast<std::byte*>(sector_buf + (ro - at));
                        if (auto st = apply_one_reloc(is_rela, rsh, em.sec_base[i], ro, ri, ra, pp, hic);
                            st != status::ok) {
                            cleanup_stream();
                            return st;
                        }
                    }
                }
                if (!cfg_.flash->erase_and_program_sector(extent_off + page_off + at, sector_buf)) {
                    cleanup_stream();
                    return status::flash_error;
                }
            }
            dmap_va[dmap_cnt]  = em.pin_va[i];
            dmap_rel[dmap_cnt] = page_off;
            dmap_len[dmap_cnt] = bytes;
            ++dmap_cnt;
            page_off += bytes;
        }
    }

    // 6. Write Sector 0 flash_obj_header and commit directory entry atomically!
    out_hdr               = flash_obj_header{};
    out_hdr.magic         = kObjMagic;
    out_hdr.kind          = static_cast<uint32_t>(kind);
    out_hdr.machine       = cfg_.machine;
    out_hdr.dep_count     = static_cast<uint16_t>(ndep);
    out_hdr.code_off      = code_off;
    out_hdr.code_bytes    = em.code_bytes;
    out_hdr.code_run      = code_run;
    out_hdr.exidx_off     = em.exidx_entries ? em.exidx_off : 0u;
    out_hdr.exidx_count   = em.exidx_entries;
    out_hdr.eh_frame_off  = em.eh_frame_bytes ? em.eh_frame_off : 0u;
    out_hdr.eh_frame_bytes= em.eh_frame_bytes;
    out_hdr.export_off    = exp_off;
    out_hdr.export_count  = nexp;
    out_hdr.export_bytes  = exp_bytes;
    out_hdr.import_off    = imp_off;
    out_hdr.import_count  = imp_cnt;
    out_hdr.import_bytes  = imp_bytes;
    out_hdr.template_off  = tpl_off;
    out_hdr.data_bytes    = em.data_bytes;
    out_hdr.data_run      = data_run;
    out_hdr.share_bytes   = (kind == flash_kind::shlib) ? share_sz : 0u;
    out_hdr.init_base     = em.init_base;
    out_hdr.init_count    = em.init_count;
    out_hdr.fini_base     = em.fini_base;
    out_hdr.fini_count    = em.fini_count;
    for (uint32_t d = 0u; d < ndep && d < kMaxAttachedLibs; ++d) {
        std::snprintf(out_hdr.dep_names[d], sizeof(out_hdr.dep_names[d]), "%s", deps[d]->name);
        out_hdr.dep_extent[d] = deps[d]->extent_off;
        out_hdr.dep_gen[d]    = deps[d]->generation;
    }
    out_hdr.data_map_count = dmap_cnt;
    for (uint32_t m = 0u; m < dmap_cnt; ++m) {
        out_hdr.data_map_va[m]  = dmap_va[m];
        out_hdr.data_map_off[m] = dmap_rel[m];
        out_hdr.data_map_bytes[m] = dmap_len[m];
    }
    if (kind == flash_kind::app) {
        uint32_t ent_addr = 0u;
        if (symidx.find("app_entry", ent_addr) || symidx.find("main", ent_addr)) {
            out_hdr.entry_off = (ent_addr & ~1u) - code_run;
        }
    }

    std::memset(sector_buf, 0xFF, flash_store::kSectorBytes);
    std::memcpy(sector_buf, &out_hdr, sizeof(out_hdr));
    if (!cfg_.flash->erase_and_program_sector(extent_off, sector_buf)) {
        cleanup_stream();
        return status::flash_error;
    }

    flash_dir_entry dent{};
    dent.name_hash    = fnv1a_32_ci(name);
    dent.key_size     = file_size;
    dent.key_crc      = key_crc;
    dent.extent_off   = extent_off;
    dent.extent_bytes = total_ext;
    dent.share_va     = data_run; // FK_APP: the address of its globals, one copy for each
    dent.share_bytes  = (kind == flash_kind::shlib) ? share_sz : 0u;
    dent.machine      = cfg_.machine;
    dent.kind         = static_cast<uint8_t>(kind);
    std::snprintf(dent.name, sizeof(dent.name), "%s", name);
    if (step == link_step::finish) {
        *out_entry = dent;
    } else if (!cfg_.flash->commit_entry(dent)) {
        cleanup_stream();
        return status::flash_error;
    }

    sym_lookups_    += symidx.lookups();
    sym_probes_     += symidx.probes();
    weak_overrides_ += symidx.weak_overrides();
    out_extent_off   = extent_off;

    cleanup_stream();
    return status::ok;
}

bool loader_engine::is_resident(const shlib_handle& sh) const noexcept {
    for (uint32_t i = 0u; i < flash_store::kMaxEntries; ++i) {
        const flash_dir_entry* e = cfg_.flash->entry_at(i);
        if (e && e->kind == static_cast<uint8_t>(flash_kind::shlib) &&
            e->machine == sh.machine && e->extent_off == sh.extent_off &&
            e->generation == sh.generation && e->build_id == cfg_.flash->build_id()) {
            return true;
        }
    }
    return false;
}

shlib_handle* loader_engine::free_handle() noexcept {
    for (auto& sh : shlibs_) {
        if (!sh.in_use) return &sh;
    }
    for (auto& sh : shlibs_) { // Evicted from the flash since: nothing to lose.
        if (sh.refcount == 0u && !sh.linking && !is_resident(sh)) return &sh;
    }
    return nullptr;
}

/// Keeps an extent from being evicted until the end of ensure_shlib_impl.
bool loader_engine::hold(uint32_t extent_off) noexcept {
    for (uint32_t i = 0u; i < hold_count_; ++i) {
        if (holds_[i] == extent_off) return true;
    }
    if (hold_count_ >= sizeof(holds_) / sizeof(holds_[0])) return false;
    cfg_.flash->pin_extent(extent_off);
    holds_[hold_count_++] = extent_off;
    return true;
}

bool loader_engine::lib_defines(const char* lib_name, std::string_view sym, char (&buf)[384]) noexcept {
    loader::byte_source* src = nullptr;
    uint32_t             size = 0u, crc = 0u;
    void*                tok = nullptr;
    if (!cfg_.catalog.open(cfg_.catalog.ctx, lib_name, src, size, crc, tok)) return false;
    bool         defines = false;
    elf_meta_box em;
    if (em && parse_elf_sections(*src, cfg_.machine, *em) == status::ok) {
        const shdr_t&  symtab = em->sh[em->symtab_idx];
        const shdr_t&  strtab = em->sh[symtab.link];
        const uint32_t stride = (symtab.entsize >= kSymSize) ? symtab.entsize : kSymSize;
        for (uint32_t j = 1u; j < symtab.size / stride && !defines; ++j) {
            uint8_t se[kSymSize];
            if (!src_read(*src, symtab.offset + j * stride, se, kSymSize)) break;
            if ((se[12] >> 4) == kStbLocal || rd16_le(se + 14) == kShnUndef) continue;
            std::string_view nm;
            defines = read_strtab_name(*src, strtab, rd32_le(se + 0), buf, sizeof(buf), nm) && nm == sym;
        }
    }
    if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
    return defines;
}

status loader_engine::find_current(const char* lib_name, bool& current) noexcept {
    struct node_t {
        const char*             name; // `lib_name`, or inside a header in the flash
        const flash_obj_header* hdr;  // nullptr: has a handle that needs no check
        uint32_t                extent_off, generation;
    };
    node_t   nodes[kMaxAttachedLibs + 1u];
    uint32_t n = 0u;
    current    = false;
    nodes[n++] = node_t{lib_name, nullptr, 0u, 0u};
    for (uint32_t i = 0u; i < n; ++i) {
        node_t&       nd  = nodes[i];
        shlib_handle* cur = find_shlib(nd.name);
        if (cur && cur->linking) return status::ok; // It gets a new place.
        if (cur && cur->refcount == 0u && !is_resident(*cur)) {
            *cur = shlib_handle{}; // Evicted from the flash since.
            cur  = nullptr;
        }
        if (cur) {
            nd.extent_off = cur->extent_off;
            nd.generation = cur->generation;
            // Used by a running app: it stays as it is, even if the file on the card is
            // new; the new file is taken when no app uses the library any more.
            // Checked already during this load: no need to read the card again.
            if (cur->refcount > 0u || cur->epoch == epoch_) continue;
        }
        loader::byte_source* src   = nullptr;
        uint32_t             fsize = 0u, fcrc = 0u;
        void*                tok   = nullptr;
        if (cfg_.catalog.open(cfg_.catalog.ctx, nd.name, src, fsize, fcrc, tok)) {
            if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
            const auto* e = cfg_.flash->find(flash_kind::shlib, cfg_.machine, nd.name, fsize, fcrc);
            if (!e) return status::ok;
            nd.extent_off = e->extent_off;
            nd.generation = e->generation;
        } else if (!cur) {
            return status::io_error;
        }
        nd.hdr = reinterpret_cast<const flash_obj_header*>(cfg_.flash->xip_ptr(nd.extent_off));
        if (!nd.hdr || nd.hdr->magic != kObjMagic) return status::ok;
        for (uint32_t d = 0u; d < nd.hdr->dep_count && d < kMaxAttachedLibs; ++d) {
            bool known = false;
            for (uint32_t k = 0u; k < n && !known; ++k) known = name_eq_ci(nodes[k].name, nd.hdr->dep_names[d]);
            if (known) continue;
            if (n > kMaxAttachedLibs) return status::too_many_libs;
            nodes[n++] = node_t{nd.hdr->dep_names[d], nullptr, 0u, 0u};
        }
    }
    // Each was linked against these very copies? If not, the addresses inside it are old.
    for (uint32_t i = 0u; i < n; ++i) {
        const auto* hdr = nodes[i].hdr;
        for (uint32_t d = 0u; hdr && d < hdr->dep_count && d < kMaxAttachedLibs; ++d) {
            for (uint32_t k = 0u; k < n; ++k) {
                if (name_eq_ci(nodes[k].name, hdr->dep_names[d]) &&
                    (nodes[k].extent_off != hdr->dep_extent[d] || nodes[k].generation != hdr->dep_gen[d])) {
                    return status::ok;
                }
            }
        }
    }
    for (uint32_t i = 0u; i < n; ++i) {
        if (!hold(nodes[i].extent_off)) return status::too_many_libs;
        ++shlib_cache_hits_;
        if (!nodes[i].hdr) continue;
        shlib_handle* slot = find_shlib(nodes[i].name);
        if (!slot) slot = free_handle();
        if (!slot) return status::too_many_libs;
        *slot            = shlib_handle{};
        slot->in_use     = true;
        slot->machine    = cfg_.machine;
        slot->extent_off = nodes[i].extent_off;
        slot->generation = nodes[i].generation;
        slot->epoch      = epoch_;
        std::memcpy(&slot->hdr, nodes[i].hdr, sizeof(slot->hdr));
        std::snprintf(slot->name, sizeof(slot->name), "%s", nodes[i].name);
    }
    current = true;
    return status::ok;
}

status loader_engine::ensure_shlib(const char* lib_name, shlib_handle*& out) noexcept {
    ++epoch_;
    return ensure_shlib_impl(lib_name, out);
}

status loader_engine::ensure_shlib_impl(const char* lib_name, shlib_handle*& out,
                                        bool force_relink) noexcept {
    out = nullptr;
    if (!cfg_.catalog.open) return status::io_error;
    if (force_relink) ++epoch_; // What was found current may need this one.
    link_seq_     = 0u;
    const auto st = ensure_member(lib_name, out, 0u, force_relink);
    if (st != status::ok) {
        out = nullptr;
        for (auto& sh : shlibs_) {
            if (sh.linking) sh = shlib_handle{};
        }
    }
    cfg_.flash->release_reserved();
    while (hold_count_ > 0u) cfg_.flash->unpin_extent(holds_[--hold_count_]);
    return st;
}

status loader_engine::ensure_member(const char* lib_name, shlib_handle*& out, uint32_t depth,
                                    bool force_relink) noexcept {
    out = find_shlib(lib_name);
    if (out && out->linking) return status::ok;
    if (!force_relink) {
        bool current = false;
        if (const auto st = find_current(lib_name, current); st != status::ok) return st;
        if (current) {
            out = find_shlib(lib_name);
            return status::ok;
        }
    }
    if (depth >= 8u) return status::too_many_libs;

    // It must be linked. First bring up to date what it needs.
    loader::byte_source* src   = nullptr;
    uint32_t             fsize = 0u, fcrc = 0u;
    void*                tok   = nullptr;
    if (!cfg_.catalog.open(cfg_.catalog.ctx, lib_name, src, fsize, fcrc, tok)) return status::io_error;
    shlib_handle* self = find_shlib(lib_name);
    if (!self) self = free_handle();
    status st = self ? status::ok : status::too_many_libs;
    const uint32_t before = link_seq_;
    if (self) {
        *self          = shlib_handle{};
        self->in_use   = true;
        self->linking  = true;
        self->machine  = cfg_.machine;
        self->link_low = static_cast<uint8_t>(depth);
        std::snprintf(self->name, sizeof(self->name), "%s", lib_name);
        st = find_deps(*self, *src, depth);
    }
    if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
    if (st != status::ok) return st;
    self->link_pos = static_cast<uint8_t>(++link_seq_);
    out            = self;
    // It needs one whose search still goes on, and that one needs it: it waits for the first
    // of them, which then links all that wait (the strongly connected components of Tarjan).
    if (self->link_low < depth) return status::ok;

    shlib_handle* group[flash_store::kMaxReserved];
    uint32_t      n = 0u;
    for (uint32_t pos = before + 1u; pos <= link_seq_; ++pos) {
        for (auto& sh : shlibs_) {
            if (!sh.in_use || !sh.linking || sh.link_pos != pos) continue;
            if (n >= flash_store::kMaxReserved) return status::too_many_libs;
            group[n++] = &sh;
        }
    }
    return link_group(group, n);
}

status loader_engine::find_deps(shlib_handle& self, loader::byte_source& src, uint32_t depth) noexcept {
    search_box box;
    if (!box.ptr) return status::out_of_memory;
    search_scratch& scr = *box.ptr;
    elf_meta_box    em_box;
    if (!em_box) return status::out_of_memory;
    elf_meta_t& em = *em_box;
    if (auto st = parse_elf_sections(src, cfg_.machine, em); st != status::ok) return st;

    auto add_dep = [&](const shlib_handle& dep) -> status {
        if (dep.linking && dep.link_low < self.link_low) self.link_low = dep.link_low;
        for (uint32_t d = 0u; d < self.hdr.dep_count; ++d) {
            if (name_eq_ci(self.hdr.dep_names[d], dep.name)) return status::ok;
        }
        if (self.hdr.dep_count >= kMaxAttachedLibs) return status::too_many_libs;
        std::snprintf(self.hdr.dep_names[self.hdr.dep_count++], sizeof(self.hdr.dep_names[0]), "%s", dep.name);
        return status::ok;
    };

    lib_cand (&cands)[kMaxCardLibs] = scr.cands;
    uint32_t ncands = 0u;
    if (cfg_.catalog.list_suffix) {
        const char* suf = (cfg_.machine == kMachineArm) ? "-arm.lib" : "-riscv.lib";
        struct list_ctx { lib_cand* c; uint32_t* n; };
        list_ctx lctx{cands, &ncands};
        cfg_.catalog.list_suffix(
            cfg_.catalog.ctx, suf,
            [](const char* nm, uint32_t sz, void* u) {
                auto* lc = static_cast<list_ctx*>(u);
                if (*lc->n < kMaxCardLibs) {
                    std::snprintf(lc->c[*lc->n].name, sizeof(lc->c[*lc->n].name), "%s", nm);
                    lc->c[*lc->n].size = sz;
                    ++(*lc->n);
                }
            },
            &lctx);
    }

    const shdr_t& symtab = em.sh[em.symtab_idx];
    const shdr_t& strtab = em.sh[symtab.link];
    const uint32_t stride = (symtab.entsize >= kSymSize) ? symtab.entsize : kSymSize;
    const uint32_t nsyms  = symtab.size / stride;

    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t se[kSymSize];
        if (!src_read(src, symtab.offset + si * stride, se, kSymSize)) return status::io_error;
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        if (bind == kStbLocal || shndx != kShnUndef || no == 0u) continue;
        std::string_view nm;
        if (!read_strtab_name(src, strtab, no, scr.nb, sizeof(scr.nb), nm)) continue;

        uint32_t dummy = 0u;
        if (cfg_.runtime.find && cfg_.runtime.find(cfg_.runtime.ctx, nm, dummy)) continue;

        // In a library that is already known to be needed. One that is being linked has no
        // export table yet: its file tells.
        bool found = false;
        for (uint32_t d = 0u; d < self.hdr.dep_count && !found; ++d) {
            const shlib_handle* dep = find_shlib(self.hdr.dep_names[d]);
            if (dep && !dep->linking) found = find_obj_export(dep->hdr, dep->extent_off, nm, dummy);
        }
        for (uint32_t d = 0u; d < self.hdr.dep_count && !found; ++d) {
            const shlib_handle* dep = find_shlib(self.hdr.dep_names[d]);
            if (dep && dep->linking) found = lib_defines(dep->name, nm, scr.lnb);
        }

        for (uint32_t i = 0u; i < 32u && !found; ++i) {
            const shlib_handle& other = shlibs_[i];
            if (!other.in_use || other.linking || other.machine != cfg_.machine || !is_resident(other) ||
                !find_obj_export(other.hdr, other.extent_off, nm, dummy)) {
                continue;
            }
            char other_name[24];
            std::snprintf(other_name, sizeof(other_name), "%.23s", other.name);
            shlib_handle* dep = nullptr;
            if (const auto st = ensure_member(other_name, dep, depth + 1u, false); st != status::ok) return st;
            if (!(dep->linking ? lib_defines(other_name, nm, scr.lnb)
                               : find_obj_export(dep->hdr, dep->extent_off, nm, dummy))) {
                continue;
            }
            if (const auto st = add_dep(*dep); st != status::ok) return st;
            found = true;
        }

        for (uint32_t c = 0u; c < ncands && !found; ++c) {
            if (name_eq_ci(cands[c].name, self.name) || !lib_defines(cands[c].name, nm, scr.lnb)) continue;
            shlib_handle* dep = nullptr;
            if (const auto st = ensure_member(cands[c].name, dep, depth + 1u, false); st != status::ok) return st;
            if (const auto st = add_dep(*dep); st != status::ok) return st;
            found = true;
        }
    }
    return status::ok;
}

/// Links one library, or several that need each other. Those know the addresses of each
/// other before the first one is linked, so they share functions, variables and types alike.
status loader_engine::link_group(shlib_handle* const* members, uint32_t n) noexcept {
    // What one is linked against: the libraries outside the group, then the others of the group,
    // always in the same order (the first definition of a weak symbol is the one that all use).
    auto deps_of = [&](uint32_t i, uint32_t upto, shlib_handle* (&deps)[kMaxAttachedLibs], uint32_t& nd) -> status {
        nd = 0u;
        const auto& hdr = members[i]->hdr;
        for (uint32_t d = 0u; d < hdr.dep_count; ++d) {
            shlib_handle* dep = find_shlib(hdr.dep_names[d]);
            if (!dep) return status::io_error;
            if (!dep->linking) deps[nd++] = dep;
        }
        for (uint32_t k = 0u; k < upto; ++k) {
            if (k == i) continue;
            if (nd >= kMaxAttachedLibs) return status::too_many_libs;
            deps[nd++] = members[k];
        }
        return status::ok;
    };
    auto link = [&](uint32_t i, uint32_t upto, link_step step, flash_dir_entry* entry) -> status {
        shlib_handle&        sh = *members[i];
        shlib_handle*        deps[kMaxAttachedLibs]{};
        uint32_t             nd = 0u;
        loader::byte_source* src   = nullptr;
        uint32_t             fsize = 0u, fcrc = 0u;
        void*                tok   = nullptr;
        if (const auto st = deps_of(i, upto, deps, nd); st != status::ok) return st;
        if (!cfg_.catalog.open(cfg_.catalog.ctx, sh.name, src, fsize, fcrc, tok)) return status::io_error;
        const auto st = link_single_object(sh.name, flash_kind::shlib, *src, fsize, fcrc, deps, nd,
                                           sh.hdr.data_run, nullptr, 0u, sh.extent_off, sh.hdr, step, entry);
        if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
        return st;
    };

    if (n == 1u) {
        members[0]->generation = cfg_.flash->next_generation();
        if (const auto st = link(0u, 1u, link_step::whole, nullptr); st != status::ok) return st;
    } else {
        for (uint32_t i = 0u; i < n; ++i) {
            if (const auto st = link(i, i, link_step::plan, nullptr); st != status::ok) return st;
        }
        auto* entries = static_cast<flash_dir_entry*>(
            global_mem().alloc(n * sizeof(flash_dir_entry), 8u, mem_tier::any));
        if (!entries) return status::out_of_memory;
        for (uint32_t i = 0u; i < n; ++i) members[i]->generation = cfg_.flash->next_generation() + i;
        status st = status::ok;
        for (uint32_t i = 0u; i < n && st == status::ok; ++i) st = link(i, n, link_step::finish, &entries[i]);
        if (st == status::ok && !cfg_.flash->commit_entries(entries, n)) st = status::flash_error;
        global_mem().free(entries);
        cfg_.flash->release_reserved();
        if (st != status::ok) return st;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        members[i]->linking = false;
        members[i]->epoch   = epoch_;
        ++shlib_links_;
        if (!hold(members[i]->extent_off)) return status::too_many_libs;
    }
    return status::ok;
}

/// What a library needs comes before it (the order of the constructors). Of libraries
/// that need each other, the one that the search reaches first comes last.
status loader_engine::attach_shlib_with_deps(shlib_handle* sh, shlib_handle** attached,
                                             uint32_t& nattached, uint32_t& visited) noexcept {
    const uint32_t bit = 1u << (sh - shlibs_);
    if (visited & bit) return status::ok;
    visited |= bit;
    for (uint32_t d = 0u; d < sh->hdr.dep_count && d < kMaxAttachedLibs; ++d) {
        if (sh->hdr.dep_names[d][0] == '\0') continue;
        shlib_handle* dep_sh = nullptr;
        auto st = ensure_shlib_impl(sh->hdr.dep_names[d], dep_sh);
        if (st != status::ok) return st;
        st = attach_shlib_with_deps(dep_sh, attached, nattached, visited);
        if (st != status::ok) return st;
    }
    for (uint32_t i = 0u; i < nattached; ++i) {
        if (attached[i] == sh) return status::ok;
    }
    if (nattached >= kMaxAttachedLibs) return status::too_many_libs;
    attached[nattached++] = sh;
    return status::ok;
}

status loader_engine::load_app(const char* app_name, app_instance*& out,
                               uint32_t heap_bytes, uint32_t stack_bytes) noexcept {
    out = nullptr;
    ++epoch_;
    last_symbol_[0] = '\0';
    if (!cfg_.catalog.open) return status::io_error;

    // Pick a free active app slot.
    int app_slot = -1;
    for (uint32_t i = 0u; i < kMaxActiveApps; ++i) {
        if (!apps_[i].active) { app_slot = static_cast<int>(i); break; }
    }
    if (app_slot < 0) return status::out_of_memory;

    loader::byte_source* src   = nullptr;
    uint32_t             fsize = 0u, fcrc = 0u;
    void*                tok   = nullptr;
    if (!cfg_.catalog.open(cfg_.catalog.ctx, app_name, src, fsize, fcrc, tok)) {
        return status::io_error;
    }
    auto close_app = [&]() {
        if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
    };

    search_box box;
    if (!box.ptr) { close_app(); return status::out_of_memory; }
    search_scratch& scr = *box.ptr;
    pin_scope       found_pins(*cfg_.flash); // What is found stays until the app itself pins it.

    // 1. Discover needed shared libraries from app's undefined symbols (no manifest!).
    elf_meta_box em_box;
    if (!em_box) { close_app(); return status::out_of_memory; }
    elf_meta_t& em = *em_box;
    if (auto st = parse_elf_sections(*src, cfg_.machine, em); st != status::ok) {
        close_app();
        return st;
    }
    const shdr_t& symtab = em.sh[em.symtab_idx];
    const shdr_t& strtab = em.sh[symtab.link];
    const uint32_t stride = (symtab.entsize >= kSymSize) ? symtab.entsize : kSymSize;
    const uint32_t nsyms  = symtab.size / stride;

    // Expose app.elf's STT_OBJECT symbols to any .lib cold-linked during this load.
    struct app_data_probe_ctx {
        loader::byte_source* src;
        const shdr_t*        symtab;
        const shdr_t*        strtab;
        uint32_t             stride;
        uint32_t             nsyms;
    } dprobe{src, &symtab, &strtab, stride, nsyms};
    auto app_data_size_fn = [](void* p, std::string_view nm) noexcept -> uint32_t {
        const auto* c = static_cast<const app_data_probe_ctx*>(p);
        for (uint32_t i = 1u; i < c->nsyms; ++i) {
            uint8_t se[kSymSize];
            if (!src_read(*c->src, c->symtab->offset + i * c->stride, se, kSymSize)) return 0u;
            const uint8_t  bind  = se[12] >> 4;
            const uint8_t  stype = se[12] & 0xFu;
            const uint16_t shndx = rd16_le(se + 14);
            const uint32_t no    = rd32_le(se + 0);
            if (bind == kStbLocal || stype != kSttObject ||
                shndx == kShnUndef || shndx == kShnAbs || no == 0u) {
                continue;
            }
            char nb[384];
            std::string_view sn;
            if (read_strtab_name(*c->src, *c->strtab, no, nb, sizeof(nb), sn) && sn == nm) {
                const uint32_t size = rd32_le(se + 8);
                return size ? size : 1u;
            }
        }
        return 0u;
    };
    struct probe_guard {
        loader_engine& eng;
        ~probe_guard() noexcept { eng.cur_app_data_size_ = nullptr; eng.cur_app_data_ctx_ = nullptr; }
    } pg{*this};
    cur_app_data_size_ = app_data_size_fn;
    cur_app_data_ctx_ = &dprobe;

    // List all .lib files of this ISA on SD card.
    lib_cand (&cands)[kMaxCardLibs] = scr.cands;
    uint32_t ncands = 0u;
    if (cfg_.catalog.list_suffix) {
        const char* suf = (cfg_.machine == kMachineArm) ? "-arm.lib" : "-riscv.lib";
        struct list_ctx { lib_cand* c; uint32_t* n; };
        list_ctx lctx{cands, &ncands};
        cfg_.catalog.list_suffix(
            cfg_.catalog.ctx, suf,
            [](const char* nm, uint32_t sz, void* u) {
                auto* lc = static_cast<list_ctx*>(u);
                if (*lc->n < kMaxCardLibs) {
                    std::snprintf(lc->c[*lc->n].name, sizeof(lc->c[*lc->n].name), "%s", nm);
                    lc->c[*lc->n].size = sz;
                    ++(*lc->n);
                }
            },
            &lctx);
    }

    shlib_handle* attached[kMaxAttachedLibs]{};
    uint32_t      nattached = 0u;
    auto attach = [&](shlib_handle* sh) -> status {
        const uint32_t before  = nattached;
        uint32_t       visited = 0u;
        const auto     st      = attach_shlib_with_deps(sh, attached, nattached, visited);
        for (uint32_t a = before; a < nattached; ++a) found_pins.add(attached[a]->extent_off);
        return st;
    };

    // Check each undefined symbol of the app against runtime -> loaded libs -> SD .lib candidates.
    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t se[kSymSize];
        if (!src_read(*src, symtab.offset + si * stride, se, kSymSize)) {
            close_app();
            return status::io_error;
        }
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        if (bind == kStbLocal || shndx != kShnUndef || no == 0u) continue;
        char (&nb)[384] = scr.nb;
        std::string_view nm;
        if (!read_strtab_name(*src, strtab, no, nb, sizeof(nb), nm)) continue;

        uint32_t dummy = 0u;
        if (cfg_.runtime.find && cfg_.runtime.find(cfg_.runtime.ctx, nm, dummy)) continue;

        bool found = false;
        for (uint32_t a = 0u; a < nattached && !found; ++a) {
            found = find_obj_export(attached[a]->hdr, attached[a]->extent_off, nm, dummy);
        }
        if (found) continue;

        // Check already-loaded single-copy shlibs first.
        for (auto& sh : shlibs_) {
            if (!sh.in_use || sh.machine != cfg_.machine || !is_resident(sh) ||
                !find_obj_export(sh.hdr, sh.extent_off, nm, dummy)) {
                continue;
            }
            char sh_name[24];
            std::snprintf(sh_name, sizeof(sh_name), "%.23s", sh.name);
            shlib_handle* now = nullptr;
            auto ast = ensure_shlib_impl(sh_name, now);
            if (ast != status::ok) { close_app(); return ast; }
            if (!find_obj_export(now->hdr, now->extent_off, nm, dummy)) continue;
            ast = attach(now);
            if (ast != status::ok) { close_app(); return ast; }
            found = true;
            break;
        }
        if (found) continue;

        // Probe SD candidate .lib files; load matching library ONCE via ensure_shlib()!
        for (uint32_t c = 0u; c < ncands && !found; ++c) {
            if (lib_defines(cands[c].name, nm, scr.lnb)) {
                shlib_handle* sh = nullptr;
                auto st = ensure_shlib_impl(cands[c].name, sh);
                if (st != status::ok) { close_app(); return st; }
                st = attach(sh);
                if (st != status::ok) { close_app(); return st; }
                found = true;
            }
        }
    }

    // A library linked earlier, for another app, may hold for a variable of this
    // app a jump, too few pages, or pages that the slot has left since: then
    // it is linked again. Not possible while another app runs it.
    bool promoted_any = false;
    for (uint32_t a = 0u; a < nattached; ++a) {
        shlib_handle* sh = attached[a];
        if (!sh || sh->hdr.import_count == 0u) continue;
        const uint8_t* iblob = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr.import_off);
        if (!iblob) continue;
        bool need_relink = false;
        for (uint32_t j = 0u; j < sh->hdr.import_count; ++j) {
            flash_import_rec rec{};
            std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
            if (rec.name_off >= sh->hdr.import_bytes) continue;
            const char*    nm   = reinterpret_cast<const char*>(iblob + rec.name_off);
            const uint32_t size = app_data_size_fn(&dprobe, nm);
            if (size == 0u) continue;
            data_ref now{};
            if ((rec.veneer_slot & kImportIsData) && find_data_slot(nm, now) &&
                now == data_ref::unpack(rec.veneer_slot) &&
                size <= now.pages * flash_store::kSectorBytes) {
                continue;
            }
            if (sh->refcount > 0u) {
                std::snprintf(last_symbol_, sizeof(last_symbol_), "%s", nm);
                close_app();
                return status::data_import;
            }
            if (!get_or_alloc_data_slot(nm, size, now)) {
                std::snprintf(last_symbol_, sizeof(last_symbol_), "%s", nm);
                close_app();
                return status::too_many_veneers;
            }
            need_relink = true;
        }
        if (need_relink) {
            char sh_name[24];
            std::snprintf(sh_name, sizeof(sh_name), "%.23s", sh->name);
            shlib_handle* now = nullptr;
            const auto rst = ensure_shlib_impl(sh_name, now, true);
            if (rst != status::ok) { close_app(); return rst; }
            attached[a] = now;
            found_pins.add(now->extent_off);
            promoted_any = true;
        }
    }
    if (promoted_any) {
        ++epoch_;
        for (uint32_t a = 0u; a < nattached; ++a) {
            char sh_name[24];
            std::snprintf(sh_name, sizeof(sh_name), "%.23s", attached[a]->name);
            shlib_handle* now = nullptr;
            const auto rst = ensure_shlib_impl(sh_name, now);
            if (rst != status::ok) { close_app(); return rst; }
            attached[a] = now;
            found_pins.add(now->extent_off);
        }
    }

    // Pin attached single-copy libraries before linking app.
    for (uint32_t a = 0u; a < nattached; ++a) {
        cfg_.flash->pin_extent(attached[a]->extent_off);
    }

    // Compute composite app cache key (file CRC + attached shlib generations + globals addr).
    uint32_t key_words[2u + kMaxAttachedLibs * 2u]{};
    uint32_t kw     = 0u;
    key_words[kw++] = fcrc;
    for (uint32_t a = 0u; a < nattached; ++a) {
        key_words[kw++] = attached[a]->extent_off;
        key_words[kw++] = attached[a]->generation;
    }

    // Allocate dynamic SRAM globals/heap/stack for this app instance.
    place_sections(em, 0u, 0u);
    const uint32_t gsize = em.data_bytes ? align_up(em.data_bytes, 16u) : 16u;
    void* gblk = global_mem().alloc(gsize, 16u, mem_tier::sram_only);
    void* hblk = heap_bytes ? global_mem().alloc(heap_bytes, 16u, mem_tier::any) : nullptr;
    void* sblk = stack_bytes ? global_mem().alloc(stack_bytes, 16u, mem_tier::sram_only) : nullptr;
    if (!gblk || (heap_bytes && !hblk) || (stack_bytes && !sblk)) {
        if (gblk) global_mem().free(gblk);
        if (hblk) global_mem().free(hblk);
        if (sblk) global_mem().free(sblk);
        for (uint32_t a = 0u; a < nattached; ++a) cfg_.flash->unpin_extent(attached[a]->extent_off);
        close_app();
        return status::out_of_memory;
    }

    const uint32_t app_data_run = cfg_.app_globals_run_base
                                      ? cfg_.app_globals_run_base
                                      : static_cast<uint32_t>(reinterpret_cast<uintptr_t>(gblk));
    key_words[kw++] = app_data_run;
    const uint32_t comp_crc = crc32_ieee(key_words, kw * 4u);

    uint32_t         extent_off = 0u;
    flash_obj_header& hdr       = scr.hdr;
    bool             cache_hit  = false;

    if (const flash_dir_entry* cached =
            cfg_.flash->find(flash_kind::app, cfg_.machine, app_name, fsize, comp_crc)) {
        const uint8_t* raw = cfg_.flash->xip_ptr(cached->extent_off);
        if (raw) {
            std::memcpy(&hdr, raw, sizeof(hdr));
            if (hdr.magic == kObjMagic) {
                extent_off = cached->extent_off;
                cache_hit  = true;
                ++app_cache_hits_;
                // Restore initial globals from Flash template into fresh dynamic SRAM block!
                if (hdr.data_bytes > 0u) {
                    const uint8_t* tpl = cfg_.flash->xip_ptr(extent_off + hdr.template_off);
                    if (tpl) std::memcpy(gblk, tpl, hdr.data_bytes);
                }
            }
        }
    }

    if (!cache_hit) {
        auto st = link_single_object(app_name, flash_kind::app, *src, fsize, comp_crc,
                                     attached, nattached, app_data_run,
                                     static_cast<uint8_t*>(gblk), gsize, extent_off, hdr);
        if (st != status::ok) {
            global_mem().free(gblk);
            if (hblk) global_mem().free(hblk);
            if (sblk) global_mem().free(sblk);
            for (uint32_t a = 0u; a < nattached; ++a) cfg_.flash->unpin_extent(attached[a]->extent_off);
            close_app();
            return st;
        }
        ++app_links_;
    }
    close_app();

    // Assemble app_instance, create private tlb-smmu space, map CoW lib globals, bind veneers!
    app_instance& app = apps_[app_slot];
    app               = app_instance{};
    app.active        = true;
    app.cache_hit     = cache_hit;
    app.machine       = cfg_.machine;
    app.asid_slot     = static_cast<uint16_t>(app_slot);
    app.extent_off    = extent_off;
    app.hdr           = hdr;
    app.sram_globals  = gblk;
    app.sram_heap     = hblk;
    app.sram_stack    = sblk;
    app.nlibs         = nattached;
    std::snprintf(app.name, sizeof(app.name), "%s", app_name);

    cfg_.flash->pin_extent(extent_off);
    for (uint32_t a = 0u; a < nattached; ++a) {
        app.libs[a] = attached[a];
        ++attached[a]->refcount;
    }

    if (cfg_.tlb.space_create) {
        app.tlb_space = cfg_.tlb.space_create(cfg_.tlb.ctx, app.name);
        if (!app.tlb_space) {
            unload_app(&app);
            return status::out_of_memory;
        }
        (void)app_heap_open(app.tlb_space, hblk, heap_bytes);
    }

    // Map each attached single-copy FK_SHLIB's fixed-VA CoW data template in app.tlb_space!
    if (cfg_.tlb.map_shlib_cow) {
        for (uint32_t a = 0u; a < nattached; ++a) {
            const shlib_handle* sh = app.libs[a];
            if (sh->hdr.share_bytes == 0u) continue;
            const uint8_t* tpl = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr.template_off);
            if (!cfg_.tlb.map_shlib_cow(cfg_.tlb.ctx, app.tlb_space,
                                        sh->hdr.data_run, sh->hdr.share_bytes, tpl)) {
                unload_app(&app);
                return status::out_of_memory;
            }
        }
        // Map each per-ASID Lib->App data/RTTI page pinned by this app!
        for (uint32_t m = 0u; m < app.hdr.data_map_count && m < kMaxAppDataMaps; ++m) {
            const uint8_t* tpl = cfg_.flash->xip_ptr(app.extent_off + app.hdr.data_map_off[m]);
            if (!cfg_.tlb.map_shlib_cow(cfg_.tlb.ctx, app.tlb_space,
                                        app.hdr.data_map_va[m], app.hdr.data_map_bytes[m], tpl)) {
                unload_app(&app);
                return status::out_of_memory;
            }
        }
    }

    // Bind Adaptive SRAM Veneers for every Lib -> App external symbol!
    if (const auto bst = bind_app_veneers(app); bst != status::ok) {
        unload_app(&app);
        return bst;
    }

    // Register ARM .ARM.exidx and RISC-V DWARF .eh_frame unwind tables!
    if (cfg_.tlb.register_exidx) {
        for (uint32_t a = 0u; a < nattached; ++a) {
            const auto& h = app.libs[a]->hdr;
            if (app.libs[a]->refcount == 1u && h.exidx_count > 0u) {
                cfg_.tlb.register_exidx(cfg_.tlb.ctx, h.code_run, h.code_bytes,
                                        h.code_run + h.exidx_off, h.exidx_count);
            }
        }
        if (app.hdr.exidx_count > 0u) {
            cfg_.tlb.register_exidx(cfg_.tlb.ctx, app.hdr.code_run, app.hdr.code_bytes,
                                    app.hdr.code_run + app.hdr.exidx_off, app.hdr.exidx_count);
        }
    }
    if (cfg_.tlb.register_eh_frame) {
        for (uint32_t a = 0u; a < nattached; ++a) {
            const auto& h = app.libs[a]->hdr;
            if (app.libs[a]->refcount == 1u && h.eh_frame_bytes > 0u) {
                const uint8_t* ep = cfg_.flash->xip_ptr(app.libs[a]->extent_off + h.code_off + h.eh_frame_off);
                if (ep) cfg_.tlb.register_eh_frame(cfg_.tlb.ctx, ep);
            }
        }
        if (app.hdr.eh_frame_bytes > 0u) {
            const uint8_t* ep = cfg_.flash->xip_ptr(app.extent_off + app.hdr.code_off + app.hdr.eh_frame_off);
            if (ep) cfg_.tlb.register_eh_frame(cfg_.tlb.ctx, ep);
        }
    }

    out = &app;
    return status::ok;
}

void loader_engine::unload_app(app_instance* app) noexcept {
    if (!app || !app->active) return;

    if (cfg_.tlb.unregister_exidx && app->hdr.exidx_count > 0u) {
        cfg_.tlb.unregister_exidx(cfg_.tlb.ctx, app->hdr.code_run);
    }
    if (cfg_.tlb.unregister_eh_frame && app->hdr.eh_frame_bytes > 0u) {
        const uint8_t* ep = cfg_.flash->xip_ptr(app->extent_off + app->hdr.code_off + app->hdr.eh_frame_off);
        if (ep) cfg_.tlb.unregister_eh_frame(cfg_.tlb.ctx, ep);
    }

    unbind_app_veneers(*app);
    app_heap_close(app->tlb_space);

    if (cfg_.tlb.space_destroy && app->tlb_space) {
        cfg_.tlb.space_destroy(cfg_.tlb.ctx, app->tlb_space);
        app->tlb_space = nullptr;
    }

    // Drop refcounts on single-copy shared libs (they STAY resident in Flash!).
    for (uint32_t a = 0u; a < app->nlibs; ++a) {
        if (app->libs[a]) {
            if (app->libs[a]->refcount > 0u) {
                --app->libs[a]->refcount;
                if (app->libs[a]->refcount == 0u) {
                    const auto& h = app->libs[a]->hdr;
                    if (cfg_.tlb.unregister_exidx && h.exidx_count > 0u) {
                        cfg_.tlb.unregister_exidx(cfg_.tlb.ctx, h.code_run);
                    }
                    if (cfg_.tlb.unregister_eh_frame && h.eh_frame_bytes > 0u) {
                        const uint8_t* ep = cfg_.flash->xip_ptr(
                            app->libs[a]->extent_off + h.code_off + h.eh_frame_off);
                        if (ep) cfg_.tlb.unregister_eh_frame(cfg_.tlb.ctx, ep);
                    }
                }
            }
            cfg_.flash->unpin_extent(app->libs[a]->extent_off);
        }
    }
    cfg_.flash->unpin_extent(app->extent_off);

    // Free dynamic SRAM blocks immediately (zero idle globals retention!).
    if (app->sram_globals) global_mem().free(app->sram_globals);
    if (app->sram_heap)    global_mem().free(app->sram_heap);
    if (app->sram_stack)   global_mem().free(app->sram_stack);

    *app = app_instance{};
}

bool loader_engine::get_veneer_info(uint32_t k, veneer_info& out) const noexcept {
    if (k >= veneer_count_ || !veneers_[k].in_use) return false;
    out = veneer_info{};
    std::snprintf(out.name, sizeof(out.name), "%s", veneers_[k].name);
    out.machine       = veneers_[k].machine;
    out.mode          = veneers_[k].mode;
    out.exec_addr     = veneer_exec_addr(veneers_[k].machine,
                                         veneer_run_base_ + k * kVeneerStride);
    out.direct_target = veneers_[k].direct_target;
    out.asid_va       = cfg_.asid_veneer_va + k * 4u;
    std::memcpy(out.code, veneer_mem_ + k * kVeneerStride, kVeneerStride);
    return true;
}

uint32_t loader_engine::active_app_count() const noexcept {
    uint32_t n = 0u;
    for (const auto& a : apps_) {
        if (a.active) ++n;
    }
    return n;
}

const app_instance* loader_engine::active_app_at(uint32_t idx) const noexcept {
    if (idx >= kMaxActiveApps || !apps_[idx].active) return nullptr;
    return &apps_[idx];
}

const shlib_handle* loader_engine::shlib_at(uint32_t idx) const noexcept {
    if (idx >= 32u || !shlibs_[idx].in_use) return nullptr;
    return &shlibs_[idx];
}

bool loader_engine::reset_cache() noexcept {
    if (active_app_count() > 0u) return false;
    std::memset(shlibs_, 0, sizeof(shlibs_));
    std::memset(veneers_, 0, sizeof(veneers_));
    std::memset(data_slots_, 0, sizeof(data_slots_));
    veneer_count_     = 0u;
    data_slot_count_  = 0u;
    data_page_count_  = 0u;
    shlib_links_      = 0u;
    shlib_cache_hits_ = 0u;
    app_links_        = 0u;
    app_cache_hits_   = 0u;
    if (veneer_mem_) {
        std::memset(veneer_mem_, 0, kMaxVeneerSlots * kVeneerStride);
        veneer_sync_icache(veneer_mem_, kMaxVeneerSlots * kVeneerStride);
    }
    return true;
}

loader_stats loader_engine::stats() const noexcept {
    loader_stats st{};
    st.sym_lookups       = sym_lookups_;
    st.sym_probes        = sym_probes_;
    st.weak_overrides    = weak_overrides_;
    st.shlib_links       = shlib_links_;
    st.shlib_cache_hits  = shlib_cache_hits_;
    st.app_links         = app_links_;
    st.app_cache_hits    = app_cache_hits_;
    st.veneers_allocated = veneer_count_;
    for (uint32_t k = 0u; k < veneer_count_; ++k) {
        if (!veneers_[k].in_use) continue;
        if (veneers_[k].mode == veneer_mode::direct_fast) ++st.veneers_mode_a;
        else if (veneers_[k].mode == veneer_mode::asid_indirect) ++st.veneers_mode_b;
    }
    return st;
}

} // namespace agy::reloc
