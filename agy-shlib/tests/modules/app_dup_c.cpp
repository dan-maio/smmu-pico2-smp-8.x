// The library libdup_c needs one of them. Returns which one it got.
#include "dup_iface.hpp"
int main(int, char**) { return dup_user() - 100; }
