/**
 * @file glue.cpp
 * @brief The few functions that the parts of libcxx.lib need and that are
 *        different on agy.
 */
#include <cxxabi.h>
#include <exception>

extern "C" {

int printf(const char*, ...);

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
