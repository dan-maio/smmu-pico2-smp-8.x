// Must be refused: has a dup_id() of its own, and libdup_c brings a library that has one too.
#include "dup_iface.hpp"
int dup_id() { return 7; }
int main(int, char**) { return dup_user() - 100; }
