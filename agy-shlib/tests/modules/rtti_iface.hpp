#pragma once
struct AppBase { virtual ~AppBase(); virtual int f(); };
AppBase* make_lib_sub();
void     lib_throw_sub();
int      lib_catch_app_throw(void (*fn)());
