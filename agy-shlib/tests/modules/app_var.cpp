extern "C" { int app_var = 42; int lib_read_var(); }
int main(int, char**) { return lib_read_var() == 42 ? 0 : 1; }
