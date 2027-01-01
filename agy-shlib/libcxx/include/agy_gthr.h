#pragma once
/**
 * @file agy_gthr.h
 * @brief Tells the standard C++ headers that agy has threads.
 *
 * The compiler was built without threads: its std::shared_ptr counts with a
 * plain ++. With this folder in front of the compiler's headers (-isystem
 * agy-shlib/libcxx/include) it counts with the functions below, which are right
 * for threads on both cores, wherever the counter is, also in the PSRAM.
 *
 * All modules that hand a std::shared_ptr to each other must be built with it.
 */
#pragma GCC system_header
#include <bits/c++config.h>

extern "C" {
void* agy_mutex_create(const char* name);
void  agy_mutex_destroy(void* mtx);
int   agy_mutex_lock(void* mtx);
int   agy_mutex_try_lock(void* mtx);
int   agy_mutex_unlock(void* mtx);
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

typedef struct { void* h; } __gthread_mutex_t;
typedef __gthread_mutex_t   __gthread_recursive_mutex_t;
typedef int                 __gthread_once_t; // Only named, in <locale>

#define __GTHREAD_MUTEX_INIT_FUNCTION           __gthread_mutex_init_function
#define __GTHREAD_RECURSIVE_MUTEX_INIT_FUNCTION __gthread_recursive_mutex_init_function

static inline int  __gthread_active_p(void) { return 1; }
static inline void __gthread_mutex_init_function(__gthread_mutex_t* m) { m->h = agy_mutex_create("std"); }
static inline int  __gthread_mutex_destroy(__gthread_mutex_t* m) { agy_mutex_destroy(m->h); m->h = nullptr; return 0; }
static inline int  __gthread_mutex_lock(__gthread_mutex_t* m) { return agy_mutex_lock(m->h); }
static inline int  __gthread_mutex_trylock(__gthread_mutex_t* m) { return agy_mutex_try_lock(m->h); }
static inline int  __gthread_mutex_unlock(__gthread_mutex_t* m) { return agy_mutex_unlock(m->h); }

// Nothing that libcxx gives needs these; a module that does stops when it is built.
#define AGY_NO_RECURSIVE __attribute__((error("agy has no recursive mutex for the C++ headers")))
AGY_NO_RECURSIVE void __gthread_recursive_mutex_init_function(__gthread_recursive_mutex_t*);
AGY_NO_RECURSIVE int  __gthread_recursive_mutex_destroy(__gthread_recursive_mutex_t*);
AGY_NO_RECURSIVE int  __gthread_recursive_mutex_lock(__gthread_recursive_mutex_t*);
AGY_NO_RECURSIVE int  __gthread_recursive_mutex_trylock(__gthread_recursive_mutex_t*);
AGY_NO_RECURSIVE int  __gthread_recursive_mutex_unlock(__gthread_recursive_mutex_t*);
#undef AGY_NO_RECURSIVE
