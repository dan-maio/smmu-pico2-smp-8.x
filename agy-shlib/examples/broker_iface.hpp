#pragma once
/**
 * @file broker_iface.hpp
 * @brief Single-copy shared library #1 (libbroker): C++20 templates,
 *        std::exception hierarchy with RTTI, µOS++ thread-safe BoundedQueue<T, N>,
 *        and late-bound App policy hooks (Adaptive SRAM Veneers).
 */

#include "agy_rtos.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>

namespace broker {

// ---- Custom C++ Exception Hierarchy (exported with RTTI from libbroker!) ---
class BrokerError : public std::exception {
public:
    explicit BrokerError(const char* msg, int32_t code = -1) noexcept;
    ~BrokerError() noexcept override;           ///< Key fn in libbroker -> single _ZTV / _ZTI!
    const char* what() const noexcept override;
    int32_t     code() const noexcept { return code_; }

private:
    const char* msg_;
    int32_t     code_;
};

class RangeError : public BrokerError {
public:
    RangeError(const char* msg, int32_t bad_val) noexcept;
    ~RangeError() noexcept override;            ///< Key fn in libbroker!
    int32_t bad_value() const noexcept { return bad_val_; }

private:
    int32_t bad_val_;
};

class QueueClosedError : public BrokerError {
public:
    explicit QueueClosedError(const char* msg) noexcept;
    ~QueueClosedError() noexcept override;      ///< Key fn in libbroker!
};

// ---- Messages carried through BoundedQueue<T, N> ---------------------------
struct JobPacket {
    uint32_t id;
    int32_t  value;
    uint32_t offset;
    uint32_t count;
};

struct JobResult {
    uint32_t id;
    float    mean;
    uint32_t worker_core;
    bool     had_error;
};

// ---- C++20 Thread-Safe Template Queue (Mutex + CondVar + LockGuard!) -------
template <typename T, std::size_t N>
class BoundedQueue {
public:
    explicit BoundedQueue(const char* name = "bq")
        : mtx_(name), not_empty_("bq-ne"), not_full_("bq-nf") {}

    void push(const T& item) {
        agy::rtos::LockGuard<agy::rtos::Mutex> lk(mtx_);
        while (count_ == N && !closed_) {
            not_full_.wait(mtx_);
        }
        if (closed_) {
            throw QueueClosedError("push into closed BoundedQueue");
        }
        ring_[tail_] = item;
        tail_        = (tail_ + 1u) % N;
        ++count_;
        not_empty_.signal();
    }

    T pop() {
        agy::rtos::LockGuard<agy::rtos::Mutex> lk(mtx_);
        while (count_ == 0u && !closed_) {
            not_empty_.wait(mtx_);
        }
        if (count_ == 0u && closed_) {
            throw QueueClosedError("pop from closed empty BoundedQueue");
        }
        T item = ring_[head_];
        head_  = (head_ + 1u) % N;
        --count_;
        not_full_.signal();
        return item;
    }

    void close() {
        agy::rtos::LockGuard<agy::rtos::Mutex> lk(mtx_);
        closed_ = true;
        not_empty_.broadcast();
        not_full_.broadcast();
    }

    std::size_t size() {
        agy::rtos::LockGuard<agy::rtos::Mutex> lk(mtx_);
        return count_;
    }

private:
    agy::rtos::Mutex   mtx_;
    agy::rtos::CondVar not_empty_;
    agy::rtos::CondVar not_full_;
    T                  ring_[N]{};
    std::size_t        head_{0u};
    std::size_t        tail_{0u};
    std::size_t        count_{0u};
    bool               closed_{false};
};

// Explicit template instantiations exported from single-copy libbroker:
extern template class BoundedQueue<JobPacket, 16>;
extern template class BoundedQueue<JobResult, 16>;

// ---- Reciprocal App-Implemented Policy Hooks (Adaptive SRAM Veneers!) ------
// Defined by EACH main app (app_mt_cpp, app_mt_cpp2). May throw RangeError
// straight back through the tail-jump SRAM veneer into libbroker!
void        app_validate_job(int32_t value);
const char* app_policy_name();

// ---- Exported libbroker Services -------------------------------------------
/// Validates `pkt` via active App's `app_validate_job()` while holding an
/// exception-safe LockGuard<Mutex>, then enqueues into `q`.
void     submit_validated(BoundedQueue<JobPacket, 16>& q, const JobPacket& pkt);
uint32_t broker_accepted_count();
uint32_t broker_rejected_count();
void     broker_reset_stats();

} // namespace broker
