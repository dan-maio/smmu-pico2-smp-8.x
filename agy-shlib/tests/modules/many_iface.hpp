#pragma once
/**
 * @file many_iface.hpp
 * @brief An app with 32 libraries: 320 functions and 32 variables of the app are used by them,
 *        and the first 16 libraries need each other in a ring.
 */
#define MANY_CAT3(a, b, c) a##b##c
#define MANY_NAME(k, what) MANY_CAT3(many_, k, what)
#define MANY_NUMBER(k) (MANY_CAT3(1, k, ) - 100) // 08 alone would be an octal number

#define MANY_LIBS(X) \
    X(00) X(01) X(02) X(03) X(04) X(05) X(06) X(07) X(08) X(09) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
#define MANY_TEN(X, k) X(k, 0) X(k, 1) X(k, 2) X(k, 3) X(k, 4) X(k, 5) X(k, 6) X(k, 7) X(k, 8) X(k, 9)

struct many_error { int value; };

#define MANY_DECLARE(k)                                                        \
    extern "C" int  MANY_NAME(k, _sum)(int x); /* of the library */            \
    extern "C" int* MANY_NAME(k, _next)();                                     \
    extern "C" int  MANY_NAME(k, _own);                                        \
    extern "C" int  MANY_NAME(k, _var);        /* of the app */
MANY_LIBS(MANY_DECLARE)
