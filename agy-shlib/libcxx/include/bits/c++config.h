// In front of the compiler's own file, which every standard header reads first:
// agy has threads, so <thread>, <mutex>, <shared_mutex> and <condition_variable>
// are not empty. agy_gthr.h has the functions that they call.
#ifndef AGY_CXXCONFIG_H
#define AGY_CXXCONFIG_H
#pragma GCC system_header
#include_next <bits/c++config.h>
#define _GLIBCXX_HAS_GTHREADS 1
#define _GLIBCXX_USE_SCHED_YIELD 1
// The timed mutexes are made from a mutex and a condition variable.
#undef _GTHREAD_USE_MUTEX_TIMEDLOCK
#endif
