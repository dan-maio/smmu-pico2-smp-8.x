#pragma once
/**
 * @file wait_list.hpp
 * @brief The list of threads that wait for a change of a variable: under
 *        std::atomic::wait, std::counting_semaphore, std::latch and std::barrier.
 *
 * One list for all modules, so that a library can wake a thread that waits in the
 * app. It only uses the address as a key and never reads the variable: that one may
 * be gone already when agy_wake is called, and it can be in any memory.
 *
 * To wait:  key = agy_wait_begin(p); look at the variable again;
 *           then agy_wait_sleep(p, key, ms) or agy_wait_cancel(p).
 * To wake:  change the variable; agy_wake(p).
 */
#include <cstdint>

namespace agy {
/// Once at the start, after the memory and before the first app. false: no memory.
bool wait_list_init() noexcept;
}

extern "C" {
uint32_t agy_wait_begin(const void* p);
void     agy_wait_cancel(const void* p);
/// Sleep until agy_wake(p), at most @p ms (0: no limit). It may also end for nothing.
void     agy_wait_sleep(const void* p, uint32_t key, uint32_t ms);
/// Wake all that wait for @p p. Cheap if nobody does.
void     agy_wake(const void* p);
}
