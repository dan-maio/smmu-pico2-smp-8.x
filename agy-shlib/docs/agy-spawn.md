---
title: "Agy-ShLib: Multi-App `spawn` & Inter-App Shared RAM Specification"
subtitle: "Unix-Like Concurrent Job Control (`spawn`, `wait`, `kill`, `ps`) and Direct Shared RAM IPC (2 KB SRAM on Non-PSRAM / 0.5 MB QMI PSRAM on PSRAM) + Virtual `tlb_shm`"
date: "2 January 2027"
---

# 1. Executive Summary

> **State, 2 January 2027: built and tested in both projects.** Chapters 1 to 6 are the design. Where the code went another way, this text was corrected. Results: section 6.3.

This document specifies two tightly integrated runtime additions for **`Agy-ShLib`** across both RP2350 repositories — **`mmu-pico2-smp-8.x`** (non-PSRAM Pico 2 / WeAct) and **`cortex-m33-pico2-smp-8.x`** (8 MB QMI PSRAM Waveshare RP2350-PiZero) — on branch **`agy-tlb-smmu-symdb-8.x`**:

1. **Unix-like `spawn` & Job Control (`spawn`, `wait`, `kill`, enhanced `ps`, `agy_should_stop()`):**
   - Replaces the fixed 2-app blocking `demo` pattern with a general multi-app launcher supporting **background execution by default** (returning immediately to the UART0 shell, matching `rp2350-unix-lite`), plus an optional **`-w` / `--wait`** synchronous flag.
   - Integrates cleanly with the `<app> [p1 p2 ... pn] [(lib1, lib2, ... libn)]` convention: supports both simple space-separated `spawn app_prod app_cons` and general `;`-separated per-app parameter/library lists (`spawn app_prod --count 64 (libipc) ; app_cons --count 64 (libipc)`).
   - Provides full SMP safety across RP2350 Core 0 and Core 1 (`s_loader_mtx` serialization, deferred worker stack reaping with zero SRAM leaks, cooperative `kill` via per-ASID `agy_should_stop()`, and live **Mode A ↔ Mode B** Adaptive SRAM Veneer switching).

2. **Inter-App Shared RAM Region (`2 KB` Non-PSRAM SRAM / `0.5 MB` PSRAM) + Virtual `tlb_shm`:**
   - Adds a dedicated **zero-trap direct physical Shared RAM** region shared by all concurrent apps on Core 0 and Core 1:
     - **Non-PSRAM (Pico 2 / WeAct):** **2 KB** (`2,048 B`) in Tier 0 internal SRAM (~8 ns native access, native hardware atomics).
     - **PSRAM (RP2350-PiZero / `agy-psram-arm`):** **0.5 MB (`512 KB`, `524,288 B`)** in QMI PSRAM at **`0x11180000`–`0x111FFFFF`**, shifting `TLB_PSRAM_SWAP_OFF` from `0x180000` to **`0x200000`** (leaving **`~5.97 MB`** of fast Tier-1 PSRAM DMA swap).
   - Exposes **both** raw flat access (`agy_shm_base()`, `agy_shm_size()`) **and** POSIX-like 32-byte-aligned named sub-segments inside that region (`agy_shm_open`, `agy_shm_close`, `agy_shm_unlink`, names of up to 23 characters), plus the interactive **`shm`** shell command (`shm`, `shm rm <name>`, `shm clear`).
   - Also exports **`libtlb_smmu`'s existing virtual 1 MB SHM** (`tlb_shm_open`, `tlb_shm_close`, `tlb_shm_unlink`) in `cpp_runtime.cpp` (`AGY_EXP`) so existing `rp2350-unix-lite`-style virtual SHM apps work out of the box alongside the fast direct Shared RAM.

3. **Example Producer/Consumer IPC Apps (`app_prod` + `app_cons`):**
   - A portable C++20 `ET_REL` producer/consumer pair communicating through a checksummed SPSC ring in the direct Shared RAM region (fitting cleanly inside 2 KB on Pico 2 and scaling with optional large buffers on 512 KB PSRAM), verified across Host Linux, QEMU Cortex-M33 (SRAM & PSRAM), Pico 2 (ARM & RISC-V), and RP2350-PiZero (ARM & RISC-V).

