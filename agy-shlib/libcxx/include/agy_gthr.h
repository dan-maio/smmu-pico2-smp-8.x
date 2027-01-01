#pragma once
/**
 * @file agy_gthr.h
 * @brief The threads of agy, as the standard C++ headers want to have them.
 *
 * The compiler was built without threads: its std::shared_ptr counts with a plain
 * ++, and its <thread> and <mutex> are empty. With this folder in front of the
 * compiler's headers (-isystem agy-shlib/libcxx/include) std::thread, std::mutex
 * and the others use the functions below, and std::shared_ptr counts rightly for
 * threads on both cores, wherever the counter is, also in the PSRAM.
 *
 * All modules that hand such an object to each other must be built with it.
 */
#pragma GCC system_header
#include <bits/c++config.h>
#include <stdint.h>
#include <time.h>

extern "C" {
void* agy_mutex_create(const char* name);
void  agy_mutex_destroy(void* mtx);
int   agy_mutex_lock(void* mtx);
int   agy_mutex_try_lock(void* mtx);
int   agy_mutex_unlock(void* mtx);
void* agy_mutex_create_recursive(const char* name);
void* agy_cond_create(const char* name);
void  agy_cond_destroy(void* cv);
int   agy_cond_wait(void* cv, void* mtx);
int   agy_cond_timed_wait(void* cv, void* mtx, uint32_t ms); ///< 0, or not 0 after @p ms
int   agy_cond_signal(void* cv);
int   agy_cond_broadcast(void* cv);
void* agy_thread_self(void);          ///< What agy_thread_create gave for the running thread
int   agy_thread_join(void* th, void** out_ret);
int   agy_thread_detach(void* th);
void  agy_thread_yield(void);
uint64_t agy_time_us(void);
int   __cxa_guard_acquire(uint64_t*); ///< Uses the first 2 bytes only
void  __cxa_guard_release(uint64_t*);
void  __cxa_guard_abort(uint64_t*);
/// The threads that wait for a change of a variable (core/wait_list.hpp).
uint32_t agy_wait_begin(const void* p);
void  agy_wait_cancel(const void* p);
void  agy_wait_sleep(const void* p, uint32_t key, uint32_t ms);
void  agy_wake(const void* p);
/// *count += by; gives the value before. In the firmware.
int   agy_count_add(volatile int* count, int by);
/// If *count is *expected, make it want; else *expected = *count. In the firmware.
bool  agy_count_cas(volatile int* count, int* expected, int want);
}

#define __GTHREADS 1

// Count with atomic operations, not with a mutex in each object ...
#ifndef _GLIBCXX_HAVE_ATOMIC_LOCK_POLICY
#define _GLIBCXX_HAVE_ATOMIC_LOCK_POLICY 1
#endif
// ... and not with the processor's instructions inline: they fail in the PSRAM.
// Then the headers call __gnu_cxx::__exchange_and_add and __atomic_add, which
// the firmware gives (core/atomic_rt.cpp).
#undef _GLIBCXX_ATOMIC_BUILTINS

// Each object holds a handle. The kernel's part is in the SRAM, so the object itself
// can be anywhere, also in the PSRAM and in virtual memory.
typedef struct { void* h; } __gthread_mutex_t;
typedef __gthread_mutex_t   __gthread_recursive_mutex_t;
typedef struct { void* h; } __gthread_cond_t;
typedef void*               __gthread_t;
typedef int                 __gthread_once_t;
typedef void*               __gthread_key_t;
typedef struct { time_t tv_sec; long tv_nsec; } __gthread_time_t;

#define __GTHREAD_MUTEX_INIT_FUNCTION           __gthread_mutex_init_function
#define __GTHREAD_RECURSIVE_MUTEX_INIT_FUNCTION __gthread_recursive_mutex_init_function
#define __GTHREAD_COND_INIT_FUNCTION            __gthread_cond_init_function
#define __GTHREAD_ONCE_INIT                     0

