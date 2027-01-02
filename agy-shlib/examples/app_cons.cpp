/**
 * @file app_cons.cpp
 * @brief Inter-App Shared RAM Consumer (ET_REL) for `spawn` + `agy_shm_*` IPC.
 *
 * Usage:
 *   spawn app_prod --count 64 ; app_cons --count 64 --unlink
 */

#include "agy_rt.h"
#include "ipc_shm_demo.hpp"

int main(int argc, char** argv) {
    uint32_t    count          = 32u;
    bool        count_override = false;
    const char* seg_name       = "ipc_ring";
    bool        forever        = false;
    bool        do_unlink      = false;

    for (int i = 1; i < argc; ++i) {
        if (ipc::streq(argv[i], "--count") && i + 1 < argc) {
            if (ipc::parse_u32(argv[++i], count)) count_override = true;
        } else if (ipc::streq(argv[i], "--seg") && i + 1 < argc) {
            seg_name = argv[++i];
        } else if (ipc::streq(argv[i], "--forever")) {
            forever = true;
        } else if (ipc::streq(argv[i], "--unlink")) {
            do_unlink = true;
        }
    }

    const uint32_t t0   = agy_ticks_ms();
    auto*          ring = ipc::open_ring(seg_name);
    // A ring of an earlier run is of no use: wait until the producer has replaced it.
    while (ring && ipc::of_no_use(*ring) && !agy_should_stop() && (agy_ticks_ms() - t0) <= 15000u) {
        (void)agy_shm_close(seg_name);
        agy_sleep_ms(1u);
        ring = ipc::open_ring(seg_name);
    }
    if (!ring) {
        printf("[app_cons] ERROR: agy_shm_open('%s', %lu) failed (region=%lu B)\n",
               seg_name, static_cast<unsigned long>(sizeof(ipc::Ring)),
               static_cast<unsigned long>(agy_shm_size()));
        return 1;
    }

    const uint32_t my_core = agy_core_id();
    ring->cons_core        = my_core;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ring->cons_ready       = 1u;

    bool           stopped = false;
    bool           timed_out = false;

    // Wait for producer to initialize the ring header
    while (ring->prod_ready == 0u) {
        if (agy_should_stop()) {
            stopped = true;
            break;
        }
        if ((agy_ticks_ms() - t0) > 15000u) {
            timed_out = true;
            break;
        }
        agy_thread_yield();
    }

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const uint32_t want = count_override ? count : (ring->target_count ? ring->target_count : count);
    uint32_t       recvd = 0u;
    uint32_t       errs  = 0u;

    while (!stopped && !timed_out && (forever || recvd < want)) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const uint32_t cur_head = ring->head;
        const uint32_t cur_tail = ring->tail;
        if (cur_tail != cur_head) {
            const ipc::Slot s = ring->slots[cur_tail & ipc::kRingMask];
            if (!ipc::verify_slot(s, recvd)) {
                ++errs;
                ring->checksum_errs = ring->checksum_errs + 1u;
            }
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            ring->tail = cur_tail + 1u;
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            ++recvd;
            if ((recvd & 7u) == 0u) agy_thread_yield();
        } else {
            if (agy_should_stop()) {
                stopped = true;
                break;
            }
            if (ring->prod_done != 0u && ring->tail == ring->head) {
                break;
            }
            if (!forever && (agy_ticks_ms() - t0) > 15000u) {
                timed_out = true;
                break;
            }
            agy_thread_yield();
        }
    }

    if (ring->prod_done != 0u) ring->cons_done = 1u;
    const uint32_t pcore = ring->prod_core;
    printf("[app_cons] seg='%s' recv=%lu/%lu errs=%lu cores=(P:%lu->C:%lu) shm=%lu KB%s\n",
           seg_name, static_cast<unsigned long>(recvd),
           static_cast<unsigned long>(want), static_cast<unsigned long>(errs),
           static_cast<unsigned long>(pcore), static_cast<unsigned long>(my_core),
           static_cast<unsigned long>(agy_shm_size() / 1024u),
           stopped ? " (stopped)" : (timed_out ? " (timeout)" : ""));

    (void)agy_shm_close(seg_name);
    if (do_unlink) (void)agy_shm_unlink(seg_name);

    const bool ok = (errs == 0u) && !timed_out && (forever || stopped || recvd == want);
    return ok ? 0 : 2;
}
