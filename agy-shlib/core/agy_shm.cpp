#include "agy_shm.hpp"

#include <cstring>

namespace agy::shm {

namespace {

alignas(kAlign) uint8_t s_default_sram[kNonPsramBytes]{};

struct slot_t {
    char     name[kNameMax];
    uint32_t off;
    uint32_t size;
    uint8_t  in_use;
    uint8_t  removed; ///< Its name is gone; the memory stays until the last one closes it.
};

/// How often one owner (the space of an app, or nullptr for the system) has a segment open.
struct ref_t {
    const void* owner;
    uint16_t    count; ///< 0 = free entry
    uint8_t     seg;
};
constexpr uint32_t kMaxRefs = 48u;

uint8_t*  s_base     = nullptr;
uint32_t  s_size     = 0u;
bool      s_is_psram = false;
void    (*s_lock)()  = nullptr;
void    (*s_unlock)()= nullptr;
slot_t    s_slots[kMaxSegments]{};
ref_t     s_refs[kMaxRefs]{};
const void* (*s_owner)() = nullptr;

struct guard {
    guard() noexcept  { if (s_lock) s_lock(); }
    ~guard() noexcept { if (s_unlock) s_unlock(); }
};

inline uint32_t align_up(uint32_t n) noexcept {
    return (n + (kAlign - 1u)) & ~(kAlign - 1u);
}

bool valid_name(const char* name) noexcept {
    if (!name || !name[0]) return false;
    size_t len = 0u;
    while (name[len] != '\0') {
        if (++len >= kNameMax) return false;
    }
    return true;
}

slot_t* find_slot(const char* name) noexcept {
    for (uint32_t i = 0u; i < kMaxSegments; ++i) {
        if (s_slots[i].in_use && !s_slots[i].removed && std::strcmp(s_slots[i].name, name) == 0) {
            return &s_slots[i];
        }
    }
    return nullptr;
}

const void* owner() noexcept { return s_owner ? s_owner() : nullptr; }
uint8_t     index_of(const slot_t& sl) noexcept { return static_cast<uint8_t>(&sl - s_slots); }

uint32_t refs_of(const slot_t& sl) noexcept {
    uint32_t n = 0u;
    for (const ref_t& r : s_refs) if (r.count != 0u && r.seg == index_of(sl)) n += r.count;
    return n;
}

bool add_ref(const slot_t& sl) noexcept {
    const void* me   = owner();
    ref_t*      free = nullptr;
    for (ref_t& r : s_refs) {
        if (r.count != 0u && r.seg == index_of(sl) && r.owner == me) {
            if (r.count == 0xFFFFu) return false;
            ++r.count;
            return true;
        }
        if (r.count == 0u && !free) free = &r;
    }
    if (!free) return false;
    *free = ref_t{me, 1u, index_of(sl)};
    return true;
}

/// Gives the memory back if the name is gone and nobody has the segment open.
void free_if_unused(slot_t& sl) noexcept {
    if (sl.in_use && sl.removed && refs_of(sl) == 0u) std::memset(&sl, 0, sizeof(sl));
}

void fill_info(const slot_t& sl, seg_info& out) noexcept {
    std::memcpy(out.name, sl.name, kNameMax);
    out.addr      = reinterpret_cast<uintptr_t>(s_base + sl.off);
    out.size      = sl.size;
    out.ref_count = refs_of(sl);
    out.removed   = sl.removed != 0u;
}

// First-fit 32-byte-aligned offset allocator inside [0, s_size).
bool alloc_offset(uint32_t need, uint32_t& out_off) noexcept {
    uint32_t cand = 0u;
    while (cand + need >= cand && cand + need <= s_size) {
        uint32_t jump = 0u;
        for (uint32_t i = 0u; i < kMaxSegments; ++i) {
            if (!s_slots[i].in_use) continue;
            const uint32_t lo = s_slots[i].off;
            const uint32_t hi = lo + s_slots[i].size;
            if (cand < hi && lo < cand + need) {
                if (hi > jump) jump = hi;
            }
        }
        if (jump == 0u) {
            out_off = cand;
            return true;
        }
        cand = jump;
    }
    return false;
}

} // namespace

void* default_sram_buffer() noexcept { return s_default_sram; }

bool init(void* base, uint32_t bytes, bool is_psram,
          void (*lock_fn)(), void (*unlock_fn)()) noexcept {
    s_lock   = lock_fn;
    s_unlock = unlock_fn;
    guard g;
    if (!base) {
        base     = s_default_sram;
        bytes    = kNonPsramBytes;
        is_psram = false;
    }
    if (bytes < kAlign) return false;
    s_base     = static_cast<uint8_t*>(base);
    s_size     = bytes & ~(kAlign - 1u);
    s_is_psram = is_psram;
    std::memset(s_slots, 0, sizeof(s_slots));
    std::memset(static_cast<void*>(s_refs), 0, sizeof(s_refs));
    std::memset(s_base, 0, s_size);
    return true;
}

void set_owner_hook(const void* (*current)()) noexcept { s_owner = current; }

void release_owner(const void* who) noexcept {
    guard g;
    for (ref_t& r : s_refs) {
        if (r.count == 0u || r.owner != who) continue;
        slot_t& sl = s_slots[r.seg];
        r          = ref_t{};
        free_if_unused(sl);
    }
}

void region_info(uintptr_t& out_base, uint32_t& out_size,
                 uint32_t& out_used, bool& out_is_psram) noexcept {
    guard g;
    out_base     = reinterpret_cast<uintptr_t>(s_base);
    out_size     = s_size;
    out_is_psram = s_is_psram;
    uint32_t used = 0u;
    for (uint32_t i = 0u; i < kMaxSegments; ++i) {
        if (s_slots[i].in_use) used += s_slots[i].size;
    }
    out_used = used;
}

region_stats region_info() noexcept {
    guard g;
    region_stats st{};
    st.base_addr   = reinterpret_cast<uintptr_t>(s_base);
    st.total_bytes = s_size;
    st.is_psram    = s_is_psram;
    for (uint32_t i = 0u; i < kMaxSegments; ++i) {
        if (s_slots[i].in_use) {
            st.used_bytes += s_slots[i].size;
            ++st.seg_count;
        }
    }
    return st;
}

uint32_t list(seg_info* out, uint32_t max_out) noexcept {
    guard g;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < kMaxSegments && n < max_out; ++i) {
        if (!s_slots[i].in_use) continue;
        fill_info(s_slots[i], out[n++]);
    }
    return n;
}

