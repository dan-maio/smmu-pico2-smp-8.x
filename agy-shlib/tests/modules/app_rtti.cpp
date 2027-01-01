#include "rtti_iface.hpp"
AppBase::~AppBase() = default;
int AppBase::f() { return 1; }
struct Other : AppBase {};
int main(int, char**) { return dynamic_cast<Other*>(make_lib_sub()) ? 1 : 0; }
