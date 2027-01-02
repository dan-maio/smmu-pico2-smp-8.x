#pragma once
/**
 * @file ipc_shm_demo.hpp
 * @brief Shared SPSC ring buffer placed inside Direct Shared RAM
 *        (2 KB SRAM on non-PSRAM Pico 2; 0.5 MB PSRAM on RP2350-PiZero).
 *
 * Total size is 1,088 bytes (<= 1,536 B), so it fits comfortably inside the
 * 2 KB non-PSRAM shared region while scaling seamlessly on 512 KB PSRAM.
 * Uses single-writer head/tail indices + full memory fences so it works
 * identically across SRAM and QMI PSRAM on both ARM Cortex-M33 and RISC-V.
 */

#include "agy_rt.h"

#include <stddef.h>
#include <stdint.h>

namespace ipc {

constexpr uint32_t kMagic        = 0x41475949u; // "AGYI"
constexpr uint32_t kRingSlots    = 16u;
constexpr uint32_t kRingMask     = kRingSlots - 1u;
constexpr uint32_t kPayloadBytes = 48u;

struct alignas(32) Slot {
    uint32_t seq;
    uint32_t len;
    uint32_t checksum;
    uint32_t core;
    uint8_t  data[kPayloadBytes];
};
static_assert(sizeof(Slot) == 64u, "ipc::Slot must be 64 bytes");

struct alignas(32) Ring {
    uint32_t          magic;
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile uint32_t prod_ready;
    volatile uint32_t cons_ready;
    volatile uint32_t target_count;
    volatile uint32_t prod_done;    ///< 1: all sent, 2: stopped before the end
    volatile uint32_t checksum_errs;
    volatile uint32_t prod_core;
    volatile uint32_t cons_core;
    volatile uint32_t cons_done;    ///< 1: a consumer has read the ring to its end
    uint32_t          reserved[5];
    Slot              slots[kRingSlots];
};
static_assert(sizeof(Ring) == 1088u, "ipc::Ring must be 1,088 bytes");
static_assert(sizeof(Ring) <= 1536u, "ipc::Ring must fit inside 2 KB non-PSRAM SHM");

/// The segment outlives the apps (see `shm`), so a ring of an earlier run may still be there.
/// The producer replaces any ring that a producer has finished. The consumer may read such a
/// ring, if it is complete and nobody has read it yet; else it waits for the next producer.
inline bool finished(const Ring& r) noexcept { return r.prod_done != 0u; }
inline bool of_no_use(const Ring& r) noexcept { return r.prod_done == 2u || (r.prod_done != 0u && r.cons_done != 0u); }

/// Opens the ring, or makes it. Where there is room for one ring only (2 KB), the old one may
/// still be open in an app that is about to close it: try again for a second.
inline Ring* open_ring(const char* name) {
    Ring* r = nullptr;
    for (uint32_t i = 0u; i < 1000u && !agy_should_stop(); ++i) {
        r = static_cast<Ring*>(agy_shm_open(name, sizeof(Ring), AGY_SHM_CREAT));
        if (r) break;
        agy_sleep_ms(1u);
    }
    return r;
}

inline uint32_t checksum(uint32_t seq, const uint8_t* data, uint32_t len) noexcept {
    uint32_t h = 2166136261u ^ (seq * 2654435761u);
    for (uint32_t i = 0u; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

inline void fill_slot(Slot& s, uint32_t seq, uint32_t core) noexcept {
    s.seq  = seq;
    s.len  = kPayloadBytes;
    s.core = core;
    for (uint32_t i = 0u; i < kPayloadBytes; ++i) {
        s.data[i] = static_cast<uint8_t>((seq * 13u + i * 7u + 0x5Au) & 0xFFu);
    }
    s.checksum = checksum(seq, s.data, s.len);
}

inline bool verify_slot(const Slot& s, uint32_t expected_seq) noexcept {
    if (s.seq != expected_seq || s.len != kPayloadBytes) return false;
    return s.checksum == checksum(s.seq, s.data, s.len);
}

inline bool streq(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

inline bool parse_u32(const char* s, uint32_t& out) noexcept {
    if (!s || !s[0]) return false;
    uint32_t v = 0u;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10u + static_cast<uint32_t>(*s - '0');
    }
    out = v;
    return true;
}

} // namespace ipc