| Capability | Non-PSRAM (`mmu-pico2-smp-8.x`) | 8 MB PSRAM (`cortex-m33-pico2-smp-8.x`) |
|---|---|---|
| **Max concurrent `spawn` slots** | `kMaxActiveApps = 16` (~4–8 practical in SRAM) | `kMaxActiveApps = 16` (12–16 practical) |
| **Direct Shared RAM size** | **2 KB** (`2,048 B`, Tier 0 SRAM) | **0.5 MB** (`512 KB`, QMI PSRAM `0x11180000–0x111FFFFF`) |
| **Direct Shared RAM latency** | **~8 ns** (native SRAM, 0 TLB traps) | **~40 ns** (cached QMI PSRAM, 0 TLB traps) |
| **Named sub-segments (`agy_shm_*`)** | Up to 16 segments, 32 B alignment | Up to 16 segments, 32 B alignment |
| **Virtual SHM (`tlb_shm_*`, 4 KB pages)** | Top 1 MB VRAM (`0x61F00000–0x61FFFFFF`) | Top 1 MB VRAM (`0x6FF00000–0x6FFFFFFF`) |
| **Tier-1 PSRAM DMA swap remaining** | N/A (SD swap) | **6,112 KB (~5.97 MB)** at `0x11200000–0x117F7FFF` |

---

# 2. Comparison With the Main Project (`rp2350-unix-lite`)

Both repositories already contain a mature `spawn` command and POSIX named SHM engine in `tests/rp2350-unix-lite/main.cpp` and `tlb_smmu/src/tlb_shm.c`:

| Feature | `rp2350-unix-lite` | `agy-shlib` before | `agy-shlib` now |
|---|---|---|---|
| **Multi-app launch** | `spawn b1 b2 ...` (background, returns immediately to shell) | `demo [a1 a2]` (2 fixed apps, blocking, no args) | `spawn [-w] <spec1> [; <spec2> ...]` + simple `spawn a1 a2 ...` (background by default, `-w` to wait) |
| **Per-app params + libs** | `spawn` passes `argv[0]` only | `run` / `<app> [p1 ...] [(lib1, ...)]` | Full `<app> [p1 ...] [(lib1, ...)]` per spawned app! |
| **Job management** | `ps`, `kill <pid\|name\|all>`, `sys_should_stop()` | `ps` (active `app_instance`s only) | Enhanced `ps`, `wait [pid\|all]`, `kill <pid\|name\|all>`, `agy_should_stop()` |
| **Virtual SHM (`tlb_shm`)** | `sys_shm_open/close/unlink` (top 1 MB VRAM, 4 KB pages, ~2.1 µs trap) + `shm` cmd | Linked via `libtlb_smmu` (`tlb_shm.c`) but not exported in `AGY_EXP` | Export `tlb_shm_open/close/unlink` in `AGY_EXP` + inspect in `shm` |
| **Direct zero-trap Shared RAM** | None (all SHM goes through Soft-TLB) | None | **2 KB SRAM** (non-PSRAM) / **0.5 MB PSRAM** (`0x11180000`), raw + 32 B-aligned named `agy_shm_*` API + `shm` cmd |

---

# 3. `spawn` Command & Background Job Manager

## 3.1 Command-Line Syntax

`spawn` harmonizes the classic `rp2350-unix-lite` multi-app shorthand with `agy-shlib`'s `<app> [p1 p2 ... pn] [(lib1, lib2, ... libn)]` convention:

```text
# 1. Classic unix-lite shorthand (no ';' present):
#    Each bare token starts a new app; an optional '(lib1, ...)' attaches to the preceding app.
spawn app_prod app_cons
spawn app_alpha app_beta app_gamma
spawn app_work (libwork) app_pair (libpair_a, libpair_b, libpair_c)
spawn app_work(libwork) app_cons

# 2. General form (';' separates apps so every app can carry main() parameters AND libs):
spawn app_prod --count 64 (libdsp) ; app_cons --count 64
spawn app_alpha p1 p2 (libdsp) ; app_beta p3 (libdsp)

# 3. Synchronous wait mode ('-w' or '--wait'):
#    Launches all apps concurrently and blocks until all exit, reporting exit codes + ms.
spawn -w app_prod --count 32 ; app_cons --count 32
```

### Parsing Rules (`agy_shell.cpp`)
1. Strip `spawn`, then check whether the first token is `-w` or `--wait` (`bool wait_all`).
2. **If `;` appears anywhere in the remainder:** split on `;` (ignoring empty trailing clauses) and feed each clause directly into the existing **`parse_app_line()`** parser (`<app> [p1 ...] [(lib1, lib2, ...)]`).
3. **If no `;` appears, but a word after the first one, outside `(...)`, begins with `-`:** the whole line is **one** app with its parameters, as in `spawn app_prod --forever --seg live_r`.
4. **If no `;` appears otherwise:** scan left-to-right:
   - Each non-`(` token creates a new `shell_spawn_spec` (`app_argv = {tok}`, `app_argc = 1`, `lib_count = 0`).
   - If the token ends with `(` (e.g. `app_work(libwork)`) or the next non-whitespace char is `(`, parse the parenthesized comma/space-separated library list and attach it to the current `shell_spawn_spec`.
   - Reject unmatched `(`, stray `)`, nested `(`, or `0` apps with a clear usage message.
