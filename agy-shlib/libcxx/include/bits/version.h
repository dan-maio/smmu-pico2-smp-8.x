// In front of the compiler's own file (read many times: no guard). It sees threads
// and switches on more than agy has; here that goes off again.
#pragma GCC system_header
#include <bits/c++config.h>
#include_next <bits/version.h>
// std::pmr as before: without synchronized_pool_resource.
#ifdef __glibcxx_memory_resource
#undef __glibcxx_memory_resource
#define __glibcxx_memory_resource 1L
#endif
#ifdef __cpp_lib_memory_resource
#undef __cpp_lib_memory_resource
#define __cpp_lib_memory_resource 1L
#endif
