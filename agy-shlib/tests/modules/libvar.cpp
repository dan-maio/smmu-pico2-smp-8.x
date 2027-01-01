// A single-copy shared library that reads AND mutates a variable of the app
// through its reserved per-ASID tlb-smmu data page.
extern "C" int app_var;
extern "C" int lib_read_var() { return app_var; }
extern "C" int lib_add_var(int delta) {
    app_var += delta;
    return app_var;
}
