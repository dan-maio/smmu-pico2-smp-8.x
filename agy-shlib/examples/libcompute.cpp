/**
 * @file libcompute.cpp
 * @brief Single-copy shared library #2 (libcompute-arm.lib / libcompute-riscv.lib).
 *
 * Depends transitively on single-copy libbroker (linked directly in Flash XIP,
 * zero veneers for libcompute -> libbroker calls and RTTI _ZTI pointers!).
 */

#include "compute_iface.hpp"
#include "agy_rt.h"

namespace compute {

// Per-app Copy-on-Write globals in libcompute:
static uint32_t g_jobs_done = 0u;
static uint32_t g_ex_caught = 0u;

// Explicit template instantiations emitted once in libcompute's Flash XIP:
template class StatsReducer<float>;
template class StatsReducer<int32_t>;

IWorkerTask::~IWorkerTask() = default;
const char* IWorkerTask::task_name() const { return "DefaultWorkerTask"; }

namespace {

struct WorkerShared {
    broker::BoundedQueue<broker::JobPacket, 16>* in_q;
    broker::BoundedQueue<broker::JobResult, 16>* out_q;
    IWorkerTask*                                 task;
    float*                                       vram;
    agy::rtos::Mutex                             mtx{"cmp-mtx"};
    agy::rtos::Semaphore                         done_sem{"cmp-done", 0, 16};
    StatsReducer<float>                          reducer;
    uint32_t                                     ok_jobs{0u};
    uint32_t                                     range_errs{0u};
    uint32_t                                     other_errs{0u};
};

void* worker_entry(void* raw) {
    auto* sh = static_cast<WorkerShared*>(raw);
    for (;;) {
        broker::JobPacket pkt{};
        try {
            pkt = sh->in_q->pop(); // Throws broker::QueueClosedError when drained!
        } catch (const broker::QueueClosedError&) {
            break;
        }

        broker::JobResult res{};
        res.id          = pkt.id;
        res.worker_core = agy::rtos::core_id();
        res.had_error   = false;
        res.mean        = 0.0f;

        try {
            StatsReducer<float> local;
            for (uint32_t i = 0u; i < pkt.count; ++i) {
                const float y = sh->task->transform(sh->vram[pkt.offset + i], pkt.value);
                sh->vram[pkt.offset + i] = y;
                local.add(y);
            }
            res.mean = static_cast<float>(local.mean());

            agy::rtos::LockGuard<agy::rtos::Mutex> lk(sh->mtx);
            sh->reducer.add(res.mean);
            ++sh->ok_jobs;
            ++g_jobs_done;
        } catch (const std::exception& ex) {
            // Cross-library RTTI check: dynamic_cast to libbroker's RangeError!
            const auto* re = dynamic_cast<const broker::RangeError*>(&ex);
            res.had_error  = true;

            agy::rtos::LockGuard<agy::rtos::Mutex> lk(sh->mtx);
            if (re) {
                ++sh->range_errs;
            } else {
                ++sh->other_errs;
            }
            ++g_ex_caught;
        }

        sh->out_q->push(res);
    }

    sh->done_sem.post();
    return nullptr;
}

} // namespace

PoolSummary run_worker_pool(broker::BoundedQueue<broker::JobPacket, 16>& in_q,
                            broker::BoundedQueue<broker::JobResult, 16>& out_q,
                            IWorkerTask* task,
                            float* vram_data,
                            uint32_t num_workers) {
    if (num_workers == 0u) num_workers = 1u;
    if (num_workers > 4u) num_workers = 4u;

    WorkerShared shared{};
    shared.in_q  = &in_q;
    shared.out_q = &out_q;
    shared.task  = task;
    shared.vram  = vram_data;

    agy::rtos::Thread workers[4];
    for (uint32_t i = 0u; i < num_workers; ++i) {
        workers[i].start("cmp-wrk", worker_entry, &shared, 6144u);
    }

    // Wait on counting semaphore until every worker thread finishes cleanly.
    for (uint32_t i = 0u; i < num_workers; ++i) {
        shared.done_sem.wait();
    }
    for (uint32_t i = 0u; i < num_workers; ++i) {
        workers[i].join();
    }

    PoolSummary sum{};
    sum.ok_jobs             = shared.ok_jobs;
    sum.caught_range_errors = shared.range_errs;
    sum.caught_other_errors = shared.other_errs;
    sum.aggregate_mean      = static_cast<float>(shared.reducer.mean());
    return sum;
}

uint32_t compute_jobs_completed()    { return g_jobs_done; }
uint32_t compute_exceptions_caught() { return g_ex_caught; }
void     compute_reset_stats()       { g_jobs_done = 0u; g_ex_caught = 0u; }

} // namespace compute