5. Maximum apps per `spawn` command: `kMaxBatch = 16` (`reloc::kMaxActiveApps`).

## 3.2 Companion Job-Control Shell Commands

| Command | Behavior |
|---|---|
| `spawn [-w] [-p] <app1> [app2 ...]` | Launch 1..16 apps concurrently in background (`-w` waits until all exit; `-p` prints, before they start, the addresses and caches of each app and its libraries: `README.md`, section 9.4). Supports `;` separator for per-app `main()` params and `(lib1, ...)` library lists. While several apps run, each line that they print begins with `[pid app_name]` (README, section 9.5). |
| `ps` | First reaps any finished background stacks, then prints a job table: `PID`, `ASID`, `STATE` (`RUN`/`STOPPING`/`DONE`), `LIBS` (how many), `CODE_XIP`, `NAME`. |
| `wait [pid \| all]` | Blocks until the specified `pid` (or all active background jobs when omitted / `all`) finishes, reaps stacks, and prints exit codes & elapsed time. Returns `0` if all waited jobs exited with `rc == 0`, non-zero otherwise. **`Ctrl-C` ends the waiting; the jobs go on** (the same for `spawn -w`). What you type meanwhile is kept for the prompt. |
| `kill <pid \| name \| all>` | Sets the cooperative stop flag for matching running job(s) so `agy_should_stop()` returns `1`. Prints how many jobs were signaled. An app that never looks at `agy_should_stop()` does not end. |
| `demo [app1 app2]` | Runs two apps at the same time and waits for both. It has its own code, not that of `spawn`: `Ctrl-C` does not end the waiting. |

## 3.3 Background Job Table & SMP Lifecycle

```cpp
struct bg_job {
    uint32_t                  pid{0};          // Monotonically increasing PID (1, 2, ...)
    uint8_t                   asid_slot{0};    // loader app_instance::asid_slot
    uint8_t                   state{kJobFree}; // kJobFree, kJobRunning, kJobDone (not yet reaped)
    uint8_t                   stopping{0};     // kill was asked for (shown by ps)
    uint8_t                   nlibs{0};        // Shown by ps
    int                       rc{0};           // Exit code returned by app_entry()
    uint32_t                  t0_ms{0};        // Launch timestamp (sysclock ms)
    uint32_t                  dt_ms{0};        // Runtime duration when finished
    uint32_t                  code_xip{0};     // Shown by ps
    uint32_t                  globals_va{0};
    char                      name[64]{};      // Resolved .elf filename
    agy::reloc::app_instance* app{nullptr};    // Owned while state == running
    void*                     stack_buf{nullptr}; // 8 KB Tier 0 SRAM stack (freed by reaper!)
    char*                     arg_buf{nullptr};   // Heap copy of app_argv strings (freed by reaper!)
    char*                     argv_ptrs[16]{};   // The name and up to 15 parameters
    int                       argc{0};
    alignas(os::rtos::thread) uint8_t thr_storage[sizeof(os::rtos::thread)]{};
    os::rtos::thread*         thr{nullptr};
};
```

### Critical Invariants for Zero Races & Zero Memory Leaks

1. **All-at-once load before thread start (atomic Mode A → Mode B transition):**
   Inside `spawn_apps(specs, count, wait_all)`:
   - Lock `s_loader_mtx`.
   - Call `reap_finished_jobs()` first to reclaim SRAM stacks from any previously exited background apps.
   - Load **all** `specs[0..count-1]` via `s_loader.load_app(..., specs[i].lib_count, specs[i].lib_names)` while holding `s_loader_mtx`.
     - If loading app `k` fails, cleanly unload apps `0..k-1`, unlock `s_loader_mtx`, and return an error (no half-started batch).
     - Loading all apps before launching guarantees that single-copy shared libraries upgrade their Adaptive SRAM Veneers **Mode A → Mode B (per-ASID)** *before* any concurrent worker thread enters the shared library!
   - Clear each app's stop flag (`agy::clear_app_stop(app->tlb_space)`), copy `app_argv` into a small `arg_buf` (because the shell's line buffer will be overwritten as soon as `spawn` returns!), allocate an `8 KB` `mem_tier::sram_only` stack, and construct the `os::rtos::thread` in `thr_storage`.
   - Unlock `s_loader_mtx`.
   - If `wait_all == true`, call `wait_jobs()` on the launched PIDs; otherwise print `[pid=... asid=...] started '...'` and return immediately to the shell prompt.

