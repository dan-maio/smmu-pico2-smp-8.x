// Oversized (> 4 KB) app variable imported by libvar: cannot fit on one 4 KB per-ASID page,
// so the loader must refuse it cleanly with status::data_import ("app_var").
extern "C" {
int app_var[1025] = {42};
int lib_read_var();
}
int main(int, char**) { return lib_read_var() == 42 ? 0 : 1; }
