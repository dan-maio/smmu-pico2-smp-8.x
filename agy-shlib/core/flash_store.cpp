#include "flash_store.hpp"
#include "sd_fat_cache.hpp"

#include <cstring>

namespace agy {

namespace {

inline uint32_t round_up_sector(uint32_t n) noexcept {
    return (n + flash_store::kSectorBytes - 1u) & ~(flash_store::kSectorBytes - 1u);
}

} // namespace

name_key key_of(const char* name) noexcept {
    uint32_t h = 0x9747B28Cu; // the steps of Murmur3: another kind of hash than FNV-1a
    for (const char* s = name; *s; ++s) {
        uint32_t k = static_cast<uint8_t>((*s >= 'A' && *s <= 'Z') ? *s - 'A' + 'a' : *s) * 0xCC9E2D51u;
        k = (k << 15 | k >> 17) * 0x1B873593u;
        h ^= k;
        h = (h << 13 | h >> 19) * 5u + 0xE6546B64u;
    }
    return name_key{fnv1a_32_ci(name), h};
}

bool flash_store::init(const flash_ops& ops, uint32_t store_bytes, uint32_t build_id) noexcept {
    if (!ops.xip_ptr || !ops.xip_run_addr || !ops.erase_sector || !ops.program_page) {
        return false;
    }
    if (store_bytes < kDirBytes + 4u * kSectorBytes) return false;
    ops_          = ops;
    store_bytes_  = store_bytes & ~(kSectorBytes - 1u);
    build_id_     = build_id;
    sector_erases_ = 0u;
    page_programs_ = 0u;
    commit_count_  = 0u;
    reserved_count_ = 0u;
    active_copy_   = 1u; // The first commit in an empty flash writes copy 0
    dir_gen_       = 0u;
    next_ent_gen_  = 1u;
    for (auto& e : entries_) e = flash_dir_entry{};
    std::memset(pins_, 0, sizeof(pins_));
    std::memset(pin_counts_, 0, sizeof(pin_counts_));

    if (!load_directory()) {
        return format();
    }
    return true;
}

bool flash_store::load_directory() noexcept {
    bool     found = false;
    uint32_t best_copy = 0u;
    uint32_t best_gen  = 0u;

    for (uint32_t c = 0u; c < 2u; ++c) {
        const uint8_t* raw = ops_.xip_ptr(ops_.ctx, c * kSectorBytes);
        if (!raw) continue;
        flash_superblock sb{};
        std::memcpy(&sb, raw, sizeof(sb));
        if (sb.magic != kMagic || sb.version != 2u || sb.entry_count != kMaxEntries) continue;
        if (sb.store_bytes != store_bytes_) continue;
        const uint32_t crc = crc32_ieee(raw + sizeof(sb), kMaxEntries * sizeof(flash_dir_entry));
        if (crc != sb.dir_crc) continue;
        if (!found || sb.generation > best_gen) {
            found     = true;
            best_copy = c;
            best_gen  = sb.generation;
        }
    }
    if (!found) return false;

    const uint8_t* raw = ops_.xip_ptr(ops_.ctx, best_copy * kSectorBytes);
    std::memcpy(entries_, raw + sizeof(flash_superblock), sizeof(entries_));
    active_copy_  = best_copy;
    dir_gen_      = best_gen;
    next_ent_gen_ = 1u;
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        if (entries_[i].kind != static_cast<uint8_t>(flash_kind::empty) &&
            entries_[i].generation >= next_ent_gen_) {
            next_ent_gen_ = entries_[i].generation + 1u;
        }
    }
    return true;
}

bool flash_store::format() noexcept {
    for (auto& e : entries_) e = flash_dir_entry{};
    // The counters go on: the next start takes the copy with the higher number, and
    // the other one still has the old entries.
    return flush_directory();
}

bool flash_store::flush_directory() noexcept {
    const uint32_t next_copy = active_copy_ ^ 1u;
    const uint32_t off       = next_copy * kSectorBytes;

    uint8_t* const sector = sector_;
    std::memset(sector, 0xFF, kSectorBytes);

    flash_superblock sb{};
    sb.magic       = kMagic;
    sb.version     = 2u;
    sb.generation  = dir_gen_ + 1u;
    sb.entry_count = kMaxEntries;
    sb.dir_crc     = crc32_ieee(entries_, sizeof(entries_));
    sb.store_bytes = store_bytes_;

    std::memcpy(sector, &sb, sizeof(sb));
    std::memcpy(sector + sizeof(sb), entries_, sizeof(entries_));

    // Write entries first, then superblock page LAST for power-cut atomicity.
    if (!ops_.erase_sector(ops_.ctx, off)) return false;
    ++sector_erases_;
    for (uint32_t p = kPageBytes; p < kSectorBytes; p += kPageBytes) {
        if (!ops_.program_page(ops_.ctx, off + p, sector + p, kPageBytes)) return false;
        ++page_programs_;
    }
    if (!ops_.program_page(ops_.ctx, off, sector, kPageBytes)) return false;
    ++page_programs_;
    if (ops_.flush_xip) ops_.flush_xip(ops_.ctx);

    active_copy_ = next_copy;
    dir_gen_     = sb.generation;
    ++commit_count_;
    return true;
}

