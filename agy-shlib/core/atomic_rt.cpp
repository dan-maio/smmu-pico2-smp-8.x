#include "atomic_rt.hpp"

#include <cstring>

#if defined(AGY_HW_BUILD)
extern "C" {
#include <tlb_smmu/port.h>
#include <tlb_smmu/tlb_smmu.h>
}
#endif

namespace {

void (*s_lock)()   = nullptr;
void (*s_unlock)() = nullptr;

struct guard {
    guard() noexcept { if (s_lock) s_lock(); }
    ~guard() noexcept { if (s_unlock) s_unlock(); }
};

// 64 bits: the compiler sends every access here, loads and stores too.
template <class F>
uint64_t rmw8(volatile void* p, F f) noexcept {
    guard g;
    auto*          v   = static_cast<volatile uint64_t*>(p);
    const uint64_t old = *v;
    *v = f(old);
    return old;
}

#if !defined(__arm__)
// Up to 32 bits an app loads and stores inline, without any lock. Only the
// processor's own atomic instructions are right beside that, so they are used
// here (this file is built with the A extension).
// PSRAM has none: there a change is made under the lock that the emulation of
// amo instructions takes too. That protects it from other changes, but not from
// a store() of the other core (cpp-agy.md, 5.6).
#if defined(AGY_HW_BUILD) && defined(__riscv)
// Virtual memory (the variables of libraries). lr.w ends in a trap, which takes
// the reservation away, so that sc.w would fail for ever, without a trap. The
// calls of tlb_smmu do the same work. Interrupts off: no other thread of this
// core comes between them.
template <class T>
bool cas_vram(uintptr_t a, T& expected, T want) noexcept {
    const uint32_t word  = a & ~3u;
    const uint32_t shift = (a & 3u) * 8u;
    const uint32_t mask  = static_cast<uint32_t>(static_cast<T>(~T{0})) << shift;
    for (;;) {
        uint32_t m;
        __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(m) :: "memory");
        const unsigned cpu = tlb_port_cpu_id();
        uint32_t       v = 0u, failed = 1u;
        bool           same = false;
        const bool     ok = tlb_space_lr(nullptr, cpu, word, &v) == TLB_OK;
        const T        old = static_cast<T>((v & mask) >> shift);
        if (ok) {
            same = old == expected;
            if (same) (void)tlb_space_sc(nullptr, cpu, word, (v & ~mask) | (static_cast<uint32_t>(want) << shift), &failed);
        }
        if (m & 8u) __asm__ volatile("csrsi mstatus, 8" ::: "memory");
        if (!ok) {
            (void)*reinterpret_cast<volatile T*>(a); // not its memory: the usual fault report
            return false;
        }
        if (!same) { expected = old; return false; }
        if (!failed) return true;
    }
}
#endif

