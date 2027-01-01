---
title: "How SRAM, Flash and microSD Work with VRAM on Raspberry Pi Pico 2 (no PSRAM, 4 MB Flash)"
subtitle: "Pico 2 / WeAct no-PSRAM port: 32 MB VRAM window, 48 SRAM 2 KB tables (96 KB), shared SRAM arena, streamed flash app cache and fixed-VA shared libraries"
date: "17 December 2026"
---

> **Board profiles note:** This tree builds two no-PSRAM profiles from the same source and the selected JSON: **`pico2`** (default; standard Raspberry Pi Pico 2, RP2350A, 520 KB SRAM, 4 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config.json`) and **`weact-rp2350`** (WeAct RP2350B, 520 KB SRAM, 16 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config-weact-rp2350.json`). Both use microSD on **SPI0 GPIO16-19 (12 MHz)**; PSRAM-dependent features (PSRAM app area, PSRAM fast swap tier, PSRAM heap, PSRAM library windows) are **disabled** by `PICO2_NO_PSRAM=1`. Both profiles enable the **streamed flash app cache** (SCL patch 0007; code/exports in flash XIP, globals in the 24 KB SRAM cache-globals region) and the **FK_LIBFILE `.lib` cache**; `weact-rp2350` also enables **flash data files** (`flash put`, `sys_flash_map`/`mmap`) in its 12 MB app store at `0x10400000`, while `pico2` keeps data files disabled and uses its 1 MB app store at `0x10300000` for app/unit/libfile entries. Both have a **32 MB VRAM window** with **48 SRAM 2 KB page tables (96 KB)**, SHM at `0x61F00000` (1 MB) and the 4 MB fixed shared-library data window at `0x61B00000`–`0x61EFFFFF`. Both share one SRAM arena between TLB frames and the process pool with a 64 KB TLB floor (`frames_min_kb=64`). Unless stated otherwise, numbers below are the `pico2` profile: `max_procs = 3`, defaults 8 KB main stack / 4 KB heap / 2 KB thread stack, SRAM configured pools 160 KB ARM / 128 KB RISC-V, arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). The `weact-rp2350` profile has `max_procs = 5`, defaults 12/6/3 KB, `uos_threads_per_proc = 2`, SRAM configured pools 160 KB ARM / 128 KB RISC-V, arena 224 KB ARM / 192 KB RISC-V (56 / 48 frames), 16 MB Flash, and a 12 MB app store at `0x10400000`; 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). Default 64-seed image ends (measured before 25 December 2026): `pico2` ARM `0x100fd9d0`, RISC-V `0x101106b8`; `weact-rp2350` ARM `0x100fe4d0`, RISC-V `0x10111228`; the `--all` (76-seeded-file) build ends at `0x1013b4c8` / `0x1014daf0` (pico2 ARM / RISC-V) and `0x1013bff0` / `0x1014e660` (WeAct); `rv_sup_xip` is in a 64 KB slot at `0x102F0000`. See [`README-PICO2.md`](README-PICO2.md) for the full profile summary. Build with `cmake --preset weact-arm` / `weact-riscv` or `./shell.sh --board weact-rp2350 --root arm|riscv`.


# 1. The one-paragraph answer

The **SMMU** in `libtlb_smmu` is a *software* memory management unit, not an
Arm hardware SMMU. The RP2350 has neither a hardware MMU nor a hardware SMMU.
`libtlb_smmu` turns the 32 MB range `0x60000000`–`0x61FFFFFF` into a **trap
window** using the MPU (Cortex-M33) or PMP entries (Hazard3 RISC-V).
Every load/store inside it faults; the handler decodes the instruction,
translates the virtual address, ensures the 4 KB page is in a **real SRAM
frame**, performs the access there, advances `PC`, and returns.

**VRAM is only a view.** The CPU never reads or writes VRAM data directly in
PSRAM or on the SD card; live virtual pages exist only in the shared SRAM
arena (floor 64 KB, 56 frames Pico 2 ARM / 48 frames Pico 2 RISC-V / 56 WeAct
ARM / 46 WeAct RISC-V when the process pool is empty).

* **Both roots run OS code XIP from flash** (only `libtlb_smmu`'s hot code
  and the SRAM flash writer are copied to SRAM; there is no PSRAM bring-up).
* **No PSRAM on standard Pico 2.** The upstream PSRAM layout (L2 tables,
  app area, library windows, PSRAM heap and fast swap tier) is disabled by
  `PICO2_NO_PSRAM=1`. The **48 L2/VMA page tables (48 × 2 KB = 96 KB) live in
  SRAM** (`g_l2_sram`), covering the 32 MB virtual window
  (`0x60000000`–`0x61FFFFFF`; 27 MB private/general, 4 MB fixed shared-library
  data window at `0x61B00000`–`0x61EFFFFF`, 1 MB SHM at `0x61F00000`).