const flash_dir_entry* flash_store::find(flash_kind kind, uint16_t machine, const char* name,
                                         uint32_t key_size, uint32_t key_crc) const noexcept {
    const name_key nk = key_of(name);
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        const auto& e = entries_[i];
        if (e.kind == static_cast<uint8_t>(kind) && e.machine == machine &&
            e.name == nk && e.key_size == key_size && e.key_crc == key_crc &&
            e.build_id == build_id_) {
            return &e;
        }
    }
    return nullptr;
}

const flash_dir_entry* flash_store::find_by_name(flash_kind kind, uint16_t machine,
                                                 const char* name) const noexcept {
    const name_key nk = key_of(name);
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        const auto& e = entries_[i];
        if (e.kind == static_cast<uint8_t>(kind) && e.machine == machine &&
            e.name == nk) {
            return &e;
        }
    }
    return nullptr;
}

const flash_dir_entry* flash_store::entry_at(uint32_t idx) const noexcept {
    if (idx >= kMaxEntries) return nullptr;
    if (entries_[idx].kind == static_cast<uint8_t>(flash_kind::empty)) return nullptr;
    return &entries_[idx];
}

bool flash_store::pin_extent(uint32_t extent_off) noexcept {
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        if (pin_counts_[i] > 0u && pins_[i] == extent_off) {
            ++pin_counts_[i];
            return true;
        }
    }
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        if (pin_counts_[i] == 0u) {
            pins_[i]       = extent_off;
            pin_counts_[i] = 1u;
            return true;
        }
    }
    return false;
}

void flash_store::unpin_extent(uint32_t extent_off) noexcept {
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        if (pin_counts_[i] > 0u && pins_[i] == extent_off) {
            --pin_counts_[i];
            return;
        }
    }
}

bool flash_store::is_pinned(uint32_t extent_off) const noexcept {
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        if (pin_counts_[i] > 0u && pins_[i] == extent_off) return true;
    }
    return false;
}

/// The oldest one of this kind that is not pinned.
bool flash_store::evict_one(flash_kind kind) noexcept {
    int victim = -1;
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        const auto& e = entries_[i];
        if (e.kind != static_cast<uint8_t>(kind) || is_pinned(e.extent_off)) continue;
        if (victim < 0 || e.generation < entries_[victim].generation) victim = static_cast<int>(i);
    }
    if (victim < 0) return false;
    entries_[victim] = flash_dir_entry{};
    return flush_directory();
}

bool flash_store::alloc_extent(uint32_t bytes, uint32_t& out_off) noexcept {
    const uint32_t need = round_up_sector(bytes);
    if (need == 0u || need > store_bytes_ - kDirBytes) return false;

    for (;;) {
        // Scan gaps starting at kDirBytes.
        uint32_t cur = kDirBytes;
        while (cur + need <= store_bytes_) {
            bool overlap = false;
            uint32_t next_cur = cur;
            auto used = [&](uint32_t off, uint32_t len) {
                if (cur < off + len && cur + need > off) {
                    overlap = true;
                    if (off + len > next_cur) next_cur = off + len;
                }
            };
            for (const auto& e : entries_) {
                if (e.kind != static_cast<uint8_t>(flash_kind::empty)) used(e.extent_off, e.extent_bytes);
            }
            for (uint32_t i = 0; i < reserved_count_; ++i) used(reserved_[i].off, reserved_[i].bytes);
            if (!overlap) {
                out_off = cur;
                return true;
            }
            cur = round_up_sector(next_cur);
        }
        if (!evict_one()) return false;
    }
}

bool flash_store::erase_and_program_sector(uint32_t store_off,
                                           const uint8_t sector_buf[kSectorBytes]) noexcept {
    if ((store_off & (kSectorBytes - 1u)) != 0u) return false;
    if (store_off < kDirBytes || store_off + kSectorBytes > store_bytes_) return false;
    if (!ops_.erase_sector(ops_.ctx, store_off)) return false;
    ++sector_erases_;
    for (uint32_t p = 0; p < kSectorBytes; p += kPageBytes) {
        if (!ops_.program_page(ops_.ctx, store_off + p, sector_buf + p, kPageBytes)) return false;
        ++page_programs_;
    }
    if (ops_.flush_xip) ops_.flush_xip(ops_.ctx);
    return true;
}

bool flash_store::write_extent(uint32_t extent_off, uint32_t rel_off,
                               const void* data, uint32_t len) noexcept {
    if (len == 0u) return true;
    const auto* src = static_cast<const uint8_t*>(data);
    uint32_t    off = extent_off + rel_off;
    uint32_t    rem = len;
    uint8_t* const sec = sector_;
    while (rem > 0u) {
        const uint32_t sbase = off & ~(kSectorBytes - 1u);
        const uint32_t soff  = off & (kSectorBytes - 1u);
        uint32_t       take  = kSectorBytes - soff;
        if (take > rem) take = rem;
        if (soff == 0u && take == kSectorBytes) {
            std::memcpy(sec, src, kSectorBytes);
        } else {
            const uint8_t* existing = ops_.xip_ptr(ops_.ctx, sbase);
            if (!existing) return false;
            std::memcpy(sec, existing, kSectorBytes);
            std::memcpy(sec + soff, src, take);
        }
        if (!erase_and_program_sector(sbase, sec)) return false;
        src += take;
        off += take;
        rem -= take;
    }
    return true;
}

