/**
 * @file libdsp.cpp
 * @brief Single-copy shared library (libdsp-arm.lib / libdsp-riscv.lib / libdsp.so).
 *
 * Loaded ONE time in ONE Flash XIP place and shared by many apps:
 *  - Exports virtual base classes dsp::IFilter and dsp::Pipeline
 *  - Leaves dsp::Pipeline::app_bias() undefined (implemented per-App -> SRAM Veneer #0)
 *  - Subclasses App's virtual base class app::IHostService as DspMonitor
 *    (imports IHostService::C2/D2/log_tag -> SRAM Veneers #1..#3)
 *  - Stores library-wide counters in fixed-VA CoW globals (0x61B01000+),
 *    while DspMonitor object fields live in physical SRAM (0 Soft-TLB traps!)
 */

#include "dsp_iface.hpp"
#include "agy_rt.h"

namespace dsp {

// Library-wide writable globals -> relocated ONCE to fixed VA 0x61B01000 (CoW per ASID!)
static uint32_t g_batches_done = 0u;
static float    g_last_avg     = 0.0f;

IFilter::~IFilter() = default;                // Key fn -> emits _ZTVN3dsp7IFilterE in libdsp
float IFilter::gain() const { return 2.0f; }

Pipeline::~Pipeline() = default;              // Key fn -> emits _ZTVN3dsp8PipelineE in libdsp
// Pipeline::app_bias() is intentionally NOT defined here -> resolved via Adaptive SRAM Veneer!

float Pipeline::run(IFilter* filter, float* vram_buf, std::size_t count) {
    const float bias = this->app_bias();      // Calls active APP via SRAM Veneer!
    double acc = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        // vram_buf resides in tlb-smmu extended VRAM; filter->process() dispatches
        // directly via vptr into active APP's Flash XIP (0 Soft-TLB traps!).
        const float y = filter->process(vram_buf[i]) + bias;
        vram_buf[i]   = y;
        acc          += static_cast<double>(y);
    }
    ++g_batches_done;
    g_last_avg = count ? static_cast<float>(acc / static_cast<double>(count)) : 0.0f;
    return g_last_avg;
}

// ── Reciprocal: Lib subclasses APP's virtual base class app::IHostService! ──
class DspMonitor final : public app::IHostService {
public:
    explicit DspMonitor(uint32_t ch) : channel_(ch), seen_(0u) {}
    ~DspMonitor() override = default;

    void on_batch(float avg) override {
        ++seen_;
        // Calls APP's inherited virtual method log_tag() via SRAM Veneer!
        printf("[%s] DspMonitor(ch=%lu, #%lu) avg=%.2f\n",
               this->log_tag(),
               static_cast<unsigned long>(channel_),
               static_cast<unsigned long>(seen_),
               static_cast<double>(avg));
    }

private:
    uint32_t channel_; // Lives in physical SRAM heap (0 Soft-TLB traps!)
    uint32_t seen_;
};

app::IHostService* create_dsp_monitor(uint32_t ch) { return new DspMonitor(ch); }
void destroy_dsp_monitor(app::IHostService* m)     { delete m; }
uint32_t dsp_batch_counter()                       { return g_batches_done; }
float    dsp_last_avg()                            { return g_last_avg; }

} // namespace dsp
