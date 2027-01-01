// A variable of three pages, with text pointers all over it: the library reads and
// writes it everywhere, and sees the app's own addresses.
#include "../../examples/agy_rtos.hpp"
#include <cstring>

struct Row { const char* name; int value; };
constexpr int kRows = 1400; // 11200 bytes
#define ROWS10(a, b) a, b, a, b, a, b, a, b, a, b
#define ROWS100(a, b) ROWS10(a, b), ROWS10(a, b), ROWS10(a, b), ROWS10(a, b), ROWS10(a, b), \
                      ROWS10(a, b), ROWS10(a, b), ROWS10(a, b), ROWS10(a, b), ROWS10(a, b)
#define ROWS700(a, b) ROWS100(a, b), ROWS100(a, b), ROWS100(a, b), ROWS100(a, b), ROWS100(a, b), ROWS100(a, b), ROWS100(a, b)
static const char kEven[] = "even", kOdd[] = "odd";
extern "C" {
Row app_var[kRows] = {ROWS700((Row{kEven, 2}), (Row{kOdd, 1})), ROWS700((Row{kEven, 2}), (Row{kOdd, 1}))};
int lib_word_at(int i);
int lib_add_at(int i, int delta);
}
int main(int, char**) {
    for (int i = 0; i < kRows; ++i) {
        if (static_cast<uint32_t>(lib_word_at(2 * i)) != reinterpret_cast<uintptr_t>(i % 2 ? kOdd : kEven)) return 1;
        if (lib_word_at(2 * i + 1) != 2 - i % 2) return 2;
        if (lib_add_at(2 * i + 1, i) != 2 - i % 2 + i) return 3;
    }
    agy_sleep_ms(5);
    for (int i = 0; i < kRows; ++i) {
        if (app_var[i].value != 2 - i % 2 + i || std::strcmp(app_var[i].name, i % 2 ? "odd" : "even") != 0) return 4;
    }
    return 0;
}
