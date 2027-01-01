#include "pair_iface.hpp"

namespace pair {
Tip::Tip(int32_t v) : Leaf(v) {}
Tip::~Tip() = default;
int32_t Tip::kind() const { return 3; }

int32_t c_total = 30;
int32_t c_sum() { return a_total + b_total + c_total; }
int32_t c_seed(int32_t add) { return app_seed[0] += add; }
}
