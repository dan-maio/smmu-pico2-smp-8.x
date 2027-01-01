// One of the 32 libraries of app_many: -DMANY_K=<two digits> -DMANY_NEXT=<two digits>.
#include "many_iface.hpp"

#define MANY_FN(k, n) extern "C" int MANY_NAME(k, _f##n)(int);
MANY_TEN(MANY_FN, MANY_K)

extern "C" {
int  MANY_NAME(MANY_K, _own) = 1000 + MANY_NUMBER(MANY_K);
int* MANY_NAME(MANY_K, _ptr) = &MANY_NAME(MANY_NEXT, _own); // a variable of another library

int MANY_NAME(MANY_K, _sum)(int x) {
    if (x < 0) throw many_error{MANY_NUMBER(MANY_K)};
    int s = 0;
#define MANY_CALL(k, n) s += MANY_NAME(k, _f##n)(x);
    MANY_TEN(MANY_CALL, MANY_K)
    MANY_NAME(MANY_K, _var) += s;
    return s;
}
int* MANY_NAME(MANY_K, _next)() { return MANY_NAME(MANY_K, _ptr); }
}
