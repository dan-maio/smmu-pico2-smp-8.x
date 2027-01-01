#include "rtti_iface.hpp"
AppBase::~AppBase() = default;
int AppBase::f() { return 1; }
struct Other : AppBase { int f() override { return 99; } };
static void throw_other() { throw Other{}; }
int main(int, char**) {
    AppBase* p = make_lib_sub();
    const bool cast_ok = (dynamic_cast<Other*>(p) == nullptr) && (p->f() == 7);
    delete p;
    if (!cast_ok) return 1;
    int caught_from_lib = 0;
    try {
        lib_throw_sub();
    } catch (const AppBase& e) {
        caught_from_lib = const_cast<AppBase&>(e).f();
    }
    if (caught_from_lib != 7) return 2;
    if (lib_catch_app_throw(throw_other) != 99) return 3;
    return 0;
}
