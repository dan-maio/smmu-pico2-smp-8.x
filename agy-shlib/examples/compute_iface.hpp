#pragma once
/**
 * @file compute_iface.hpp
 * @brief Single-copy shared library #2 (libcompute) — DEPENDS ON libbroker!
 *
 * Demonstrates transitive multi-library dependency (app -> libcompute -> libbroker),
 * C++20 generic + specialized templates (StatsReducer<T>), cross-library RTTI
 * (dynamic_cast<const broker::RangeError*>), and multi-threaded µOS++ SMP execution
 * sharing a tlb_vmalloc VRAM buffer.
 */

#include "broker_iface.hpp"

#include <cstddef>
#include <cstdint>

namespace compute {

// ---- C++20 Template Class + Explicit Specialization ------------------------
template <typename T>
class StatsReducer {
public:
    void add(T v) {
        if (count_ == 0u) {
            min_ = max_ = v;
        } else {
            if (v < min_) min_ = v;
            if (v > max_) max_ = v;
        }
        sum_ += static_cast<double>(v);
        ++count_;
    }

    std::size_t count() const noexcept { return count_; }
    T           min_val() const noexcept { return min_; }
    T           max_val() const noexcept { return max_; }
    double      mean() const noexcept {
        return count_ ? (sum_ / static_cast<double>(count_)) : 0.0;
    }

private:
    double      sum_{0.0};
    T           min_{};
    T           max_{};
    std::size_t count_{0u};
};

// Explicit template instantiations exported from single-copy libcompute:
extern template class StatsReducer<float>;
extern template class StatsReducer<int32_t>;

// ---- Virtual Worker Interface (owned by libcompute, overridden by App!) ----
class IWorkerTask {
public:
    virtual ~IWorkerTask();                        ///< Key fn in libcompute
    virtual const char* task_name() const;         ///< Default impl in libcompute
    /// Called concurrently from µOS++ worker threads; may throw broker::RangeError!
    virtual float transform(float sample, int32_t job_value) = 0;
};

// ---- Multi-Threaded µOS++ SMP Worker Pool (uses libbroker queues + Sem) ----
struct PoolSummary {
    uint32_t ok_jobs;
    uint32_t caught_range_errors;
    uint32_t caught_other_errors;
    float    aggregate_mean;
};

/// Spawns `num_workers` real µOS++ threads (running across Core 0 & Core 1),
/// drains `in_q`, applies `task->transform()` over `vram_data`, catches C++
/// exceptions across lib/app boundaries using RTTI dynamic_cast, and pushes
/// results to `out_q`.
PoolSummary run_worker_pool(broker::BoundedQueue<broker::JobPacket, 16>& in_q,
                            broker::BoundedQueue<broker::JobResult, 16>& out_q,
                            IWorkerTask* task,
                            float* vram_data,
                            uint32_t num_workers);

uint32_t compute_jobs_completed();
uint32_t compute_exceptions_caught();
void     compute_reset_stats();

} // namespace compute
