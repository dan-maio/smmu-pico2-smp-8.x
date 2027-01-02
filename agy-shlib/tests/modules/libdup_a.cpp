#include "dup_iface.hpp"
int dup_id() { return 1; }
int dup_only_a() { return dup_same(9) + dup_id(); }
template int dup_same<int>(int);
