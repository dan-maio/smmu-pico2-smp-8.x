#include "work_iface.hpp"

namespace work {
static uint32_t s_calls = 0;              // every app gets its own copy

Job::~Job() = default;                    // here, not in the header
TooBig::TooBig(int32_t v) noexcept : value_(v) {}
TooBig::~TooBig() noexcept = default;
const char* TooBig::what() const noexcept { return "too big"; }

int32_t run_all(Job& job, const int32_t* in, uint32_t n) {
    ++s_calls;
    int32_t sum = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const int32_t y = job.compute(in[i]);      // library -> app, virtual
        if (y > app_limit()) throw TooBig(y);      // library -> app, function
        sum += y;
    }
    return sum;
}
uint32_t calls() { return s_calls; }
}