2. **Safe Worker Exit & Deferred Stack Reaping:**
   ```text
   Worker thread (Core 0 or Core 1):
     1. tlb_uos_bind_thread(self, app->tlb_space); tlb_activate(app->tlb_space);
     2. rc = agy::run_loaded_app(*app, job->argc, job->argv_ptrs);
     3. tlb_activate(tlb_global_space()); tlb_uos_unbind_thread(self);
     4. Lock s_loader_mtx:
          agy::clear_app_stop(job->app->tlb_space);
          s_loader.unload_app(job->app);   // Releases ASID, CoW pages, app globals, veneers!
          job->app   = nullptr;
          job->rc    = rc;
          job->dt_ms = now() - job->t0_ms;
          job->state = kJobDone;
        Unlock s_loader_mtx.
     5. Return from thread function (stack still valid until joined!).

   Reaper (called before every shell command, and in ps / wait / spawn / run / demo;
   not while the prompt waits):
     For each slot where state == kJobDone:
       job->thr->join();
       job->thr->~thread();
       global_mem().free(job->stack_buf);
       global_mem().free(job->arg_buf);
       clear slot (state = kJobFree).
   ```
   - Because `unload_app()` runs immediately on exit (before reaping), ASIDs, shared-lib refcounts, Mode B → Mode A downgrade, and Flash eviction slots are freed right away, while the `8 KB` thread stack is safely freed only *after* `thr->join()` completes — guaranteeing **0 bytes leaked** and zero use-after-free on stack memory!

3. **Core-1 Flash XIP-Off Safety During Concurrent `spawn`:**
   `rp_flash_exec()` in `agy-shlib/core/main.cpp` already brackets every `mu_flash_run()` with `tlb_uos_core1_park_request()` / `tlb_uos_core1_park_release()`. Thus, cold-linking a newly spawned app on Core 0 while existing spawned apps execute out of Flash XIP or read direct QMI PSRAM on Core 1 is already hardware-safe on RP2350!

4. **Cooperative Stop (`int agy_should_stop(void)`):**
   - Maintained in `cpp_runtime.cpp` as a lock-free table of 16 atomics, `s_stop_spaces[kMaxActiveApps]`. An entry holds the address space (`tlb_space`) of an app that must stop.
   - `agy::set_app_stop(const void* tlb_space)` writes the entry; `agy::clear_app_stop(const void* tlb_space)` takes it out, when an app starts and when it ends.
   - `extern "C" int agy_should_stop()` returns 1 if `tlb_current_space()` is in the table, and 0 if it is not, or if the thread belongs to no app.
   - Works identically from an app's main thread and from any child `agy::rtos::Thread` / `std::thread` spawned by that app on either core, without a lock.

5. **`flash-clear` & `rm` Protection:**
   - `flash-clear` refuses if `loader->active_app_count() > 0` (already enforced).
   - `rm` continues to work on idle files and skips Flash pruning while any app is active.

6. **Concurrency Headroom:**
   - **Non-PSRAM Pico 2 (256 KB ARM / 228 KB RISC-V arena):** Each spawned app uses an `8 KB` SRAM stack, `~4 KB` app globals, and ~1–4 L2 tables (2–8 KB) → **4–8 concurrent apps** fit comfortably.
   - **PSRAM RP2350-PiZero (384 KB ARM / 356 KB RISC-V arena, 0 B SRAM L2):** Easily runs **12–16 concurrent apps** (`kMaxActiveApps = 16`).

---

# 4. Inter-App Shared RAM Region (`2 KB` Non-PSRAM / `0.5 MB` PSRAM)

## 4.1 Physical Memory Map

### A. Non-PSRAM (`mmu-pico2-smp-8.x`, Pico 2 / WeAct)
- **Size:** **`2 KB` (`2,048 B`)**
- **Placement:** Fixed `alignas(32)` static SRAM region inside `core/agy_shm.cpp` (`static uint8_t s_default_sram[kNonPsramBytes]`) — outside the dynamic `mem_mgr` arena so it costs **0 B** of dynamic arena accounting (`sram_used_bytes == 0` when idle!) and represents `< 0.4%` of the RP2350's 520 KB SRAM.
- **Properties:** ~8 ns zero-trap direct access from both cores; native ARM `LDREX`/`STREX` and RISC-V atomics work directly; always accessible even during QSPI Flash writes.

