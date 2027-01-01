// In front of the compiler's own file (read many times: no guard). It sees threads
// and switches on more than agy has; here that goes off again.
#pragma GCC system_header
#include <bits/c++config.h>
#include_next <bits/version.h>
// std::atomic::wait and all that is made with it: each module would get a list of
// waiting threads of its own, and a wake-up from another module would be lost.
#undef __glibcxx_atomic_wait
#undef __cpp_lib_atomic_wait
#undef __glibcxx_semaphore
#undef __cpp_lib_semaphore
#undef __glibcxx_latch
#undef __cpp_lib_latch
#undef __glibcxx_barrier
#undef __cpp_lib_barrier
#undef __glibcxx_jthread
#undef __cpp_lib_jthread
// std::pmr as before: without synchronized_pool_resource.
#ifdef __glibcxx_memory_resource
#undef __glibcxx_memory_resource
#define __glibcxx_memory_resource 1L
#endif
#ifdef __cpp_lib_memory_resource
#undef __cpp_lib_memory_resource
#define __cpp_lib_memory_resource 1L
#endif
