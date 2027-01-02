#include "agy_reloc.hpp"
#include "../core/app_heap.hpp"
#include "../core/app_print.hpp"
#include "../core/mem_mgr.hpp"
#include "../core/sd_fat_cache.hpp"

#include "loader/arm-reloc.hpp"
#include "reloc/riscv-reloc.hpp"

#include <cstdio>
#include <cstring>
#include <new>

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
constexpr uint8_t  kSttFunc   = 2u;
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
    void*     mem{nullptr}; ///< One block for the five tables, each with shnum places
    shdr_t*   sh{nullptr};
    uint32_t* sec_base{nullptr};
    uint32_t* pin_va{nullptr};
    bool*     in_data{nullptr};
    bool*     in_pin{nullptr};
    uint32_t code_bytes{0};
    uint32_t data_bytes{0};
    uint32_t exidx_entries{0};
    uint32_t exidx_off{0};
    uint32_t eh_frame_off{0};
    uint32_t eh_frame_bytes{0};
    uint32_t init_base{0}, init_count{0};
    uint32_t fini_base{0}, fini_count{0};
    /// Variables of an app that its libraries use, and the pages that they get.
    struct req_t { uint32_t hash; uint32_t va; uint32_t bytes; const char* name; };
    req_t    reqs[kMaxAppDataMaps]{};
    uint32_t dmap_va[kMaxAppDataMaps]{};
    uint32_t dmap_rel[kMaxAppDataMaps]{};
    uint32_t dmap_len[kMaxAppDataMaps]{};
};

struct elf_meta_box {
    elf_meta_t* ptr{nullptr};
    elf_meta_box() noexcept {
        ptr = static_cast<elf_meta_t*>(
            global_mem().alloc(sizeof(elf_meta_t), 8u, mem_tier::any));
        if (ptr) *ptr = elf_meta_t{};
    }
    ~elf_meta_box() noexcept {
        if (ptr && ptr->mem) global_mem().free(ptr->mem);
        if (ptr) global_mem().free(ptr);
    }
    elf_meta_box(const elf_meta_box&) = delete;
    elf_meta_box& operator=(const elf_meta_box&) = delete;
    explicit operator bool() const noexcept { return ptr != nullptr; }
    elf_meta_t& operator*() noexcept { return *ptr; }
    elf_meta_t* operator->() noexcept { return ptr; }
};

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

bool src_read(loader::byte_source& s, uint32_t off, void* dst, uint32_t len) noexcept {
    if (len == 0u) return true;
    auto r = s.read_at(off, std::span<std::byte>(static_cast<std::byte*>(dst), len));
    return static_cast<bool>(r);
}

status parse_elf_sections(loader::byte_source& src, uint16_t want_machine,
                          elf_meta_t& out) noexcept {
    if (out.mem || src.size() < 52u) return status::not_elf;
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
    if (out.shnum == 0u || out.shentsize < 40u) {
        return status::bad_section;
    }
    if (uint64_t(out.shoff) + uint64_t(out.shnum) * out.shentsize > src.size()) {
        return status::bad_section;
    }
    const uint32_t bytes = out.shnum * (sizeof(shdr_t) + 2u * sizeof(uint32_t) + 2u * sizeof(bool));
    out.mem = global_mem().alloc(bytes, 8u, mem_tier::any);
    if (!out.mem) return status::out_of_memory;
    std::memset(out.mem, 0, bytes);
    out.sh       = static_cast<shdr_t*>(out.mem);
    out.sec_base = reinterpret_cast<uint32_t*>(out.sh + out.shnum);
    out.pin_va   = out.sec_base + out.shnum;
    out.in_data  = reinterpret_cast<bool*>(out.pin_va + out.shnum);
    out.in_pin   = out.in_data + out.shnum;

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

/// The variables and type information of the app, for the libraries that are linked during
/// this load. Listed once: a library asks for each name that it does not know.
/// With `funcs` also the functions of the app that are not weak.
struct app_data_t {
    static constexpr uint32_t kStrong = 1u << 31; // in `size`: not a weak symbol. A function has size 0.
    struct item_t { uint32_t hash, name_off, size; };
    loader::byte_source* src;
    shdr_t               symtab, strtab;
    uint32_t             stride, nsyms;
    bool                 funcs;
    item_t*              items{nullptr};
    uint32_t             n{0};

    ~app_data_t() noexcept { release(); }
    void release() noexcept {
        if (items) global_mem().free(items);
        items = nullptr;
    }
    template <typename F> // f(name_off, size) -> false: stop
    bool each(F&& f) const noexcept {
        for (uint32_t i = 1u; i < nsyms; ++i) {
            uint8_t se[kSymSize];
            if (!src_read(*src, symtab.offset + i * stride, se, kSymSize)) return false;
            const uint16_t shndx = rd16_le(se + 14);
            const uint32_t no    = rd32_le(se + 0);
            const uint8_t  bind  = se[12] >> 4;
            const bool     data  = (se[12] & 0xFu) == kSttObject;
            if (bind == kStbLocal || shndx == kShnUndef || shndx == kShnAbs || no == 0u) continue;
            if (!data && !(funcs && bind == kStbGlobal && (se[12] & 0xFu) == kSttFunc)) continue;
            const uint32_t size = rd32_le(se + 8);
            if (!f(no, (data ? (size ? size : 1u) : 0u) | (bind == kStbGlobal ? kStrong : 0u))) break;
        }
        return true;
    }
    /// Without memory for the list each question reads the file: slow, but right.
    void list(char (&nb)[384]) noexcept {
        uint32_t cap = 0u;
        if (!each([&](uint32_t, uint32_t) { ++cap; return true; }) || cap == 0u) return;
        items = static_cast<item_t*>(global_mem().alloc(cap * sizeof(item_t), 4u, mem_tier::any));
        if (!items) return;
        n = 0u;
        const bool ok = each([&](uint32_t no, uint32_t size) {
            std::string_view sn;
            if (read_strtab_name(*src, strtab, no, nb, sizeof(nb), sn) && n < cap) {
                items[n++] = item_t{fnv1a_32(sn.data(), sn.size()), no, size};
            }
            return true;
        });
        if (!ok) release();
    }
    /// What is known of a name: its size and kStrong; 0: the app does not have it.
    uint32_t look_up(std::string_view nm) const noexcept {
        char     nb[384];
        uint32_t found = 0u;
        auto     same  = [&](uint32_t no, uint32_t size) {
            std::string_view sn;
            if (read_strtab_name(*src, strtab, no, nb, sizeof(nb), sn) && sn == nm) found = size;
            return found == 0u;
        };
        if (!items) {
            (void)each(same);
            return found;
        }
        const uint32_t h = fnv1a_32(nm.data(), nm.size());
        for (uint32_t i = 0u; i < n; ++i) {
            if (items[i].hash == h && !same(items[i].name_off, items[i].size)) break;
        }
        return found;
    }
    uint32_t size_of(std::string_view nm) const noexcept { return look_up(nm) & ~kStrong; }
};

void place_sections(elf_meta_t& em, uint32_t code_run, uint32_t data_run) noexcept {
    uint32_t cu = 0u, du = 0u, ex = 0u;
    std::memset(em.in_data, 0, em.shnum * sizeof(bool));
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
        case status::too_many_apps:     return "too_many_apps";
        case status::name_too_long:     return "name_too_long";
    }
    return "unknown";
}

// ============================================================================
// sym_index: O(1) FNV-1a open-addressed symbol table with ELF ODR precedence
// ============================================================================

