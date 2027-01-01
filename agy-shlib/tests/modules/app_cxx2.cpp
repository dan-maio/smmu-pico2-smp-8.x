#include "cxx_checks.hpp"
int main(int, char**) {
    const int check = cxx_checks(50, "second");
    if (check) std::printf("app_cxx2: check %d failed\n", check);
    return check;
}
