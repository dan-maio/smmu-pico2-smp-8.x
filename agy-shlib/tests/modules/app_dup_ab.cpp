// Needs both of them. Returns whose dup_id() it got; each library must keep its own.
#include "dup_iface.hpp"
extern template int dup_same<int>(int);
int main(int, char**) {
    if (dup_only_a() != 11 || dup_only_b() != 12 || dup_same(1) != 2) return 50;
    return dup_id();
}