### B. 8 MB QMI PSRAM (`cortex-m33-pico2-smp-8.x` & `agy-psram-arm`)
- **Size:** **`0.5 MB` (`512 KB`, `524,288 B`)**
- **Placement:** Carved cleanly from 8 MB QMI PSRAM at **`0x11180000`–`0x111FFFFF`**, shifting `TLB_PSRAM_SWAP_OFF` from `0x180000` to **`0x200000`** (`CMakeLists.txt` + `mem_mgr.cpp`):

```text
+-----------------------------------------------------------------------------+
| 8 MB QMI QSPI PSRAM Layout (0x11000000 - 0x117FFFFF, cached alias)          |
+--------------------------+---------+----------------------------------------+
| 0x11000000 - 0x1107FFFF  |  512 KB | libtlb_smmu L2 tables (256 MB VRAM)    |
| 0x11080000 - 0x1117FFFF  | 1024 KB | Tier 1 Dynamic PSRAM Pool (mem_mgr)    |
| 0x11180000 - 0x111FFFFF  |  512 KB | Direct Inter-App Shared RAM (0.5 MB)   | <-- NEW
| 0x11200000 - 0x117F7FFF  | 6112 KB | Tier-1 Fast PSRAM Swap (DMA 0x15200000)|
| 0x117F8000 - 0x117FFFFF  |   32 KB | Swap bitmap (1 GB combined swap)       |
+--------------------------+---------+----------------------------------------+
```

- **Zero changes to `tlb_smmu/`:** Because `tlb-smmu::tlb-smmu` is a CMake `INTERFACE` library, changing `"TLB_PSRAM_SWAP_OFF=0x180000u"` → **`"TLB_PSRAM_SWAP_OFF=0x200000u"`** in `agy-shlib/CMakeLists.txt` automatically shifts both `rp2350_uos_smp.cpp` (ARM) and `rp2350_uos_smp_rv.cpp` (RISC-V)!
- **Fast swap impact:** Only 512 KB less PSRAM swap (`6,624 KB → 6,112 KB`, still nearly **6 MB** of ~130 µs DMA Tier-1 swap).

## 4.2 RP2350 Hardware Coherency & Atomics Rules (CRITICAL for 0.5 MB PSRAM)

1. **Shared 16 KB QMI XIP Cache:** Both RP2350 cores share the same on-chip XIP cache, so Core 0 and Core 1 automatically observe coherent cached PSRAM (`0x11180000`–`0x111FFFFF`) when paired with standard memory barriers (`__atomic_thread_fence(__ATOMIC_SEQ_CST)` / `dmb ish` / `fence rw,rw`).
2. **NO raw hardware `LDREX`/`STREX` or RISC-V `LR`/`SC` in QMI PSRAM:** RP2350's QMI PSRAM controller does not support exclusive monitors. However, **`agy-shlib/core/atomic_rt.cpp` ALREADY handles `0x11000000` PSRAM addresses safely** inside **`agy_count_add()`** and **`agy_count_cas()`** by serializing PSRAM RMWs under SIO spinlock 31 (`tlb_port_lock()`) on **both ARM and RISC-V**!
3. **Recommended synchronization patterns in Direct Shared RAM:**
   - **Lock-free SPSC ring buffer** (producer writes `head`, consumer writes `tail`, fenced with `__atomic_thread_fence(__ATOMIC_SEQ_CST)`) — works natively at full speed in both 2 KB SRAM and 512 KB PSRAM!
   - **Multi-producer / shared counters:** use `agy_count_add(&val, delta)` / `agy_count_cas(&val, &exp, want)` (already exported in `AGY_EXP`!) or `agy::rtos::Mutex` / `agy_wake` / `agy_wait_*` (whose mutex/waitlist control structures live in Tier 0 SRAM!).
4. **Flash XIP-off safety:** `rp_flash_exec()` parks Core 1 in SRAM during every `mu_flash_run()`, so Core 1 never touches `0x11180000` while QMI XIP is momentarily disabled.

## 4.3 Dual Shared-Memory API (Direct Shared RAM + Virtual `tlb_shm`)

### A. Direct Physical Shared RAM (`core/agy_shm.{hpp,cpp}`, exported in `AGY_EXP` & `examples/agy_rt.h`)

Supports **both** raw flat region access **and** POSIX-like 32-byte-aligned named sub-segments inside the `2 KB` (non-PSRAM) / `512 KB` (PSRAM) region:

