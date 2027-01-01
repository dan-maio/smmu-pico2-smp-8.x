// Static objects of functions: one made inside another, and one wanted by
// several threads at once. With one lock for all of them this never ends.
#include "../../examples/agy_rt.h"
#include "../../examples/agy_rtos.hpp"
static int s_made = 0;
struct Inner { int v; Inner() : v(5) { ++s_made; } };
static Inner& inner() { static Inner i; return i; }
struct Outer { int v; Outer() : v(inner().v + 1) { ++s_made; } };
static Outer& outer() { static Outer o; return o; }
static int s_slow_made = 0;
struct Slow { int v; Slow() : v(0) { ++s_slow_made; agy_sleep_ms(20); v = 9; } };
static Slow& slow() { static Slow s; return s; }
static void* use_slow(void*) { return reinterpret_cast<void*>(static_cast<uintptr_t>(slow().v)); }
int main(int, char**) {
    if (outer().v != 6 || inner().v != 5 || s_made != 2) return 1;
    void* t[3]; int bad = 0;
    for (auto& x : t) x = agy_thread_create("slow", use_slow, nullptr, 4096u);
    for (auto x : t) { void* r = nullptr; if (!x || agy_thread_join(x, &r) != 0 || reinterpret_cast<uintptr_t>(r) != 9u) ++bad; }
    return (bad == 0 && s_slow_made == 1) ? 0 : 2;
}
