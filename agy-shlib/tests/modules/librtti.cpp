// A single-copy shared library that derives from an App class (AppBase),
// uses App RTTI (_ZTI7AppBase) for dynamic_cast, and throws/catches AppBase across the boundary.
#include "rtti_iface.hpp"
struct LibSub : AppBase { int f() override { return 7; } };
AppBase* make_lib_sub() { return new LibSub; }
void lib_throw_sub() { throw LibSub{}; }
int lib_catch_app_throw(void (*fn)()) {
    try {
        fn();
    } catch (const AppBase& e) {
        return const_cast<AppBase&>(e).f();
    }
    return -1;
}
