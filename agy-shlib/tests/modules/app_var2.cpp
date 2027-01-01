#include "../../examples/agy_rtos.hpp"
extern "C" {
int app_var = 777;
int lib_read_var();
int lib_add_var(int delta);
}
int main(int, char**) {
    if (lib_read_var() != 777) return 1;
    agy_sleep_ms(5);
    if (lib_add_var(23) != 800) return 2;
    agy_sleep_ms(5);
    if (app_var != 800 || lib_read_var() != 800) return 3;
    return 0;
}