```c
#define AGY_SHM_CREAT (1u << 0) /* create named segment if it does not exist */
#define AGY_SHM_EXCL  (1u << 1) /* with CREAT: fail if segment already exists */
#define AGY_SHM_TRUNC (1u << 2) /* zero existing segment on open */

/* 1. Raw Direct Shared RAM region (2 KB SRAM on non-PSRAM, 512 KB PSRAM on PSRAM) */
void*  agy_shm_base(void);
size_t agy_shm_size(void);

/* 2. Named sub-segments inside the Direct Shared RAM region (32-byte aligned, max 16) */
void*  agy_shm_open(const char* name, size_t bytes, uint32_t flags);
int    agy_shm_close(const char* name);
int    agy_shm_unlink(const char* name);

/* 3. Cooperative stop check for background `spawn` jobs (signaled by `kill`) */
int    agy_should_stop(void);
```

**Allocator & Semantics (`core/agy_shm.cpp`):**

- Two small tables in **Tier 0 SRAM**, also on PSRAM boards: `s_slots[16]` (name, place, size rounded up to 32 B, number of users, "removed") and `s_refs[48]` (which app has which segment open).
- **First-fit 32-byte-aligned sub-allocator** inside `[base, base + size)`:
  - Unlike 4 KB-paged `tlb_shm`, a 128-byte or 1,536-byte segment fits easily inside the **2 KB** non-PSRAM region without wasting a full 4 KB page!
  - All operations are protected by an `os::rtos::mutex` (on RP2350) / lock hook (on Host/QEMU).
- **How long a segment lives (as in POSIX):**

| What happens | What it does |
|---|---|
| `agy_shm_open(name, bytes, AGY_SHM_CREAT)` | Makes a segment filled with zeros, or opens the one that is there, **with what it holds** (`bytes` must not be more than its size) |
| `agy_shm_close(name)` | This app no longer uses it. The segment and its contents stay, so a producer may end before the consumer starts |
| `agy_shm_unlink(name)`, `shm rm`, `shm clear` | **The name goes at once, the memory only when nobody has the segment open.** Until then `shm` shows `(removed, still open)`. A new segment with the same name gets memory of its own |
| An app ends, also after `kill` or an exception, without closing | Its segments are closed for it. They are not removed |

- A size that does not fit, also one near 4 GB, gives `nullptr`.
- **Note on mixing Raw vs. Named usage:** Raw `agy_shm_base()` starts at offset `0` of the region; apps using named segments (`agy_shm_open`) should not simultaneously overwrite raw offsets unless they coordinate offsets (or reserve offset `0` via a named segment like `"raw"`).

### B. Existing Virtual 1 MB SHM from `libtlb_smmu` (Also Exported!)

Already compiled into `agy-shlib` via `tlb_smmu/src/tlb_shm.c`, now exported in `cpp_runtime.cpp` (`AGY_EXP`) and declared in `examples/agy_rt.h`:

```c
#define TLB_SHM_CREAT (1u << 0)
#define TLB_SHM_EXCL  (1u << 1)
#define TLB_SHM_TRUNC (1u << 2)

void* tlb_shm_open(const char* name, size_t bytes, uint32_t flags);
int   tlb_shm_close(const char* name);
int   tlb_shm_unlink(const char* name);
```

- Lives in the top **1 MB** of the `libtlb_smmu` virtual window (`0x61F00000–0x61FFFFFF` on non-PSRAM, `0x6FF00000–0x6FFFFFFF` on PSRAM).
- 4 KB page-granular with automatic trailing 4 KB guard page, demand-zero allocation, SD swap backing (so even non-PSRAM Pico 2 can share > 2 KB virtually), and SIO-spinlock-coherent `LDREX`/`STREX`.

### C. Shell Command: `shm`

```text
shm                 # Show Direct Shared RAM (2 KB SRAM or 512 KB PSRAM) + Virtual TLB SHM
shm rm <name>       # Unlink <name> (searches Direct Shared RAM first, then Virtual TLB SHM)
shm clear           # Unlink all Direct + Virtual SHM segments (open ones: see the table above)
```

Example output on RP2350-PiZero (PSRAM):
```text
Direct Shared RAM (PSRAM): 0x11180000 - 0x111FFFFF (512 KB total, 1088 B used)
  NAME              ADDR        SIZE      REFS
  ipc_ring          0x11180000    1088 B     2
Virtual TLB SHM (VRAM):    0x6FF00000 - 0x6FFFFFFF (1024 KB total, 0 KB used)
  (no active virtual TLB SHM segments)
```

Example output on Pico 2 (non-PSRAM):
```text
Direct Shared RAM (SRAM):  0x2001D200 - 0x2001D9FF (2 KB total, 1088 B used)
  NAME              ADDR        SIZE      REFS
  ipc_ring          0x2001D200    1088 B     2
Virtual TLB SHM (VRAM):    0x61F00000 - 0x61FFFFFF (1024 KB total, 0 KB used)
  (no active virtual TLB SHM segments)
```

