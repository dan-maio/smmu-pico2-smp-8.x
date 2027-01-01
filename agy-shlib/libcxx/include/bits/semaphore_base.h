// Instead of the compiler's own file: the semaphore under <semaphore>. It counts with
// the firmware (agy_gthr.h says why), so it can be anywhere, also in the PSRAM.
#ifndef _GLIBCXX_SEMAPHORE_BASE_H
#define _GLIBCXX_SEMAPHORE_BASE_H 1
#pragma GCC system_header
#include <bits/atomic_base.h>
#include <bits/chrono.h>
#if __glibcxx_atomic_wait
namespace std {
struct __agy_semaphore {
    static constexpr ptrdiff_t _S_max = __INT_MAX__;

    explicit __agy_semaphore(ptrdiff_t n) noexcept : _M_count(static_cast<int>(n)) {
        __glibcxx_assert(n >= 0 && n <= _S_max);
    }
    __agy_semaphore(const __agy_semaphore&) = delete;
    __agy_semaphore& operator=(const __agy_semaphore&) = delete;

    bool _M_try_acquire() noexcept {
        int n = __atomic_load_n(&_M_count, __ATOMIC_ACQUIRE);
        while (n > 0)
            if (agy_count_cas(&_M_count, &n, n - 1)) return true;
        return false;
    }
    void _M_acquire() noexcept {
        auto take = [this] { return _M_try_acquire(); };
        __detail::__agy_wait(&_M_count, take);
    }
    template <typename Clock, typename Dur>
    bool _M_try_acquire_until(const chrono::time_point<Clock, Dur>& end) noexcept {
        auto take = [this] { return _M_try_acquire(); };
        return __detail::__agy_wait_until(&_M_count, take, [&]() -> uint32_t {
            const auto now = Clock::now();
            if (now >= end) return 0;
            const auto ms = chrono::ceil<chrono::milliseconds>(end - now).count();
            return ms < 3600000 ? static_cast<uint32_t>(ms) : 3600000u;
        });
    }
    template <typename Rep, typename Period>
    bool _M_try_acquire_for(const chrono::duration<Rep, Period>& time) noexcept {
        return _M_try_acquire_until(chrono::steady_clock::now() + chrono::ceil<chrono::steady_clock::duration>(time));
    }
    /// The other thread may destroy the semaphore as soon as it is counted: then only the address is used.
    void _M_release(ptrdiff_t n) noexcept {
        (void)agy_count_add(&_M_count, static_cast<int>(n));
        agy_wake(&_M_count);
    }

private:
    int _M_count;
};
using __semaphore_impl = __agy_semaphore;
}
#endif
#endif
