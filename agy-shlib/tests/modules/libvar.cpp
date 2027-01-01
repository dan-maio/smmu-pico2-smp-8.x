// A single-copy shared library that reads AND mutates a variable of the app
// through its reserved per-ASID tlb-smmu data page.
extern "C" int app_var;
extern "C" int lib_read_var() { return app_var; }
extern "C" int lib_add_var(int delta) {
    app_var += delta;
    return app_var;
}
// The same variable, as an array of words: some apps have a large one.
extern "C" int lib_word_at(int i) { return (&app_var)[i]; }
extern "C" int lib_add_at(int i, int delta) { return (&app_var)[i] += delta; }
