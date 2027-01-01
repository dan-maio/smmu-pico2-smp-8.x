// A library that reads a variable of the app: cannot be shared, must be refused.
extern "C" int app_var;
extern "C" int lib_read_var() { return app_var; }
