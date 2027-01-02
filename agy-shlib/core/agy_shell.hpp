#pragma once
/**
 * @file agy_shell.hpp
 * @brief Interactive UART0 CLI shell for Agy-ShLib:
 *        help, ls [glob], rm <name|*>, run <app> [args...], demo [a1 a2],
 *        ps, libs, mem, flash-clear, clear.
 *
 * Platform-independent command dispatcher (unit-tested on Host Linux and
 * driven interactively over RP2350 PL011 UART0 on hardware).
 */

#include "flash_store.hpp"
#include "sym_db.hpp"
#include "../loader/agy_reloc.hpp"

#include <cstdint>

namespace agy {

/// Callbacks connecting agy_shell to FAT32 SD, app runner, and memory telemetry.
struct shell_env {
    uint16_t                  machine{reloc::kMachineArm};
    reloc::loader_engine*     loader{nullptr};
    flash_store*              flash{nullptr};
    symdb::sym_db*            sym_db{nullptr};

    /// List all files in microSD FAT32 root directory.
    bool (*sd_list)(void* ctx,
                    void (*cb)(const char* name, uint32_t size, void* u),
                    void* u) noexcept = nullptr;

    /// Remove a single file by exact name from microSD FAT32 root (returns 0 on success).
    int  (*sd_remove)(void* ctx, const char* name) noexcept = nullptr;

    /// Load & execute a single app:
    ///   - `app_argv[0..app_argc-1]` are passed to `main(argc, argv)` (execution params only).
    ///   - `lib_names[0..lib_count-1]` are the optional shared libs from `(lib1, lib2, ...)`.
    int  (*run_app)(void* ctx, const char* app_name,
                    int app_argc, char** app_argv,
                    int lib_count, char** lib_names) noexcept = nullptr;

    /// Run two apps concurrently (SMP threads on RP2350, concurrent load on host),
    /// proving single-copy .lib sharing and Mode A -> Mode B -> Mode A veneers!
    int  (*run_concurrent)(void* ctx, const char* app1, const char* app2) noexcept = nullptr;

    /// Print full memory / PSRAM / tiered swap / Flash XIP telemetry (`mem` command).
    void (*print_mem)(void* ctx) noexcept = nullptr;

    /// Optional custom printf sink (nullptr -> std::printf).
    void (*write_str)(void* ctx, const char* s) noexcept = nullptr;

    /// Optional blocking keypress reader for paged commands (e.g. `symdb dump`).
    /// Returns character code (0..255) or <0 on EOF; nullptr disables interactive pause.
    int  (*read_char)(void* ctx) noexcept = nullptr;

    void* ctx{nullptr};
};

/// Case-insensitive wildcard glob matcher supporting `*` and `?`.
bool shell_glob_match_ci(const char* pattern, const char* text) noexcept;

/// Execute a single CLI command line; returns 0 on success, non-zero on usage/runtime error.
int shell_exec_line(shell_env& env, const char* line) noexcept;

/// Run the interactive RP2350 UART0 PL011 shell loop (never returns on hardware).
void shell_run_uart0(shell_env& env) noexcept;

} // namespace agy
