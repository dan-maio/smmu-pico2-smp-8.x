---
name: agy-shlib
description: Facts, build, tests and rules for Agy-ShLib (agy-shlib/), the small shared-library runtime on branch agy-tlb-smmu-symdb-8.x of mmu-pico2-smp-8.x. Load before building, testing, changing code or docs of agy-shlib, or when the user says "agy tests".
---

# Agy-ShLib (Pico 2, 4 MB flash, and WeAct RP2350B, 16 MB, without PSRAM)

One copy of each `.lib` in the flash, used by many apps; libraries and apps call
each other in both directions; data in the software MMU (`libtlb_smmu`). Plain
relocatable files (`-fno-pic -r`), no GOT or PLT.

**Read first** (documents are in `agy-shlib/docs/`, only `README.*` in `agy-shlib/`): `readme-agy-shared.md` (build, flash, rules for modules),
`agy-shared-lib.md` (design), `aby-summary.md` (plain words), `cpp-agy.md`
(how to write a new test, and why the limits exist), `agy-sym-db.md` (the symbol
database on the card), `agy-spawn.md` (`spawn`, `wait`, `kill`, shared memory),
`agy-readme.md` (all commands, short), `README.md` (the full guide for a new user: clone, PC, QEMU,
SD card, board; shell only, all tests, one test; keep it right, it has a PDF too).

**"agy tests" are the tests on this page.** They are not the tests of `smp-8.1`
(the OS in `tests/rp2350-unix-*`, `shell.sh --all`, `brd.sh`).

## Where things are

| Path | What |
|---|---|
| `agy-shlib/core/main.cpp` | boot, board hooks, starting apps |
| `agy-shlib/core/mem_mgr.*` | SRAM arena shared with the TLB frames, PSRAM pool |
| `agy-shlib/core/flash_store.*` | linked copies in the flash, two directories |
| `agy-shlib/core/sd_fat_cache.*` | sector cache for the card |
| `tlb_smmu/src/backends/backend_sdcard.cpp` | the card: starts at 12 MHz, and goes to `SD_SPI_MHZ` (25) only if the test at the first start is good |
| `tlb_smmu/src/backends/backend_sd*.cpp`, restart | after a fault in a transfer the next transfer starts the card again, with the card's lock held: inside `tlb_sd_init()` use only `sd_read_raw()`, never `tlb_sd_read_sectors()` (the lock cannot be taken twice) |
| `agy-shlib/core/load_report.*` | option `-p` of `run`, `spawn`, `demo`: addresses and caches after a load (board, QEMU and PC tests) |
| `agy-shlib/core/app_print.*` | `[pid name]` in front of each line when several apps run; test app `app_lines`, checks in `tests/lines_check.hpp` |
| `agy-shlib/core/cpp_runtime.*` | functions exported to modules, `runtime_abi_id()` |
| `agy-shlib/core/app_heap.*` | a heap and an atexit list for each app |
| `agy-shlib/core/atomic_rt.*` | `std::atomic` for modules: what the compiler does not do inline |
| `agy-shlib/core/wait_list.*` | waiting threads of all modules (`std::atomic::wait`, semaphores) |
| `agy-shlib/core/{timed_wait,tlb_tables,rt_memory}.hpp` | waits that do not end too early; page tables taken at the load; `new` and `vmalloc` of apps |
| `agy-shlib/core/sym_db.*` | symbol database on the card (`SYMA_*`, `SYMR_*`) |
| `agy-shlib/core/agy_shm.*` | named memory segments shared by apps |
| `agy-shlib/core/agy_shell.*` | shell on UART0; `spawn`, `wait`, `kill`, `shm`, `symdb` |
| `agy-shlib/libcxx/` | the standard C++ library as `libcxx-<isa>.lib`: `symbols.txt` (what it gives), `mk_libcxx.py` |
| `agy-shlib/stdcpp/` | the StateOS stdc++ package, unchanged |
| `agy-shlib/loader/` | `agy_reloc.*` (linking, caches), `veneer_emit.hpp` |
| `agy-shlib/examples/` | `libdsp`, `libbroker`, `libcompute`, seven apps (`app_prod`, `app_cons`: shared memory) |
| `agy-shlib/docs/` | all documents but the README, each with its PDF |
| `agy-shlib/tests/` | PC tests, `qemu/`, `board/`, `modules/` |

Layout here: veneer table `0x61B00000`, library globals from `0x61B01000`, Lib→App per-ASID data/RTTI pages downward from `0x61F00000` (256 pages = 1 MB), 32 MB of VRAM.

## Build and test

