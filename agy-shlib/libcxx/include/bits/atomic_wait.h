// Instead of the compiler's own file. There, each module has its own list of waiting
// threads; here it is the one of the firmware (core/wait_list.cpp), for all modules.
#ifndef _GLIBCXX_ATOMIC_WAIT_H
#define _GLIBCXX_ATOMIC_WAIT_H 1
#pragma GCC system_header
#include <bits/version.h>
#if __glibcxx_atomic_wait
#include <cstdint>
#include <bits/functional_hash.h>
#include <bits/gthr.h>
#include <ext/numeric_traits.h>

namespace std {
namespace __detail {
using __platform_wait_t = unsigned long; // Also the type of std::atomic_signed_lock_free
inline constexpr size_t __platform_wait_alignment = __alignof__(__platform_wait_t);

inline void __thread_yield() noexcept { __gthread_yield(); }
inline void __thread_relax() noexcept { __gthread_yield(); }

/// Wait until @p pred is true. @p left gives the milliseconds to go: 0 = no time left.
template <typename Pred, typename Left>
bool __agy_wait_until(const void* p, Pred& pred, Left left) noexcept {
    for (;;) {
        if (pred()) return true;
        const uint32_t ms = left();
        if (!ms) return false;
        const uint32_t key = agy_wait_begin(p);
        if (pred()) {
            agy_wait_cancel(p);
            return true;
        }
        agy_wait_sleep(p, key, ms);
    }
}
template <typename Pred>
void __agy_wait(const void* p, Pred& pred) noexcept {
    while (!pred()) {
        const uint32_t key = agy_wait_begin(p);
        if (pred()) {
            agy_wait_cancel(p);
            return;
        }
        agy_wait_sleep(p, key, 0);
    }
}
}

template <typename T, typename Value>
void __atomic_wait_address_v(const T* p, T old, Value value) noexcept {
    auto changed = [&] {
        const T now = value();
        return __builtin_memcmp(&old, &now, sizeof(T)) != 0;
    };
    __detail::__agy_wait(p, changed);
}
template <typename T, typename Pred>
void __atomic_wait_address(const T* p, Pred pred) noexcept { __detail::__agy_wait(p, pred); }
template <typename T>
void __atomic_notify_address(const T* p, bool) noexcept { agy_wake(p); }
}
#endif
#endif
