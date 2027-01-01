// The app puts its variable between two others in the same section, so the loader
// cannot give it pages of its own: it must refuse, with the name.
extern "C" {
__attribute__((section(".data"))) int app_first = 1;
__attribute__((section(".data"))) int app_var = 42;
__attribute__((section(".data"))) int app_last = 3;
int lib_read_var();
}
int main(int, char**) { return lib_read_var() == 42 && app_first + app_last == 4 ? 0 : 1; }
