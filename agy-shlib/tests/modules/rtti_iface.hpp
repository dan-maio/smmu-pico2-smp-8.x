#pragma once
struct AppBase { virtual ~AppBase(); virtual int f(); };
AppBase* make_lib_sub();
