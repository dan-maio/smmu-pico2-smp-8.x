#pragma once
// Three libraries that need each other: libpair_a <-> libpair_b, and the ring
// libpair_a -> libpair_b -> libpair_c -> libpair_a.
#include <cstdint>

namespace pair {
// Owned by libpair_a.
struct Node {
    virtual ~Node();
    virtual int32_t kind() const;
    int32_t value = 0;
};
extern int32_t  a_total;       // .data, 10
extern int32_t  a_table[3000]; // .bss, 3 pages
extern int32_t* const a_sees_b; // in A: the address of a variable of B
int32_t a_add_to_b(int32_t n);
int32_t a_catch(int32_t v);    // B throws its Leaf, A catches Node and looks for Leaf
bool    a_is_leaf(const Node& n);
int32_t a_once();

// Owned by libpair_b: derives from the class of A.
struct Leaf : Node {
    explicit Leaf(int32_t v);
    ~Leaf() override;
    int32_t kind() const override;
};
extern int32_t  b_total;        // .data, 20
extern Node*    b_last;
extern int32_t* const b_sees_a;
int32_t b_add_to_a(int32_t n);
[[noreturn]] void b_throw(int32_t v);
Node*   b_make(int32_t v);
int32_t b_once();

// Owned by libpair_c: derives from the class of B, and A uses it.
struct Tip : Leaf {
    explicit Tip(int32_t v);
    ~Tip() override;
    int32_t kind() const override;
};
extern int32_t c_total;         // .data, 30
int32_t c_sum();                // variables of A, B and C
extern int32_t app_seed[];      // of the APP, a library of the ring uses it
int32_t c_seed(int32_t add);

// The same variable in each library that uses it: there must be one of them.
inline int32_t shared_once = 5;
inline int32_t& counter() {
    static int32_t n = 100;
    return n;
}
template <typename T> struct Box { // a class without an owner: its type is in all of them
    virtual ~Box() = default;
    T v{};
};
Box<int32_t>* b_box();
int32_t       a_box_value(const Box<int32_t>* b); // throws and catches it too
}
