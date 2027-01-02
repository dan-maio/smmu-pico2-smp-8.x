/**
 * @file app_prod.cpp
 * @brief Inter-App Shared RAM Producer (ET_REL) for `spawn` + `agy_shm_*` IPC.
 *
 * Usage:
 *   spawn app_prod --count 64 ; app_cons --count 64 --unlink
 *   spawn app_prod --forever --seg live_ring
 *     (then inspect with `ps`, `shm`, stop gracefully with `kill app_prod`)
 */

#include "agy_rt.h"
#include "ipc_shm_demo.hpp"

int main(int argc, char** argv) {
    uint32_t    count     = 32u;
    uint32_t    sleep_ms  = 0u;
    const char* seg_name  = "ipc_ring";
    bool        forever   = false;
    bool        do_unlink = false;

    for (int i = 1; i < argc; ++i) {
        if (ipc::streq(argv[i], "--count") && i + 1 < argc) {
            (void)ipc::parse_u32(argv[++i], count);
        } else if (ipc::streq(argv[i], "--seg") && i + 1 < argc) {
            seg_name = argv[++i];
        } else if (ipc::streq(argv[i], "--sleep") && i + 1 < argc) {
            (void)ipc::parse_u32(argv[++i], sleep_ms);
        } else if (ipc::streq(argv[i], "--forever")) {
            forever = true;
        } else if (ipc::streq(argv[i], "--unlink")) {
            do_unlink = true;
        }
    }

    const uint32_t t0   = agy_ticks_ms();
    auto*          ring = ipc::open_ring(seg_name);
    if (ring && ipc::finished(*ring)) {
        // From an earlier run: a new ring under the same name, which starts with zeros. Close
        // before the name goes: so there is no moment without the name and without the memory.
        (void)agy_shm_close(seg_name);
        (void)agy_shm_unlink(seg_name);
        ring = ipc::open_ring(seg_name);
    }
    if (!ring) {
        printf("[app_prod] ERROR: agy_shm_open('%s', %lu) failed (region=%lu B)\n",
               seg_name, static_cast<unsigned long>(sizeof(ipc::Ring)),
               static_cast<unsigned long>(agy_shm_size()));
        return 1;
    }

    const uint32_t my_core = agy_core_id();
    ring->magic        = ipc::kMagic;
    ring->target_count = forever ? 0u : count;
    ring->prod_core    = my_core;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ring->prod_ready   = 1u;

    uint32_t       sent    = 0u;
    bool           stopped = false;
    bool           timed_out = false;

    while (forever || sent < count) {
        if (agy_should_stop()) {
            stopped = true;
            break;
        }
        // Wait for space in the SPSC ring
        while ((ring->head - ring->tail) >= ipc::kRingSlots) {
            if (agy_should_stop()) {
                stopped = true;
                break;
            }
            if (!forever && (agy_ticks_ms() - t0) > 15000u) {
                timed_out = true;
                break;
            }
            if (forever) {
                agy_sleep_ms(5u);
            } else {
                agy_thread_yield();
            }
        }
        if (stopped || timed_out) break;

        ipc::fill_slot(ring->slots[sent & ipc::kRingMask], sent, my_core);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        ring->head = sent + 1u;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        ++sent;

        if (forever) {
            agy_sleep_ms(sleep_ms ? sleep_ms : 5u);
        } else if (sleep_ms > 0u) {
            agy_sleep_ms(sleep_ms);
        } else if ((sent & 7u) == 0u) {
            agy_thread_yield();
        }
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ring->prod_done = (stopped || timed_out) ? 2u : 1u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    printf("[app_prod] seg='%s' sent=%lu core=%lu shm=%lu KB%s\n",
           seg_name, static_cast<unsigned long>(sent),
           static_cast<unsigned long>(my_core),
           static_cast<unsigned long>(agy_shm_size() / 1024u),
           stopped ? " (stopped)" : (timed_out ? " (timeout)" : ""));

    (void)agy_shm_close(seg_name);
    if (do_unlink) (void)agy_shm_unlink(seg_name);
    return timed_out ? 2 : 0;
}
