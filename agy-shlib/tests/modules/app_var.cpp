#include "../../examples/agy_rtos.hpp"
extern "C" {
int app_var = 42;
int lib_read_var();
int lib_add_var(int delta);
}
int main(int, char**) {
    if (lib_read_var() != 42) return 1;
    agy_sleep_ms(5);
    if (lib_add_var(8) != 50) return 2;
    agy_sleep_ms(5);
    if (app_var != 50) return 3;
    app_var = 100;
    return lib_read_var() == 100 ? 0 : 4;
}
