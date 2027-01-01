#pragma once
// What the test suites of the stdc++ package (stdcpp/mtp-stdcpp) use of uTest++,
// so that they run unchanged in an app.
#include <cstdio>
#ifndef OS_NCPU
#define OS_NCPU 2
#endif

namespace mtp_board {
inline int checks = 0, failed = 0, first = 0; // first: the number of the first one that failed
struct runner {};
}
namespace mt {
template <typename A, typename B> bool eq(const A& a, const B& b) { return a == b; }

struct result {
    bool ok;
    const result& operator<<(const char* what) const {
        if (!ok) std::printf("    failed: %s (check %d)\n", what, mtp_board::checks);
        return *this;
    }
};
struct test {
    result expect(bool ok) {
        ++mtp_board::checks;
        if (!ok && ++mtp_board::failed == 1) mtp_board::first = mtp_board::checks;
        return {ok};
    }
};
struct suite {
    template <typename F> void test(const char* name, F body) {
        const int before = mtp_board::failed;
        struct test t;
        body(t);
        if (mtp_board::failed != before) std::printf("  FAILED: %s\n", name);
    }
};
struct static_suite {
    const char* name;
    void (*body)(suite&);
    static_suite* next;
    static inline static_suite* first = nullptr;
    static inline static_suite** end  = &first;
    static_suite(const char* n, mtp_board::runner, void (*b)(suite&)) : name(n), body(b), next(nullptr) {
        *end = this;
        end  = &next;
    }
};
}
