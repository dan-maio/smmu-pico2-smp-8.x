#pragma once
/**
 * @file atomic_rt.hpp
 * @brief std::atomic for the modules: what the compiler does not do inline.
 *
 * Arm: 64 bits and larger. RISC-V: also every change of 8, 16 and 32 bits,
 * because the modules are built without the A extension. The names are those of
 * the compiler (__atomic_fetch_add_4, ...), here with "agy" in front.
 */
#include <cstddef>
#include <cstdint>

namespace agy {
/// Lock for 64 bits and larger. It may sleep: the variable can be in a page of
/// virtual memory that must be read from the card first.
void atomic_set_lock(void (*lock)(), void (*unlock)()) noexcept;
} // namespace agy

#define AGY_ATOMIC_FN(n, T)                                                 \
    T    agy__atomic_exchange_##n(volatile void*, T, int);                     \
    bool agy__atomic_compare_exchange_##n(volatile void*, void*, T, int, int); \
    T    agy__atomic_fetch_add_##n(volatile void*, T, int);                    \
    T    agy__atomic_fetch_sub_##n(volatile void*, T, int);                    \
    T    agy__atomic_fetch_and_##n(volatile void*, T, int);                    \
    T    agy__atomic_fetch_or_##n(volatile void*, T, int);                     \
    T    agy__atomic_fetch_xor_##n(volatile void*, T, int);

extern "C" {
AGY_ATOMIC_FN(8, uint64_t)
uint64_t agy__atomic_load_8(const volatile void*, int);
void     agy__atomic_store_8(volatile void*, uint64_t, int);
// Any other size (std::atomic<struct>).
void agy__atomic_load(size_t, const volatile void*, void*, int);
void agy__atomic_store(size_t, volatile void*, const void*, int);
void agy__atomic_exchange(size_t, volatile void*, const void*, void*, int);
bool agy__atomic_compare_exchange(size_t, volatile void*, void*, const void*, int, int);
bool agy__atomic_is_lock_free(size_t, const volatile void*);
#if !defined(__arm__)
AGY_ATOMIC_FN(1, uint8_t)
AGY_ATOMIC_FN(2, uint16_t)
AGY_ATOMIC_FN(4, uint32_t)
bool agy__atomic_test_and_set(volatile void*, int);
#endif
}

// The counters of std::shared_ptr (libcxx/include/agy_gthr.h). Every change goes
// through these two, so they are right in the PSRAM too.
extern "C" {
int  agy_count_add(volatile int* count, int by); ///< Gives the value before
bool agy_count_cas(volatile int* count, int* expected, int want);
}
/// The names that the C++ headers call: __gnu_cxx::__exchange_and_add, __atomic_add.
#define AGY_COUNT_SYMS(X)                                                      \
    X("_ZN9__gnu_cxx18__exchange_and_addEPVii", agy_count_add)                 \
    X("_ZN9__gnu_cxx12__atomic_addEPVii",       agy_count_add)                 \
    X("agy_count_add",                          agy_count_add)                 \
    X("agy_count_cas",                          agy_count_cas)

// The list for the firmware's table; libcxx/mk_libcxx.py reads it too.
#if defined(__riscv)
#define AGY_ATOMIC_ISA_SYMS(X)                                                 \
    X(__atomic_exchange_1) X(__atomic_compare_exchange_1)                      \
    X(__atomic_fetch_add_1) X(__atomic_fetch_sub_1) X(__atomic_fetch_and_1)    \
    X(__atomic_fetch_or_1) X(__atomic_fetch_xor_1)                             \
    X(__atomic_exchange_2) X(__atomic_compare_exchange_2)                      \
    X(__atomic_fetch_add_2) X(__atomic_fetch_sub_2) X(__atomic_fetch_and_2)    \
    X(__atomic_fetch_or_2) X(__atomic_fetch_xor_2)                             \
    X(__atomic_exchange_4) X(__atomic_compare_exchange_4)                      \
    X(__atomic_fetch_add_4) X(__atomic_fetch_sub_4) X(__atomic_fetch_and_4)    \
    X(__atomic_fetch_or_4) X(__atomic_fetch_xor_4) X(__atomic_test_and_set)
#else
#define AGY_ATOMIC_ISA_SYMS(X)
#endif
#define AGY_ATOMIC_SYMS(X)                                                     \
    X(__atomic_load_8) X(__atomic_store_8)                                     \
    X(__atomic_exchange_8) X(__atomic_compare_exchange_8)                      \
    X(__atomic_fetch_add_8) X(__atomic_fetch_sub_8) X(__atomic_fetch_and_8)    \
    X(__atomic_fetch_or_8) X(__atomic_fetch_xor_8)                             \
    X(__atomic_load) X(__atomic_store) X(__atomic_exchange)                    \
    X(__atomic_compare_exchange) X(__atomic_is_lock_free)                      \
    AGY_ATOMIC_ISA_SYMS(X)
