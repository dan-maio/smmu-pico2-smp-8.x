/**
 * @file glue.cpp
 * @brief The few functions that the parts of libcxx.lib need and that are
 *        different on agy.
 */
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <exception>
#include <memory>

extern "C" {

int      printf(const char*, ...);
uint64_t agy_time_us(void);

[[noreturn]] void abort() { std::terminate(); }

[[noreturn]] void __assert_func(const char* file, int line, const char*, const char* what) {
    printf("assertion \"%s\" failed: %s:%d\n", what, file, line);
    std::terminate();
}

} // extern "C"

// std::string has handlers for this type. Nothing on agy throws it, and the
// compiler's own part with it also holds std::exception, which the firmware has.
namespace __cxxabiv1 {
__forced_unwind::~__forced_unwind() noexcept {}
}

// std::atomic_load, atomic_store ... of a std::shared_ptr: one lock for all of them
// in an app. (The compiler's own ones need its threads.)
namespace {
struct ptr_lock {
    void* m = agy_mutex_create("shared_ptr");
    ~ptr_lock() {
        agy_mutex_destroy(m);
        m = nullptr;
    }
};
ptr_lock& the_ptr_lock() {
    static ptr_lock l;
    return l;
}
}
namespace std {
_Sp_locker::_Sp_locker(const void*) noexcept { (void)agy_mutex_lock(the_ptr_lock().m); }
_Sp_locker::_Sp_locker(const void*, const void*) noexcept { (void)agy_mutex_lock(the_ptr_lock().m); }
_Sp_locker::~_Sp_locker() { (void)agy_mutex_unlock(the_ptr_lock().m); }
}

// Both clocks count from the start of the board: it has no date.
namespace std::chrono {
inline namespace _V2 {
steady_clock::time_point steady_clock::now() noexcept {
    return time_point(duration_cast<duration>(microseconds(agy_time_us())));
}
system_clock::time_point system_clock::now() noexcept {
    return time_point(duration_cast<duration>(microseconds(agy_time_us())));
}
}
}

// strtod and strtof: text to the nearest double or float. newlib's own ones keep
// a pool of memory that an app would never give back, and that two threads could
// damage. These use about 1 KB of the stack, and nothing else.
namespace {

constexpr int kDigits = 768; // More never change the result, except "not 0 after here"

/// A whole number of up to 3776 bits.
struct big {
    uint32_t w[118];
    int      n = 0; ///< Words in use

