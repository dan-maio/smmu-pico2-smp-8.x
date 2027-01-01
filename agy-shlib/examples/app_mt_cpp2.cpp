/**
 * @file app_mt_cpp2.cpp
 * @brief Complex C++20 Main App #2:
 *   Shares the EXACT SAME single Flash copies of libbroker + libcompute as
 *   app_mt_cpp, with a DIFFERENT App policy hook (POSITIVE-500) and task class!
 */

#include "compute_iface.hpp"
#include "agy_rt.h"

namespace broker {
void app_validate_job(int32_t value) {
    if (value < 0 || value > 500) {
        throw RangeError("POSITIVE-500 policy rejected value", value);
    }
}
const char* app_policy_name() { return "POSITIVE-500"; }
} // namespace broker

class ScaleTask final : public compute::IWorkerTask {
public:
    const char* task_name() const override { return "ScaleTask"; }

    float transform(float sample, int32_t job_value) override {
        if (job_value == 404) {
            throw broker::RangeError("ScaleTask 404 sentinel", job_value);
        }
        return sample + static_cast<float>(job_value) * 0.5f;
    }
};

int main(int, char**) {
    broker::broker_reset_stats();
    compute::compute_reset_stats();

    constexpr uint32_t kJobs         = 6u;
    constexpr uint32_t kSliceSamples = 256u;
    auto* vram = static_cast<float*>(agy_vmalloc(kJobs * kSliceSamples * sizeof(float)));
    if (!vram) return 1;
    for (uint32_t i = 0u; i < kJobs * kSliceSamples; ++i) vram[i] = 10.0f;

    broker::BoundedQueue<broker::JobPacket, 16> in_q("in2-q");
    broker::BoundedQueue<broker::JobResult, 16> out_q("out2-q");

    uint32_t submit_rejected = 0u;
    const int32_t job_vals[7] = {100, -5, 200, 404, 300, 600, 400};
    uint32_t slice = 0u;
    for (uint32_t i = 0u; i < 7u; ++i) {
        broker::JobPacket pkt{i, job_vals[i], slice * kSliceSamples, kSliceSamples};
        try {
            broker::submit_validated(in_q, pkt);
            ++slice;
        } catch (const broker::RangeError& re) {
            if (re.bad_value() == job_vals[i]) ++submit_rejected;
        }
    }
    in_q.close();

    ScaleTask task;
    const compute::PoolSummary sum = compute::run_worker_pool(in_q, out_q, &task, vram, 2u);
    out_q.close();

    // Valid non-poison jobs: 100, 200, 300, 400 -> 10 + val*0.5 = 60, 110, 160, 210 -> mean = 135.00
    printf("[%s] MT-CPP2 ok=%lu ex_worker=%lu ex_submit=%lu mean=%.2f\n",
           broker::app_policy_name(),
           static_cast<unsigned long>(sum.ok_jobs),
           static_cast<unsigned long>(sum.caught_range_errors),
           static_cast<unsigned long>(submit_rejected),
           static_cast<double>(sum.aggregate_mean));

    agy_vfree(vram);

    const bool ok =
        (submit_rejected == 2u) &&
        (sum.ok_jobs == 4u) &&
        (sum.caught_range_errors == 1u) &&
        (sum.aggregate_mean > 134.99f && sum.aggregate_mean < 135.01f);
    return ok ? 0 : 2;
}
