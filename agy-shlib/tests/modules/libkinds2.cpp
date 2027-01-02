// The second library: uses the first one (Lib) and the app (App).
#include "../../examples/agy_rt.h"
#include "kinds_iface.hpp"

Lib2Room::~Lib2Room() = default;
int Lib2Room::area() const { return 10 * floor.area(); }

int lib2_mix(int n) {
    const int k = app_table[0];                // the app that called: 1, 2 or 3
    for (int i = 1; i <= n; ++i) {
        lib_point.x += app_table[0];           // a variable of the first library: one for each app
        app_point.y += app_table[0];           // a variable of the app
        agy_sleep_ms(1);                       // the other apps run here
        if (lib_point.x != i * k || app_point.y != i * k) return i;
        if (app_sum(Point{1, 0, Level::low}) != 20 * k) return -i;
    }
    return 0;
}