template <class T>
bool cas(volatile void* p, T& expected, T want) noexcept {
    auto* v = static_cast<volatile T*>(p);
#if defined(AGY_HW_BUILD) && defined(__riscv)
    const auto a = reinterpret_cast<uintptr_t>(p);
    if (a - 0x60000000u < 0x10000000u) return cas_vram(a, expected, want);
    if (a - 0x11000000u < 0x01000000u) {
        const uint32_t s   = tlb_port_lock();
        const T        old = *v;
        const bool     ok  = old == expected;
        if (ok) *v = want;
        tlb_port_unlock(s);
        expected = old;
        return ok;
    }
#endif
    return __atomic_compare_exchange_n(v, &expected, want, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

template <class T, class F>
T rmw(volatile void* p, F f) noexcept {
    T old = __atomic_load_n(static_cast<volatile T*>(p), __ATOMIC_RELAXED);
    while (!cas<T>(p, old, static_cast<T>(f(old)))) {}
    return old;
}
#endif

#if defined(AGY_HW_BUILD) && defined(__arm__)
// The processor's instructions do not work between the cores in the PSRAM.
template <class F>
bool in_psram(volatile int* p, F change) noexcept {
    if (reinterpret_cast<uintptr_t>(p) - 0x11000000u >= 0x01000000u) return false;
    const uint32_t s = tlb_port_lock();
    change();
    tlb_port_unlock(s);
    return true;
}
#endif

} // namespace

void agy::atomic_set_lock(void (*lock)(), void (*unlock)()) noexcept {
    s_lock   = lock;
    s_unlock = unlock;
}

#define AGY_ATOMIC_OPS(n, T, RMW)                                              \
    T agy__atomic_exchange_##n(volatile void* p, T v, int) { return RMW(p, [v](T) { return v; }); }        \
    T agy__atomic_fetch_add_##n(volatile void* p, T v, int) { return RMW(p, [v](T o) { return o + v; }); } \
    T agy__atomic_fetch_sub_##n(volatile void* p, T v, int) { return RMW(p, [v](T o) { return o - v; }); } \
    T agy__atomic_fetch_and_##n(volatile void* p, T v, int) { return RMW(p, [v](T o) { return o & v; }); } \
    T agy__atomic_fetch_or_##n(volatile void* p, T v, int) { return RMW(p, [v](T o) { return o | v; }); }  \
    T agy__atomic_fetch_xor_##n(volatile void* p, T v, int) { return RMW(p, [v](T o) { return o ^ v; }); }

extern "C" {

AGY_ATOMIC_OPS(8, uint64_t, rmw8)

uint64_t agy__atomic_load_8(const volatile void* p, int) {
    guard g;
    return *static_cast<const volatile uint64_t*>(p);
}
void agy__atomic_store_8(volatile void* p, uint64_t v, int) {
    guard g;
    *static_cast<volatile uint64_t*>(p) = v;
}
bool agy__atomic_compare_exchange_8(volatile void* p, void* expected, uint64_t want, int, int) {
    return agy__atomic_compare_exchange(8u, p, expected, &want, 0, 0);
}

void agy__atomic_load(size_t n, const volatile void* p, void* out, int) {
    guard g;
    std::memcpy(out, const_cast<const void*>(p), n);
}
void agy__atomic_store(size_t n, volatile void* p, const void* v, int) {
    guard g;
    std::memcpy(const_cast<void*>(p), v, n);
}
void agy__atomic_exchange(size_t n, volatile void* p, const void* v, void* out, int) {
    guard g;
    auto*       m = static_cast<uint8_t*>(const_cast<void*>(p));
    const auto* w = static_cast<const uint8_t*>(v);
    auto*       o = static_cast<uint8_t*>(out);
    for (size_t i = 0u; i < n; ++i) { // v and out may be the same
        const uint8_t old = m[i];
        m[i] = w[i];
        o[i] = old;
    }
}
bool agy__atomic_compare_exchange(size_t n, volatile void* p, void* expected, const void* want, int, int) {
    guard g;
    void* m = const_cast<void*>(p);
    if (std::memcmp(m, expected, n) == 0) {
        std::memcpy(m, want, n);
        return true;
    }
    std::memcpy(expected, m, n);
    return false;
}
bool agy__atomic_is_lock_free(size_t n, const volatile void*) { return n == 1u || n == 2u || n == 4u; }

int agy_count_add(volatile int* p, int by) {
#if defined(__arm__)
#if defined(AGY_HW_BUILD)
    int old = 0;
    if (in_psram(p, [&]() { old = *p; *p = old + by; })) return old;
#endif
    return __atomic_fetch_add(p, by, __ATOMIC_SEQ_CST);
#else
    return static_cast<int>(agy__atomic_fetch_add_4(p, static_cast<uint32_t>(by), 0));
#endif
}
bool agy_count_cas(volatile int* p, int* expected, int want) {
#if defined(__arm__)
#if defined(AGY_HW_BUILD)
    bool same = false;
    if (in_psram(p, [&]() {
            const int old = *p;
            same = old == *expected;
            if (same) *p = want; else *expected = old;
        })) return same;
#endif
    return __atomic_compare_exchange_n(p, expected, want, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#else
    return agy__atomic_compare_exchange_4(p, expected, static_cast<uint32_t>(want), 0, 0);
#endif
}

#if !defined(__arm__)
AGY_ATOMIC_OPS(1, uint8_t, rmw<uint8_t>)
AGY_ATOMIC_OPS(2, uint16_t, rmw<uint16_t>)
AGY_ATOMIC_OPS(4, uint32_t, rmw<uint32_t>)
bool agy__atomic_compare_exchange_1(volatile void* p, void* e, uint8_t v, int, int) { return cas(p, *static_cast<uint8_t*>(e), v); }
bool agy__atomic_compare_exchange_2(volatile void* p, void* e, uint16_t v, int, int) { return cas(p, *static_cast<uint16_t*>(e), v); }
bool agy__atomic_compare_exchange_4(volatile void* p, void* e, uint32_t v, int, int) { return cas(p, *static_cast<uint32_t*>(e), v); }
bool agy__atomic_test_and_set(volatile void* p, int) { return agy__atomic_exchange_1(p, 1u, 0) != 0u; }
#endif

} // extern "C"