    void mul_add(uint32_t m, uint32_t a) {
        uint64_t c = a;
        for (int i = 0; i < n; ++i) {
            c += uint64_t(w[i]) * m;
            w[i] = uint32_t(c);
            c >>= 32;
        }
        if (c) w[n++] = uint32_t(c);
    }
    void mul_pow10(int e) {
        for (; e >= 9; e -= 9) mul_add(1000000000u, 0);
        for (; e > 0; --e) mul_add(10u, 0);
    }
    int  bits() const { return n ? n * 32 - __builtin_clz(w[n - 1]) : 0; }
    void shift(int by) {
        const int words = by / 32, rest = by % 32;
        if (!n || by <= 0) return;
        uint32_t high = rest ? w[n - 1] >> (32 - rest) : 0u;
        for (int i = n - 1; i >= 0; --i) {
            const uint32_t low = (i && rest) ? w[i - 1] >> (32 - rest) : 0u;
            w[i + words] = (w[i] << rest) | low;
        }
        for (int i = 0; i < words; ++i) w[i] = 0u;
        n += words;
        if (high) w[n++] = high;
    }
    bool less(const big& o) const {
        if (n != o.n) return n < o.n;
        for (int i = n - 1; i >= 0; --i) if (w[i] != o.w[i]) return w[i] < o.w[i];
        return false;
    }
    void sub(const big& o) {
        uint64_t borrow = 0;
        for (int i = 0; i < n; ++i) {
            const uint64_t d = uint64_t(w[i]) - (i < o.n ? o.w[i] : 0u) - borrow;
            w[i]   = uint32_t(d);
            borrow = (d >> 32) & 1u;
        }
        while (n && w[n - 1] == 0u) --n;
    }
};

struct format { int prec, emin, emax; };

/// (a / b) * 2^exp2 as the bits of a floating number without its sign, rounded to
/// the nearest one (half: to even). a and b are changed.
uint64_t nearest(big& a, big& b, int exp2, const format& f) {
    if (!a.n) return 0u;
    int e = a.bits() - b.bits();
    if (e >= 0) b.shift(e); else a.shift(-e);
    if (a.less(b)) { a.shift(1); --e; } // now 1 <= a / b < 2
    e += exp2;
    const uint64_t inf = uint64_t(f.emax - f.emin + 2) << (f.prec - 1);
    if (e > f.emax) return inf;
    const bool tiny = e < f.emin;
    const int  want = tiny ? f.prec - (f.emin - e) : f.prec;
    if (want < 0) return 0u;
    uint64_t m = 0u;
    for (int i = 0; i < want; ++i) {
        m <<= 1;
        if (!a.less(b)) { a.sub(b); m |= 1u; }
        a.shift(1);
    }
    if (!a.less(b)) { // the next bit is 1: half or more
        a.sub(b);
        if (a.n || (m & 1u)) ++m;
    }
    return tiny ? m : (uint64_t(e - f.emin) << (f.prec - 1)) + m; // m has the first bit: one more exponent
}

int lower(char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int digit(char c) { return (c >= '0' && c <= '9') ? c - '0' : (lower(c) >= 'a' && lower(c) <= 'f') ? lower(c) - 'a' + 10 : 99; }
bool word(const char*& p, const char* w) {
    int i = 0;
    for (; w[i]; ++i) if (lower(p[i]) != w[i]) return false;
    p += i;
    return true;
}

uint64_t parse(const char* text, char** end, const format& f) {
    const char*    p    = text;
    const uint64_t inf  = uint64_t(f.emax - f.emin + 2) << (f.prec - 1);
    const uint64_t sign = uint64_t(1) << (f.prec == 53 ? 63 : 31);
    while (*p == ' ' || (*p >= '\t' && *p <= '\r')) ++p;
    const uint64_t neg = *p == '-' ? sign : 0u;
    if (*p == '-' || *p == '+') ++p;
    if (word(p, "inf")) {
        (void)word(p, "inity");
        if (end) *end = const_cast<char*>(p);
        return neg | inf;
    }
    if (word(p, "nan")) {
        if (end) *end = const_cast<char*>(p);
        return neg | inf | (uint64_t(1) << (f.prec - 2));
    }
    const bool hex  = p[0] == '0' && lower(p[1]) == 'x' && (digit(p[2]) < 16 || (p[2] == '.' && digit(p[3]) < 16));
    const int  base = hex ? 16 : 10;
    if (hex) p += 2;

    big  a, b;
    int  exp = 0, used = 0;
    bool any = false, dot = false, more = false;
    for (;; ++p) {
        if (*p == '.' && !dot) { dot = true; continue; }
        const int d = digit(*p);
        if (d >= base) break;
        any = true;
        if (used < kDigits) {
            if (used || d) { ++used; a.mul_add(unsigned(base), unsigned(d)); if (!a.n) a.w[a.n++] = unsigned(d); }
            if (dot && exp > -100000) --exp;
        } else {
            more |= d != 0;
            if (!dot && exp < 100000) ++exp;
        }
    }
    if (!any) {
        if (end) *end = const_cast<char*>(text);
        return 0u;
    }
    if (more) { a.mul_add(unsigned(base), 1u); --exp; ++used; }
    if (hex) exp *= 4;
    if (lower(*p) == (hex ? 'p' : 'e')) {
        const char* q = p + 1;
        const bool  m = *q == '-';
        if (*q == '-' || *q == '+') ++q;
        if (digit(*q) < 10) {
            int e = 0;
            for (; digit(*q) < 10; ++q) if (e < 1000000) e = e * 10 + digit(*q);
            exp += m ? -e : e;
            p = q;
        }
    }
    if (end) *end = const_cast<char*>(p);
    if (!a.n) return neg;

    uint64_t r;
    b.w[b.n++] = 1u;
    if (hex) {
        r = nearest(a, b, exp, f);
    } else if (used + exp > 310) {
        r = inf;
    } else if (used + exp < -326) {
        r = 0u;
    } else {
        if (exp >= 0) a.mul_pow10(exp); else b.mul_pow10(-exp);
        r = nearest(a, b, 0, f);
    }
    if (r == 0u || r == inf) errno = ERANGE;
    return neg | r;
}

} // namespace

extern "C" double strtod(const char* text, char** end) {
    const uint64_t r = parse(text, end, {53, -1022, 1023});
    double d;
    std::memcpy(&d, &r, sizeof(d));
    return d;
}

extern "C" float strtof(const char* text, char** end) {
    const auto r = static_cast<uint32_t>(parse(text, end, {24, -126, 127}));
    float f;
    std::memcpy(&f, &r, sizeof(f));
    return f;
}
