#include "sd_fat_cache.hpp"
#include "mem_mgr.hpp"

#include <cstring>

namespace agy {

uint32_t crc32_ieee(const void* data, size_t len, uint32_t seed) noexcept {
    uint32_t crc = ~seed;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

uint32_t fnv1a_32(const char* s, size_t len) noexcept {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 16777619u;
    }
    return h ? h : 1u;
}

uint32_t hash2_32(const char* s, size_t len) noexcept {
    uint32_t h = 0x9747B28Cu;
    for (size_t i = 0; i < len; ++i) {
        uint32_t k = static_cast<uint8_t>(s[i]) * 0xCC9E2D51u;
        k = (k << 15 | k >> 17) * 0x1B873593u;
        h ^= k;
        h = (h << 13 | h >> 19) * 5u + 0xE6546B64u;
    }
    return h;
}

uint32_t fnv1a_32_ci(const char* s) noexcept {
    uint32_t h = 2166136261u;
    for (; *s; ++s) {
        uint8_t c = static_cast<uint8_t>(*s);
        if (c >= 'A' && c <= 'Z') c = static_cast<uint8_t>(c - 'A' + 'a');
        h ^= c;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

cached_byte_source::~cached_byte_source() { reset(); }

void cached_byte_source::reset() noexcept {
    if (owns_buf_ && buf_) {
        global_mem().free(buf_);
    }
    buf_      = nullptr;
    owns_buf_ = false;
    slots_    = 0u;
    clock_    = 0u;
    ops_      = file_reader_ops{};
    stats_    = cache_stats_t{};
    std::memset(meta_, 0, sizeof(meta_));
}

bool cached_byte_source::init(const file_reader_ops& ops, uint8_t* external_buf,
                              uint32_t slots) noexcept {
    reset();
    if (!ops.read_sector || slots == 0u) return false;
    if (slots > kMaxSlots) slots = kMaxSlots;
    ops_   = ops;
    slots_ = slots;
    if (external_buf) {
        buf_      = external_buf;
        owns_buf_ = false;
    } else {
        buf_ = static_cast<uint8_t*>(
            global_mem().alloc(slots * kSectorSize, 8u, mem_tier::ext_pref));
        if (!buf_) return false;
        owns_buf_ = true;
    }
    totals_.bytes = slots * kSectorSize;
    totals_.ext   = global_mem().is_ext(buf_);
    return true;
}

const uint8_t* cached_byte_source::fetch_sector(uint32_t sector) noexcept {
    // Hit check
    for (uint32_t i = 0; i < slots_; ++i) {
        if (meta_[i].valid && meta_[i].sector == sector) {
            meta_[i].stamp = ++clock_;
            ++stats_.hits;
            ++totals_.hits;
            return buf_ + i * kSectorSize;
        }
    }
    // Miss: pick invalid slot or LRU slot
    uint32_t victim = 0u;
    uint32_t oldest = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < slots_; ++i) {
        if (!meta_[i].valid) {
            victim = i;
            break;
        }
        if (meta_[i].stamp < oldest) {
            oldest = meta_[i].stamp;
            victim = i;
        }
    }
    uint8_t* dst = buf_ + victim * kSectorSize;
    if (!ops_.read_sector(ops_.ctx, sector, dst)) return nullptr;
    meta_[victim] = slot_meta{sector, ++clock_, true};
    ++stats_.misses;
    ++totals_.misses;
    return dst;
}

loader::result<void> cached_byte_source::read_at(std::size_t offset,
                                                 std::span<std::byte> out) noexcept {
    if (offset > ops_.file_size || out.size() > ops_.file_size - offset) {
        return loader::unexpected(loader::error::SHORT_READ);
    }
    if (out.empty()) return {};

    size_t   pos = offset;
    size_t   rem = out.size();
    uint8_t* dst = reinterpret_cast<uint8_t*>(out.data());
    while (rem > 0u) {
        const uint32_t sec  = static_cast<uint32_t>(pos / kSectorSize);
        const uint32_t soff = static_cast<uint32_t>(pos % kSectorSize);
        const uint8_t* src  = fetch_sector(sec);
        if (!src) return loader::unexpected(loader::error::SHORT_READ);
        uint32_t take = kSectorSize - soff;
        if (take > rem) take = static_cast<uint32_t>(rem);
        std::memcpy(dst, src + soff, take);
        dst += take;
        pos += take;
        rem -= take;
        stats_.bytes_read += take;
    }
    return {};
}

bool cached_byte_source::compute_crc32(uint32_t& out_crc) noexcept {
    uint32_t crc = 0u;
    std::byte buf[512];
    uint32_t pos = 0u;
    while (pos < ops_.file_size) {
        uint32_t take = ops_.file_size - pos;
        if (take > sizeof(buf)) take = sizeof(buf);
        auto r = read_at(pos, std::span<std::byte>(buf, take));
        if (!r) return false;
        crc = crc32_ieee(buf, take, crc);
        pos += take;
    }
    out_crc = crc;
    return true;
}

} // namespace agy