static inline int         __gthread_active_p(void) { return 1; }
static inline __gthread_t __gthread_self(void) { return agy_thread_self(); }
static inline int         __gthread_equal(__gthread_t a, __gthread_t b) { return a == b; }
static inline int         __gthread_yield(void) { agy_thread_yield(); return 0; }
static inline int         __gthread_join(__gthread_t t, void** ret) { return agy_thread_join(t, ret); }
static inline int         __gthread_detach(__gthread_t t) { return agy_thread_detach(t); }

// No handle: there was no memory for it. lock() then throws std::system_error (12, ENOMEM).
static inline void __gthread_mutex_init_function(__gthread_mutex_t* m) { m->h = agy_mutex_create("std"); }
static inline int  __gthread_mutex_destroy(__gthread_mutex_t* m) { agy_mutex_destroy(m->h); m->h = nullptr; return 0; }
static inline int  __gthread_mutex_lock(__gthread_mutex_t* m) { return m->h ? agy_mutex_lock(m->h) : 12; }
static inline int  __gthread_mutex_trylock(__gthread_mutex_t* m) { return agy_mutex_try_lock(m->h); }
static inline int  __gthread_mutex_unlock(__gthread_mutex_t* m) { return agy_mutex_unlock(m->h); }

static inline void __gthread_recursive_mutex_init_function(__gthread_recursive_mutex_t* m) { m->h = agy_mutex_create_recursive("std"); }
static inline int  __gthread_recursive_mutex_destroy(__gthread_recursive_mutex_t* m) { return __gthread_mutex_destroy(m); }
static inline int  __gthread_recursive_mutex_lock(__gthread_recursive_mutex_t* m) { return __gthread_mutex_lock(m); }
static inline int  __gthread_recursive_mutex_trylock(__gthread_recursive_mutex_t* m) { return __gthread_mutex_trylock(m); }
static inline int  __gthread_recursive_mutex_unlock(__gthread_recursive_mutex_t* m) { return __gthread_mutex_unlock(m); }

static inline void __gthread_cond_init_function(__gthread_cond_t* c) { c->h = agy_cond_create("std"); }
static inline int  __gthread_cond_destroy(__gthread_cond_t* c) { agy_cond_destroy(c->h); c->h = nullptr; return 0; }
static inline int  __gthread_cond_signal(__gthread_cond_t* c) { return agy_cond_signal(c->h); }
static inline int  __gthread_cond_broadcast(__gthread_cond_t* c) { return agy_cond_broadcast(c->h); }
static inline int  __gthread_cond_wait(__gthread_cond_t* c, __gthread_mutex_t* m) { return agy_cond_wait(c->h, m->h); }
/// Until @p t of std::chrono::system_clock. It may end earlier: the headers look at the clock.
static inline int __gthread_cond_timedwait(__gthread_cond_t* c, __gthread_mutex_t* m, const __gthread_time_t* t) {
    const int64_t left = int64_t(t->tv_sec) * 1000000 + (t->tv_nsec + 999) / 1000 - int64_t(agy_time_us());
    if (left <= 0) return 1;
    return agy_cond_timed_wait(c->h, m->h, left < 3600000000ll ? uint32_t((left + 999) / 1000) : 3600000u);
}

// A value for each thread: in libcxx.lib (libcxx/tls.cpp).
extern "C" {
int   __gthread_key_create(__gthread_key_t* key, void (*end)(void*));
void* __gthread_getspecific(__gthread_key_t key);
int   __gthread_setspecific(__gthread_key_t key, const void* value);
}

/// true: this thread does the work, and then calls __agy_once_end.
static inline bool __agy_once_begin(__gthread_once_t* once) {
    if (__atomic_load_n(reinterpret_cast<unsigned char*>(once), __ATOMIC_ACQUIRE)) return false;
    return __cxa_guard_acquire(reinterpret_cast<uint64_t*>(once)) != 0;
}
static inline void __agy_once_end(__gthread_once_t* once, bool done) {
    if (done) __cxa_guard_release(reinterpret_cast<uint64_t*>(once));
    else      __cxa_guard_abort(reinterpret_cast<uint64_t*>(once));
}
static inline int __gthread_once(__gthread_once_t* once, void (*fn)(void)) {
    if (__agy_once_begin(once)) { fn(); __agy_once_end(once, true); }
    return 0;
}
