/**
 * @file app_alpha.cpp
 * @brief Main App 1: uses single-copy libdsp in BOTH directions + 2 MB VRAM data.
 */

#include "dsp_iface.hpp"
#include "agy_rt.h"

namespace app {
IHostService::~IHostService() = default;              // Key fn -> _ZTV in app_alpha
const char* IHostService::log_tag() const { return "ALPHA"; }
} // namespace app

namespace dsp {
float Pipeline::app_bias() const { return 1.5f; }     // Split method implemented in app_alpha
} // namespace dsp

class AlphaFilter final : public dsp::IFilter {
public:
    explicit AlphaFilter(float s) : scale_(s) {}
    float process(float x) override {
        return x * scale_ * this->gain();             // Calls libdsp::IFilter::gain() (= 2.0f)
    }
private:
    float scale_;                                     // Physical SRAM stack (0 traps!)
};

int main(int, char**) {
    constexpr std::size_t kSamples = 4096u;           // 16 KB (scalable to 2 MB in VRAM!)
    auto* sig = static_cast<float*>(agy_vmalloc(kSamples * sizeof(float)));
    if (!sig) return 1;
    for (std::size_t i = 0; i < kSamples; ++i) sig[i] = 1.0f;

    AlphaFilter   flt(3.0f);
    dsp::Pipeline pipe;
    const float   avg = pipe.run(&flt, sig, kSamples); // 1.0 * 3.0 * 2.0 + 1.5 = 7.50

    app::IHostService* mon = dsp::create_dsp_monitor(1u);
    mon->on_batch(avg);
    dsp::destroy_dsp_monitor(mon);

    const uint32_t batches = dsp::dsp_batch_counter();
    printf("ALPHA batches=%lu avg=%.2f\n",
           static_cast<unsigned long>(batches), static_cast<double>(avg));
    agy_vfree(sig);

    const bool ok = (avg > 7.49f && avg < 7.51f && batches == 1u);
    return ok ? 0 : 2;
}
