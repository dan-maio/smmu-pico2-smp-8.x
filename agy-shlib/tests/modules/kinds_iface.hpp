// Every kind of symbol that an app and a library can share, in both directions.
// All are built with this one header: libkinds.cpp owns the names with Lib, libkinds2.cpp
// those with Lib2, and each app those with App. There are two apps with the same names
// and other values (all times K: 1 in app_kinds, 2 in app_kinds2), which run together.
#pragma once

// ---- Types without a symbol: the header is all that is needed ----------------
enum class Level : int { low = 1, high = 2 };
struct Point {
    int   x, y;
    Level level;
};

// ---- Functions ---------------------------------------------------------------
int lib_sum(const Point& p);               // library -> used by the app
int app_sum(const Point& p);               // app -> used by the library
using callback_t = int (*)(int);
int lib_call(callback_t f, int v);         // a pointer to a function, from either side

// ---- Variables: extern here, defined once in the .cpp of the owner -----------
extern Point     lib_point;
extern const int lib_table[4];
extern Point     app_point;
extern const int app_table[4];

// ---- Classes without virtual functions ---------------------------------------
class LibCounter {
public:
    explicit LibCounter(int start);
    int        add(int n);
    static int made;                       // a static member is a variable of the owner
private:
    int n_;
};
class AppCounter {
public:
    explicit AppCounter(int start);
    int        add(int n);
    static int made;
private:
    int n_;
};

// ---- Classes with virtual functions: the destructor is in the .cpp of the owner.
// That puts the one table of functions and the one type record there.
struct LibShape {
    virtual ~LibShape();
    virtual int area() const = 0;
    int         twice() const { return 2 * area(); }
};
struct AppShape {
    virtual ~AppShape();
    virtual int area() const;
};
LibShape* lib_make_square(int side);       // a class of the library behind its own base
AppShape* lib_make_wide(int w);            // a class of the library, derived from the app's

// ---- Exceptions are types too ------------------------------------------------
struct LibError {
    explicit LibError(int c);
    virtual ~LibError();
    int code;
};
struct AppError {
    explicit AppError(int c);
    virtual ~AppError();
    int code;
};
void lib_throw(bool of_app, int code);     // throws AppError or LibError
int  lib_catch(void (*f)());               // catches what the app throws

// ---- Templates and inline variables: whole in the header, one copy in the end -
inline int shared_total = 0;
template <typename T>
T biggest(T a, T b) {
    static int calls = 0;
    shared_total += ++calls;
    return a < b ? b : a;
}
int  lib_biggest(int a, int b);
int* lib_total_addr();

/// Checks in the library everything that belongs to the app. 0, or the number of the check.
int lib_checks_app(int k);

// ---- The second library: uses the first one and the app ----------------------
struct Lib2Room final : LibShape {         // derived from a class of the first library
    explicit Lib2Room(const AppShape& s) : floor(s) {}
    ~Lib2Room() override;
    int             area() const override; // calls a virtual function of the app
    const AppShape& floor;
};
int lib2_mix(int n);                       // writes lib_point and app_point, n times, and lets others run
