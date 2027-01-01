/**
 * @file app_gamma.cpp
 * @brief Main App 3: partial-subset app sharing the EXACT SAME single copy of libdsp!
 *
 * Implements ONLY dsp::IFilter + dsp::Pipeline::app_bias(), and intentionally
 * does NOT define app::IHostService. Proves agy::reloc safely binds unused
 * libdsp veneers to __agy_unresolved_trap without blocking app_gamma from loading.
 */

#include "dsp_iface.hpp"
#include "agy_rt.h"

namespace dsp {
float Pipeline::app_bias() const { return 10.0f; }
} // namespace dsp

class GammaFilter final : public dsp::IFilter {
public:
    float process(float x) override { return x * this->gain(); } // 1.0 * 2.0 = 2.0
};

int main(int, char**) {
    constexpr std::size_t kSamples = 1024u;
    auto* sig = static_cast<float*>(agy_vmalloc(kSamples * sizeof(float)));
    if (!sig) return 1;
    for (std::size_t i = 0; i < kSamples; ++i) sig[i] = 1.0f;

    GammaFilter   flt;
    dsp::Pipeline pipe;
    const float   avg = pipe.run(&flt, sig, kSamples); // 1.0 * 2.0 + 10.0 = 12.00

    printf("GAMMA batches=%lu avg=%.2f\n",
           static_cast<unsigned long>(dsp::dsp_batch_counter()),
           static_cast<double>(avg));
    agy_vfree(sig);

    const bool ok = (avg > 11.99f && avg < 12.01f && dsp::dsp_batch_counter() == 1u);
    return ok ? 0 : 2;
}
