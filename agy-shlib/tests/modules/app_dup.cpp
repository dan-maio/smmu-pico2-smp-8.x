// Needs one of libdup_a and libdup_b. Returns which one it got (1 or 2).
#include "dup_iface.hpp"
int main(int, char**) { return dup_id(); }
