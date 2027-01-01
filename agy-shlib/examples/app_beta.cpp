/**
 * @file app_beta.cpp
 * @brief Main App 2: shares the EXACT SAME single Flash copy of libdsp as app_alpha,
 *        providing its own distinct IHostService, Pipeline::app_bias(), and BetaFilter!
 */

#include "dsp_iface.hpp"
#include "agy_rt.h"

namespace app {
IHostService::~IHostService() = default;              // Key fn -> _ZTV in app_beta
const char* IHostService::log_tag() const { return "BETA"; }
} // namespace app

namespace dsp {
float Pipeline::app_bias() const { return -2.0f; }    // Distinct split method in app_beta
} // namespace dsp

class BetaFilter final : public dsp::IFilter {
public:
    explicit BetaFilter(float s) : scale_(s) {}
    float process(float x) override {
        return x * scale_ * this->gain();             // Calls SAME libdsp::IFilter::gain()
    }
private:
    float scale_;
};

int main(int, char**) {
    constexpr std::size_t kSamples = 4096u;
    auto* sig = static_cast<float*>(agy_vmalloc(kSamples * sizeof(float)));
    if (!sig) return 1;
    for (std::size_t i = 0; i < kSamples; ++i) sig[i] = 1.0f;

    BetaFilter    flt(0.5f);
    dsp::Pipeline pipe;
    const float   avg = pipe.run(&flt, sig, kSamples); // 1.0 * 0.5 * 2.0 - 2.0 = -1.00

    app::IHostService* mon = dsp::create_dsp_monitor(2u);
    mon->on_batch(avg);
    dsp::destroy_dsp_monitor(mon);

    const uint32_t batches = dsp::dsp_batch_counter();
    printf("BETA batches=%lu avg=%.2f\n",
           static_cast<unsigned long>(batches), static_cast<double>(avg));
    agy_vfree(sig);

    const bool ok = (avg < -0.99f && avg > -1.01f && batches == 1u);
    return ok ? 0 : 2;
}
