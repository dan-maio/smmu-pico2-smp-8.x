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

#include "agy_shm.hpp"
#include "flash_store.hpp"
#include "sym_db.hpp"
#include "../loader/agy_reloc.hpp"

#include <cstdint>

namespace agy {

/// One app specification parsed by `spawn` (`<app> [p1 ...] [(lib1, lib2, ...)]`).
struct shell_spawn_spec {
    char   app_name[64];
    int    app_argc;
    char** app_argv;
    int    lib_count;
    char** lib_names;
};

/// Callbacks connecting agy_shell to FAT32 SD, app runner, job control, and telemetry.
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

    /// Option -p of `run`, `spawn` and `demo`: until it is switched off, the three callbacks
    /// around here print where each app and library is after its load (print_load_report()).
    void (*report_loads)(void* ctx, bool on) noexcept = nullptr;

    /// Launch 1..kMaxActiveApps apps concurrently (background by default; wait_all=true for `-w`).
    int  (*spawn_apps)(void* ctx, const shell_spawn_spec* specs, uint32_t count,
                       bool wait_all) noexcept = nullptr;

    /// Wait for background job `pid` (`pid == 0` -> wait for all running background jobs).
    int  (*wait_jobs)(void* ctx, int pid) noexcept = nullptr;

    /// Signal cooperative stop (`agy_should_stop()`) to job(s) matching `target` ("all", <pid>, or <name>).
    int  (*kill_jobs)(void* ctx, const char* target) noexcept = nullptr;

    /// Optional non-blocking reaper for finished background jobs (frees stacks before commands).
    void (*reap_jobs)(void* ctx) noexcept = nullptr;

    /// Optional enhanced `ps` callback showing PID/ASID/STATE/RC (falls back to loader active apps).
    bool (*list_jobs)(void* ctx) noexcept = nullptr;

    /// Optional: no background job ends (and unloads its app) while a command reads the loader.
    void (*lock_loader)(void* ctx, bool on) noexcept = nullptr;

    /// Optional virtual TLB SHM hooks (libtlb_smmu top 1 MB VRAM SHM, alongside Direct Shared RAM).
    bool     (*tlb_shm_info)(void* ctx, uint32_t& base, uint32_t& size, uint32_t& used) noexcept = nullptr;
    uint32_t (*tlb_shm_list)(void* ctx, shm::seg_info* out, uint32_t max_out) noexcept = nullptr;
    int      (*tlb_shm_unlink)(void* ctx, const char* name) noexcept = nullptr;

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

/// True if Ctrl-C was typed since the last call. Does not wait; other keys stay for the prompt.
/// Always false before the prompt of shell_run_uart0().
bool shell_ctrl_c() noexcept;

} // namespace agy
