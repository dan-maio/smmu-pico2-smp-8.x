// The library: owns the names with Lib, and uses all those of the app.
#include "kinds_iface.hpp"

#include <typeinfo>

Point     lib_point{3, 4, Level::low};
const int lib_table[4] = {10, 20, 30, 40};

int lib_sum(const Point& p) { return p.x + p.y + static_cast<int>(p.level); }
int lib_call(callback_t f, int v) { return f(v) + 1; }

int LibCounter::made = 0;
LibCounter::LibCounter(int start) : n_(start) { ++made; }
int LibCounter::add(int n) { return n_ += n; }

LibShape::~LibShape() = default;
struct Square final : LibShape {
    explicit Square(int s) : side(s) {}
    int area() const override { return side * side; }
    int side;
};
LibShape* lib_make_square(int side) { return new Square(side); }

// Derived from a class of the app: needs its table, its type record and its functions.
struct Wide final : AppShape {
    explicit Wide(int w) : width(w) {}
    int area() const override { return 100 * width + AppShape::area(); }
    int width;
};
AppShape* lib_make_wide(int w) { return new Wide(w); }

LibError::LibError(int c) : code(c) {}
LibError::~LibError() = default;
void lib_throw(bool of_app, int code) {
    if (of_app) throw AppError(code);
    throw LibError(code);
}
int lib_catch(void (*f)()) {
    try {
        f();
    } catch (const AppError& e) {
        return e.code;
    } catch (const LibError& e) {
        return -e.code;
    }
    return 0;
}

int  lib_biggest(int a, int b) { return biggest(a, b); }
int* lib_total_addr() { return &shared_total; }

int lib_checks_app(int k) {
    if (app_sum(Point{1, 2, Level::high}) != 50 * k) return 1;                 // function
    if (app_point.x != 7 * k || app_point.level != Level::high) return 2;      // variable, read
    app_point.y += 5;                                                      // variable, written
    if (app_table[0] != k || app_table[3] != 4 * k) return 3;                  // constant table
    AppCounter c(5);                                                       // class: constructor
    if (c.add(6) != 11) return 4;                                          // class: function
    if (AppCounter::made < 1) return 5;                                    // class: static member
    AppShape own;                                                          // virtual class of the app
    AppShape* p = &own;
    if (p->area() != 9 * k) return 6;
    if (typeid(*p) != typeid(AppShape)) return 7;                          // type record of the app
    return 0;
}
