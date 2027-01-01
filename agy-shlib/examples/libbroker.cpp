/**
 * @file libbroker.cpp
 * @brief Single-copy shared library #1 (libbroker-arm.lib / libbroker-riscv.lib).
 *
 * Demonstrates:
 *  - Exported std::exception subclass hierarchy with RTTI (_ZTV/_ZTI in Flash)
 *  - Explicit C++20 template instantiations (BoundedQueue<JobPacket, 16>, <JobResult, 16>)
 *  - Exception-safe µOS++ Mutex + CondVar + LockGuard<Mutex>
 *  - Reciprocal App callback (app_validate_job) that throws RangeError back
 *    through an Adaptive SRAM Veneer while unwinding LockGuard<Mutex>!
 */

#include "broker_iface.hpp"
#include "agy_rt.h"

namespace broker {

// Per-app Copy-on-Write globals (fixed VA 0x61B01000+ / 0x6F001000+):
static uint32_t          g_accepted = 0u;
static uint32_t          g_rejected = 0u;
static agy::rtos::Mutex* g_stat_mtx = nullptr;

static agy::rtos::Mutex& stat_mutex() {
    if (!g_stat_mtx) {
        g_stat_mtx = new agy::rtos::Mutex("brk-stat");
    }
    return *g_stat_mtx;
}

__attribute__((destructor)) static void broker_fini() {
    delete g_stat_mtx;
    g_stat_mtx = nullptr;
}

BrokerError::BrokerError(const char* msg, int32_t code) noexcept
    : msg_(msg ? msg : "BrokerError"), code_(code) {}
BrokerError::~BrokerError() noexcept = default;
const char* BrokerError::what() const noexcept { return msg_; }

RangeError::RangeError(const char* msg, int32_t bad_val) noexcept
    : BrokerError(msg, -2), bad_val_(bad_val) {}
RangeError::~RangeError() noexcept = default;

QueueClosedError::QueueClosedError(const char* msg) noexcept
    : BrokerError(msg, -3) {}
QueueClosedError::~QueueClosedError() noexcept = default;

// Explicit template instantiations live ONCE in libbroker's Flash XIP!
template class BoundedQueue<JobPacket, 16>;
template class BoundedQueue<JobResult, 16>;

void submit_validated(BoundedQueue<JobPacket, 16>& q, const JobPacket& pkt) {
    {
        // Hold µOS++ mutex across the reciprocal App call via SRAM veneer!
        // If app_validate_job() throws RangeError, ~LockGuard() MUST run
        // during C++ stack unwinding so the mutex is never left locked!
        agy::rtos::LockGuard<agy::rtos::Mutex> lk(stat_mutex());
        try {
            app_validate_job(pkt.value);
            ++g_accepted;
        } catch (const RangeError&) {
            ++g_rejected;
            throw; // Re-throw across libbroker -> caller boundary!
        }
    }
    q.push(pkt);
}

uint32_t broker_accepted_count() {
    agy::rtos::LockGuard<agy::rtos::Mutex> lk(stat_mutex());
    return g_accepted;
}

uint32_t broker_rejected_count() {
    agy::rtos::LockGuard<agy::rtos::Mutex> lk(stat_mutex());
    return g_rejected;
}

void broker_reset_stats() {
    agy::rtos::LockGuard<agy::rtos::Mutex> lk(stat_mutex());
    g_accepted = 0u;
    g_rejected = 0u;
}

} // namespace broker
