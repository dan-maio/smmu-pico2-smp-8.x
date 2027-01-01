/**
 * @file app_mt_cpp.cpp
 * @brief Complex C++20 Main App #1:
 *   - Transitive multi-library chain: app_mt_cpp -> libcompute -> libbroker
 *   - C++20 Templates: BoundedQueue<T, N>, StatsReducer<float/int32_t>, LockGuard<Mutex>
 *   - Cross-boundary C++ Exceptions & RTTI (dynamic_cast, std::exception):
 *       * App throws RangeError THROUGH Adaptive SRAM Veneer -> libbroker unwinds LockGuard!
 *       * App virtual transform() throws RangeError -> libcompute worker thread catches!
 *       * libbroker QueueClosedError -> libcompute worker exits cleanly!
 *   - Real µOS++ IIIe SMP multi-threading: Thread, Mutex, CondVar, Semaphore + VRAM!
 */

#include "compute_iface.hpp"
#include "agy_rt.h"

// ---- Reciprocal App policy hooks imported by single-copy libbroker ---------
namespace broker {
void app_validate_job(int32_t value) {
    if (value < -100 || value > 100) {
        throw RangeError("STRICT-100 policy rejected value", value);
    }
}
const char* app_policy_name() { return "STRICT-100"; }
} // namespace broker

// ---- App virtual subclass of libcompute::IWorkerTask -----------------------
class StrictTask final : public compute::IWorkerTask {
public:
    const char* task_name() const override { return "StrictTask"; }

    float transform(float sample, int32_t job_value) override {
        if (job_value == -99) {
            // Poison job triggers cross-library exception inside worker thread!
            throw broker::RangeError("StrictTask poison value", job_value);
        }
        return sample * 2.0f + static_cast<float>(job_value);
    }
};

int main(int, char**) {
    broker::broker_reset_stats();
    compute::compute_reset_stats();

    constexpr uint32_t kJobs         = 8u;
    constexpr uint32_t kSliceSamples = 512u; // 8 * 512 * 4B = 16 KB in tlb-smmu VRAM
    auto* vram = static_cast<float*>(agy_vmalloc(kJobs * kSliceSamples * sizeof(float)));
    if (!vram) return 1;
    for (uint32_t i = 0u; i < kJobs * kSliceSamples; ++i) vram[i] = 1.0f;

    broker::BoundedQueue<broker::JobPacket, 16> in_q("in-q");
    broker::BoundedQueue<broker::JobResult, 16> out_q("out-q");

    // 1. Test App -> libbroker -> SRAM Veneer -> App throw -> LockGuard unwind -> App catch!
    uint32_t submit_rejected = 0u;
    const int32_t job_vals[10] = {10, 20, 999, 30, -99, 40, -500, 50, -99, 60};
    uint32_t slice = 0u;
    for (uint32_t i = 0u; i < 10u; ++i) {
        broker::JobPacket pkt{i, job_vals[i], slice * kSliceSamples, kSliceSamples};
        try {
            broker::submit_validated(in_q, pkt);
            ++slice;
        } catch (const broker::RangeError& re) {
            // Verify RTTI + exception payload crossed libbroker cleanly!
            if (re.bad_value() == job_vals[i]) ++submit_rejected;
        }
    }
    in_q.close();

    // 2. Run 2 concurrent µOS++ SMP worker threads in libcompute!
    StrictTask task;
    const compute::PoolSummary sum = compute::run_worker_pool(in_q, out_q, &task, vram, 2u);
    out_q.close();

    // 3. Drain results & reduce with C++20 StatsReducer<int32_t> template!
    compute::StatsReducer<int32_t> id_stats;
    uint32_t results_seen = 0u;
    for (;;) {
        try {
            auto r = out_q.pop();
            id_stats.add(static_cast<int32_t>(r.id));
            ++results_seen;
        } catch (const broker::QueueClosedError&) {
            break;
        }
    }

    // Valid non-poison jobs: 10, 20, 30, 40, 50, 60 -> sample*2 + val = 12,22,32,42,52,62 -> mean = 37.00
    printf("[%s] MT-CPP ok=%lu ex_worker=%lu ex_submit=%lu mean=%.2f accepted=%lu rejected=%lu\n",
           broker::app_policy_name(),
           static_cast<unsigned long>(sum.ok_jobs),
           static_cast<unsigned long>(sum.caught_range_errors),
           static_cast<unsigned long>(submit_rejected),
           static_cast<double>(sum.aggregate_mean),
           static_cast<unsigned long>(broker::broker_accepted_count()),
           static_cast<unsigned long>(broker::broker_rejected_count()));

    agy_vfree(vram);

    const bool ok =
        (submit_rejected == 2u) &&
        (broker::broker_accepted_count() == 8u) &&
        (broker::broker_rejected_count() == 2u) &&
        (sum.ok_jobs == 6u) &&
        (sum.caught_range_errors == 2u) &&
        (sum.caught_other_errors == 0u) &&
        (results_seen == 8u) &&
        (compute::compute_jobs_completed() == 6u) &&
        (compute::compute_exceptions_caught() == 2u) &&
        (sum.aggregate_mean > 36.99f && sum.aggregate_mean < 37.01f);
    return ok ? 0 : 2;
}
