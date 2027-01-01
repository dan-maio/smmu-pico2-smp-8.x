#include "cxx_checks.hpp"
int main(int, char**) {
    const int check = cxx_checks(3, "first");
    if (check) std::printf("app_cxx1: check %d failed\n", check);
    return check;
}
