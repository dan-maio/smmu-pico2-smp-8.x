// Its class needs the type information of the app's class: must be refused.
#include "rtti_iface.hpp"
struct LibSub : AppBase { int f() override { return 7; } };
AppBase* make_lib_sub() { return new LibSub; }