---

# 5. Example Producer / Consumer IPC Apps (`app_prod` + `app_cons`)

To prove `spawn`, per-app `main(argc, argv)` parameters, `agy_should_stop()`, and both **2 KB SRAM** and **512 KB PSRAM** direct Shared RAM end to end, there are three small files in `agy-shlib/examples/`:

1. **`examples/ipc_shm_demo.hpp`** — the ring, 1,088 bytes, so it fits in the **2 KB** of a board without PSRAM:
   ```cpp
   struct alignas(32) Ring {
       uint32_t          magic;         // "AGYI"
       volatile uint32_t head;          // written only by app_prod
       volatile uint32_t tail;          // written only by app_cons
       volatile uint32_t prod_ready, cons_ready, target_count;
       volatile uint32_t prod_done;     // 1: all sent, 2: stopped before the end
       volatile uint32_t checksum_errs, prod_core, cons_core;
       volatile uint32_t cons_done;     // 1: a consumer has read it to its end
       uint32_t          reserved[5];
       Slot              slots[16];     // 64 B each: number, length, sum, core, 48 B of data
   };
   ```
2. **`examples/app_prod.cpp`:** `--count <N>` (32), `--seg <name>` (`ipc_ring`), `--forever` (until `kill`), `--sleep <ms>` (a wait between two messages), `--unlink` (remove the name at the end). Writes the messages, closes the segment and returns 0; 2 if the ring stays full for 15 seconds, 1 if there is no memory for the ring.
3. **`examples/app_cons.cpp`:** `--count <N>`, `--seg <name>`, `--forever`, `--unlink` (remove the name at the end). Checks the number and the sum of each message. Returns 0 only if all were right, 2 if not, or if they have not all come after 15 seconds, and 1 if there is no ring.

**The ring of an earlier run.** A segment outlives its apps, so the second `spawn app_prod app_cons` finds the old ring. These rules keep it from being taken for new:

- **The producer** replaces a ring that a producer has finished: it closes it, removes the name and makes a new one. The new ring starts with zeros.
- **The consumer** reads a finished ring only if it is complete (`prod_done` = 1) and nobody has read it (`cons_done` = 0). Otherwise it waits for the next producer.
- In 2 KB there is room for one ring. So an app that gets no memory tries again for a second: the other app may be about to close the old ring (`ipc::open_ring`).

Your own apps need rules of this kind too, or a new name for each run, or `--unlink` at the end.

### Example Interactive Usage on RP2350 UART0 Shell

```text
# 1. Launch producer + consumer concurrently in background (unix-like!):
agy-arm:/# spawn app_prod app_cons
  started [pid=1 asid=1] 'app_prod-arm.elf'
  started [pid=2 asid=2] 'app_cons-arm.elf'
  spawned 2 app(s) in background (use 'ps', 'wait', or 'kill <pid|name|all>')

agy-arm:/# ps
agy-arm:/# shm
agy-arm:/# wait

# 2. Launch with per-app main() parameters and wait synchronously:
agy-arm:/# spawn -w app_prod --count 256 ; app_cons --count 256 --unlink

# 3. Long-running background producer stopped cleanly with `kill`:
agy-arm:/# spawn app_prod --forever
agy-arm:/# ps
agy-arm:/# kill app_prod
agy-arm:/# wait
```

---

# 6. Files and Tests

## 6.1 Files in Both Repositories