bool flash_store::reserve(uint32_t extent_off, uint32_t bytes, uint32_t share_va,
                          uint32_t share_bytes) noexcept {
    if (reserved_count_ >= kMaxReserved) return false;
    reserved_[reserved_count_++] = reserved_t{extent_off, round_up_sector(bytes), share_va, share_bytes};
    return true;
}

uint32_t flash_store::reserved_bytes(uint32_t extent_off) const noexcept {
    for (uint32_t i = 0; i < reserved_count_; ++i) {
        if (reserved_[i].off == extent_off) return reserved_[i].bytes;
    }
    return 0u;
}

bool flash_store::commit_entries(const flash_dir_entry* ents, uint32_t n) noexcept {
    for (uint32_t i = 0; i < n; ++i) {
        if (!place_entry(ents[i])) return false;
    }
    return flush_directory();
}

bool flash_store::place_entry(const flash_dir_entry& ent) noexcept {
    int      slot = -1, oldest = -1;
    uint32_t idle = 0u;
    for (uint32_t i = 0; i < kMaxEntries && slot < 0; ++i) {
        const auto& e = entries_[i];
        if (e.kind != ent.kind || e.machine != ent.machine || e.name != ent.name) {
            continue;
        }
        if (e.kind != static_cast<uint8_t>(flash_kind::app)) {
            slot = static_cast<int>(i);
        } else if (is_pinned(e.extent_off)) {
            continue; // Runs now.
        } else if (e.share_va == ent.share_va || e.key_size != ent.key_size || e.build_id != build_id_) {
            slot = static_cast<int>(i);
        } else {
            ++idle;
            if (oldest < 0 || e.generation < entries_[oldest].generation) oldest = static_cast<int>(i);
        }
    }
    if (slot < 0 && idle >= kIdleAppCopies) slot = oldest;
    if (slot < 0) {
        for (uint32_t i = 0; i < kMaxEntries; ++i) {
            if (entries_[i].kind == static_cast<uint8_t>(flash_kind::empty)) {
                slot = static_cast<int>(i);
                break;
            }
        }
    }
    if (slot < 0) {
        if (!evict_one()) return false;
        for (uint32_t i = 0; i < kMaxEntries; ++i) {
            if (entries_[i].kind == static_cast<uint8_t>(flash_kind::empty)) {
                slot = static_cast<int>(i);
                break;
            }
        }
    }
    if (slot < 0) return false;

    entries_[slot]            = ent;
    entries_[slot].generation = next_ent_gen_++;
    entries_[slot].build_id   = build_id_;
    return true;
}

bool flash_store::remove_entry(flash_kind kind, uint16_t machine, const char* name) noexcept {
    const name_key nk = key_of(name);
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        const auto& e = entries_[i];
        if (e.kind == static_cast<uint8_t>(kind) && e.machine == machine &&
            e.name == nk) {
            if (is_pinned(e.extent_off)) return false;
            entries_[i] = flash_dir_entry{};
            return flush_directory();
        }
    }
    return false;
}

bool flash_store::alloc_share_va(uint32_t va_base, uint32_t va_end, uint32_t bytes,
                                 uint32_t& out_va) const noexcept {
    const uint32_t need = round_up_sector(bytes ? bytes : kSectorBytes);
    uint32_t       cur  = va_base;
    while (cur + need <= va_end) {
        bool     overlap = false;
        uint32_t next    = cur;
        auto used = [&](uint32_t va, uint32_t len) {
            if (len != 0u && cur < va + len && cur + need > va) {
                overlap = true;
                if (va + len > next) next = va + len;
            }
        };
        for (const auto& e : entries_) {
            if (e.kind == static_cast<uint8_t>(flash_kind::shlib)) used(e.share_va, e.share_bytes);
        }
        for (uint32_t i = 0; i < reserved_count_; ++i) used(reserved_[i].va, reserved_[i].va_bytes);
        if (!overlap) {
            out_va = cur;
            return true;
        }
        cur = round_up_sector(next);
    }
    return false;
}

flash_store_stats flash_store::stats() const noexcept {
    flash_store_stats st{};
    st.store_bytes   = store_bytes_;
    st.used_bytes    = kDirBytes;
    st.sector_erases = sector_erases_;
    st.page_programs = page_programs_;
    st.commit_count  = commit_count_;
    for (uint32_t i = 0; i < kMaxEntries; ++i) {
        const auto& e = entries_[i];
        if (e.kind == static_cast<uint8_t>(flash_kind::shlib)) {
            ++st.shlib_count;
            st.used_bytes += e.extent_bytes;
        } else if (e.kind == static_cast<uint8_t>(flash_kind::app)) {
            ++st.app_count;
            st.used_bytes += e.extent_bytes;
        }
    }
    return st;
}

} // namespace agy
