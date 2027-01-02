// Prints in every way that an app can. Alone its lines are as they are here; with other
// apps at the same time each line begins with "[pid app_lines] ".
#include "../../examples/agy_rtos.hpp"

#include "lines_format.hpp"

extern "C" {
int printf(const char*, ...);
int puts(const char*);
}

namespace {

int s_bad = 0;

void* more_lines(void*) {
    for (int k = 0; k < lines_format::kThread; ++k) {
        if (printf("line %d of the second thread end\n", k) != 32) s_bad = 1;
        agy_sleep_ms(1);
    }
    return nullptr;
}

} // namespace

int main(int, char**) {
    // A line in pieces, with time for others between them.
    for (int k = 0; k < lines_format::kPieces; ++k) {
        printf("line %d", k);
        agy_sleep_ms(1);
        printf(" in pieces, %.2f", 1.25 * k);
        agy_sleep_ms(1);
        printf(" end\n");
    }
    // Several lines in one print, a long line (longer than the buffer of the firmware), and puts.
    printf("line one of three end\nline two of three end\nline three of three end\n");
    char text[lines_format::kLong + 1];
    for (int i = 0; i < lines_format::kLong; ++i) text[i] = static_cast<char>('a' + i % 26);
    text[lines_format::kLong] = '\0';
    if (printf("line %s end\n", text) != lines_format::kLong + 10) return 1;
    puts("line of puts end");

    void* t = agy_thread_create("lines", more_lines, nullptr, 4096u);
    if (!t) return 2;
    for (int k = 0; k < lines_format::kThread; ++k) {
        printf("line %d of the main thread end\n", k);
        agy_sleep_ms(1);
    }
    agy_thread_join(t, nullptr);
    return s_bad ? 3 : 0;
}
