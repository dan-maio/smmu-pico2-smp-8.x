// In front of the compiler's own file. weak_ptr::lock() changes the counter with
// one inline compare-and-exchange; here it becomes a call of the firmware, as all
// other changes of the counter (agy_gthr.h says why).
#ifndef AGY_SHARED_PTR_BASE_H
#define AGY_SHARED_PTR_BASE_H
#pragma GCC system_header
// What the file includes comes first, so that only the file itself is changed.
#include <typeinfo>
#include <bits/allocated_ptr.h>
#include <bits/allocator.h>
#include <bits/exception_defines.h>
#include <bits/functional_hash.h>
#include <bits/refwrap.h>
#include <bits/stl_function.h>
#include <bits/unique_ptr.h>
#include <ext/aligned_buffer.h>
#include <ext/atomicity.h>
#include <ext/concurrence.h>
#if __cplusplus >= 202002L
#include <compare>
#include <bits/align.h>
#include <bits/stl_uninitialized.h>
#endif
#pragma push_macro("__atomic_compare_exchange_n")
#define __atomic_compare_exchange_n(count, expected, want, weak, yes, no) agy_count_cas(count, expected, want)
#include_next <bits/shared_ptr_base.h>
#pragma pop_macro("__atomic_compare_exchange_n")
#endif