```sh
make -C agy-shlib/tests test        # PC tests: 1844 passed, 0 failed
make -C agy-shlib/tests qemu-test   # QEMU: 115 / 0 (SRAM), 117 / 0 (PSRAM)
cd agy-shlib && cmake --preset agy-arm && cmake --build --preset agy-arm
```

Presets: `agy-arm`, `agy-riscv` (Pico 2), `agy-weact-arm`, `agy-psram-arm`; WeAct on
RISC-V has no preset: `--preset agy-riscv -DBOARD_PROFILE=weact-rp2350` with its
own `-B` folder. Build both ISAs after every change. `build/xpacks` must hold the pinned
commits (`scripts/clone-deps.sh`, no patches): with the warning "not built on the
pinned commit" the build is not valid. Move the old folder away and build again.

Sizes on 2 January 2027: Arm 216,240 B text, 256 KB arena (64 frames); RISC-V 258,648 B, 228 KB (57).

## The standard C++ library (`libcxx`)

- One copy for all apps and libraries; each app has its own variables and heap.
- `symbol_not_found <name>` for a standard function: add it to `libcxx/symbols.txt`.
  `mk_libcxx.py` stops if something is missing or would be there twice.
- RISC-V: GNU ld with `-r --gc-sections` damages `.eh_frame` (relocations stay at the
  old places), and the first exception ends in a trap (`mcause=5` in `strlen`, called
  by `get_cie_encoding`). `mk_libcxx.py` cleans the table itself and checks it; the PC
  test walks it. Do not use `--gc-sections` for other RISC-V modules with exceptions.
- QEMU runs Arm only, on one core: after a change in `libcxx`, the loader or the
  atomics, run both ISAs on a board.
- Never take newlib's `strtod`/`strtof` (memory pool shared by threads, never freed):
  ours are in `libcxx/glue.cpp`. `printf` of a `double` uses that pool too:
  `s_double_mtx` in `cpp_runtime.cpp` lets one thread at a time do it.
- `agy_time_us()` (both C++ clocks) reads a counter that both cores share. Before
  the port's `b3df38b` (1 January 2027), `os::rtos::hrclock` on RISC-V could go
  back by one tick on core 1.
- `std::thread`, `std::mutex` ...: `libcxx/include/agy_gthr.h` (functions for the headers),
  `bits/c++config.h` (switches them on), `mutex` (own `call_once`), `glue.cpp` (the library's
  part). `std::thread` has 8 KB of stack.
- `std::future`, `std::async`, `thread_local`: `agy-shlib/stdcpp` is a full, unchanged copy of the
  StateOS stdc++ package (from `micro-os-scaffold/templates/stdcpp`; never edit it here). Only
  `future.cc` and `emutls.cc` are built (`libcxx/stdcpp.cpp`), on `libcxx/tls.cpp`. Its test suites
  run unchanged in `app_stdcpp` (94 checks; `tests/modules/mtp_board.hpp` stands in for uTest++).
- A kernel wait of n ticks lasts n-1 to n ms. `core/timed_wait.hpp` adds the missing tick, for the
  firmware and for QEMU. QEMU's stand-ins must wait and count time as the chip does: a kinder one
  hid this fault until the boards showed it.
- Exceptions go between threads: on RISC-V the firmware must link the `rv32imac` `libsupc++.a`
  (the `rv32imc` one counts without atomic instructions), and exceptions stay in the SRAM.
- The loader's `sym_index` keeps two hashes, not the names: a large C++ app has 100 KB of names,
  and did not link on a board without PSRAM.
- `std::atomic::wait`, semaphore, latch, barrier, `jthread`: one waiting list in the firmware,
  `core/wait_list.cpp` (QEMU uses the same file). Own headers `bits/atomic_wait.h`,
  `bits/semaphore_base.h`, `latch`, `barrier`; `stop_token` changes the compiler's one:
  look at it again with a new compiler. Counting goes through `agy_count_*` (PSRAM).
