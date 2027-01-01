#include "pair_iface.hpp"

namespace pair {
Leaf::Leaf(int32_t v) { value = v; }
Leaf::~Leaf() = default;
int32_t Leaf::kind() const { return 2; }

int32_t        b_total = 20;
Node*          b_last;
int32_t* const b_sees_a = &a_table[2999]; // behind the first page of it

int32_t b_add_to_a(int32_t n) {
    a_table[2999] += n;
    return a_total += n;
}
void  b_throw(int32_t v) { throw Leaf(v); }
Node* b_make(int32_t v) {
    if (v > c_total) return b_last = new Tip(v);
    return b_last = new Leaf(v);
}
int32_t b_once() {
    ++shared_once;
    return ++counter();
}
Box<int32_t>* b_box() {
    auto* b = new Box<int32_t>;
    b->v = 77;
    return b;
}
}