/// Another kind of hash than FNV-1a (Murmur3's steps), so that the two do not fail together.
static uint32_t second_hash(std::string_view s) noexcept {
    return agy::hash2_32(s.data(), s.size());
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

template <class F> void loader_engine::each_flash_import(F&& fn) const noexcept {
    for (uint32_t i = 0u; i < flash_store::kMaxEntries; ++i) {
        const flash_dir_entry* e = cfg_.flash->entry_at(i);
        // An entry of another firmware holds that firmware's addresses: not used.
        if (!e || e->kind != static_cast<uint8_t>(flash_kind::shlib) || e->machine != cfg_.machine ||
            e->build_id != cfg_.flash->build_id()) {
            continue;
        }
        const auto* hdr = reinterpret_cast<const flash_obj_header*>(cfg_.flash->xip_ptr(e->extent_off));
        if (!hdr || hdr->magic != kObjMagic || hdr->kind != e->kind) continue;
        const uint8_t* iblob = cfg_.flash->xip_ptr(e->extent_off + hdr->import_off);
        for (uint32_t j = 0u; iblob && j < hdr->import_count; ++j) {
            flash_import_rec rec{};
            std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
            if (rec.name_off < hdr->import_bytes) fn(rec, reinterpret_cast<const char*>(iblob + rec.name_off));
        }
    }
}

loader_engine::sym_key loader_engine::key_of_symbol(std::string_view name) noexcept {
    return sym_key{fnv1a_32(name.data(), name.size()), second_hash(name), static_cast<uint16_t>(name.size())};
}

bool loader_engine::init(const loader_config& cfg) noexcept {
    if (!cfg.flash) return false;
    cfg_ = cfg;
    for (auto& x : veneers_) x = veneer_slot_t{};
    for (auto& x : data_slots_) x = data_slot_t{};
    for (auto& x : shlibs_) x = shlib_handle{};
    for (auto& x : apps_) x = app_instance{};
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

    if (cfg.machine == kMachineRiscv) {
        // The lower 12 bits as in the page of each app: see veneer_emit.hpp.
        if ((cfg.asid_veneer_va & 0xFFFu) != 0u || (cfg.veneer_run_base & 0xFFFu) != 0u) return false;
        owns_veneer_words_ = cfg.veneer_words_buf == nullptr;
        veneer_words_      = cfg.veneer_words_buf;
        if (!veneer_words_) {
            veneer_words_ = static_cast<uint32_t*>(
                global_mem().alloc(kMaxVeneerSlots * sizeof(uint32_t), 4096u, mem_tier::sram_only));
        }
        if (!veneer_words_) return false;
        std::memset(veneer_words_, 0, kMaxVeneerSlots * sizeof(uint32_t));
        veneer_words_run_ = cfg.veneer_run_base ? cfg.veneer_run_base + kMaxVeneerSlots * kVeneerStride
                                                : static_cast<uint32_t>(reinterpret_cast<uintptr_t>(veneer_words_));
    }
    if (cfg.veneer_sram_buf) {
        veneer_mem_      = cfg.veneer_sram_buf;
        owns_veneer_mem_ = false;
    } else {
        veneer_mem_ = static_cast<uint8_t*>(
            global_mem().alloc(kMaxVeneerSlots * kVeneerStride, 16u, mem_tier::sram_only));
        if (!veneer_mem_) {
            if (owns_veneer_words_ && veneer_words_) global_mem().free(veneer_words_);
            veneer_words_ = nullptr;
            return false;
        }
        owns_veneer_mem_ = true;
    }
    std::memset(veneer_mem_, 0, kMaxVeneerSlots * kVeneerStride);
    veneer_run_base_ = cfg.veneer_run_base
                           ? cfg.veneer_run_base
                           : static_cast<uint32_t>(reinterpret_cast<uintptr_t>(veneer_mem_));

    // The libraries in the flash hold addresses of slots: those keep their names.
    each_flash_import([this](const flash_import_rec& rec, const char* nm) {
        if (rec.veneer_slot & kImportIsData) {
            const data_ref r = data_ref::unpack(rec.veneer_slot);
            if (!r.valid()) return;
            auto& ds = data_slots_[r.slot];
            if (r.page + 1u > data_page_count_) data_page_count_ = r.page + 1u;
            if (r.slot + 1u > data_slot_count_) data_slot_count_ = r.slot + 1u;
            if (ds.use != slot_use::free && ds.pages >= r.pages) return; // Two libraries: the larger place.
            ds = data_slot_t{key_of_symbol(nm), static_cast<uint16_t>(r.page), static_cast<uint16_t>(r.pages), slot_use::used};
        } else if (rec.veneer_slot < kMaxVeneerSlots) {
            veneers_[rec.veneer_slot] = veneer_slot_t{key_of_symbol(nm), veneer_mode::uninitialized, slot_use::used, 0u};
            if (rec.veneer_slot + 1u > veneer_count_) veneer_count_ = rec.veneer_slot + 1u;
            recompute_veneer(rec.veneer_slot);
        }
    });
    return true;
}

void loader_engine::shutdown() noexcept {
    for (uint32_t i = 0u; i < kMaxActiveApps; ++i) {
        if (apps_[i].active) unload_app(&apps_[i]);
    }
    if (owns_veneer_mem_ && veneer_mem_) {
        global_mem().free(veneer_mem_);
    }
    if (owns_veneer_words_ && veneer_words_) global_mem().free(veneer_words_);
    owns_veneer_words_ = false;
    veneer_mem_      = nullptr;
    veneer_words_    = nullptr;
    owns_veneer_mem_ = false;
}

void loader_engine::begin_load() noexcept {
    ++epoch_;
    named_count_ = 0u;
    for (auto& vs : veneers_)    if (vs.use == slot_use::fresh) vs.use = slot_use::used;
    for (auto& ds : data_slots_) if (ds.use == slot_use::fresh) ds.use = slot_use::used;
}

uint32_t loader_engine::reclaim_slots() noexcept {
    uint32_t calls[kMaxVeneerSlots / 32u]{}, vars[kMaxDataSlots / 32u]{};
    each_flash_import([&](const flash_import_rec& rec, const char*) {
        const bool     is_data = (rec.veneer_slot & kImportIsData) != 0u;
        const uint32_t k       = is_data ? data_ref::unpack(rec.veneer_slot).slot : rec.veneer_slot;
        if (k < (is_data ? kMaxDataSlots : kMaxVeneerSlots)) (is_data ? vars : calls)[k / 32u] |= 1u << (k % 32u);
    });
    uint32_t freed = 0u;
    for (uint32_t k = 0u; k < kMaxVeneerSlots; ++k) {
        if (veneers_[k].use != slot_use::used || (calls[k / 32u] >> (k % 32u) & 1u)) continue;
        veneers_[k] = veneer_slot_t{};
        ++freed;
    }
    for (uint32_t k = 0u; k < kMaxDataSlots; ++k) {
        if (data_slots_[k].use != slot_use::used || (vars[k / 32u] >> (k % 32u) & 1u)) continue;
        data_slots_[k] = data_slot_t{};
        ++freed;
    }
    return freed;
}

bool loader_engine::make_room() noexcept {
    while (reclaim_slots() == 0u) {
        if (!cfg_.flash->evict_shlib()) return false;
    }
    return true;
}

bool loader_engine::get_or_alloc_veneer(std::string_view name, uint32_t& out_slot,
                                        uint32_t& out_exec_addr) noexcept {
    const sym_key key = key_of_symbol(name);
    uint32_t      k   = kMaxVeneerSlots;
    do {
        for (uint32_t i = 0u; i < kMaxVeneerSlots; ++i) {
            if (veneers_[i].use != slot_use::free && veneers_[i].key == key) { k = i; break; }
            if (veneers_[i].use == slot_use::free && k == kMaxVeneerSlots) k = i;
        }
    } while (k == kMaxVeneerSlots && make_room());
    if (k == kMaxVeneerSlots) return false;
    if (veneers_[k].use == slot_use::free) {
        veneers_[k] = veneer_slot_t{key, veneer_mode::uninitialized, slot_use::fresh, 0u};
        if (k >= veneer_count_) veneer_count_ = k + 1u;
        recompute_veneer(k);
    }
    veneers_[k].use = slot_use::fresh;
    out_slot        = k;
    out_exec_addr   = veneer_exec_addr(cfg_.machine, veneer_run_base_ + k * kVeneerStride);
    return true;
}

bool loader_engine::find_data_slot(std::string_view name, data_ref& out) const noexcept {
    const sym_key key = key_of_symbol(name);
    for (uint32_t k = 0u; k < data_slot_count_; ++k) {
        const data_slot_t& ds = data_slots_[k];
        if (ds.use != slot_use::free && ds.key == key) {
            out = data_ref{k, ds.page, ds.pages};
            return true;
        }
    }
    return false;
}

/// First pages that were never used; then a gap that no slot and no library in the flash has.
bool loader_engine::find_pages(uint32_t pages, uint32_t& out_page) const noexcept {
    if (pages <= kMaxDataPages - data_page_count_) {
        out_page = data_page_count_ + pages - 1u;
        return true;
    }
    uint32_t taken[kMaxDataPages / 32u]{};
    auto     take = [&](const data_ref& r) {
        for (uint32_t i = 0u; r.valid() && i < r.pages; ++i) taken[(r.page - i) / 32u] |= 1u << ((r.page - i) % 32u);
    };
    for (uint32_t k = 0u; k < kMaxDataSlots; ++k) {
        if (data_slots_[k].use != slot_use::free) take(data_ref{k, data_slots_[k].page, data_slots_[k].pages});
    }
    each_flash_import([&](const flash_import_rec& rec, const char*) {
        if (rec.veneer_slot & kImportIsData) take(data_ref::unpack(rec.veneer_slot));
    });
    uint32_t run = 0u;
    for (uint32_t p = 0u; p < kMaxDataPages; ++p) {
        run = (taken[p / 32u] >> (p % 32u) & 1u) ? 0u : run + 1u;
        if (run == pages) {
            out_page = p;
            return true;
        }
    }
    return false;
}

bool loader_engine::get_or_alloc_data_slot(std::string_view name, uint32_t bytes, data_ref& out) noexcept {
    const uint32_t pages = round_up_sector(bytes ? bytes : 1u) / flash_store::kSectorBytes;
    const bool     known = find_data_slot(name, out);
    if (known) data_slots_[out.slot].use = slot_use::fresh;
    if (known && out.pages >= pages) return true;
    if (pages > kMaxDataPages ||
        cfg_.share_va_end < cfg_.share_va_base + (kMaxDataPages + 1u) * flash_store::kSectorBytes) {
        return false;
    }
    // A slot that grows leaves its old pages: an idle library may still have
    // their address. It is linked again before an app uses it.
    uint32_t k = known ? out.slot : kMaxDataSlots, page = 0u;
    for (;;) {
        for (uint32_t i = 0u; i < kMaxDataSlots && k == kMaxDataSlots; ++i) {
            if (data_slots_[i].use == slot_use::free) k = i;
        }
        if (k < kMaxDataSlots && find_pages(pages, page)) break;
        if (!make_room()) return false;
    }
    if (k >= data_slot_count_) data_slot_count_ = k + 1u;
    if (page >= data_page_count_) data_page_count_ = page + 1u;
    data_slots_[k] = data_slot_t{key_of_symbol(name), static_cast<uint16_t>(page), static_cast<uint16_t>(pages), slot_use::fresh};
    out            = data_ref{k, page, pages};
    return true;
}

void loader_engine::recompute_veneer(uint32_t k) noexcept {
    if (k >= veneer_count_ || veneers_[k].use == slot_use::free) return;
    veneer_slot_t& vs = veneers_[k];

    uint32_t first_target = 0u;
    bool     have_first   = false;
    bool     conflict     = false;

    for (const auto& app : apps_) {
        if (!app.active || k >= app.ntargets || app.targets[k] == 0u) continue;
        if (!have_first) {
            first_target = app.targets[k];
            have_first   = true;
        } else if (app.targets[k] != first_target) {
            conflict = true;
            break;
        }
    }

    // Mode B: the apps define DIFFERENT targets, each one reads its own. Mode A: one target for all.
    uint8_t* slot_ptr = veneer_mem_ + k * kVeneerStride;
    vs.mode           = conflict ? veneer_mode::asid_indirect : veneer_mode::direct_fast;
    vs.direct_target  = conflict ? 0u : have_first ? first_target : cfg_.unresolved_trap_addr;
    emit_veneer(cfg_.machine,
                veneer_place{slot_ptr, veneer_words_ ? veneer_words_ + k : nullptr,
                             veneer_words_run_ + k * 4u, cfg_.asid_veneer_va + k * 4u},
                vs.mode, vs.direct_target);
    veneer_sync_icache(slot_ptr, kVeneerStride);
}

bool loader_engine::find_obj_export(const obj_info& hdr, uint32_t extent_off,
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
    if (veneer_count_ > 0u) {
        app.targets = static_cast<uint32_t*>(global_mem().alloc(veneer_count_ * sizeof(uint32_t), 4u, mem_tier::any));
        if (!app.targets) return status::out_of_memory;
        std::memset(app.targets, 0, veneer_count_ * sizeof(uint32_t));
        app.ntargets = veneer_count_;
    }
    for (uint32_t li = 0u; li < app.nlibs; ++li) {
        const shlib_handle* sh = app.libs[li];
        if (!sh || sh->hdr->import_count == 0u) continue;
        const uint8_t* iblob = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr->import_off);
        if (!iblob) return status::flash_error;
        for (uint32_t j = 0u; j < sh->hdr->import_count; ++j) {
            flash_import_rec rec{};
            std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
            if (rec.veneer_slot & kImportIsData) {
                continue; // Bound per-ASID via app.hdr->data_map_* in tlb-smmu.
            }
            if (rec.veneer_slot >= app.ntargets || rec.name_off >= sh->hdr->import_bytes) {
                return status::flash_error;
            }
            const char*      sym_name = reinterpret_cast<const char*>(iblob + rec.name_off);
            uint32_t         resolved = cfg_.unresolved_trap_addr; // Guarded fallback for subset apps!
            bool             is_data  = false;
            (void)find_obj_export(*app.hdr, app.extent_off, sym_name, resolved, &is_data);

            // Also check other attached libraries (in case LibB satisfies LibA's late import).
            if (resolved == cfg_.unresolved_trap_addr) {
                for (uint32_t lj = 0u; lj < app.nlibs; ++lj) {
                    if (lj != li && find_obj_export(*app.libs[lj]->hdr, app.libs[lj]->extent_off,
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

            app.targets[rec.veneer_slot] = resolved;
            recompute_veneer(rec.veneer_slot);
        }
    }
    return status::ok;
}

void loader_engine::unbind_app_veneers(app_instance& app) noexcept {
    for (uint32_t k = 0u; k < app.ntargets; ++k) {
        if (app.targets[k] == 0u) continue;
        app.targets[k] = 0u;
        recompute_veneer(k);
    }
    if (app.targets) global_mem().free(app.targets);
    app.targets  = nullptr;
    app.ntargets = 0u;
}

shlib_handle* loader_engine::find_shlib(const char* lib_name) noexcept {
    const name_key key = key_of(lib_name);
    for (auto& sh : shlibs_) {
        if (sh.in_use && sh.machine == cfg_.machine && sh.key == key) {
            return &sh;
        }
    }
    return nullptr;
}

const shlib_handle* loader_engine::chosen(std::string_view nm, shlib_handle* const* libs, uint32_t n,
                                          uint32_t& addr) const noexcept {
    for (uint32_t k = 0u; k < named_count_; ++k) {
        for (uint32_t d = 0u; d < n; ++d) {
            if (libs[d] && libs[d]->key == named_[k] && find_obj_export(libs[d]->info(), libs[d]->extent_off, nm, addr)) {
                return libs[d];
            }
        }
    }
    return nullptr;
}

name_picks::~name_picks() noexcept {
    if (list) global_mem().free(list);
}

bool name_picks::add(uint32_t sym, uint32_t addr) noexcept {
    if (count == cap) {
        const uint32_t more = cap == 0u ? 16u : cap * 2u;
        auto*          p    = static_cast<pick*>(global_mem().alloc(more * sizeof(pick), 4u, mem_tier::any));
        if (!p) return false;
        if (list) {
            std::memcpy(p, list, count * sizeof(pick));
            global_mem().free(list);
        }
        list = p;
        cap  = more;
    }
    list[count++] = pick{sym, addr};
    return true;
}

__attribute__((noinline)) status loader_engine::settle_names(const char* user, flash_kind kind, loader::byte_source& src,
                                                             shlib_handle* const* deps, uint32_t ndep,
                                                             name_picks& picks) noexcept {
    const bool ask = cfg_.ambiguous && cfg_.sym_db && cfg_.sym_db->ready();
    if (ndep == 0u || (!ask && named_count_ == 0u)) return status::ok;
    constexpr uint32_t kHits = 16u, kPairs = 4u;
    struct work_t {
        char              nb[384];
        symdb::lookup_hit hits[kHits];
        ambiguity         pairs[kPairs];
    };
    struct box_t {
        work_t* p = static_cast<work_t*>(global_mem().alloc(sizeof(work_t), 8u, mem_tier::any));
        ~box_t() noexcept { if (p) global_mem().free(p); }
    } box;
    elf_meta_box em_box;
    if (!box.p || !em_box) return status::out_of_memory;
    work_t&     w  = *box.p;
    elf_meta_t& em = *em_box;
    if (const auto st = parse_elf_sections(src, cfg_.machine, em); st != status::ok) return st;
    const shdr_t& symtab = em.sh[em.symtab_idx];
    if (symtab.link >= em.shnum) return status::bad_section;
    const shdr_t&  strtab = em.sh[symtab.link];
    const uint32_t stride = symtab.entsize >= kSymSize ? symtab.entsize : kSymSize;
    const uint32_t nsyms  = symtab.size / stride;
    uint32_t       npairs = 0u;

    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t se[kSymSize];
        if (!src_read(src, symtab.offset + si * stride, se, kSymSize)) return status::io_error;
        const uint32_t no = rd32_le(se + 0);
        if ((se[12] >> 4) == kStbLocal || rd16_le(se + 14) != kShnUndef || no == 0u) continue;
        std::string_view nm;
        if (!read_strtab_name(src, strtab, no, w.nb, sizeof(w.nb), nm)) continue;

        // The last one of `deps` that has the name gives it, if nothing else is said.
        const shlib_handle* used = nullptr;
        uint32_t            addr = 0u, want_addr = 0u;
        for (uint32_t d = ndep; d-- > 0u && !used;) {
            if (deps[d] && find_obj_export(deps[d]->info(), deps[d]->extent_off, nm, addr)) used = deps[d];
        }
        if (!used) continue;
        const shlib_handle* want = chosen(nm, deps, ndep, want_addr);
        if (want && want_addr == addr) continue;
        if (want && kind == flash_kind::app) {
            if (!picks.add(si, want_addr)) return status::out_of_memory;
            continue;
        }
        if (!ask) continue;

        const uint32_t n     = cfg_.sym_db->find(cfg_.machine, nm, w.hits, kHits);
        const char*    other = nullptr;
        if (want) used = want;
        for (uint32_t h = 0u; h < n && !other; ++h) {
            if (w.hits[h].kind == symdb::mod_kind::lib && w.hits[h].sym_bind != kStbWeak &&
                !name_eq_ci(w.hits[h].module_name, used->name()) && !name_eq_ci(w.hits[h].module_name, user)) {
                other = w.hits[h].module_name;
            }
        }
        if (want) {
            // Every library has its own copy of an inline function, and those of a ring agree on one:
            // a library changes only if the name is a strong one.
            if (other && !picks.add(si, want_addr)) return status::out_of_memory;
            continue;
        }
        if (!other && kind == flash_kind::shlib && cur_app_has_ && cur_app_has_(cur_app_data_ctx_, nm)) other = "";
        if (!other) continue;

        uint32_t p = 0u;
        while (p < npairs && (!name_eq_ci(w.pairs[p].used, used->name()) || !name_eq_ci(w.pairs[p].other, other))) ++p;
        if (p < npairs) { ++w.pairs[p].more; continue; }
        if (npairs == kPairs) continue;
        ambiguity& a = *new (&w.pairs[npairs++]) ambiguity{};
        std::snprintf(a.symbol, sizeof(a.symbol), "%.*s", static_cast<int>(nm.size()), nm.data());
        std::snprintf(a.used, sizeof(a.used), "%s", used->name());
        std::snprintf(a.other, sizeof(a.other), "%s", other);
        a.user      = user;
        a.user_kind = kind;
    }
    for (uint32_t p = 0u; p < npairs; ++p) cfg_.ambiguous(w.pairs[p]);
    return status::ok;
}

status loader_engine::link_single_object(const char* name, flash_kind kind,
                                         loader::byte_source& src, uint32_t file_size,
                                         uint32_t key_crc, const name_picks& picks, shlib_handle* const* deps,
                                         uint32_t ndep, uint32_t data_run_override,
                                         uint8_t* data_stage_buf, uint32_t data_stage_cap,
                                         uint32_t& out_extent_off,
                                         link_step step, obj_info* out_plan,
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
        auto& reqs = em.reqs;
        uint32_t nreq = 0u;
        for (uint32_t d = 0u; d < ndep; ++d) {
            const shlib_handle* sh = deps[d];
            if (!sh || sh->info().import_count == 0u) continue;
            const uint8_t* iblob = cfg_.flash->xip_ptr(sh->extent_off + sh->info().import_off);
            if (!iblob) return status::flash_error;
            for (uint32_t j = 0u; j < sh->info().import_count; ++j) {
                flash_import_rec rec{};
                std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
                if (!(rec.veneer_slot & kImportIsData) || rec.name_off >= sh->info().import_bytes) continue;
                const data_ref dref = data_ref::unpack(rec.veneer_slot);
                if (!dref.valid()) return status::flash_error;
                const uint32_t va = data_va(dref);
                bool dup = false;
                for (uint32_t r = 0u; r < nreq; ++r) {
                    if (reqs[r].va == va) { dup = true; break; }
                }
                if (!dup) {
                    if (nreq >= kMaxAppDataMaps) return status::too_many_veneers;
                    reqs[nreq++] = elf_meta_t::req_t{rec.hash, va, dref.pages * flash_store::kSectorBytes,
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
            if (!sh || sh->info().export_count == 0u) continue;
            const uint8_t* eblob = cfg_.flash->xip_ptr(sh->extent_off + sh->info().export_off);
            if (!eblob) return false;
            for (uint32_t i = 0u; i < sh->info().export_count; ++i) {
                flash_export_rec rec{};
                std::memcpy(&rec, eblob + i * sizeof(rec), sizeof(rec));
                const uint32_t noff = rec.name_off & ~kExportIsData;
                if (noff >= sh->info().export_bytes) continue;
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
    for (uint32_t i = 0u; i < picks.count; ++i) {
        uint8_t          se[kSymSize];
        char             nb[384];
        std::string_view nm;
        if (!src_read(src, symtab.offset + picks.list[i].sym * sym_stride, se, kSymSize) ||
            !read_strtab_name(src, strtab, rd32_le(se + 0), nb, sizeof(nb), nm)) {
            return status::io_error;
        }
        if (const auto st = symidx.insert(nm, picks.list[i].addr, sym_index::bind_t::global, true); st != status::ok) return st;
    }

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
        while (!cfg_.flash->alloc_share_va(cfg_.share_va_base, shlib_va_end, share_sz, data_run)) {
            if (!cfg_.flash->evict_shlib()) return status::out_of_memory;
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
            if (st != status::ok) {
                std::snprintf(last_symbol_, sizeof(last_symbol_), "%.*s", static_cast<int>(nm.size()), nm.data());
                cleanup_all();
                return st;
            }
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
        // What a library that uses this one reads.
        out_extent_off         = extent_off;
        out_plan->code_run     = code_run;
        out_plan->data_run     = data_run;
        out_plan->export_off   = exp_off;
        out_plan->export_count = nexp;
        out_plan->export_bytes = exp_bytes;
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
        for (uint16_t j = 0u; j < em.shnum; ++j) {
            if (em.sh[j].type == (is_rela ? kShtRela : kShtRel) && em.sh[j].info == i &&
                em.sh[j].size > 0u) {
                if (nr == 8u) { cleanup_stream(); return status::bad_section; }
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
            em.dmap_va[dmap_cnt]  = em.pin_va[i];
            em.dmap_rel[dmap_cnt] = page_off;
            em.dmap_len[dmap_cnt] = bytes;
            ++dmap_cnt;
            page_off += bytes;
        }
    }

    // 6. Write Sector 0 flash_obj_header and commit directory entry atomically!
    std::memset(sector_buf, 0xFF, flash_store::kSectorBytes);
    auto& out_hdr = *new (sector_buf) flash_obj_header{};
    std::snprintf(out_hdr.name, sizeof(out_hdr.name), "%s", name);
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
        std::snprintf(out_hdr.dep_names[d], sizeof(out_hdr.dep_names[d]), "%s", deps[d]->name());
        out_hdr.dep_extent[d] = deps[d]->extent_off;
        out_hdr.dep_gen[d]    = deps[d]->generation;
    }
    out_hdr.data_map_count = dmap_cnt;
    for (uint32_t m = 0u; m < dmap_cnt; ++m) {
        out_hdr.data_map_va[m]  = em.dmap_va[m];
        out_hdr.data_map_off[m] = em.dmap_rel[m];
        out_hdr.data_map_bytes[m] = em.dmap_len[m];
    }
    if (kind == flash_kind::app) {
        uint32_t ent_addr = 0u;
        if (symidx.find("app_entry", ent_addr) || symidx.find("main", ent_addr)) {
            out_hdr.entry_off = (ent_addr & ~1u) - code_run;
        }
    }

    if (!cfg_.flash->erase_and_program_sector(extent_off, sector_buf)) {
        cleanup_stream();
        return status::flash_error;
    }

    flash_dir_entry dent{};
    dent.name         = key_of(name);
    dent.key_size     = file_size;
    dent.key_crc      = key_crc;
    dent.extent_off   = extent_off;
    dent.extent_bytes = total_ext;
    dent.share_va     = data_run; // FK_APP: the address of its globals, one copy for each
    dent.share_bytes  = (kind == flash_kind::shlib) ? share_sz : 0u;
    dent.machine      = cfg_.machine;
    dent.kind         = static_cast<uint8_t>(kind);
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

/// What the caches have done since the start. Apart from load_app(), to keep that one's stack small.
__attribute__((noinline)) void loader_engine::count_caches(load_info& out) const noexcept {
    const auto card      = cached_byte_source::totals();
    out.card_hits        = card.hits;
    out.card_reads       = card.misses;
    out.card_cache_bytes = static_cast<uint16_t>(card.bytes);
    out.card_cache_ext   = card.ext;
    if (!cfg_.sym_db) return;
    const auto db  = cfg_.sym_db->stats();
    out.db_lookups = db.lookups;
    out.db_hits    = db.hits;
}

__attribute__((noinline)) void loader_engine::end_count(const app_instance& app) noexcept {
    load_info now{};
    count_caches(now);
    now.card_hits  -= load_.card_hits;
    now.card_reads -= load_.card_reads;
    now.db_lookups -= load_.db_lookups;
    now.db_hits    -= load_.db_hits;
    if (now.card_hits + now.card_reads == 0u) now.card_cache_bytes = 0u;
    for (uint32_t a = 0u; a < app.nlibs; ++a) {
        if (app.libs[a]->linked) now.linked_libs |= 1u << a;
    }
    load_ = now;
}

bool loader_engine::is_resident(const shlib_handle& sh) const noexcept {
    const flash_dir_entry* e = cfg_.flash->entry_at(sh.dir_index);
    return e && e->kind == static_cast<uint8_t>(flash_kind::shlib) && e->extent_off == sh.extent_off &&
           e->generation == sh.generation && e->build_id == cfg_.flash->build_id();
}

/// The handle of a library that is in the flash.
void loader_engine::fill_handle(shlib_handle& sh, const char* name, uint32_t extent_off, uint32_t generation) noexcept {
    const bool same   = sh.in_use && !sh.linking && sh.extent_off == extent_off && sh.generation == generation;
    const bool linked = same && sh.linked;
    sh            = shlib_handle{};
    sh.linked     = linked;
    sh.in_use     = true;
    sh.key        = key_of(name);
    sh.machine    = cfg_.machine;
    sh.extent_off = extent_off;
    sh.generation = generation;
    sh.hdr        = reinterpret_cast<const flash_obj_header*>(cfg_.flash->xip_ptr(extent_off));
    sh.epoch      = epoch_;
    while (sh.dir_index < flash_store::kMaxEntries && !is_resident(sh)) ++sh.dir_index;
}

shlib_handle* loader_engine::free_handle() noexcept {
    for (auto& sh : shlibs_) {
        if (!sh.in_use) return &sh;
    }
    // An idle one can go: what the flash has is found there again.
    for (auto& sh : shlibs_) {
        if (sh.refcount == 0u && !sh.linking && (!is_resident(sh) || !cfg_.flash->is_pinned(sh.extent_off))) return &sh;
    }
    return nullptr;
}

void loader_engine::drop_work(shlib_handle& sh) noexcept {
    if (sh.work) global_mem().free(sh.work);
    sh = shlib_handle{};
}

/// Keeps extents from being evicted until the end of the scope, which is one load.
struct loader_engine::pin_scope {
    flash_store& store;
    uint32_t     (&off)[2u * kMaxAttachedLibs]; // each library, and once more when it is linked again
    uint32_t     n{0};
    ~pin_scope() noexcept { while (n > 0u) store.unpin_extent(off[--n]); }
    bool add(uint32_t extent_off) noexcept {
        for (uint32_t i = 0u; i < n; ++i) if (off[i] == extent_off) return true;
        if (n >= 2u * kMaxAttachedLibs || !store.pin_extent(extent_off)) return false;
        off[n++] = extent_off;
        return true;
    }
};

/// A library on the card, during one load.
struct loader_engine::card_lib {
    char     name[kNameMax];
    uint8_t* filter; ///< Of the names it defines (a Bloom filter, 1 byte for each); nullptr: not read yet, or no memory
    uint32_t mask;   ///< Bits of the filter - 1
    bool     read;
    bool     told; ///< tell_not_named() has told

    /// Three bits for each name, from two hashes.
    template <typename F>
    static void each_bit(std::string_view nm, uint32_t mask, F&& f) noexcept {
        const uint32_t h = fnv1a_32(nm.data(), nm.size());
        uint32_t       g = h ^ (h >> 16);
        g = (g * 0x85EBCA6Bu) ^ static_cast<uint32_t>(nm.size()) * 0x9E3779B1u;
        g = (g ^ (g >> 13)) | 1u;
        for (uint32_t i = 0u; i < 3u; ++i) f((h + i * g) & mask);
    }
    void add(std::string_view nm) noexcept {
        each_bit(nm, mask, [&](uint32_t b) { filter[b / 8u] = static_cast<uint8_t>(filter[b / 8u] | 1u << (b % 8u)); });
    }
    bool may_define(std::string_view nm) const noexcept {
        if (!filter) return true;
        bool all = true;
        each_bit(nm, mask, [&](uint32_t b) { all = all && (filter[b / 8u] >> (b % 8u) & 1u) != 0u; });
        return all;
    }
};

struct loader_engine::card_scope {
    loader_engine& eng;
    ~card_scope() noexcept { release(); }
    void release() noexcept {
        for (uint32_t i = 0u; i < eng.card_count_; ++i) {
            if (eng.card_[i].filter) global_mem().free(eng.card_[i].filter);
        }
        if (eng.card_) global_mem().free(eng.card_);
        eng.card_        = nullptr;
        eng.card_count_  = 0u;
        eng.card_named_  = 0u;
        eng.card_listed_ = false;
    }
};

status loader_engine::list_card() noexcept {
    if (card_listed_ || !cfg_.catalog.list_suffix) return status::ok;
    const char* suf = (cfg_.machine == kMachineArm) ? "-arm.lib" : "-riscv.lib";
    struct list_ctx { card_lib* libs; uint32_t n, cap; } lc{nullptr, 0u, 0u};
    auto one = [](const char* nm, uint32_t, void* u) {
        auto* c = static_cast<list_ctx*>(u);
        if (c->libs && (c->n == c->cap || std::strlen(nm) >= kNameMax)) return;
        if (c->libs) std::snprintf((new (&c->libs[c->n]) card_lib{})->name, kNameMax, "%s", nm);
        ++c->n;
    };
    (void)cfg_.catalog.list_suffix(cfg_.catalog.ctx, suf, one, &lc); // First only the number.
    if (lc.n > 0u) {
        lc.libs = static_cast<card_lib*>(global_mem().alloc(lc.n * sizeof(card_lib), alignof(card_lib), mem_tier::any));
        if (!lc.libs) return status::out_of_memory;
        lc.cap = lc.n;
        lc.n   = 0u;
        (void)cfg_.catalog.list_suffix(cfg_.catalog.ctx, suf, one, &lc);
    }
    card_        = lc.libs;
    card_count_  = lc.n;
    card_listed_ = true;
    return status::ok;
}

/// The user named libraries, but not this one: to name it makes the start faster.
void loader_engine::tell_not_named(uint32_t c) noexcept {
    if (card_named_ == 0u || c < card_named_ || card_[c].told || !cfg_.not_named) return;
    card_[c].told = true;
    cfg_.not_named(card_[c].name);
}

void loader_engine::tell_not_named_by_name(const char* lib_name) noexcept {
    if (card_named_ == 0u || !cfg_.not_named || !lib_name) return;
    for (uint32_t c = 0u; c < card_count_; ++c) {
        if (name_eq_ci(card_[c].name, lib_name)) {
            tell_not_named(c);
            return;
        }
    }
    cfg_.not_named(lib_name);
}

status loader_engine::named_with(std::string_view nm, const char* self, uint32_t& c) noexcept {
    for (c = 0u; c < card_named_; ++c) {
        if (self && name_eq_ci(card_[c].name, self)) continue;
        bool                has = false;
        uint32_t            dummy = 0u;
        const shlib_handle* sh = find_shlib(card_[c].name);
        if (sh && !sh->linking && is_resident(*sh)) { // No need to read the file.
            has = find_obj_export(*sh->hdr, sh->extent_off, nm, dummy);
        } else if (const auto st = lib_defines(card_[c].name, nm, has); st != status::ok) {
            return st;
        }
        if (has) return status::ok;
    }
    c = card_count_;
    return status::ok;
}

__attribute__((noinline)) status loader_engine::named_dep(std::string_view nm, const shlib_handle& self, uint32_t& c,
                                                          bool& known) noexcept {
    if (const auto st = named_with(nm, self.name(), c); st != status::ok) return st;
    const shlib_handle* have = c < card_count_ ? find_shlib(card_[c].name) : nullptr;
    for (uint32_t d = 0u; have && d < self.work->dep_count && !known; ++d) known = &shlibs_[self.work->deps[d]] == have;
    return status::ok;
}

status loader_engine::resolve_from_symdb(std::string_view nm, const char* exclude_name,
                                         uint32_t depth, bool for_dep,
                                         char (&name_buf)[kNameMax],
                                         shlib_handle*& out_sh, bool& found) noexcept {
    out_sh = nullptr;
    found  = false;
    if (!cfg_.sym_db || !cfg_.sym_db->ready()) return status::ok;

    // Leaf lookup pops before recursing into ensure_member() (kMaxLinkDepth=16).
    auto pick_first_lib = [&]() __attribute__((noinline)) -> bool {
        symdb::lookup_hit hit{};
        if (!cfg_.sym_db->find_first(cfg_.machine, nm, exclude_name, true, hit)) return false;
        std::snprintf(name_buf, sizeof(name_buf), "%s", hit.module_name);
        return true;
    };

    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        if (!pick_first_lib()) break;

        shlib_handle* sh = nullptr;
        const auto st = for_dep ? ensure_member(name_buf, sh, depth + 1u, false)
                                : ensure_shlib_impl(name_buf, sh);
        if (st == status::io_error) {
            cfg_.sym_db->on_file_unreadable(name_buf);
            continue;
        }
        if (st != status::ok) return st;

        if (!sh->linking) {
            uint32_t dummy = 0u;
            if (!find_obj_export(*sh->hdr, sh->extent_off, nm, dummy)) {
                (void)cfg_.sym_db->on_file_saved(name_buf);
                continue;
            }
        }
        tell_not_named_by_name(name_buf);
        out_sh = sh;
        found  = true;
        return status::ok;
    }
    return status::ok;
}

/// The libraries that the arguments of an app name, as `libwork` or `libwork-arm.lib`, go to
/// the front, in that order: they are searched first. Any other argument is only for the app.
void loader_engine::listed_first(int argc, const char* const* argv) noexcept {
    const size_t suf = std::strlen((cfg_.machine == kMachineArm) ? "-arm.lib" : "-riscv.lib");
    for (int a = 0; argv && a < argc; ++a) {
        if (!argv[a]) continue;
        const size_t len = std::strlen(argv[a]);
        for (uint32_t c = card_named_; c < card_count_; ++c) {
            const size_t full = std::strlen(card_[c].name);
            if (len != full && len + suf != full) continue;
            char nm[kNameMax];
            std::snprintf(nm, sizeof(nm), "%.*s", static_cast<int>(len), card_[c].name);
            if (!name_eq_ci(nm, argv[a])) continue;
            const card_lib it = card_[c];
            for (uint32_t k = c; k > card_named_; --k) card_[k] = card_[k - 1u];
            card_[card_named_++] = it;
            break;
        }
    }
}

/// Keeps an extent from being evicted until the end of ensure_shlib_impl.
bool loader_engine::hold(uint32_t extent_off) noexcept {
    for (uint32_t i = 0u; i < hold_count_; ++i) {
        if (holds_[i] == extent_off) return true;
    }
    if (hold_count_ >= kMaxShlibs || !cfg_.flash->pin_extent(extent_off)) return false;
    holds_[hold_count_++] = extent_off;
    return true;
}

/// Not finding out is an error: a library linked without one that it needs would stay in the flash.
/// To open a file is to read all of it. So the first time also fills the filter of the library:
/// after that only a file that (almost certainly) has the name is opened.
status loader_engine::lib_defines(const char* lib_name, std::string_view sym, bool& defines) noexcept {
    defines = false;
    card_lib* lib = nullptr;
    for (uint32_t i = 0u; i < card_count_ && !lib; ++i) {
        if (name_eq_ci(card_[i].name, lib_name)) lib = &card_[i];
    }
    if (lib && lib->read && !lib->may_define(sym)) return status::ok;

    loader::byte_source* src = nullptr;
    uint32_t             size = 0u, crc = 0u;
    void*                tok = nullptr;
    if (!cfg_.catalog.open(cfg_.catalog.ctx, lib_name, src, size, crc, tok)) return status::io_error;
    status st = status::out_of_memory;
    struct box_t {
        char* buf = static_cast<char*>(global_mem().alloc(384u, 4u, mem_tier::any));
        ~box_t() noexcept { if (buf) global_mem().free(buf); }
    } box;
    shdr_t symtab{}, strtab{};
    if (box.buf) {
        elf_meta_box em; // Gone before the filter is made: its memory is free for it.
        if (em) st = parse_elf_sections(*src, cfg_.machine, *em);
        if (st == status::ok) {
            symtab = em->sh[em->symtab_idx];
            strtab = em->sh[symtab.link < em->shnum ? symtab.link : 0u];
        }
    }
    bool fill = lib && !lib->read;
    if (st == status::ok) {
        const uint32_t stride = (symtab.entsize >= kSymSize) ? symtab.entsize : kSymSize;
        const uint32_t nsyms  = symtab.size / stride;
        if (fill) {
            uint32_t bytes = 32u;
            while (bytes < nsyms - (symtab.info < nsyms ? symtab.info : 0u)) bytes *= 2u;
            lib->filter = static_cast<uint8_t*>(global_mem().alloc(bytes, 4u, mem_tier::any));
            lib->mask   = bytes * 8u - 1u;
            fill        = lib->filter != nullptr; // Without memory for it: slow, but right.
            if (fill) std::memset(lib->filter, 0, bytes);
        }
        for (uint32_t j = 1u; j < nsyms && (fill || !defines); ++j) {
            uint8_t se[kSymSize];
            if (!src_read(*src, symtab.offset + j * stride, se, kSymSize)) { st = status::io_error; break; }
            if ((se[12] >> 4) == kStbLocal || rd16_le(se + 14) == kShnUndef) continue;
            std::string_view nm;
            if (!read_strtab_name(*src, strtab, rd32_le(se + 0), box.buf, 384u, nm)) continue;
            if (fill) lib->add(nm);
            defines = defines || nm == sym;
        }
        if (fill && st == status::ok) lib->read = true;
        if (fill && st != status::ok) {
            global_mem().free(lib->filter);
            lib->filter = nullptr;
        }
    } else if (st != status::out_of_memory && st != status::io_error) {
        st = status::ok; // A file that is no library has nothing.
    }
    if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
    return st;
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
    for (uint32_t i = 0u; i < n; ++i) { // All of them first: free_handle() takes one that nothing holds.
        if (!hold(nodes[i].extent_off)) return status::too_many_libs;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        ++shlib_cache_hits_;
        if (!nodes[i].hdr) continue;
        shlib_handle* slot = find_shlib(nodes[i].name);
        if (!slot) slot = free_handle();
        if (!slot) return status::too_many_libs;
        fill_handle(*slot, nodes[i].name, nodes[i].extent_off, nodes[i].generation);
    }
    current = true;
    return status::ok;
}

status loader_engine::ensure_shlib(const char* lib_name, shlib_handle*& out) noexcept {
    begin_load();
    card_scope card{*this};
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
            if (sh.linking) drop_work(sh);
        }
    }
    cfg_.flash->release_reserved();
    while (hold_count_ > 0u) cfg_.flash->unpin_extent(holds_[--hold_count_]);
    return st;
}

status loader_engine::ensure_member(const char* lib_name, shlib_handle*& out, uint32_t depth,
                                    bool force_relink) noexcept {
    if (std::strlen(lib_name) >= kNameMax) return status::name_too_long;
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
    if (depth >= kMaxLinkDepth) return status::too_many_libs;

    // It must be linked. First bring up to date what it needs.
    loader::byte_source* src   = nullptr;
    uint32_t             fsize = 0u, fcrc = 0u;
    void*                tok   = nullptr;
    if (!cfg_.catalog.open(cfg_.catalog.ctx, lib_name, src, fsize, fcrc, tok)) return status::io_error;
    // Lazy exact-CRC check: if file changed in-place externally on PC, heal sym_db immediately.
    if (cfg_.sym_db && cfg_.sym_db->ready()) {
        uint32_t db_crc = 0u;
        if (!cfg_.sym_db->module_crc(lib_name, db_crc) || db_crc != fcrc) {
            (void)cfg_.sym_db->reindex_open_file(lib_name, 0u, *src, fsize, fcrc);
        }
    }
    shlib_handle* self = find_shlib(lib_name);
    if (!self) self = free_handle();
    status st = self ? status::ok : status::too_many_libs;
    const uint32_t before = link_seq_;
    auto* work = self ? static_cast<link_work*>(global_mem().alloc(sizeof(link_work), 4u, mem_tier::any)) : nullptr;
    if (self && !work) st = status::out_of_memory;
    if (work) {
        *work = link_work{};
        std::snprintf(work->name, sizeof(work->name), "%s", lib_name);
        *self          = shlib_handle{};
        self->in_use   = true;
        self->linking  = true;
        self->key      = key_of(lib_name);
        self->work     = work;
        self->machine  = cfg_.machine;
        self->link_low = static_cast<uint8_t>(depth);
        st = find_deps(*self, *src, depth);
    }
    if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
    if (st != status::ok) return st;
    self->link_pos = static_cast<uint8_t>(++link_seq_);
    out            = self;
    // It needs one whose search still goes on, and that one needs it: it waits for the first
    // of them, which then links all that wait (the strongly connected components of Tarjan).
    if (self->link_low < depth) return status::ok;

    return link_waiting(before);
}

/// Links all that wait since `before`. Apart from ensure_member(): the list would be on the
/// stack once for each library that waits.
__attribute__((noinline)) status loader_engine::link_waiting(uint32_t before) noexcept {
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
    // While one library waits here for another, its tables are not in the memory. What it
    // keeps is small and not on the stack: kMaxLinkDepth libraries can wait.
    struct keep_t {
        shdr_t  symtab, strtab;
        uint8_t se[kSymSize];
        char    other_name[kNameMax]; // A copy: its place in the flash can be given to another one.
        char    nb[384];
        // These too: each level of the recursion costs stack.
        shlib_handle* dep;
        uint32_t      dummy, named;
        bool          found;
    };
    struct box_t {
        keep_t* k = static_cast<keep_t*>(global_mem().alloc(sizeof(keep_t), 4u, mem_tier::any));
        ~box_t() noexcept { if (k) global_mem().free(k); }
    } box;
    if (!box.k) return status::out_of_memory;
    keep_t& k = *box.k;
    {
        elf_meta_box em;
        if (!em) return status::out_of_memory;
        if (auto st = parse_elf_sections(src, cfg_.machine, *em); st != status::ok) return st;
        k.symtab = em->sh[em->symtab_idx];
        if (k.symtab.link >= em->shnum) return status::bad_section;
        k.strtab = em->sh[k.symtab.link];
    }
    if (const auto st = list_card(); st != status::ok) return st;

    link_work& work    = *self.work;
    auto       add_dep = [&](const shlib_handle& dep) -> status {
        if (dep.linking && dep.link_low < self.link_low) self.link_low = dep.link_low;
        const auto at = static_cast<uint8_t>(&dep - shlibs_);
        for (uint32_t d = 0u; d < work.dep_count; ++d) {
            if (work.deps[d] == at) return status::ok;
        }
        if (work.dep_count >= kMaxAttachedLibs) return status::too_many_libs;
        work.deps[work.dep_count++] = at;
        return status::ok;
    };

    const uint32_t stride = (k.symtab.entsize >= kSymSize) ? k.symtab.entsize : kSymSize;
    const uint32_t nsyms  = k.symtab.size / stride;

    for (uint32_t si = 1u; si < nsyms; ++si) {
        uint8_t* const se = k.se;
        if (!src_read(src, k.symtab.offset + si * stride, se, kSymSize)) return status::io_error;
        const uint8_t  bind  = se[12] >> 4;
        const uint16_t shndx = rd16_le(se + 14);
        const uint32_t no    = rd32_le(se + 0);
        if (bind == kStbLocal || shndx != kShnUndef || no == 0u) continue;
        std::string_view nm;
        if (!read_strtab_name(src, k.strtab, no, k.nb, sizeof(k.nb), nm)) continue;

        if (cfg_.runtime.find && cfg_.runtime.find(cfg_.runtime.ctx, nm, k.dummy)) continue;

        // In a library that the user named.
        k.found = false;
        k.dep   = nullptr;
        k.named = card_count_;
        if (card_named_ > 0u) {
            if (const auto st = named_dep(nm, self, k.named, k.found); st != status::ok) return st;
        }
        if (k.named < card_count_ && !k.found) {
            if (const auto st = ensure_member(card_[k.named].name, k.dep, depth + 1u, false); st != status::ok) return st;
            k.found = k.dep->linking || find_obj_export(*k.dep->hdr, k.dep->extent_off, nm, k.dummy);
            if (k.found) {
                if (const auto st = add_dep(*k.dep); st != status::ok) return st;
            }
        }

        // In a library that is already known to be needed. One that is being linked has no
        // export table yet: its file tells.
        for (uint32_t d = 0u; d < work.dep_count && !k.found; ++d) {
            const shlib_handle* dep = &shlibs_[work.deps[d]];
            if (!dep->linking) k.found = find_obj_export(*dep->hdr, dep->extent_off, nm, k.dummy);
        }
        for (uint32_t d = 0u; d < work.dep_count && !k.found; ++d) {
            const shlib_handle* dep = &shlibs_[work.deps[d]];
            if (!dep->linking) continue;
            if (const auto st = lib_defines(dep->name(), nm, k.found); st != status::ok) return st;
        }

        for (uint32_t i = 0u; i < kMaxShlibs && !k.found; ++i) {
            const shlib_handle& other = shlibs_[i];
            if (!other.in_use || other.linking || other.machine != cfg_.machine || !is_resident(other) ||
                !find_obj_export(*other.hdr, other.extent_off, nm, k.dummy)) {
                continue;
            }
            std::snprintf(k.other_name, sizeof(k.other_name), "%s", other.name());
            if (const auto st = ensure_member(k.other_name, k.dep, depth + 1u, false); st != status::ok) return st;
            bool has = false;
            if (!k.dep->linking) {
                has = find_obj_export(*k.dep->hdr, k.dep->extent_off, nm, k.dummy);
            } else if (const auto st = lib_defines(k.other_name, nm, has); st != status::ok) {
                return st;
            }
            if (!has) continue;
            if (const auto st = add_dep(*k.dep); st != status::ok) return st;
            k.found = true;
        }

        // All the others, if the database cannot tell.
        const bool use_db = (cfg_.sym_db && cfg_.sym_db->ready() && cfg_.sym_db->complete());
        for (uint32_t c = use_db ? card_count_ : card_named_; c < card_count_ && !k.found; ++c) {
            // The app named its libraries, and none of them has it, but the app has: it is the
            // one that is meant, as for a linker. No need to read the other files.
            if (c == card_named_ && c > 0u && cur_app_has_ && cur_app_has_(cur_app_data_ctx_, nm)) break;
            bool has = false;
            if (name_eq_ci(card_[c].name, self.name())) continue;
            if (const auto st = lib_defines(card_[c].name, nm, has); st != status::ok) return st;
            if (!has) continue;
            tell_not_named(c);
            if (const auto st = ensure_member(card_[c].name, k.dep, depth + 1u, false); st != status::ok) return st;
            if (const auto st = add_dep(*k.dep); st != status::ok) return st;
            k.found = true;
        }

        // Last resort: query persistent SD-card symbol DB (pick the first eligible .lib).
        if (!k.found && cfg_.sym_db && cfg_.sym_db->ready()) {
            const bool app_owns = (card_named_ > 0u && cur_app_has_ && cur_app_has_(cur_app_data_ctx_, nm));
            if (!app_owns) {
                if (const auto st = resolve_from_symdb(nm, self.name(), depth, true, k.other_name, k.dep, k.found);
                    st != status::ok) {
                    return st;
                }
                if (k.found && k.dep) {
                    if (const auto st = add_dep(*k.dep); st != status::ok) return st;
                }
            }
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
        const link_work& work = *members[i]->work;
        for (uint32_t d = 0u; d < work.dep_count; ++d) {
            shlib_handle* dep = &shlibs_[work.deps[d]];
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
        if (!cfg_.catalog.open(cfg_.catalog.ctx, sh.name(), src, fsize, fcrc, tok)) return status::io_error;
        name_picks picks;
        auto       st = step == link_step::plan ? status::ok : settle_names(sh.name(), flash_kind::shlib, *src, deps, nd, picks);
        if (st == status::ok) st = link_single_object(sh.name(), flash_kind::shlib, *src, fsize, fcrc, picks, deps, nd,
                                           sh.work->data_run, nullptr, 0u, sh.extent_off, step, sh.work, entry);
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
        link_work* done = members[i]->work;
        fill_handle(*members[i], done->name, members[i]->extent_off, members[i]->generation);
        members[i]->linked = true;
        global_mem().free(done);
        ++shlib_links_;
        if (!hold(members[i]->extent_off)) return status::too_many_libs;
    }
    return status::ok;
}

/// What a library needs comes before it (the order of the constructors). Of libraries
/// that need each other, the one that the search reaches first comes last.
status loader_engine::attach_shlib_with_deps(shlib_handle* sh, shlib_handle** attached, uint32_t& nattached,
                                             uint64_t& visited, pin_scope& pins) noexcept {
    const uint64_t bit = uint64_t{1u} << (sh - shlibs_);
    if (visited & bit) return status::ok;
    visited |= bit;
    if (!pins.add(sh->extent_off)) return status::too_many_libs; // Its list of names is in the flash.
    for (uint32_t d = 0u; d < sh->hdr->dep_count && d < kMaxAttachedLibs; ++d) {
        shlib_handle* dep_sh = nullptr;
        auto st = ensure_shlib_impl(sh->hdr->dep_names[d], dep_sh);
        if (st != status::ok) return st;
        st = attach_shlib_with_deps(dep_sh, attached, nattached, visited, pins);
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
                               uint32_t heap_bytes, uint32_t stack_bytes,
                               int argc, const char* const* argv) noexcept {
    out = nullptr;
    begin_load();
    last_symbol_[0] = '\0';
    for (auto& sh : shlibs_) sh.linked = false;
    count_caches(load_);
    if (!cfg_.catalog.open) return status::io_error;

    // Pick a free active app slot.
    int app_slot = -1;
    for (uint32_t i = 0u; i < kMaxActiveApps; ++i) {
        if (!apps_[i].active) { app_slot = static_cast<int>(i); break; }
    }
    if (app_slot < 0) return status::too_many_apps;
    if (std::strlen(app_name) >= kNameMax) return status::name_too_long;

    loader::byte_source* src   = nullptr;
    uint32_t             fsize = 0u, fcrc = 0u;
    void*                tok   = nullptr;
    if (!cfg_.catalog.open(cfg_.catalog.ctx, app_name, src, fsize, fcrc, tok)) {
        return status::io_error;
    }
    // Lazy exact-CRC check for the app itself in sym_db.
    if (cfg_.sym_db && cfg_.sym_db->ready()) {
        uint32_t db_crc = 0u;
        if (!cfg_.sym_db->module_crc(app_name, db_crc) || db_crc != fcrc) {
            (void)cfg_.sym_db->reindex_open_file(app_name, 0u, *src, fsize, fcrc);
        }
    }
    auto close_app = [&]() {
        if (cfg_.catalog.close && tok) cfg_.catalog.close(cfg_.catalog.ctx, tok);
    };

    card_scope card{*this};
    struct scratch_t {
        char             nb[384];
        shlib_handle*    attached[kMaxAttachedLibs];
        uint32_t         key_words[3u + kMaxAttachedLibs * 2u];
        uint32_t         pins[2u * kMaxAttachedLibs];
    };
    struct box_t {
        scratch_t* ptr = static_cast<scratch_t*>(global_mem().alloc(sizeof(scratch_t), 8u, mem_tier::any));
        ~box_t() noexcept { if (ptr) global_mem().free(ptr); }
    } box;
    if (!box.ptr) { close_app(); return status::out_of_memory; }
    std::memset(box.ptr, 0, sizeof(scratch_t));
    scratch_t& scr = *box.ptr;
    pin_scope  found_pins{*cfg_.flash, scr.pins}; // What is found stays until the app itself pins it.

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

    if (const auto st = list_card(); st != status::ok) { close_app(); return st; }
    listed_first(argc, argv);
    for (; named_count_ < card_named_ && named_count_ < kMaxAttachedLibs; ++named_count_) {
        named_[named_count_] = key_of(card_[named_count_].name);
    }

    app_data_t dprobe{src, symtab, strtab, stride, nsyms, card_named_ > 0u};
    dprobe.list(scr.nb);
    auto app_has_fn = [](void* p, std::string_view nm) noexcept -> bool {
        return (static_cast<const app_data_t*>(p)->look_up(nm) & app_data_t::kStrong) != 0u;
    };
    auto app_data_size_fn = [](void* p, std::string_view nm) noexcept -> uint32_t {
        return static_cast<const app_data_t*>(p)->size_of(nm);
    };
    struct probe_guard {
        loader_engine& eng;
        ~probe_guard() noexcept { eng.cur_app_data_size_ = nullptr; eng.cur_app_has_ = nullptr; eng.cur_app_data_ctx_ = nullptr; }
    } pg{*this};
    cur_app_data_size_ = app_data_size_fn;
    cur_app_has_ = app_has_fn;
    cur_app_data_ctx_ = &dprobe;

    auto&         attached  = scr.attached;
    uint32_t      nattached = 0u;
    auto attach = [&](shlib_handle* sh) -> status {
        uint64_t visited = 0u;
        return attach_shlib_with_deps(sh, attached, nattached, visited, found_pins);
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

        // A library that the user named goes before all others, loaded already or not.
        bool     found = false;
        uint32_t named = card_count_;
        if (card_named_ > 0u) {
            if (const auto st = named_with(nm, nullptr, named); st != status::ok) { close_app(); return st; }
        }
        if (named < card_count_) {
            shlib_handle* sh = find_shlib(card_[named].name);
            for (uint32_t a = 0u; sh && a < nattached && !found; ++a) found = attached[a] == sh;
            if (!found) {
                auto st = ensure_shlib_impl(card_[named].name, sh);
                if (st != status::ok) { close_app(); return st; }
                if (find_obj_export(*sh->hdr, sh->extent_off, nm, dummy)) {
                    st = attach(sh);
                    if (st != status::ok) { close_app(); return st; }
                    found = true;
                }
            }
        }
        for (uint32_t a = 0u; a < nattached && !found; ++a) {
            found = find_obj_export(*attached[a]->hdr, attached[a]->extent_off, nm, dummy);
        }
        if (found) continue;

        // Check already-loaded single-copy shlibs first.
        for (auto& sh : shlibs_) {
            if (!sh.in_use || sh.machine != cfg_.machine || !is_resident(sh) ||
                !find_obj_export(*sh.hdr, sh.extent_off, nm, dummy)) {
                continue;
            }
            char sh_name[kNameMax];
            std::snprintf(sh_name, sizeof(sh_name), "%s", sh.name());
            shlib_handle* now = nullptr;
            auto ast = ensure_shlib_impl(sh_name, now);
            if (ast != status::ok) { close_app(); return ast; }
            if (!find_obj_export(*now->hdr, now->extent_off, nm, dummy)) continue;
            ast = attach(now);
            if (ast != status::ok) { close_app(); return ast; }
            found = true;
            break;
        }
        if (found) continue;

        // Probe CLI-named SD candidate .lib files first (or all card files if sym_db is missing or not complete).
        const bool use_db = (cfg_.sym_db && cfg_.sym_db->ready() && cfg_.sym_db->complete());
        const uint32_t named_limit = use_db ? card_named_ : card_count_;
        for (uint32_t c = 0u; c < named_limit && !found; ++c) {
            bool has = false;
            if (const auto st = lib_defines(card_[c].name, nm, has); st != status::ok) { close_app(); return st; }
            if (has) {
                tell_not_named(c);
                shlib_handle* sh = nullptr;
                auto st = ensure_shlib_impl(card_[c].name, sh);
                if (st != status::ok) { close_app(); return st; }
                st = attach(sh);
                if (st != status::ok) { close_app(); return st; }
                found = true;
            }
        }

        // Last resort: query persistent SD-card symbol DB (pick the first eligible .lib).
        if (!found && cfg_.sym_db && cfg_.sym_db->ready()) {
            shlib_handle* sh = nullptr;
            char db_lib[kNameMax];
            auto st = resolve_from_symdb(nm, app_name, 0u, false, db_lib, sh, found);
            if (st != status::ok) { close_app(); return st; }
            if (found && sh) {
                st = attach(sh);
                if (st != status::ok) { close_app(); return st; }
            }
        }
    }

    // A library linked earlier, for another app, may hold for a variable of this
    // app a jump, too few pages, or pages that the slot has left since: then
    // it is linked again. Not possible while another app runs it.
    bool promoted_any = false;
    for (uint32_t a = 0u; a < nattached; ++a) {
        shlib_handle* sh = attached[a];
        if (!sh || sh->hdr->import_count == 0u) continue;
        const uint8_t* iblob = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr->import_off);
        if (!iblob) continue;
        bool need_relink = false;
        for (uint32_t j = 0u; j < sh->hdr->import_count; ++j) {
            flash_import_rec rec{};
            std::memcpy(&rec, iblob + j * sizeof(rec), sizeof(rec));
            if (rec.name_off >= sh->hdr->import_bytes) continue;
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
            char sh_name[kNameMax];
            std::snprintf(sh_name, sizeof(sh_name), "%s", sh->name());
            shlib_handle* now = nullptr;
            const auto rst = ensure_shlib_impl(sh_name, now, true);
            if (rst != status::ok) { close_app(); return rst; }
            attached[a] = now;
            if (!found_pins.add(now->extent_off)) { close_app(); return status::too_many_libs; }
            promoted_any = true;
        }
    }
    if (promoted_any) {
        ++epoch_;
        for (uint32_t a = 0u; a < nattached; ++a) {
            char sh_name[kNameMax];
            std::snprintf(sh_name, sizeof(sh_name), "%s", attached[a]->name());
            shlib_handle* now = nullptr;
            const auto rst = ensure_shlib_impl(sh_name, now);
            if (rst != status::ok) { close_app(); return rst; }
            attached[a] = now;
            if (!found_pins.add(now->extent_off)) { close_app(); return status::too_many_libs; }
        }
    }

    // Pin attached single-copy libraries before linking app.
    for (uint32_t a = 0u; a < nattached; ++a) {
        (void)cfg_.flash->pin_extent(attached[a]->extent_off); // Pinned already: cannot fail.
    }

    // Compute composite app cache key (file CRC + attached shlib generations + globals addr).
    auto&    key_words = scr.key_words;
    uint32_t kw     = 0u;
    key_words[kw++] = fcrc;
    for (uint32_t a = 0u; a < nattached; ++a) {
        key_words[kw++] = attached[a]->extent_off;
        key_words[kw++] = attached[a]->generation;
    }

    // Which library gives a name depends on the order in `( )` too, if several have it.
    if (named_count_ > 0u && nattached > 1u) {
        uint32_t picks = 0u;
        for (uint32_t si = 1u; si < nsyms; ++si) {
            uint8_t se[kSymSize];
            if (!src_read(*src, symtab.offset + si * stride, se, kSymSize)) { close_app(); return status::io_error; }
            std::string_view nm;
            if ((se[12] >> 4) == kStbLocal || rd16_le(se + 14) != kShnUndef || rd32_le(se + 0) == 0u ||
                !read_strtab_name(*src, strtab, rd32_le(se + 0), scr.nb, sizeof(scr.nb), nm)) {
                continue;
            }
            uint32_t want = 0u, last = 0u;
            if (!chosen(nm, attached, nattached, want)) continue;
            for (uint32_t a = 0u; a < nattached; ++a) (void)find_obj_export(*attached[a]->hdr, attached[a]->extent_off, nm, last);
            if (want != last) picks = (picks ^ want ^ (si << 8)) * 0x01000193u | 1u;
        }
        if (picks != 0u) key_words[kw++] = picks;
    }

    // What the search used goes first: the address of the variables is part of the key, so it
    // must be the same whether the libraries were searched on the card or known already.
    card.release();
    dprobe.release();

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
    bool             cache_hit  = false;

    if (const flash_dir_entry* cached =
            cfg_.flash->find(flash_kind::app, cfg_.machine, app_name, fsize, comp_crc)) {
        const auto* hdr = reinterpret_cast<const flash_obj_header*>(cfg_.flash->xip_ptr(cached->extent_off));
        if (hdr && hdr->magic == kObjMagic) {
            extent_off = cached->extent_off;
            cache_hit  = true;
            ++app_cache_hits_;
            // Its variables start again from their first values.
            const uint8_t* tpl = cfg_.flash->xip_ptr(extent_off + hdr->template_off);
            if (hdr->data_bytes > 0u && tpl) std::memcpy(gblk, tpl, hdr->data_bytes);
        }
    }

    if (!cache_hit) {
        name_picks picks;
        auto       st = settle_names(app_name, flash_kind::app, *src, attached, nattached, picks);
        if (st == status::ok) st = link_single_object(app_name, flash_kind::app, *src, fsize, comp_crc, picks,
                                     attached, nattached, app_data_run,
                                     static_cast<uint8_t*>(gblk), gsize, extent_off);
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
    app.hdr           = reinterpret_cast<const flash_obj_header*>(cfg_.flash->xip_ptr(extent_off));
    app.sram_globals  = gblk;
    app.sram_heap     = hblk;
    app.sram_stack    = sblk;
    app.nlibs         = nattached;
    std::snprintf(app.name, sizeof(app.name), "%s", app_name);

    (void)cfg_.flash->pin_extent(extent_off);
    for (uint32_t a = 0u; a < nattached; ++a) {
        app.libs[a] = attached[a];
        ++attached[a]->refcount;
    }
    end_count(app);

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
            if (sh->hdr->share_bytes == 0u) continue;
            const uint8_t* tpl = cfg_.flash->xip_ptr(sh->extent_off + sh->hdr->template_off);
            if (!cfg_.tlb.map_shlib_cow(cfg_.tlb.ctx, app.tlb_space,
                                        sh->hdr->data_run, sh->hdr->share_bytes, tpl)) {
                unload_app(&app);
                return status::out_of_memory;
            }
        }
        // Map each per-ASID Lib->App data/RTTI page pinned by this app!
        for (uint32_t m = 0u; m < app.hdr->data_map_count && m < kMaxAppDataMaps; ++m) {
            const uint8_t* tpl = cfg_.flash->xip_ptr(app.extent_off + app.hdr->data_map_off[m]);
            if (!cfg_.tlb.map_shlib_cow(cfg_.tlb.ctx, app.tlb_space,
                                        app.hdr->data_map_va[m], app.hdr->data_map_bytes[m], tpl)) {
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
            const auto& h = *app.libs[a]->hdr;
            if (app.libs[a]->refcount == 1u && h.exidx_count > 0u) {
                cfg_.tlb.register_exidx(cfg_.tlb.ctx, h.code_run, h.code_bytes,
                                        h.code_run + h.exidx_off, h.exidx_count);
            }
        }
        if (app.hdr->exidx_count > 0u) {
            cfg_.tlb.register_exidx(cfg_.tlb.ctx, app.hdr->code_run, app.hdr->code_bytes,
                                    app.hdr->code_run + app.hdr->exidx_off, app.hdr->exidx_count);
        }
    }
    if (cfg_.tlb.register_eh_frame) {
        for (uint32_t a = 0u; a < nattached; ++a) {
            const auto& h = *app.libs[a]->hdr;
            if (app.libs[a]->refcount == 1u && h.eh_frame_bytes > 0u) {
                const uint8_t* ep = cfg_.flash->xip_ptr(app.libs[a]->extent_off + h.code_off + h.eh_frame_off);
                if (ep) cfg_.tlb.register_eh_frame(cfg_.tlb.ctx, ep);
            }
        }
        if (app.hdr->eh_frame_bytes > 0u) {
            const uint8_t* ep = cfg_.flash->xip_ptr(app.extent_off + app.hdr->code_off + app.hdr->eh_frame_off);
            if (ep) cfg_.tlb.register_eh_frame(cfg_.tlb.ctx, ep);
        }
    }

    out = &app;
    return status::ok;
}

void loader_engine::unload_app(app_instance* app) noexcept {
    if (!app || !app->active) return;

    if (cfg_.tlb.unregister_exidx && app->hdr->exidx_count > 0u) {
        cfg_.tlb.unregister_exidx(cfg_.tlb.ctx, app->hdr->code_run);
    }
    if (cfg_.tlb.unregister_eh_frame && app->hdr->eh_frame_bytes > 0u) {
        const uint8_t* ep = cfg_.flash->xip_ptr(app->extent_off + app->hdr->code_off + app->hdr->eh_frame_off);
        if (ep) cfg_.tlb.unregister_eh_frame(cfg_.tlb.ctx, ep);
    }

    unbind_app_veneers(*app);
    app_heap_close(app->tlb_space);
    app_print_close(*app);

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
                    const auto& h = *app->libs[a]->hdr;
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
    if (k >= veneer_count_ || veneers_[k].use == slot_use::free) return false;
    out = veneer_info{};
    each_flash_import([&](const flash_import_rec& rec, const char* nm) {
        if (rec.veneer_slot == k && !out.name[0]) std::snprintf(out.name, sizeof(out.name), "%s", nm);
    });
    out.machine       = cfg_.machine;
    out.mode          = veneers_[k].mode;
    out.exec_addr     = veneer_exec_addr(cfg_.machine, veneer_run_base_ + k * kVeneerStride);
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
    if (idx >= kMaxShlibs || !shlibs_[idx].in_use || !is_resident(shlibs_[idx])) return nullptr;
    return &shlibs_[idx];
}

bool loader_engine::reset_cache() noexcept {
    if (active_app_count() > 0u) return false;
    for (auto& x : shlibs_) x = shlib_handle{};
    for (auto& x : veneers_) x = veneer_slot_t{};
    for (auto& x : data_slots_) x = data_slot_t{};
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
        if (veneers_[k].use == slot_use::free) continue;
        if (veneers_[k].mode == veneer_mode::direct_fast) ++st.veneers_mode_a;
        else if (veneers_[k].mode == veneer_mode::asid_indirect) ++st.veneers_mode_b;
    }
    return st;
}

} // namespace agy::reloc