* **Flash (4 MB)** holds the kernel image (~0.99 MB ARM / ~1.06 MB RISC-V with
  the default 64 seeds), `rv_sup_xip` in its 64 KB slot at `0x102F0000`, and a
  **1 MB app store** at `0x10300000` holding the streamed flash app cache,
  `.lib` copies and fixed-VA shared units; flash data files are disabled on
  `pico2` (enabled on WeAct's 12 MB store).
* **microSD** over SPI0 (GPIO16 MISO, GPIO17 CS, GPIO18 SCK, GPIO19 MOSI,
  12 MHz): FAT32 Partition 1 (apps, `.lib` files, user files) and optional raw
  swap Partition 2 (1 GB). Without Partition 2 the OS runs with the arena's
  resident frames only.
* **SRAM (520 KB)** holds the process table (up to `max_procs = 3`), the
  **variable-size process pool** (160 KB ARM / 128 KB RISC-V) in a shared
  **SRAM arena** (224 KB ARM / 192 KB RISC-V, floor 64 KB; 56 / 48 frames),
  48 table slots (96 KB), MMU state, the 32 KB swap bitmap, the 24 KB cache
  globals, the guest supervisor/mailbox, and kernel data/stacks/heap.
* **On both no-PSRAM profiles the streamed flash app cache** links apps and
  their needed libraries into flash extents (code runs XIP; globals in the
  24 KB SRAM cache region; `.unix_share` libraries map fixed data VAs in the
  4 MB window). There is no RAM loader: code runs only from flash, and big
  data lives in VMEM (`docs/big_code_and_data.md`).

# 1.1 Why is there no PSRAM tier on Pico 2?

The standard Raspberry Pi Pico 2 (RP2350A) has **no QSPI PSRAM**; only its
520 KB internal SRAM and 4 MB QSPI Flash are available. The upstream
RP2350-PiZero/RP2350B board had 8 MB of external PSRAM, and the
`psram_flash_apps_design.md` design used it for L2 tables, an app area,
library windows, a heap area and a fast swap tier. In this port:

1. **L2/VMA page tables move into 96 KB of SRAM** (`48 × 2 KB`), limiting
   the virtual window to **32 MB** (27 MB general + 4 MB fixed shared-library
   window + 1 MB SHM) with no PSRAM page walk.
2. **The streamed flash app cache works without PSRAM** (SCL patch 0007):
   code and exports stream directly into the flash app store, globals live in
   a 24 KB SRAM cache-globals region, and `.unix_share` libraries use the
   global fixed-VA units/window.
3. **The 1 MB Pico 2 app store** (`0x10300000`) holds streamed app/unit
   extents, raw `.lib` copies (`FK_LIBFILE`) and shared fixed-VA units;
   `weact-rp2350` uses a 12 MB store and also enables flash data files.
4. **The only swap tier is the optional microSD raw partition** (1 GB over
   SPI0 at 12 MHz); the SRAM arena is shared between TLB frames and the
   process pool (floor 64 KB; 56/48 Pico 2 ARM/RV, 56/48 WeAct ARM/RV frames
   when the pool is empty).
5. **SRAM is the hot tier** for VRAM: each trapped access maps to an SRAM
   frame; dirty evictions go directly to SD when Partition 2 is present.
   Code runs from Flash/SRAM (never VRAM); no PSRAM code region exists.

# 1.2 What does "VRAM access is trapped and emulated" mean?

**Plain English:** the CPU is not allowed to touch the virtual-memory range
directly. When a program tries to read or write there, hardware stops the
instruction *before it happens* and jumps to OS code. That code works out what
the instruction was doing, brings the right real page into SRAM, performs the
read or write itself, and returns as if the instruction had worked normally.

* **Trapped:** MPU/PMP marks `0x60000000`–`0x61FFFFFF` no-access. A load/store
  faults (MemManage / load-store access fault) before reaching the bus.
* **Emulated:** the handler decodes the faulting instruction (load/store, size,
  register, address; FPU `vldr`/`vstr`; atomics `ldrex`/`strex`, LR/SC/AMO),
  translates the page, copies a page from microSD or flash if needed, performs
  the equivalent operation in C on the SRAM frame, advances `PC` past the
  instruction so it is not re-executed, and returns. For an unaligned access
  crossing a page boundary, one handler call splits it into two page accesses.
  Bulk copies use explicit helpers (`tlb_read`/`tlb_write`, guest `VREAD`/
  `VWRITE`) rather than trapping per element.

# 1.3 Does VRAM depend on where the app is loaded or how big it is?

No — VRAM is virtual, so it works regardless of app position or size, as long
as the app uses addresses inside the window and stays within limits:

* The trap window is always `0x60000000`–`0x61FFFFFF` (32 MB): 27 MB
  private/general at `0x60000000`–`0x61AFFFFF`, the 4 MB fixed shared-library
  data window at `0x61B00000`–`0x61EFFFFF` (only `TLB_MAP_LIB` mappings), and
  `0x61F00000`–`0x61FFFFFF` (1 MB global SHM), regardless of where the app's
  code lives (always flash).
* Each process has its own ASID, L1 directory (a 2 KB slot of the SRAM table
  pool, taken at its first mapping) and SRAM pool blocks for heap + stack; two apps using the same VA get
  different SRAM frames.
* On the no-PSRAM profiles the streamed flash cache keeps an app's code and
  ordinary libraries in a flash extent and its globals in a block of the
  24 KB SRAM cache-globals region; heap + main stack come from one SRAM pool
  block (160 KB ARM / 128 KB RISC-V `pico2`; 160/128 KB `weact-rp2350`).
  An app declares its needs with `UNIX_APP_NEEDS`
  (`docs/new_app.md` §13.1; defaults 8/4/2 KB `pico2`, 12/6/3 KB WeAct;
  `mat-arm`/`mat-riscv` declare 16 KB stack).
* Guest apps (other ISA on Core 1) use the same window; faults/syscalls are
  proxied to Core 0 over the mailbox.

Limits and caveats: addresses must be in-window; 8,192 pages (32 MB total);
the shared SRAM arena holds 56 Pico 2 ARM / 48 Pico 2 RV / 56 WeAct ARM /
46 WeAct RV 4 KB frames when the pool is empty (TLB floor 64 KB = 16
frames); swap capacity is the optional raw SD Partition 2 (1 GB), otherwise
only the arena's resident frames; 85 VMAs per address space; global ASID-0
mappings (`.vram_bss`, `tlb_vmalloc_global`, `new[] >= 8 KB`) are visible to
all processes; VRAM is active only after `tlb_uos_smp_init()` installs the
MPU/PMP window.

# 1.4 What is a "slot"? (process table entries, pool blocks and swap slots)

The word *slot* names three related but distinct things in elf-opt.

**Process descriptor (`s_procs[kMaxProcSlots]`, 16 pointers)**: bookkeeping
only, taken from the SRAM pool at admission (936 B `pico2` ARM, 960 B WeAct
ARM, 912 B RISC-V), at most **3 running** (`max_procs = 3`, `guest_max_tasks = 3`
in `os_config.json`). It holds `tlb_space_t` (L1 directory + VMAs + ASID),
thread pointers, pid/name/args, heap region list, tty state, C++/RISC-V
exception state.

**Pool block**: a variable-size block taken from the shared SRAM arena
(`s_sram`, **160 KB ARM / 128 KB RISC-V** `pico2`, **160/128 KB**
`weact-rp2350`, first fit, 32-byte aligned) at `exec`:

```text
cached app (both no-PSRAM profiles):
  Flash app store: FK_APP extent (streamed code + ordinary libraries + globals template)
  24 KB SRAM cache-globals region: app + library globals, lib_hdr_t
  SRAM pool block: heap (4 KB pico2 / 6 KB WeAct; grows) + main stack (8 / 12 KB)

second thread: separate stack block from the pool when created (2 / 3 KB).
```

`UNIX_APP_NEEDS (.stack, .heap, .thread_stack, .flags)` overrides the
defaults; `mat-arm`/`mat-riscv` declare 16 KB stack. Native app heaps grow
when full from the SRAM pool only (no PSRAM heap area); a region completely
freed goes back.

![](diagrams/pool.svg){width=100%}

**Swap slot**: a numbered 4 KB page location in backing storage, allocated
only when a dirty VRAM page is evicted from an SRAM frame. The 32 KB swap
bitmap has room for 262,144 slots; the SD backend reserves the last 256 KB
of Partition 2, so a 1,024 MiB partition gives 262,080 usable slots:

* **SD cold slots:** `0..262,079` on the standard 1,024 MiB raw Partition 2;
  the allocator uses a circular rover. There are **no PSRAM fast slots** on
  Pico 2 (`PICO2_NO_PSRAM=1`).

The PTE records the slot in `backing`; it stays reserved while the page is
mapped so a later eviction of the same page reuses it, and is freed on
`munmap`/`vfree`/exit/`MADV_DONTNEED`.

# 1.5 How SRAM, Flash and the SD card work together for parallel apps

![](diagrams/overview.svg){width=100%}

| Medium | Contribution |
|---|---|
| **Flash (4 MB QSPI, XIP; 16 MB on WeAct)** | Non-volatile firmware and code storage. Kernel image at `0x10000000` (default 64 seeds end at `0x100fd9d0` ARM, `0x101106b8` RISC-V `pico2`; `0x100fe4d0` / `0x10111228` WeAct), `rv_sup_xip` C++ runtime slot at `0x102F0000` (ARM root), plus the app store: **1 MB at `0x10300000` `pico2`** (streamed app cache, `.lib` copies, fixed-VA units; data files disabled) or **12 MB at `0x10400000` `weact-rp2350`** (same + data files). |
| **SRAM (520 KB)** | Active execution/memory: process descriptors from the pool (up to 3 × 936 B `pico2` ARM, 5 × 960 B WeAct ARM; 912 B RISC-V), variable **process pool** (160/128 KB `pico2`, 160/128 KB WeAct) heap/stack of apps, shared **SRAM arena** (224/192 KB `pico2`, 224/192 KB WeAct; 56/48 or 56/48 frames), **48 page tables (96 KB)**, soft-TLBs/L1s/32 KB swap bitmap, **24 KB cache globals**, kernel data, shell/guest-proxy stacks, guest supervisor and 1 KB mailbox at `0x2007F000`. |
| **PSRAM** | **None on standard Pico 2.** PSRAM app area, library windows, heap area and fast swap tier are disabled (`PICO2_NO_PSRAM=1`). |
| **microSD (SPI0 GPIO16-19, 12 MHz)** | **Partition 1 (FAT32):** `.elf` apps, `.lib` libraries, user files, `rx`/`tx` uploads. **Partition 2 (raw swap, optional):** dirty VRAM pages, one 4 KB page = 8 sectors. |

## Scheduling model: native vs guest apps

Both roots compile the same `main.cpp`; `__riscv` selects the RISC-V root.

* **Native apps (root's ISA):** up to `max_procs` (3 `pico2`, 5 WeAct)
  processes. One µOS++ thread per process (main stack from the pool block) is
  created; a second thread via `sys_thread_create` takes a separate
  `thread_stack_kb` (2 KB `pico2`, 3 KB WeAct) pool block when called. Native
  ARM apps may also use the µOS++ API for up to `uos_threads_per_proc` (1
  `pico2`, 2 WeAct) extra threads (stacks from the app heap); native RISC-V
  apps have the C/C++ runtime/newlib but no µOS++ API. Threads are unpinned
  (`AFF = 0+1`) and the SMP scheduler spreads them across both cores.
* **Guest apps (other ISA):** the first guest triggers `core1_enter_guest()`:
  `cpu_online(1, false)` removes Core 1 from µOS++ scheduling (Core 0 runs all
  native threads), the supervisor is copied into SRAM
  (`rv_sup.bin` 6,140 B at `0x2007C000` on ARM root, with its C++/DWARF runtime
  `rv_sup_xip` 38,320 B at `0x102F0000` in flash; or `arm_sup.bin` ~20 KB
  (20,224 B `pico2`, 20,228 B WeAct) at `0x2007A000` on RISC-V root),
  `ARCHSEL` is set (`0x2` ARM→RV32; `0x1` RV32→ARM), Core 1 is reset/launched
  via bootrom FIFO.
* **Guest execution:** the supervisor has a cooperative round-robin scheduler
  for up to `guest_max_tasks` (3 `pico2`, 5 WeAct) tasks; a guest takes the
  first free mailbox task (`p->guest_task`, not its slot index).
  Guest syscalls/VRAM traps go through the SRAM mailbox to Core 0's
  `guest_proxy_func`. Guests have no µOS++ threads (`thread_create` returns
  `-1`), but multiple guests time-share Core 1.
* **True mixed-ISA concurrency:** while Core 1 runs a guest, Core 0 continues
  running the shell and all native µOS++ threads and services RPCs, so a native
  app and a guest app run simultaneously. They share the global 1 MB SHM
  window (`0x61F00000`, ASID 0), atomic ops, FAT32 files and the VRAM backing
  tiers. When the last guest exits, `core1_leave_guest()` halts the supervisor,
  relaunches Core 1 native, sets `cpu_online(1, true)` and IPIs it — no reboot.
* **Flash writes during parallel runs:** a flash transaction borrows a 4 KB
  staging sector from the SRAM pool, takes the flash/loader locks, parks Core 1
  **per XIP-off call** (native: `cpu_online(1,false)` then SRAM spin; guest:
  `sup_halt_req` pause in the supervisor loop, timeout 500 ms aborts the write),
  disables Core 0 interrupts, and restores QMI/XIP state on return. A park
  timeout abandons the write and `exec` refuses the app (no RAM loader).

![](diagrams/multiapp.svg){width=100%}

### A concrete parallel example

On the ARM root:

```text
rp2350-arm:/# spawn prod-arm.elf cons-riscv.elf
```

1. Shell finds two free process-table entries. `exec` opens both `.elf`
   files from FAT32, parses `.unix_needs`, and scans for libraries (`.lib`
   files of each ISA, resolved by undefined symbols). On the active streamed
   cache path each app gets a flash extent + 24 KB SRAM cache globals + a
   pool block for heap/stack; a cache miss links it into a new flash extent,
   and if that fails `exec` refuses the app (no RAM loader).
2. `prod-arm.elf` is native; `cons-riscv.elf` is a guest:
   `core1_enter_guest()` copies `rv_sup` into SRAM, sets `ARCHSEL=0x2`, and
   Core 1 resets into Hazard3; the guest task slot and pool block are
   prepared the same way.
3. Core 0 runs `prod-arm.elf`'s µOS++ thread(s), the shell and the RPC proxy;
   Core 1 runs `cons-riscv.elf` under `rv_sup`. They exchange data via named
   SHM at `0x61F00000`; VRAM faults on Core 1 are decoded by `rv_sup`, sent as
   RPC, and resolved by Core 0's proxy (soft-TLB/L2/frames). Both apps' VRAM
   pages share the arena SRAM frames (56/48 Pico 2 ARM/RV, 56/48 WeAct ARM/RV when idle) and optional SD cold swap.
4. A flash-store diagnostic takes a staging block from the SRAM pool and
   parks Core 1 via `sup_halt_req`; after the write the supervisor resumes
   exactly where it paused. (On Pico 2 only the data-file path is disabled;
   the streamed app cache uses the flash writer.) `ps` lists both
   slots; when the last guest exits, Core 1 rejoins µOS++ SMP and
   `prod-arm.elf` continues.

## 1.5.1 Cross-ISA execution in detail: ARM root runs RISC-V, RISC-V root runs ARM

The boot ROM's `IMAGE_DEF` picks the root ISA once (both cores start as
Cortex-M33 on the ARM root, or both as Hazard3 on the RISC-V root).
After boot, the OS changes **only Core 1's ISA at run time** through the
`ARCHSEL` register (`0x40120158`; status read from `0x4012015C`). Core 0
always stays on the root ISA and owns the OS.

![](diagrams/crossisa.svg){width=100%}

| | **ARM root** (`rp2350-arm:/#`) | **RISC-V root** (`rp2350-riscv:/#`) |
|---|---|---|
| Native ISA (Core 0 + both) | 2× Cortex-M33 | 2× Hazard3 RV32 |
| Guest ISA on Core 1 | Hazard3 RV32 | Cortex-M33 (ARMv8-M, FPU) |
| `ARCHSEL` native / guest | `0x0` / `0x2` (Core 0 stays ARM) | `0x3` / `0x1` (Core 0 stays RISC-V) |
| Guest supervisor | `rv_sup.bin` 6,140 B in SRAM at `0x2007C000` (entry `0x2007C200`, trap vector at base) + `rv_sup_xip` 38,320 B in flash at `0x102F0000` (libsupc++/DWARF unwinder, XIP) | `arm_sup.bin` ~20 KB (20,224 B `pico2`, 20,228 B WeAct) in SRAM at `0x2007A000` (20 KB slot; includes libsupc++, ARM unwinder, C++ runtime) |
| Supervisor stack / mailbox | stack top `0x20080000` (3 KB) / 1 KB mailbox `0x2007F000` (`"RV32"` alive magic) | stack top `0x20080000` (3 KB) / 1 KB mailbox `0x2007F000` (`"ARM3"` alive magic) |
| Guest binary names | `*-riscv.elf` (`e_machine` 243) | `*-arm.elf` (`e_machine` 40) |
| Guest code location | streamed flash extent (`FK_APP`, code XIP; globals in 24 KB SRAM cache) | same |
| Guest libraries | RISC-V `.lib` files cached as `FK_LIBFILE`; ordinary libs in app extent, `.unix_share` as `FK_LIBSHARE` fixed-VA | ARM `.lib` files, same mechanism |
| C++/newlib in guest | `rv_sup` runtime (C++/DWARF exceptions, newlib via RPC) | `arm_sup` runtime (C++/ARM exidx, newlib via RPC) |

### Step-by-step: `exec` of a guest app

1. **Decide native vs guest.** `exec` reads the `.elf` from FAT32, checks
   `e_machine` (40 ARM, 243 RISC-V) against the root: same = native µOS++
   process; different = guest. Guest libraries are found/linked for the
   guest ISA before Core 1 is switched: Core 0 copies the needed `.lib`
   files into the app store (`FK_LIBFILE`) and links them with the app into
   its flash extent (or as `FK_LIBSHARE` units).
2. **First guest arms Core 1.** `proc_launch()` sets the task fields and calls
   `core1_enter_guest()` if Core 1 is not already in guest mode. It calls
   `os::rtos::scheduler::cpu_online(1, false)`; because no thread is pinned
   (`AFF=0+1`), Core 1's current thread returns to the shared ready list and
   **Core 0 now runs every native thread**. Core 0 waits until Core 1 is its
   idle thread (IPI kicks), then on the ARM root disables the Core 0 SIO FIFO
   IRQ while the bootrom launch uses the FIFO.
3. **Install supervisor + mailbox.** Core 0 copies the supervisor binary from
   the Flash seed array to `GUEST_SUP_BASE` (`rv_sup` at `0x2007C000`, or
   `arm_sup` at `0x2007A000`), zeroes the `rv_bridge_t` mailbox at
   `0x2007F000` (1 KB: tasks array + single RPC request/ack), executes a
   memory barrier, and writes `ARCHSEL_GUEST` to `0x40120158`.
4. **Reset and boot Core 1 in the other ISA.** `launch_core1_raw()` pulses
   `PSM_FRCE_OFF.PROC1` (bit 24, `0x40018004`), then performs the bootrom
   launch handshake over the SIO FIFO:
   `{0, 0, 1, vector/mtvec, SP=0x20080000, entry}`. On the ARM root it pushes
   FIFO commands and waits for their echoes; on the RISC-V root it calls
   `h3_unblock()` to wake Core 1 in the bootrom. For ARM guests the reset
   entry is read from `arm_sup`'s vector table word 1 (`Reset|1`), with SP
   from word 0; for RISC-V guests the entry is `RV_SUP_ENTRY` (`0x2007C200`)
   and `mtvec` is `0x2007C000`. Core 0 waits up to 50 ms for
   `mailbox->sup_alive` to equal `"RV32"`/`"ARM3"`; the shell prints
   `[hetero] Core 1 switched: <native CPU> -> <guest CPU> (ARCHSEL=...)`.
5. **Prepare the guest process.** The process already has its process-table
   entry, `tlb_space_t` (ASID, L1 directory, VMA list) and its block from the
   **SRAM pool** (main stack + heap). `proc_launch` fills the first free
   mailbox task (`tasks[p->guest_task]`, 116 B each; default 3, at most 8 fit
   the 1 KB mailbox): `code_addr` (the app's flash extent),
   `entry_off`, `arg`, `stack_top`, `heap_lo`/`heap_hi`, `init_base`/count,
   `fini_base`/count, ARM `.ARM.exidx` table range, and library header/code/
   exidx pointers. It sets `cmd = 1` (IDLE -> START) and returns to the
   shell immediately.
6. **Supervisor schedules guest tasks.** `rv_sup`/`arm_sup` runs in SRAM on
   Core 1 from its own reset entry: it installs its MPU/PMP trap window
   (RV32/RV32C/RV32A or Thumb-16/32 + VFP + LDREX/STREX), initializes its
   runtime, sets `sup_alive`, and enters a loop. It picks up `cmd == 1`
   tasks, creates their context/stack (from the task slot), and runs a
   **cooperative round-robin scheduler** across up to `guest_max_tasks`
   (default 3) guest tasks. `yield`/`usleep` use RP2350 TIMER0 `TIMELR`
   (`0x400B0028`); a sleeping task is skipped until its wake time or
   `stop_req`. Several guest apps can share Core 1. A guest has no µOS++
   threads (`sys_thread_create` returns `-1`) and its heap grows: when
   `malloc` finds no room, the supervisor asks Core 0 for another region
   (`RV_RPC_HEAP_GROW`, up to 4; from the SRAM pool, there is no PSRAM
   heap area), freed when the process ends.
7. **Run constructors and libraries.** The supervisor writes its own
   `unix_api_t` pointer into the app's `__unix_sys`/slot library header or
   the fixed `0x61B00000` page (for `.unix_share` units) so libunix and
   libraries call the supervisor's API table. It runs shared/per-app library
   constructors first, then app constructors; destructors run
   in reverse on exit. ARM guest exceptions use the sorted `.ARM.exidx`
   ranges for the app and its libraries (passed in the task slot/`lib_hdr_t`)
   with `arm_sup`'s unwinder; RISC-V guest exceptions use DWARF `.eh_frame`
   registered by each module's crtbegin constructor and dropped when the task
   ends. C++ runtime and newlib (`libc-arm.lib`/`libc-riscv.lib`) work through
   the supervisor's syscall table.
8. **Syscalls and VRAM traps become RPCs.** The guest libunix's syscall table
   points at the supervisor. For OS calls the supervisor fills
   `rpc_slot/op/a0..a3`, executes a fence, increments `rpc_req_seq`, and spins
   until `rpc_ack_seq` matches. Core 0's `guest_proxy_func` thread services up
   to 16 RPCs per burst then yields to native apps. Ops include `puts`/hex/dec,
   `mmap/munmap/mprotect/vmalloc/vfree`, `getpid/getasid`, file read/write,
   SHM open/close/unlink, non-blocking `getc`, flash `map`/`mmap`, and VRAM
   operations `VMEM_READ/WRITE/AMO/LR/SC` + bulk `VREAD/VWRITE`.
   For a VRAM access, the supervisor's small emulator decodes the guest
   instruction and sends the address/size/value over RPC; Core 0's proxy
   resolves it through `libtlb_smmu` for the guest process's `p->space`
   (ASID, L1/L2, SRAM frame, SD swap) and returns the result. Core 0 is the
   single owner of page tables, frames, soft-TLBs and swap; Core 1 never
   modifies them directly. Guests therefore share the same arena SRAM frames and
   optional SD cold swap as native apps.
9. **Flash writes while a guest runs.** A cache miss, a `.lib` copy or
   `flash put` (WeAct) uses `flash_txn_begin`;
   it takes flash + SCL locks and a 4 KB staging sector from the SRAM pool. For each XIP-off call (at most one 4 KB sector), Core 0's
   `flash_park_core1()` sets `sup_halt_req = 1`; the supervisor sees it in
   its scheduler loop, sets `sup_halted = 1` and busy-spins on a fence inside
   its **SRAM** loop (interrupts are off, so not WFI). Core 0 does the flash
   erase/program via the ROM with XIP off, then clears `sup_halt_req` and the
   supervisor resumes where it paused (`sup_halted = 0`). RPC waits are *not*
   aborted by `sup_halt_req`: the proxy always answers an in-flight request.
   A 500 ms park timeout abandons the write and `exec` refuses the app (no
   RAM loader). Core 1 is parked only around each XIP-off call, not the
   whole transaction; guest code is in flash, so Core 1 waits in the
   supervisor's SRAM loop while XIP is off.
10. **Return to native SMP.** The Core 0 proxy harvests `tasks[i].state ==
    DONE` into `p->done`; `wait`/`kill`/reaper frees the process's space,
    frames, swap slots and pool blocks (the globals block and library header
    stay with the app's cache entry). When the last guest
    is gone (`g_guest_active_count == 0`), `core1_leave_guest()` sets
    `sup_halt_req = 1`, waits for `sup_halted`, clears
    `g_core1_is_guest`, calls `relaunch_core1_native()`
    (`tlb_uos_smp_relaunch_core1_arm` or `..._rv`), sets
    `cpu_online(1, true)` and sends an IPI. Both cores are again native
    µOS++ SMP CPUs; the shell prints
    `[hetero] Core 1 restored: <guest CPU> -> <native CPU> SMP (...)`. No
    reboot happens and native processes keep running.

### Examples on the board

On the ARM root (native ARM, guest RISC-V):

```text
rp2350-arm:/# exec hello-riscv.elf
[hetero] Core 1 switched: ARM Cortex-M33 -> Hazard3 RV32 (ARCHSEL=0x2)
...
[hetero] Core 1 restored: Hazard3 RV32 -> ARM Cortex-M33 SMP (ARCHSEL=0x0, guest_traps=...)

rp2350-arm:/# spawn prod-arm.elf cons-riscv.elf     # native ARM + guest RISC-V at once
rp2350-arm:/# arch                                  # shows ARCHSEL_STATUS and switch counts
```

On the RISC-V root (native RISC-V, guest ARM):

```text
rp2350-riscv:/# exec hello-arm.elf
[hetero] Core 1 switched: Hazard3 RV32 -> ARM Cortex-M33 (ARCHSEL=0x1)
...
[hetero] Core 1 restored: ARM Cortex-M33 -> Hazard3 RV32 SMP (ARCHSEL=0x3, guest_traps=...)

rp2350-riscv:/# spawn prod-riscv.elf cons-arm.elf   # native RISC-V + guest ARM at once
```

In both directions the guest is a normal `.ELF` started with `exec`/`spawn`;
while it runs, Core 0 keeps the shell and all native µOS++ threads on the
root ISA, Core 1 runs the guest supervisor and its cooperative guest tasks,
and both sides can communicate through the same 1 MB global SHM window, files
on FAT32, and shared VRAM backing tiers.

# 1.6 How the 520 KB of SRAM is used on Pico 2

The RP2350 has 520 KB (`0x20000000`–`0x20081FFF`); the linker scripts reserve
the top region for `arm_sup`/`rv_sup`, the mailbox and its stack.

- **ARM root:** RAM 496 KB (`0x20000000`–`0x2007C000`); the next 16 KB
  (`0x2007C000`–`0x20080000`) hold `rv_sup` (8 KB slot), the mailbox at
  `0x2007F000` and its stack; the final 8 KB of the 520 KB SRAM
  (`0x20080000`–`0x20081FFF`) is not referenced by the map. `.data`/`.bss`
  contain the shared `s_sram` storage (224 KB = 56 × 4 KB frames when the pool is empty;
  pool, floor 64 KB), 96 KB SRAM page tables (48 × 2 KB), the 32 KB swap
  bitmap, 24 KB cache globals, `tlb_g`, the 16-pointer process index
  (descriptors come from the pool),
  kernel data; the µOS++ heap is 32 KB and boot stack 8 KB (`unix.ld`),
  leaving 16,376 B free between the stack top (`0x20078008`) and `0x2007C000`.
- **RISC-V root:** RAM 488 KB (`0x20000000`–`0x2007A000`); the next 24 KB
  hold `arm_sup`, the mailbox and stack (the final 8 KB of 520 KB is unused
  by the map). After `.data`/`.bss` (shared 192 KB storage = 48 × 4 KB frames
  with 128 KB pool, 96 KB page tables, 32 KB swap bitmap, 24 KB cache
  globals, kernel data) and the irq/boot stacks (16 KB), the µOS++ heap is
  49,584 B (~48 KB).
- **`.vram_bss` is 1 MB** at `0x60000000` in this lean build and costs 0 B
  SRAM until touched. The virtual window is 32 MB: 32 L1 entries cover 1 MB
  each, and the L2 tables (2 KB each) come from a 48-table / 96 KB SRAM pool
  (32 for the window plus per-space L1/VMA tables).

Key points: the 48 page tables live in 96 KB of SRAM (32 for the 32 MB
window plus per-space L1/VMA tables); cached apps stream code/libraries to
the flash store with globals in the 24 KB SRAM cache region and use the pool
for heap + stack; at most 3 (`pico2`) or 5 (WeAct) apps run at once; no PSRAM
heap/app-area/fast-swap memory exists. WeAct uses a 224/192 KB arena (56/48 frames), 160/128 KB pool, 12/6/3 KB defaults and a 12 MB app store.

# 2. The address space and its geometry

Each address in the 32 MB window splits into a 5-bit L1 index within the
256-entry L1 directory, an 8-bit L2 index and a 12-bit page offset:

```text
32-bit VA: [31:28] 0x6 | [27:25] 0 | [24:20] L1 | [19:12] L2 | [11:0] offset
VPN = (va - 0x60000000) >> 12   (13 bits in this window, 0..8191)
L1  = VPN >> 8   (0..31 used; L1 table 1.5 KB in a 2 KB SRAM table slot, 1 MB per entry)
L2  = VPN & 0xFF (0..255; L2 table 2 KB in SRAM pool, 4 KB per PTE)
```

![](diagrams/address-space.svg){width=70%}

* **L1 table:** 256 entries (+ valid counts), 1.5 KB per address space, in a
  2 KB slot of the SRAM table pool taken at the first mapping
  (`p->space.l1t`).
* **L2 page table:** 256 PTEs × 8 B = 2 KB, allocated lazily from a
  **48-table SRAM pool (96 KB)** (`g_l2_sram`, `l2_tables = 48`: 32 tables
  for the 32 MB window plus per-space L1/VMA tables). There is no PSRAM L2
  pool.
* **PTE (8 bytes):** flags `VALID`, `PRESENT`, `READ`, `WRITE`, `DIRTY`,
  `ACCESSED`, `SWAPPED`, `COW`; `frame` (arena frame index when resident; 0..55 `pico2` ARM, 0..47 RISC-V);
  `backing` (swap slot 0..262079 on a 1,024 MiB SD partition, or backend offset);
  `src_kind` (`ANON`, `DIRECT`, `BACKEND`).
* **VMA list:** up to 85 ranges per address space (one 2 KB table). `mmap` / `.vram_bss` only
  registers VMAs; L2 tables, PTEs and SRAM frames are materialised on first
  touch.
* **Hardware trap window:** two overlapping Armv8-M MPU regions (Arm root) or
  a NAPOT PMP entry (RISC-V root) mark the window no-access.
  Apps run privileged unless started with `exec -u`; the trap is about address trap/emulation, not hardware
  page translation.

# 3. Physical memory maps in elf-opt

## 3.1 PSRAM: none on standard Pico 2

The standard Raspberry Pi Pico 2 has **no PSRAM**. The PSRAM table from the
upstream RP2350B board (8 MB APS6404: L2 page tables, app area, library
windows, 1 MB ARM heap area and 5.5/6.5 MB swap tier) is disabled by
`PICO2_NO_PSRAM=1`:

| Resource | Upstream PSRAM board | Pico 2 port |
|---|---|---|
| L2 page tables | 512 KB pool in PSRAM (256 tables) | **96 KB SRAM pool (48 tables)** |
| App code / library globals | 512 KB app area + 512 KB library windows | **streamed flash extents + 24 KB SRAM cache globals** |
| ARM heap growth | 1 MB PSRAM heap area | SRAM pool growth regions only |
| Fast swap tier | 5.5 MB ARM / 6.5 MB RISC-V | **none** |
| Cold swap | 1 GB SD Partition 2 | 1 GB SD Partition 2 (optional) |

`os_config.json` keeps the PSRAM keys (`app_area_*`, `lib_*`, `psram_heap_kb`)
for validation compatibility with the shared schema, but they are unused in
this port.

## 3.2 Flash (4 MB): kernel image and reserved app store

![](diagrams/flash.svg){width=100%}

| Flash range | Use |
|---|---|
| `0x10000000`–`0x100fd9d0` (ARM) / `0x101106b8` (RISC-V) | Kernel image (XIP): OS code/rodata, generated µOS++ export table, seed arrays of the default 64 files. Link asserts the image stays below the app store. |
| `0x102F0000`–`0x10300000` | `rv_sup_xip` 64 KB slot (ARM root): RISC-V guest C++ runtime (libsupc++/DWARF unwinder), ~33.8 KB used. |
| `0x10300000`–`0x10304000` | App-store directory copy 0 (16 KB) — header of the 1 MB streamed app cache / library-file store. |
| `0x10304000`–`0x10308000` | App-store directory copy 1 (alternate copy). |
| `0x10308000`–`0x103FF000` | Extents for streamed app/unit code, `.lib` copies and shared fixed-VA units (flash data files remain disabled on `pico2`). |
| `0x103FF000`–`0x10400000` | Last sector: flash writer scratch/test sector. |

`flash_identify()` reads the JEDEC id at boot (`Flash: JEDEC ef 40 16,
4 MB`). The streamed flash app cache is active on both no-PSRAM profiles:
`FK_APP`/`FK_LIBSHARE`/`FK_LIBFILE` extents live in the store, cached code
runs XIP, and cached app globals live in the 24 KB SRAM cache-globals
region; `weact-rp2350` also enables `FK_DATA` flash data files. The flash
writer remains available for the store and diagnostic commands.

Flash writes clean the 16 KB XIP cache and park Core 1 per XIP-off call;
the routine runs from SRAM. There is no PSRAM/QMI chip-select-1 restore on
Pico 2.

## 3.3 microSD card: FAT32 files and cold swap

* **Wiring:** external SPI0 adapter on standard Pico 2: **MISO=GPIO16,
  CS=GPIO17, SCK=GPIO18, MOSI=GPIO19**, SPI0 base `0x40080000` (reset bit 18),
  **12 MHz** validated default. LED activity on **GPIO25**.
* **Partition 1 — FAT32:** apps (`name-arm.elf`, `name-riscv.elf`), libraries
  (`name-isa.lib`), user files; `exec`/`spawn` read from here, `--push`/`rx`
  upload here (limit: largest free pool block; `xfer.py` caps at 128 KB on
  both boards). Boot writes the seeded apps/libraries
  to FAT32 every boot. Flash data files (`flash put`) are enabled on
  `weact-rp2350` and disabled on `pico2`.
* **Partition 2 — raw swap (MBR type `0x82`, up to 1 GB, optional):** found at
  boot from the MBR, first/last 64 KB zeroed by `tlb_sd_clean_swap()`. One
  4 KB page = 8 consecutive sectors, one multi-block transaction. Slots start
  at 0 (no PSRAM fast-slot range). If absent, `tlb_sd_init()` returns success
  with `sd.ready == 0` and the OS runs with the arena's resident SRAM frames
  and no swap.
* **No PIO 4-bit SDIO:** `--sdio` / `SD_PIO_SDIO=ON` is rejected on the
  standard Pico 2 wiring.

## 3.4 Two-tier VRAM backing on Pico 2

![](diagrams/tiers.svg){width=100%}

1. **Tier 1 — SRAM arena frames:** 56 Pico 2 ARM / 48 Pico 2 RISC-V / 56
   WeAct ARM / 46 WeAct RISC-V × 4 KB when the pool is empty (TLB floor 64 KB
   = 16 frames), shared by every process and the process pool; Clock-LRU
   with second-chance `ACCESSED` bit; dirty victims write back.
2. **Tier 2 — SD Partition 2:** raw swap slots `0..262079` on a 1,024 MiB partition, circular rover,
   SPI0 @ 12 MHz; used whenever a dirty page exceeds the resident frames.

There is **no PSRAM swap tier** on standard Pico 2. `swap_alloc_l()` allocates
only SD slots; `swap_free_l()` releases them on unmap/exit/discard. If no raw
swap Partition 2 exists, only the arena's resident SRAM frames are available.
`TLB_SWAP_TIERED` falls back to SD; `TLB_SWAP_PSRAM` is unavailable without
PSRAM; `TLB_SWAP_SDCARD` selects SD directly.

# 4. Translation machinery in SRAM

* **Soft-TLB:** per core 16 sets × 2 ways = 32 entries in shared SRAM.
  Tag = `(ASID << 16) | VPN`; set = `(VPN ^ (VPN >> 4) ^ ASID) & 15`. Global
  ASID 0 pages are found by scanning all sets on shootdown. Thread binds
  (`tlb_uos_bind_thread`) are sized to
  `max_proc_slots × (2 + uos_threads_per_proc)` = 48 `pico2` (`16 × (2+1)`) /
  64 WeAct (`16 × (2+2)`; configure caps 64).
* **ASID tagging:** each process has a unique 16-bit ASID; ASID 0 is global
  (kernel VRAM sections + 1 MB SHM). Thread context switches do not flush the
  TLB.
* **Zero-IPI shootdown:** page-table mutations/evictions hold SIO spinlock 31
  and clear stale entries directly in both cores' SRAM TLB arrays.
* **Clock-LRU:** up to two sweeps over the resident arena frame metadata; dirty
  anonymous/private pages write back to the tiered swap backend; clean
  `DIRECT` pages (`.vram_data` or, upstream, flash data-file views) are simply dropped
  (no swap write). Shared backend mappings write back to their backend.
* **CoW:** `DIRECT` mappings start copy-on-write; first write drops `COW`,
  turns the page anonymous and later evictions go to swap.
* **Guest traps:** `rv_sup`/`arm_sup` decode the guest ISA fault and forward
  the operation over the mailbox; Core 0 performs the same TLB/PTE/frame/swap
  path for the guest's space (or bulk `VREAD`/`VWRITE` for buffer copies).

# 5. Simple examples

```c
#include <tlb_smmu/posix.h>

/* 4 KB, linker VRAM section at 0x60000000, NOLOAD: 0 B Flash/SRAM at build. */
TLB_VRAM_BSS static uint32_t buf[1024];

int main (void)
{
    buf[42] = 0x1234;                   /* ordinary C store into VRAM */
    return buf[42] == 0x1234u ? 0 : 1;
}
```

At boot `.vram_bss` is only a global demand-zero VMA; `buf[42]` traps, allocates
the L2 table/PTE and one SRAM frame, zeroes it, inserts the translation, and
emulates the store. The next access hits the soft-TLB (~2.1 µs) with no page
walk or swap traffic.

Other ways to use memory in elf-opt:

```c
/* Per-process anonymous VRAM + guard page. */
void *p = tlb_vmalloc (1u << 20);       /* or sys_vmalloc in libunix */
tlb_vfree (p);

/* POSIX-style mapping. */
void *q = tlb_mmap (NULL, 2u << 20, TLB_PROT_RW,
                    TLB_MAP_ANON | TLB_MAP_GUARD, NULL, 0);
tlb_madvise (q, 2u << 20, TLB_MADV_DONTNEED);

/* Small heap stays SRAM; large new[]/malloc >= 8 KB goes to global VRAM. */
float *a = new float[1u << 20];         /* 4 MB in VRAM */
delete[] a;

/* Let the app ask for a smaller/larger pool stack/heap: */
UNIX_APP_NEEDS (.stack = 8192, .heap = 32768);

/* Read-only XIP view, read-only VRAM view, or CoW VRAM view of flash data: */
const void *xip = sys_flash_map ("DATA.DAT", &sz);
void *ro = sys_flash_mmap ("DATA.DAT", &sz);      /* traps, clean pages */
void *rw = sys_flash_mmap_rw ("DATA.DAT", &sz);   /* traps, CoW on write */
```

# 6. End-to-end workflows

## 6.1 One trapped VRAM store

![](diagrams/fault-flow.svg){width=72%}

## 6.2 Boot sequence on Pico 2

1. Early init: clocks/UART/LED/DWT, free-store setup. No PSRAM bring-up
   (`PICO2_NO_PSRAM=1`; `.psram_ram` AMO objects fold into `.data`/`.bss` on
   RISC-V so normal start-up copy/zero runs).
2. `tlb_uos_smp_init()`: init SD card/Partition 2 (optional), build SD swap
   backend if `sd.ready`, init MMU with the shared SRAM arena (floor 64 KB,
   56/48 `pico2` or 56/48 WeAct × 4 KB frames idle) + 48 SRAM 2 KB tables
   (96 KB), install MPU/PMP on Core 0/Core 1, auto-map
   `.vram_bss`/`.vram_data`, install hybrid heap threshold 8 KB -> VRAM.
3. Boot order: RISC-V root initializes SD/MMU before launching Core 1
   (XIP/AMO safety); ARM root launches Core 1 first, then SD/MMU.
4. `flash_identify()` reads JEDEC id (`ef 40 16`, 4 MB); `flash_store_init()`
   loads directory metadata but no PSRAM cache blocks are reserved; seeds the
   default 64 files (apps/libs) and README.TXT to FAT32.
5. Lean boot skips the full self-test, prints the compact status block and
   enters the interactive shell.

## 6.3 `exec` / loader flow on Pico 2 / WeAct (streamed flash cache)

![](diagrams/libs.svg){width=100%}

Both no-PSRAM profiles run apps from the streamed flash app cache; a
normal `exec` runs the cached path:

1. **Open byte sources:** open the FAT32 app file (`fat_byte_source`) and
   needed `.lib` files (from the cached `FK_LIBFILE` flash copies); reject
   non-ELF; check `e_machine` (40 ARM / 243 RISC-V) for native vs guest;
   read `.unix_needs` (`UNIX_APP_NEEDS` fields stack/heap/thread_stack/flags;
   0 = profile default; stacks capped 64 KB).
2. **Library scan:** if the app has imports not provided by the OS/supervisor,
   list the card's `.lib` files of its ISA dynamically, compute the closure
   by undefined symbols (≤15 libs; cycles form one unit). `.unix_share`
   self-contained units become global `FK_LIBSHARE` units; ordinary libraries
   link with the app.
3. **Measure & allocate:** `measure_split_set_no_init()` gives exact
   code/data/exidx sizes; take an SRAM pool block for heap + main stack, a
   globals block in the 24 KB SRAM cache-globals region, and a flash extent
   in the app store (1 MB `pico2` / 12 MB `weact-rp2350`).
4. **Stream-link:** `load_split_set_stream_no_init()` (SCL patch 0007)
   streams code/exports into the extent, relocates writable sections into
   the cache-globals block, writes the initial globals template into the
   extent, and records `lib_hdr_t`, constructors/destructors and unwind
   ranges. A cache hit reuses the extent and copies the globals template.
5. **Launch:** create `tlb_space_t` (ASID, L1 directory) in the process-table
   entry; create one µOS++ thread (native) with main stack from the pool, or
   start a guest task on Core 1. `.unix_share` units map at the 4 MB fixed-VA
   window `0x61B00000`–`0x61EFFFFF`; `__unix_sys` is at `0x61B00000`.

**No RAM loader:** an app that cannot be linked into flash does not run.
Native `thread_create` takes a separate 2 KB (`pico2`) / 3 KB (WeAct) pool
block; native heaps grow further from the SRAM pool.

## 6.4 Flash write sequence

Both no-PSRAM profiles have the streamed flash app store active (`pico2`
1 MB at `0x10300000`, `weact-rp2350` 12 MB at `0x10400000`); `flash put` and
data files are enabled only on `weact-rp2350`, disabled on `pico2`.
`flash_write_bytes` stages each 4 KB sector in a pool block, `flash_run`
parks Core 1 per XIP-off call, `mu_flash_run` erases/programs with interrupts
off and ROM functions, restores QMI flash settings, and flushes the XIP
cache at transaction end. Directory writes use the alternate 16 KB copy,
sectors 1–3 first and superblock page 0 last; per-sector CRCs detect torn
writes. Diagnostics `flash test|check|pctest|evtest` use the same writer.

# 7. Libraries (`.lib` files), shared and per-app

![](diagrams/sharedlib.svg){width=100%}

A library is a relocatable ELF (`gcc -r`) built like an app without crt0:
exports are its own source globals; libunix/libgcc definitions are localized
to local symbols; imports are resolved at `exec` in this order:
`__unix_sys` -> OS / guest supervisor table -> shared/other libraries in the
group -> the app last.

* **Finding/linking:** FAT32 `name-arm.lib` / `name-riscv.lib`, closure by
  symbols; root library files are listed dynamically (no fixed 24-file
  cap), up to 15 libs used. Cyclic imports are one unit linked together with
  SCL `load_split_set_stream_no_init` (patch 0007; patch 0006 `ext_first`
  keeps lookup order).
* **No-PSRAM sharing (both profiles):** raw `.lib` files are cached in the
  app store as `FK_LIBFILE`. Ordinary libraries link with the app into its
  streamed `FK_APP` flash extent; `.unix_share` self-contained libraries are
  global fixed-VA `FK_LIBSHARE` units (code XIP + data template in flash,
  mapped copy-on-write at `0x61B00000`–`0x61EFFFFF`).
* **Constructors/destructors:** library constructors run before the app's, a
  library after those it imports from; destructors in reverse at exit, for
  natives and guests alike. `lib_hdr_t` carries the runtime arrays and unwind
  ranges to the guest supervisor.
* **Unwind:** ARM uses sorted `.ARM.exidx`; RISC-V uses DWARF `.eh_frame` with
  crtbegin/crtend registration and per-process cleanup.
* **Seeded fixtures:** CMake builds 13 `.lib` files per ISA (`shp`, `shq`,
  `shc`, `cppsh`, `cbk`, `fmif`, `myl1`, `myl2`, `prov`, `cons`, `m`, `alt1`, `alt2`) and 8
  shared-library test apps per ISA (`sa`, `sb`, `sh-cppsh`, `cb`, `shx`,
  `myl-fmif-myl1-myl2`, `pc-prov-cons`, `alt`, 16 files total). The upstream
  `libc-*`, `c1/c2/cpp3`, `cppeh/ehx` fixtures are not seeded in the
  default set.
* **Without app store:** `exec` refuses the app (`exec: 'X': no flash app
  store`); code runs only from flash. On both no-PSRAM profiles the OS
  caches raw `.lib` files in the app store as `FK_LIBFILE` and links from
  flash XIP.

## 7.1 How shared libraries fit the memory picture

Shared libraries are not a separate memory tier. On the no-PSRAM profiles
they reuse the flash app store, the 24 KB SRAM cache-globals region, the 4 MB
fixed shared-VA window, and the SRAM pool (heap/stack):

| Piece | No-PSRAM location | Who uses it / how it connects |
|---|---|---|
| Library file `name-arm.lib` / `name-riscv.lib` | microSD FAT32 Partition 1; cached copy `FK_LIBFILE` in the app store | Read via FAT or flash XIP at `exec` |
| Linked ordinary library code | Streamed into the app's `FK_APP` flash extent | Called directly; relocations applied at `exec` |
| `lib_hdr_t` + app/library globals | 24 KB SRAM cache-globals block | Fresh per process; header holds `__unix_sys`, ctor/dtor arrays, unwind ranges |
| `.unix_share` library | `FK_LIBSHARE` global unit: code + data template in flash | Private CoW data pages at fixed VA `0x61B00000`–`0x61EFFFFF`; `__unix_sys` at `0x61B00000` |
| Per-app library (imports app symbol) | Linked with app in same flash extent | Private to that app |
| Library `__unix_sys`/API table | `lib_hdr_t.sys` (fixed VA page for `.unix_share`) | Native: `&g_unix_api`; guest: supervisor table |
| VRAM | only `.unix_share` fixed data window and explicit app mappings | Code cannot run from VRAM |

Guests use the same layout on Core 1: the supervisor reads `lib_hdr_t`, sets
`__unix_sys`, runs constructors/destructors, and uses the library unwind
ranges.

# 8. Flash data files and VRAM views (WeAct enabled; Pico 2 disabled)

> On `weact-rp2350` (`flash_data_files=1`) the 12 MB app store at
> `0x10400000` accepts `FK_DATA` data files. On `pico2`
> (`flash_data_files=0`) the data-file path is disabled: `flash put` refuses
> with a clear message and the API returns `NULL`; the entries remain in
> `unix_api_t` for compatibility. The streamed app/`.lib` cache is active on
> both profiles.

`flash put FILE [NAME]` copies a FAT32 file unchanged into a `FK_DATA` extent
in the app store (4 KB aligned, explicit rare flash write). Shell commands:
`flash ls`, `flash rm NAME`, `flash clear`, `flash put`, plus diagnostics
`flash test|check|pctest|evtest`.

An app reads the data file by name through three ABI calls appended to `sys`:

* `sys_flash_map(name, &size)`: direct XIP pointer into cached flash — fastest,
  no copy, nothing mapped into VRAM.
* `sys_flash_mmap(name, &size)`: maps the file read-only into the process's
  VRAM (`TLB_MAP_PRIVATE | TLB_MAP_DIRECT`, `TLB_SRC_DIRECT`): pages are copied
  from flash into SRAM frames on first touch and dropped cleanly on eviction
  (no SD swap write).
* `sys_flash_mmap_rw(name, &size)`: writable private copy-on-write view; a
  written page becomes anonymous and then swaps like any other dirty page.

# 9. Native runtime, µOS++ API and native heap growth

* **Native apps on both roots** get the OS's C/C++ runtime (`malloc`/`free`,
  `new`/`delete`, guards, `atexit`, C++ exceptions/RTTI, `__unix_exit`) and
  the five math functions (`sinf`, `cosf`, `logf`, `sqrtf`, `log`). ARM guests
  get `arm_sup`'s runtime; RISC-V guests get `rv_sup`'s runtime (SRAM + XIP
  runtime in flash). RISC-V native/guest use DWARF unwinding with per-module
  frame registration; ARM uses sorted `.ARM.exidx`.
* **µOS++ API (ARM root native apps only):** `cmake/gen-uos-exports.py` emits
  a sorted export table (661 symbols, +72 KB flash) so apps build with
  `ARM_UOS_APP_FLAGS` can use `os::rtos` classes/C API (`uosapi-arm.elf` is
  the example). The OS replaces the default memory resource with
  `s_app_uos_res`: allocations from an app's thread come from the app heap;
  thread constructors are wrapped to register threads in the process, bind
  them to its TLB space and allocate stacks from the app heap if none given.
  At app exit the OS kills leftover app threads (`[APP] thread 'x' ...`) and
  unlinks the app's running timers. Limits: `uos_threads_per_proc = 1` extra
  threads on `pico2` (`2` on `weact-rp2350`); RISC-V root/guests have no
  µOS++ API.
* **App heap growth:** native apps start with `.heap` (default 4 KB `pico2`,
  6 KB WeAct) in their pool block; when `malloc`/`new` finds no room, the OS
  adds regions from the SRAM pool (up to 7 regions). There is no PSRAM heap
  area on either profile.
  Entirely free grown regions return immediately; all return on process exit.
  Guest heaps grow too: the supervisor asks Core 0 for up to 4 more regions
  (`RV_RPC_HEAP_GROW`).
* **Per-process cleanup:** `kill`/exit destroys the TLB space (frees frames,
  swap slots, flushes ASID), releases pool blocks (and grown heap regions),
  leaves the cached globals block (and its library header) to the cache
  entry, unregisters unwind tables, and reaps slot.

# 10. Cleanup and reclamation

* `munmap`, `vfree`, `delete[]`, process exit release present SRAM frames and
  swap bits (SD), shoot down soft-TLB entries in both cores and remove
  VMAs. `free` returns to initial values (all arena frames free: `56/56`
  ARM, `48/48` Pico 2 RISC-V, `48/48` WeAct RISC-V with an empty pool).
* `madvise(TLB_MADV_DONTNEED)` drops frames and swap slots; next access is
  zero-filled/reloaded. `WILLNEED` pre-faults pages.
* On both no-PSRAM profiles library files are cached in flash
  (`FK_LIBFILE`), marked `.unix_share` libraries are global fixed-VA units
  (`FK_LIBSHARE`), and cached apps'/groups' globals live in the 24 KB SRAM
  cache region.
* The `pico2` 1 MB app-store region at `0x10300000` above the kernel image
  holds streamed app cache entries, `.lib` copies and shared units;
  `weact-rp2350` has 12 MB at `0x10400000` and also enables `flash put` data
  files.

# 11. Practical limits, configuration (`os_config.json`) and shell commands

OS constants live in `os_config.json` at the project root; CMake checks them
and generates `build/<root>/gen/os_config.h`:

| Key | Default | Meaning |
|---|---:|---|
| `frames_kb` | 64 | nominal 4 KB frames in the SRAM arena (multiple of 4; floor `frames_min_kb` = 64 KB / 16 frames). |
| `max_procs` | 3 | cap on concurrent processes (0–16, 0 = no cap; admission is dynamic, at most 16 descriptors; keep equal to `guest_max_tasks`; >8 lacks mux channels). |
| `default_stack_kb` / `thread_stack_kb` / `default_heap_kb` | 8 / 2 / 4 | defaults for apps without `UNIX_APP_NEEDS` (`mat` apps declare 16 KB stack). |
| `uos_threads_per_proc` | 1 | extra µOS++ threads per native ARM app; binds = `max_proc_slots*(2+n)` = 48. |
| `sram_pool_kb_arm` / `sram_pool_kb_riscv` | 160 / 128 | variable process pool sizes (`pico2`; WeAct 160/128): heap and stack of apps. |
| `guest_max_tasks` | 3 | mailbox task slots for Core 1 guests (>=max_procs; <=11). |
| `l2_tables` / `vram_window_mb` | 48 / 32 | SRAM 2 KB page-table pool (48 × 2 KB = 96 KB; 32 for the window plus L1/VMA tables) for the 32 MB window. |
| `app_area_base` / `app_area_kb` | `0x11080000` / 512 | PSRAM-only keys retained for validation; unused on Pico 2. |
| `lib_window_base` / `lib_window_kb` / `lib_area_kb` | `0x11100000` / 64 / 512 | PSRAM-only keys retained for validation; unused on Pico 2. |
| `psram_heap_kb` | 1024 | PSRAM-only key; unused on Pico 2. |
| `flash_base` / `flash_mb` | `0x10000000` / 4 | 4 MB QSPI Flash (`pico2`; WeAct 16 MB). |
| `flash_data_files` / `flash_cache_globals_kb` | 0 / 24 | data files off (`pico2`), 24 KB SRAM cache-globals region (`weact-rp2350`: 1 / 24). |
| `app_store_base` / `app_store_mb` | `0x10300000` / 1 | 1 MB app-store region: streamed app cache, `.lib` cache, shared units; data files disabled on `pico2` (`weact-rp2350`: 12 MB at `0x10400000`, data files enabled). |

Other build options (`-D`): `SYS_KHZ`, `SD_SPI_MHZ`, `SD_PIO_SDIO`,
`INTERACTIVE_SHELL`, `APPS` (`all`/`none`/names), `EXTRA_APPS`, `EXTRA_DEFS`,
`UOS_XPACKS_DIR`. `APP_IMAGE_KB` / `FRAMES_KB` CMake options from the
non-opt tree are replaced by `os_config.json`.

Shell commands include `exec`, `spawn` (up to `max_procs` names), `wait`,
`kill`, `ps`, `free`, `shm`, `vtest`, `sdbench`, `rx`/`tx`, `ls`/`cat`/
`write`/`rm`, `flash [ls|put|rm|clear|test|check|...]`, `lib [ls|rm]`,
`bench APP [runs]`, `uname` (includes flash JEDEC id), `arch`, `mux`,
`help`, `exit`. `free` reports TLB Frames (all arena frames free: `56/56`
ARM, `48/48` Pico 2 RISC-V, `48/48` WeAct RISC-V with empty pool), Proc Pool
(160/128 KB Pico 2, 160/128 KB WeAct), VRAM Win (32 MB, L2 tables used),
Flash (4 or 16 MB), App Store, Cache Data (24 KB SRAM) and SD Swap (1 GB or
none), Soft-TLB stats. PSRAM Heap/App Area/Tiered Swap rows are omitted when
there is no PSRAM.

Limits: no PSRAM fast tier; streamed flash app cache on both profiles (24 KB
SRAM cache globals; `pico2` 1 MB store with data files off, `weact-rp2350`
12 MB store with data files on); no RAM loader;
`max_procs = 3` (`pico2`); optional raw SD swap Partition 2 (without it only
the arena's resident frames); code cannot run from VRAM; 85 VMAs per space;
1 MB global SHM at `0x61F00000`; fixed shared-library data window 4 MB at
`0x61B00000`–`0x61EFFFFF`; SPI0 12 MHz on GPIO16-19; UART0 115200 on
GPIO0/1; LED GPIO25.

# 12. Where to read the code

| Topic | File |
|---|---|
| Core MMU, soft-TLB, 2-level walk, Clock-LRU, swap allocator | `tlb_smmu/src/tlb_core.c` |
| Fault decode/emulation (Arm/RISC-V) | `tlb_smmu/src/tlb_emulate.c`, `tlb_emulate_rv.c`, `tlb_fault_m33.S`, `tlb_pmp_rv.c` |
| VMA API (`mmap`, `munmap`, `mprotect`, `madvise`, `vmalloc`) | `tlb_smmu/src/tlb_vma.c`, `include/tlb_smmu/posix.h` |
| Shared memory | `tlb_smmu/src/tlb_shm.c` |
| PSRAM/DMA backend (upstream), tiered backend, SD SPI0 / PIO SDIO (upstream) | `tlb_smmu/src/backends/backend_memory.c`, `backend_tiered.c`, `backend_sdcard.cpp`, `backend_sdio_pio.cpp` |
| SRAM flash writer (ROM/QMI/XIP) | `tlb_smmu/src/ports/flash_rp2350.cpp`, `include/tlb_smmu/flash_rp2350.h` |
| Port, PSRAM bring-up (compiled out on Pico 2), init, Core 1 parking, hybrid heap | `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp` |
| Process table/pool, app/library scan/link, flash store hooks (data files enabled WeAct, disabled Pico 2) | `tests/rp2350-unix-lite/main.cpp` |
| Linker scripts (SRAM/VRAM/flash reservations) | `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld` |
