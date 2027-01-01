#pragma once
#include "pair_iface.hpp"
extern "C" int printf(const char* fmt, ...);

// `step` makes the numbers of each app different: two of them run together.
inline int pair_checks(int32_t step) {
    using namespace pair;
    int  bad = 0, n = 0;
    auto check = [&](bool ok, const char* what) {
        ++n;
        if (!ok) { ++bad; printf("  pair check %d: %s\n", n, what); }
    };
    check(a_total == 10 && b_total == 20 && c_total == 30, "the first values");
    check(a_sees_b == &b_total && b_sees_a == &a_table[2999], "addresses stored in the other library");
    bool one = true;
    for (int32_t i = 1; i <= 50; ++i) {
        one = one && a_add_to_b(step) == 20 + i * step && b_total == 20 + i * step;
        one = one && b_add_to_a(step) == 10 + i * step && a_total == 10 + i * step;
        one = one && a_table[2999] == i * step && *b_sees_a == i * step;
    }
    check(one, "A writes the variable of B, B the one of A");
    check(c_sum() == 60 + 100 * step, "C reads the variables of all three");

    Node* leaf = b_make(7);
    check(leaf == b_last && leaf->kind() == 2 && a_is_leaf(*leaf), "a Leaf of B, known in A");
    Node plain;
    check(!a_is_leaf(plain) && plain.kind() == 1, "a Node is no Leaf");
    Node* tip = b_make(31);
    check(tip->kind() == 3 && a_is_leaf(*tip) && dynamic_cast<Tip*>(tip) && !dynamic_cast<Tip*>(leaf), "a Tip of C");
    delete leaf;
    delete tip;
    check(a_catch(5) == 2005, "B throws, A catches");
    int32_t got = 0;
    try { b_throw(step); } catch (const Node& e) { got = e.value; }
    check(got == step, "B throws, the app catches");

    const int32_t c0 = counter();
    check(a_once() == c0 + 1 && b_once() == c0 + 2 && counter() == c0 + 2 && shared_once == 7, "one copy of an inline variable");
    Box<int32_t>* box = b_box();
    check(a_box_value(box) == 77 && dynamic_cast<Box<int32_t>*>(box), "a template class of all three");
    delete box;
    check(c_seed(step) == 1000 + step && app_seed[0] == 1000 + step, "C writes the variable of the app");
    return bad;
}
