// 32 libraries, 320 functions and 32 variables of the app, more than 128 sections.
#include "many_iface.hpp"
#include "../../examples/agy_rt.h"

#define MANY_FN(k, n) extern "C" int MANY_NAME(k, _f##n)(int x) { return x + 10 * MANY_NUMBER(k) + n; }
#define MANY_DEFINE(k)                                                         \
    MANY_TEN(MANY_FN, k)                                                       \
    int MANY_NAME(k, _var) = MANY_NUMBER(k);                                   \
    int MANY_NAME(k, _a)[2] = {1, 2}; /* each in a section of its own */       \
    int MANY_NAME(k, _b)[2] = {3, 4};                                          \
    int MANY_NAME(k, _c)[2] = {5, 6};                                          \
    int MANY_NAME(k, _d)[2] = {7, 8};
MANY_LIBS(MANY_DEFINE)

#define MANY_SUM(k) MANY_NAME(k, _sum),
#define MANY_NXT(k) MANY_NAME(k, _next),
#define MANY_VAR(k) &MANY_NAME(k, _var),
#define MANY_OWN(k) &MANY_NAME(k, _own),
static int (*const s_sum[])(int) = {MANY_LIBS(MANY_SUM)};
static int* (*const s_next[])()  = {MANY_LIBS(MANY_NXT)};
static int* const s_var[]        = {MANY_LIBS(MANY_VAR)};
static int* const s_own[]        = {MANY_LIBS(MANY_OWN)};

int main(int, char**) {
    for (int k = 0; k < 32; ++k) {
        const int next = k < 16 ? (k + 1) % 16 : k;
        if (*s_own[k] != 1000 + k) { printf("app_many: own %d\n", k); return 1000 + k; }
        if (s_next[k]() != s_own[next]) { printf("app_many: next %d\n", k); return 2000 + k; }
        const int want = 10 * 5 + 100 * k + 45;
        if (s_sum[k](5) != want) { printf("app_many: sum %d\n", k); return 3000 + k; }
        if (*s_var[k] != k + want) { printf("app_many: variable %d\n", k); return 4000 + k; }
        int got = -1;
        try { (void)s_sum[k](-1); } catch (const many_error& e) { got = e.value; }
        if (got != k) { printf("app_many: exception %d\n", k); return 5000 + k; }
    }
    return 0;
}
