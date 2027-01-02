#include "dup_iface.hpp"
int dup_id() { return 2; }
int dup_only_b() { return dup_same(9) + dup_id(); }
template int dup_same<int>(int);
