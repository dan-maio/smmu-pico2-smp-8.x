#pragma once
/**
 * @file timed_wait.hpp
 * @brief A wait for an event that, without the event, lasts at least the time asked for.
 *
 * The kernel counts whole ticks, and the present one has partly passed: a wait of 2
 * ticks ends after 1 to 2 ms. The C++ headers then look at the microsecond clock and
 * say "no timeout". So wait one tick more. If core 0 was late to count a tick, a few
 * microseconds can still be missing: those pass here.
 */
#include <cerrno>
#include <cstdint>

namespace agy {
/// @p wait_ticks waits for a number of ticks of 1 ms; it gives ETIMEDOUT if nothing came.
template <typename Now, typename Wait>
int wait_at_least_ms(uint32_t ms, Now now_us, Wait wait_ticks) noexcept {
    const uint64_t end = now_us() + uint64_t(ms) * 1000u;
    const int      rc  = wait_ticks(ms + 1u);
    while (rc == ETIMEDOUT && now_us() < end) {}
    return rc;
}
}
