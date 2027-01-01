/**
 * @file crt0_agy.c
 * @brief Minimal 10-line entry point for Agy-ShLib ET_REL apps.
 */

#ifdef __cplusplus
extern "C" {
#endif

int main(int argc, char** argv);

__attribute__((section(".text.app_entry"), used))
int app_entry(int argc, char** argv) {
    return main(argc, argv);
}

#ifdef __cplusplus
}
#endif
