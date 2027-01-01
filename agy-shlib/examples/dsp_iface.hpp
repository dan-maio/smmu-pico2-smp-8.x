#pragma once
/**
 * @file dsp_iface.hpp
 * @brief Shared C++20 reciprocal virtual interfaces between single-copy libdsp
 *        and multiple independent main apps (app_alpha, app_beta, app_gamma).
 */

#include <cstddef>
#include <cstdint>

// ── Direction 1: App-owned virtual base class (subclassed by libdsp!) ──
namespace app {
class IHostService {
public:
    virtual ~IHostService();                  ///< Key function: defined in APP
    virtual const char* log_tag() const;      ///< Default impl: defined in APP
    virtual void on_batch(float avg) = 0;     ///< Overridden by LIB (DspMonitor)
};
} // namespace app

// ── Direction 2: Lib-owned virtual classes (subclassed & extended by App!) ──
namespace dsp {
class IFilter {
public:
    virtual ~IFilter();                       ///< Key function: defined in LIB
    virtual float gain() const;               ///< Default impl: defined in LIB
    virtual float process(float x) = 0;       ///< Overridden by APP
};

class Pipeline {
public:
    virtual ~Pipeline();                      ///< Key function: defined in LIB
    virtual float app_bias() const;           ///< SPLIT METHOD: declared here, DEFINED IN APP!
    float run(IFilter* filter, float* vram_buf, std::size_t count);
};

// Factory exported by libdsp: returns a lib-implemented subclass of app::IHostService!
app::IHostService* create_dsp_monitor(uint32_t channel);
void               destroy_dsp_monitor(app::IHostService* mon);
uint32_t           dsp_batch_counter();       ///< Reads libdsp's per-app CoW global
float              dsp_last_avg();            ///< Reads libdsp's per-app CoW global
} // namespace dsp