bool stat(const char* name, seg_info& out) noexcept {
    if (!valid_name(name)) return false;
    guard g;
    const slot_t* sl = find_slot(name);
    if (!sl) return false;
    fill_info(*sl, out);
    return true;
}

uint32_t clear() noexcept {
    guard g;
    uint32_t removed = 0u;
    for (uint32_t i = 0u; i < kMaxSegments; ++i) {
        if (!s_slots[i].in_use || s_slots[i].removed) continue;
        ++removed;
        s_slots[i].removed = 1u;
        free_if_unused(s_slots[i]);
    }
    return removed;
}

} // namespace agy::shm

extern "C" {

void* agy_shm_base(void) {
    return agy::shm::s_base;
}

size_t agy_shm_size(void) {
    return agy::shm::s_size;
}

void* agy_shm_open(const char* name, size_t bytes, uint32_t flags) {
    using namespace agy::shm;
    if (!s_base || !valid_name(name)) return nullptr;
    guard g;

    if (slot_t* sl = find_slot(name)) {
        if ((flags & kFlagCreat) && (flags & kFlagExcl)) return nullptr;
        if (bytes > sl->size) return nullptr; // Before the rounding, which could overflow.
        if (bytes > 0u && align_up(static_cast<uint32_t>(bytes)) > sl->size) return nullptr;
        if (!add_ref(*sl)) return nullptr;
        if (flags & kFlagTrunc) std::memset(s_base + sl->off, 0, sl->size);
        return s_base + sl->off;
    }

    if (!(flags & kFlagCreat) || bytes == 0u || bytes > s_size) return nullptr;
    const uint32_t need = align_up(static_cast<uint32_t>(bytes));
    if (need == 0u || need > s_size) return nullptr;

    slot_t* free_sl = nullptr;
    for (uint32_t i = 0u; i < kMaxSegments; ++i) {
        if (!s_slots[i].in_use) { free_sl = &s_slots[i]; break; }
    }
    if (!free_sl) return nullptr;

    uint32_t off = 0u;
    if (!alloc_offset(need, off)) return nullptr;

    if (!add_ref(*free_sl)) return nullptr;
    std::memset(s_base + off, 0, need);
    std::memset(free_sl, 0, sizeof(*free_sl));
    std::strncpy(free_sl->name, name, kNameMax - 1u);
    free_sl->off       = off;
    free_sl->size      = need;
    free_sl->in_use    = 1u;
    return s_base + off;
}

int agy_shm_close(const char* name) {
    using namespace agy::shm;
    if (!s_base || !valid_name(name)) return -1;
    guard g;
    // What this owner has open under that name; one whose name is already gone comes first,
    // since a new segment may have the same name by now.
    const void* me  = owner();
    ref_t*      hit = nullptr;
    for (ref_t& r : s_refs) {
        if (r.count == 0u || r.owner != me || std::strcmp(s_slots[r.seg].name, name) != 0) continue;
        if (!hit || s_slots[r.seg].removed) hit = &r;
    }
    if (!hit) return find_slot(name) ? 0 : -1;
    slot_t& sl = s_slots[hit->seg];
    if (--hit->count == 0u) *hit = ref_t{};
    free_if_unused(sl);
    return 0;
}

int agy_shm_unlink(const char* name) {
    using namespace agy::shm;
    if (!s_base || !valid_name(name)) return -1;
    guard g;
    slot_t* sl = find_slot(name);
    if (!sl) return -1;
    sl->removed = 1u;
    free_if_unused(*sl);
    return 0;
}

} // extern "C"