- An app waits for its detached threads (`end_detached` in `cpp_runtime.cpp`, and in QEMU).
- `libcxx/include` (`-isystem`, before the compiler's headers) says "there are threads":
  `std::shared_ptr` then counts with `agy_count_add`/`agy_count_cas` (`atomic_rt.cpp`),
  right in the PSRAM too. `bits/shared_ptr_base.h` there changes one inline
  compare-and-exchange (`weak_ptr::lock`): look at it again with a new compiler.
  All modules that share a `shared_ptr` must be built with this folder.
- `std::atomic`: on Arm 1 to 4 bytes are inline `LDREX`/`STREX`, which see the other core
  only because `tlb_mpu_install()` marks the SRAM shareable (`shared_base`); on RISC-V
  every change is a call into `atomic_rt.cpp`; 8 bytes and more take a mutex on both.
  `lr.w`/`sc.w` in virtual memory never succeed (the trap ends the reservation): use
  `tlb_space_lr`/`tlb_space_sc`. QEMU has the same problem with `STREX`; the RP2350 has not.
  PSRAM: not safe between the cores. All limits: `cpp-agy.md` 5.5 and 5.6.
- Modules that use it: no `-ffreestanding`, but `-fno-builtin-printf -fexceptions -frtti -isystem agy-shlib/libcxx/include`.
- A function new in `AGY_EXP` must also go into the list in `tests/qemu/qemu_main.cpp`.

All tests in tables (libraries, apps, what each brings, build, use): `cpp-agy.md`,
section 12. A new test goes there too. How to build apps and libraries for every kind of
symbol, both ways (options, linker scripts, commands): section 13.

## Which library gives a name

- Libraries in `( )` are asked first, in their order, loaded already or not; then those that are
  loaded; then the symbol database. `loader_engine::settle_names()` decides before the link, and
  calls `loader_config::ambiguous` when several libraries have a strong name and none was named.
- The warning comes only at a link, not for a copy from the Flash. Test modules: `libdup_*`, `app_dup*`.
- `find_deps()` calls itself once for each library of a ring (16 levels): a few bytes more in its
  frame cost 16 times that of the main stack. Put locals in its `keep_t`. Print the frames with `-fstack-usage`.

## Board test

The test firmware is larger than 1 MB, so in that build the flash store
starts at `0x10180000`.


`-DAGY_BOARD_TEST=ON` puts the modules in the firmware. At boot it writes them to
the card, runs them and counts in `agy_bt_pass`, `agy_bt_fail`, `agy_bt_done`.

```sh
.claude/skills/agy-shlib/agy-brd.sh pico2 arm          # build, flash, read
.claude/skills/agy-shlib/agy-brd.sh pico2 arm reset    # restart only: one check more, if app_alpha is still in the flash
```

Another probe: `PROBE="0xVVVV 0xPPPP"` in front (numbers from `lsusb`). First copy a
file to RAM and back (`load_image`, `dump_image`, `cmp`), then flash. Seen on 2 January 2027:

- `1a86:8011` (WCH-Link, CMSIS-DAP mode) works without a special setting, all four runs passed. Slow (9 to 11 KB/s): flash and verify take 3 to 4 minutes, and the UART is silent until the verify ends.
- `1993:2021` (LUele CMSIS-DAP, HID) fails on the last block of each transfer: add `QUIRK=enable`; then all is right (14 KB/s).
  Its original firmware has no serial port in Linux (wrong interfaces in the CDC Union descriptor) and sets the speed one step late. Both faults were repaired in the firmware of the two probes here; flashing was not tested again after that.
- `c251:f001` (Keil CMSIS_DAP) leaves the USB in long transfers; the cause is not known. Do not use it to flash.

The log of each flash try is in `build/agy-bt-<board>-<isa>/agy-brd.log.try1` to `.try3`.

Run the first line, then the second, for each ISA. About one to two minutes each. The script stops when nothing has changed for 90 s.

| Board | Name | Probe | Arm | RISC-V |
|---|---|---|---|---|
| Pico 2 | `pico2` | `2e8a:000c` (Debug Probe) | 84 / 0 | 83 / 0 |
| WeAct | `weact` | `2e8a:000c` (the same probe) | 84 / 0 | 83 / 0 |

The count stays at 0 / 0 for more than 30 s: the card does not answer (UART:
`tlb_sd_init failed (rc=-10)`; later 1 / 1, `card mounted`). Do not run it again:
ask to push the card in again and to take the power off, the probe too.

(Passed / failed on 2 January 2027, first start; after a restart one more, if `app_alpha` is still in the flash. A board that
already holds the same modules in its flash gives the restart number on the first start too.)

- **It replaces what is in the flash** and files with the same names on the card.
  Tell the user, and run it only when they say that the board is on.
- Never open a serial port: the terminal is the user's. The script reads over SWD.
- One run per probe; the Pico 2 and the WeAct share one probe, so one of them at a time. The
  script checks the flash size and stops if the other board is connected.
- Both ISAs run one after the other without a power cycle.
- A silent UART is not proof of a cable fault: check the firmware first. The first
  Arm version threw its text away (`_write`), and the user's wires were right.
- Stop after two failed runs, and say what is proven.

## Rules of the code

- **Flash and PSRAM cannot be read while the flash is programmed.** The sector
  buffer, the veneers and the app stacks stay in SRAM (`mem_tier::sram_only`).
- **Start `tlb_init` before `mem_mgr`:** it brings up the PSRAM.
- **A linked copy holds absolute addresses.** It is used again only if the file
  (size, CRC-32), the firmware (`runtime_abi_id()`) and the copies of its
  libraries (`dep_extent`, `dep_gen`) are the same. After a change of
  `flash_obj_header`, change `kObjMagic`.
- **Libraries that need each other** are one group (`ensure_member` finds it, `link_group`
  links it: plan all, then finish all, one commit). `find_current` decides for a library
  and all that it needs at once: never check one alone. Test 13 on the PC and `app_pair`.
- **Lib → App variables and RTTI (`extern int app_var`, `_ZTI*`)** work via per-ASID `tlb-smmu` data pages (`kImportIsData`, up to 128 slots total / 32 per app, 256 pages of 4 KB together) when `.elf` apps are built with `-fdata-sections -T agy_app_rel.ld`. Unsplit objects are still refused cleanly with `data_import`.
- The list of limits (gone, can change, stays) is `cpp-agy.md` 5.10: keep it up to date.
- Limits: 16 apps (without PSRAM about 11: 48 page tables, 4 for each), 32 libraries per app (16 deep, 16 in a ring, 64 in use), 48 threads, 512 function veneers, 128 Lib→App data/RTTI slots, names up to 63 characters. What is full must be refused with an error, at the load: never dropped, and never a fault later (`tlb_take_tables`).
- **To open a file on the card is to read all of it.** Never open the libraries again for each symbol: `lib_defines()` keeps a filter. QEMU does not show this (its card is memory): Test 14 counts the files.
- `run app p1 p2 (lib1, lib2)`: `p1 p2` go to `main()`, the libraries in `(...)` are searched first (`listed_first()`), then the rest of the card, with a message for each library that was not named (`tell_not_named()`). Tests 15 and 16.
- Free what the search used before the variables of the app are allocated: their address is part of the key of the linked copy.
- Big objects do not go on the main stack (12,288 B, about 3 KB never used in the board test).
- Never add the RISC-V A extension to the flags of the modules.
- An app's code holds the addresses of its globals in the SRAM: `flash_store` keeps one
  copy for each place (`share_va`), never replaces one that runs, and keeps 2 idle ones.
- The board test keeps what the app returned at the first failure in `agy_bt_fail_rc`
  (for `app_cxx1`: the number of the check in `cxx_checks.hpp`).
- `agy_bt_fails` has the names of the first 6 failed checks; `agy-brd.sh` prints them all.
- `no SRAM lost`: without PSRAM the table of the symbol database is in the SRAM. It grows by one block of
  3,072 B for each 32 modules, and the check takes exactly that away (`sym_db::table_bytes()`).

- **Import slots change in one 32-bit write** (`emit_veneer`, word 0), because the other core may be
  inside one. Write the target and the table of the apps first, then word 0. The layout is in
  `agy-shared-lib.md` 4.4; RISC-V has a table of targets at a 4 KB boundary (`veneer_words_`).
- **`sym_db::complete()`**: only then may "not found" end a search; else `lib_defines()`. Every path
  that fails (write, read, memory) must make it false. The card image can be made full with `room` in the PC test.
- **Shared memory**: `unlink` takes the name, the last `close` the memory. `release_owner()` in the
  destroy callback of the address space closes what an app left open.
- The board's 2 KB hold one demo ring only: two at once is a real case there, never on the PiZero.

## Working rules

- Work in the user's folder, directly on `agy-tlb-smmu-symdb-8.x`. Do not switch
  the branch.
- The loader is the same in `cortex-m33-pico2-smp-8.x`: make each change in both
  projects, and test both.
- A fault gets a PC test that fails before the fix and passes after it.
- Ask before commit and before push. "Push" means both `origin` (local) and
  `github`, in the same step: never leave GitHub behind.
- After a change, correct the documents (the list in the loop) from the code and from the measured
  results, then rebuild only the PDFs whose `.md` or diagram changed:

```sh
for f in README docs/cpp-agy docs/aby-summary docs/agy-shared-lib docs/readme-agy-shared \
    docs/agy-readme docs/agy-sym-db docs/agy-spawn; do
  pandoc agy-shlib/$f.md -o agy-shlib/$f.pdf --from=markdown --pdf-engine=typst \
    --template=docs/pdf-style.typ --toc --toc-depth=2 --resource-path="agy-shlib/docs:."; done
```
