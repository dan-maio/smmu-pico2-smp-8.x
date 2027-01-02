// The app: owns the names with App, and uses all those of the two libraries.
// app_kinds2.cpp and app_kinds3.cpp are the same app with K = 2 and 3: other values behind the same names.
#ifndef K
#define K 1
#endif
#include "kinds_iface.hpp"

#include <typeinfo>

Point     app_point{7 * K, 8, Level::high};
const int app_table[4] = {K, 2 * K, 3 * K, 4 * K};

int app_sum(const Point& p) { return 10 * K * (p.x + p.y + static_cast<int>(p.level)); }

int AppCounter::made = 0;
AppCounter::AppCounter(int start) : n_(start) { ++made; }
int AppCounter::add(int n) { return n_ += n; }

AppShape::~AppShape() = default;
int AppShape::area() const { return 9 * K; }

AppError::AppError(int c) : code(c) {}
AppError::~AppError() = default;

// Derived from a class of the library.
struct Strip final : LibShape {
    int area() const override { return 21; }
};
static int  triple(int v) { return 3 * v; }
static void throw_app() { throw AppError(11); }
static void throw_lib() { throw LibError(12); }

int main(int, char**) {
    // The library's symbols, used by the app.
    if (lib_sum(Point{1, 2, Level::low}) != 4) return 21;                  // function
    if (lib_point.x != 3) return 22;                                       // variable
    lib_point.x = 30;
    if (lib_sum(lib_point) != 35) return 23;                               // ... the same one
    if (lib_table[2] != 30) return 24;                                     // constant table
    LibCounter c(1);                                                       // class
    if (c.add(2) != 3 || LibCounter::made != 1) return 25;
    Strip     strip;                                                       // virtual, both ways
    LibShape* shapes[2] = {&strip, lib_make_square(4)};
    if (shapes[0]->twice() != 42 || shapes[1]->twice() != 32) return 26;
    if (dynamic_cast<Strip*>(shapes[0]) != &strip || dynamic_cast<Strip*>(shapes[1])) return 27;
    delete shapes[1];
    if (lib_call(triple, 5) != 16) return 28;                              // pointer to a function

    // The app's symbols, used by the library.
    if (const int rc = lib_checks_app(K)) return rc;
    if (app_point.y != 13) return 29;                                      // written by the library
    AppShape* w = lib_make_wide(2);
    if (w->area() != 200 + 9 * K || typeid(*w) == typeid(AppShape)) return 30;
    delete w;

    // Exceptions, thrown on one side and caught on the other.
    int got = 0;
    try { lib_throw(true, 5); } catch (const AppError& e) { got = e.code; }
    if (got != 5) return 31;
    try { lib_throw(false, 6); } catch (const LibError& e) { got = e.code; }
    if (got != 6) return 32;
    if (lib_catch(throw_app) != 11 || lib_catch(throw_lib) != -12) return 33;

    // Templates and inline variables: one copy for both sides.
    if (biggest(3, 9) != 9 || lib_biggest(8, 2) != 8) return 34;
    if (lib_total_addr() != &shared_total) return 35;
    if (shared_total != 3) return 36;                                      // calls: 1 + 2

    // The second library, which uses the first one and this app.
    AppShape ground;
    Lib2Room room(ground);
    if (room.area() != 90 * K || room.twice() != 180 * K) return 37;
    lib_point.x = 0;
    app_point.y = 0;
    if (lib2_mix(50) != 0) return 38;                                      // never the other app's values
    if (lib_point.x != 50 * K || app_point.y != 50 * K) return 39;
    return 0;
}