| File | Action | Purpose |
|---|---|---|
| `agy-shlib/core/agy_shm.hpp`, `agy_shm.cpp` | **Add** | Direct Shared RAM manager (`2 KB` SRAM / `512 KB` PSRAM): raw + 32 B-aligned named segments + `shm` introspection |
| `agy-shlib/core/mem_mgr.hpp`, `mem_mgr.cpp` | **Modify** | Reserve `512 KB` (`0x11180000`–`0x111FFFFF`) in `ext_ram_layout::ipc_shm_addr`/`ipc_shm_bytes`, shift `swap_addr` to `0x11200000` |
| `agy-shlib/CMakeLists.txt` (both repos) | **Modify** | Set `TLB_PSRAM_SWAP_OFF=0x200000u`, add `core/agy_shm.cpp`, build `app_prod-<arch>.elf` & `app_cons-<arch>.elf` |
| `agy-shlib/core/cpp_runtime.hpp`, `cpp_runtime.cpp` | **Modify** | Export `agy_shm_*`, `tlb_shm_*`, and `agy_should_stop` in `AGY_EXP`; add `set_app_stop()` / `clear_app_stop()` |
| `agy-shlib/examples/agy_rt.h` | **Modify** | Declare `agy_shm_*`, `tlb_shm_*`, and `agy_should_stop()` for `.elf` and `.lib` modules |
| `agy-shlib/core/agy_shell.hpp`, `agy_shell.cpp` | **Modify** | Add `spawn [-w]`, `wait`, `kill`, `shm [rm\|clear]`, and enhanced `ps` |
| `agy-shlib/core/main.cpp` (both repos) | **Modify** | Init `agy::shm` (`2 KB` SRAM vs `512 KB` PSRAM), add `s_loader_mtx` + `bg_job[16]` background job manager + reaper |
| `agy-shlib/examples/ipc_shm_demo.hpp`, `app_prod.cpp`, `app_cons.cpp` | **Add** | Example producer/consumer IPC apps verifying Shared RAM, params, and `agy_should_stop()` |
| `agy-shlib/tests/Makefile`, `test_agy_loader.cpp`, `qemu/qemu_main.cpp`, `board/board_test.cpp` | **Modify** | Unit + live QEMU (SRAM 2 KB & PSRAM 512 KB) + real Pico 2 & RP2350-PiZero hardware tests |

## 6.2 What Is Tested

1. **Host Linux Suite (`make -C agy-shlib/tests test`):**
   - Unit-test `agy_shm` in both **2 KB** (non-PSRAM) and **512 KB** (PSRAM) modes: raw base/size, 32-byte alignment, `CREAT`/`EXCL`/`TRUNC`, exhaustion boundary (`> 2 KB` rejected cleanly on non-PSRAM, `256 KB` succeeds on PSRAM), `close` persistence, `unlink` reclamation, and `clear`.
   - Unit-test `spawn` parser: `spawn a b`, `spawn a (l1) b (l2)`, `spawn a p1 p2 (l1) ; b p3 (l2, l3)`, `spawn -w ...`, malformed syntax rejection, plus `wait`, `kill`, and `shm` shell commands.
   - Verify `app_prod-{arm,riscv}.elf` and `app_cons-{arm,riscv}.elf` link cleanly with zero unresolved symbols and zero SRAM/PSRAM leaks.
2. **QEMU ARM Cortex-M33 (`make -C agy-shlib/tests qemu-test`):**
   - **SRAM-only (2 KB direct SRAM):** verify `agy_shm_size() == 2048`, run `spawn app_prod --count 64 ; app_cons --count 64 --unlink` + `wait`, verify `shm`, verify `kill` stops `app_prod --forever`, verify `tlb_shm_open/unlink`, and check `sram_used_bytes == 0`.
   - **8 MB PSRAM (512 KB direct PSRAM at `0x11180000`):** verify `agy_shm_size() == 524288`, run `app_prod` + `app_cons`, verify a 256 KB named segment succeeds in PSRAM, and confirm 0 leaks + ≥ 2 KB main stack headroom.
3. **Live RP2350 Hardware (`-DAGY_BOARD_TEST=ON`, SWD-only):**
   - Run full board self-test on **Pico 2** (ARM & RISC-V, verifying 2 KB direct SRAM + dual-core `spawn` IPC) and **Waveshare RP2350-PiZero** (ARM & RISC-V, verifying 512 KB direct PSRAM + dual-core `spawn` IPC + zero Flash-write interference when spawning while another app runs on Core 1).

## 6.3 Results (2 January 2027)

| Where | Result | Main stack never used |
|---|---|---:|
| PC, both projects | **1,844 passed, 0 failed** | |
| QEMU, Arm, without PSRAM | **115 passed, 0 failed** | more than 2 KB |
| QEMU, Arm, 8 MB PSRAM | **117 passed, 0 failed** | more than 2 KB |
| Pico 2, Arm | **72 passed, 0 failed** (before the 12 newest checks) | 3,444 B |
| Pico 2, RISC-V | **71 passed, 0 failed** (before the 12 newest checks) | 3,120 B |
| WeAct RP2350B, Arm | **84 passed, 0 failed** | 3,644 B |
| WeAct RP2350B, RISC-V | **83 passed, 0 failed** | 3,072 B |
| RP2350-PiZero, Arm | **84 passed, 0 failed** | 3,644 B |
| RP2350-PiZero, RISC-V | **83 passed, 0 failed** | 3,072 B |

Four of the checks are for faults that the first version had: the second run of `app_prod` and `app_cons` read the old ring; `shm rm` gave away memory that an app was still using; a full card made the database say that a library did not exist; and an import slot was changed in several writes while the other core could be in it.
