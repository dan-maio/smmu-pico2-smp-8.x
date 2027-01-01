#include "pair_iface.hpp"

namespace pair {
Node::~Node() = default;
int32_t Node::kind() const { return 1; }

int32_t        a_total = 10;
int32_t        a_table[3000];
int32_t* const a_sees_b = &b_total;

int32_t a_add_to_b(int32_t n) { return b_total += n; }
bool    a_is_leaf(const Node& n) { return dynamic_cast<const Leaf*>(&n) != nullptr; }
int32_t a_catch(int32_t v) {
    try {
        b_throw(v);
    } catch (const Tip&) {
        return -1;
    } catch (const Node& n) {
        return a_is_leaf(n) ? n.kind() * 1000 + n.value : -2;
    }
}
int32_t a_once() {
    ++shared_once;
    return ++counter();
}
int32_t a_box_value(const Box<int32_t>* b) {
    try {
        throw *b;
    } catch (const Box<int32_t>& x) {
        return x.v;
    }
}
}
