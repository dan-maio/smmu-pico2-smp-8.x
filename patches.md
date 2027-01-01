---
title: "The patches: why, when, how"
subtitle: "mmu-pico2 — the local patches to µOS++, SCL and common-elf-reader"
---

# This tree: µOS++ 8.1, no patch applied (1 January 2027)

mmu-pico2-smp-8.x builds on the `smp-development-8.1` branches of the kernel and
the two ports, at the commits in the table. They hold all thirteen of this
project's changes: seven since 31 December 2026, the last six since 1 January
2027. `scripts/clone-deps.sh` applies nothing; the patch files are in the
`merged/` folders, kept as history. SCL and common-elf-reader are as below:
upstream, their patches not applied. A `*.patch` file put directly in
`patches/<repository>/`, to try a new change, is still applied at the next
build (Section 2).

| Repository | Branch, pinned commit | History (`patches/<repository>/merged/`) |
|---|---|---|
| `micro-os-plus-iii` | `smp-development-8.1`, `3bb1a342` | 0001–0009 |
| `micro-os-plus-iii-cortexm` | `smp-development-8.1`, `734dcbe3` | 0001–0002 |
| `micro-os-plus-iii-riscv` | `smp-development-8.1`, `b3df38b3` | 0001–0002 |
| `micro-os-plus-iii-devices-rp2xxx` | `smp`, `45fb301b` (no 8.1 branch) | none |

The patches and their commits in µOS++:

| Patch | Commit |
|---|---|
| kernel 0001 (`cpu_online ()`) | `5c99281e` |
| kernel 0002 (wake placement) | `739b5d86` |
| kernel 0003 (PSRAM, volatile counter) | `4583f2e3` |
| kernel 0004 (PSRAM, receive FIFO) | `5bce6b58` |
| kernel 0005 (multicore, volatile counter) | `e96cc64d` |
| kernel 0006 (mutex before the scheduler) | `1fd89038` |
| kernel 0007 (hooks at a context switch) | `e5006d7f` |
| kernel 0008 (Core 1's `mscratch`) | `0524c792` |
| kernel 0009 (weak C++ exception globals) | `48298a25` |
| Cortex-M port 0001 (save of a thread without privilege) | `734dcbe` |
| Cortex-M port 0002 (`scheduler::locked ()`) | `0d0ff0e` |
| RISC-V port 0001 (apps in U-mode) | `d8ee086` |
| RISC-V port 0002 (frames off an M-mode thread's stack) | `a94c133` |

The RISC-V port's `b3df38b` came after them, and was never a patch here:
`hrclock` reads the platform timer. Before it, `hrclock.now ()` on core 1 could
go back by almost one tick, in RISC-V mode.

The sources of before (the older pins with the last six patches applied) and
those of the commits in the table above, without `b3df38b`, differ only in
documents of the kernel. The six images (PiZero,
Pico 2 and WeAct, ARM and RISC-V), built with fresh clones, are byte for byte
those of before, so the board results hold for them. On 1 January 2027, with the
same images: PiZero ARM 471/0/1, RISC-V 469/0/4; Pico 2 ARM 219/0, RISC-V
219/0.

With `b3df38b`, 1 January 2027: the three RISC-V images build, host tests 44/0,
PiZero RISC-V 469/0/4, Pico 2 RISC-V 219/0. These runs also have a fix in
`arm_sup` (a guest in user mode that an interrupt could end as it started;
`docs/TLB-SMMU-MIXT.md`). Not run again: the WeAct, and the ARM images, which
use neither the RISC-V port nor `arm_sup`.

µOS++'s own tests passed with the last six changes: 580 under QEMU, and ten
boards (section 13.9 of the suite's `HOWTO.md`).

Never move a pin back before these commits without moving the patches back from
`merged/`: the two go together. A clone made before this change is not updated:
`clone-deps.sh` warns "not built on the pinned commit"; delete `build/xpacks`
and build again.

What follows, to Section 0, is how the tree got here in December 2026.

The port to 8.1:
- kernel 0001 (`cpu_online`): its declaration next to 8.1's
  `internal_is_rotation_requested_[]` in `os-sched.h`;
- kernel 0002 (wake placement): 8.1's `resume()` calls
  `scheduler::internal_reschedule ()` (the request deferred while the
  scheduler is locked); the placement calls it too, in place of
  `port::scheduler::reschedule ()`;
- kernel 0007 (switch hooks): the switch-in hook in 8.1's single-core path,
  after its time-slice code; the switch-out hook is in
  `internal_relink_running_ ()`, which both paths call;
- kernel 0009 (new): 8.1 defines `__cxa_get_globals()` and
  `__cxa_get_globals_fast()` (the C++ exception state of each thread);
  they are weak, so the OS keeps its own, the state of a thread without
  privilege in memory the thread may write.

The OS, for 8.1: `port_cpu_id()` is declared `unsigned`, as 8.1 does. The
memstat table grows in chunks of 8 entries, never copied (in mmu-pico2 too,
since b89ef1e): the thread
object is 12 bytes bigger in 8.1, and one growing table no longer found
a free piece of the 32 KB OS heap. The OS heap's out-of-memory hook is
cleared at start, so `new (std::nothrow)` returns null (the plain `new`
still ends the system with `bad_alloc`).

Board tests, on the pins of 30 December (kernel `1f9ef2d7`, RISC-V port
`2dbf55ba`), Pico 2 and WeAct: ARM 219/0, RISC-V 219/0 (the same patches on the PiZero, cortex-m33-pico2-smp-8.x: ARM 471/0/1, RISC-V 469/0/4).

The pins of 31 December 2026: the kernel and the RISC-V port moved to the
heads of `smp-development-8.1`; the Cortex-M port and the devices package
have no new commits. The patches apply unchanged. What is new for this
tree, from upstream:
- #207: a killed thread is forgotten by what it waited for before its
  context and its stack are destroyed (`thread_destroy_hook ()` runs
  earlier);
- #208: the idle thread tests the list of terminated threads under the
  lock.

The rest is tests and documents (the RISC-V port: `package-lock.json`
only).

Tests of these pins: all four images build; host tests 44/0. The
board tests are with the fix below. The ARM root ran under a QEMU model of the RP2350 made for this test
(not in this repository: two Cortex-M33, core 1 also as Hazard3, no PSRAM,
an SD card on SPI0; no instruction timing). The board image, unchanged,
boots on it and runs its whole self-test, swap and the RISC-V guests
included: Pico 2 219/0 in many runs, but one to four checks fail in others,
on the pins of 30 December too; WeAct 218/1 (one run). The RISC-V root was
not run.

Fixed on 31 December 2026, a race older than these pins (it caused the
failed checks under QEMU, on the pins of 30 December too): some code read
the core number and then that core's entry of a table with interrupts on. A
thread preempted between the two reads can go on on the other core, and it
then used that core's entry. Both reads now have interrupts off:
- `cur_thread ()` (new, `main.cpp`), used by `current_proc ()`,
  `app_fatal ()`, `app_unix_exit ()` and `os_cxa_get_globals ()`, and
  `tlb_port_current_space ()` (both ports): an app's call could be served
  for another process, or for none (a false "out of memory" or `EINVAL`);
- `scheduler::locked ()` of the Cortex-M port: patch 0002 of
  `patches/micro-os-plus-iii-cortexm/`.

`cur_thread ()` does not use `scheduler::current_thread ()`: that one takes
the kernel lock, and the OS also asks for the thread with other locks held.

Tested under the same QEMU model (ARM root, Pico 2 and WeAct images):
219/0 in 7 of 7 runs of the final images (4 and 3).

Board tests with these pins and this fix, 31 December 2026 (Pico 2 and
WeAct, one run each): ARM 219/0, RISC-V 219/0, the counts of 30 December.
The race was never seen on a board, so these runs show no regression, not
that it is gone.

# 0. Upstream, not applied (mmu-pico2, 30 December 2026)

*In this tree: no longer so for the kernel and the ports (see above).*


The 19 patches below are commits on the dan-maio branches since 30
December 2026. `scripts/clone-deps.sh` clones those branches at the
commits that hold them and applies nothing; `patches/` and this document
stay as history: what each change does, why, and what in the OS uses it.

| Repository | Branch | Commits, in order (patches) | Pinned |
|---|---|---|---|
| `dan-maio/micro-os-plus-iii` | `smp-2026-11-27` | `caa3e55e` `17759097` `6f2ecfcb` `c001a512` `6584c114` `e4a9c640` `7a48ab6c` `3824ea3c` (0001–0008) | `3824ea3c` |
| `dan-maio/micro-os-plus-iii-riscv` | `smp` | `049c902` `b524aa7` (0001–0002) | `b524aa7` |
| `dan-maio/micro-os-plus-iii-cortexm` | `smp` | `c515893` (0001) | `c515893` |
| `dan-maio/SCL-shared-new` | `master` | `ff09f50` `b44c95d` `9a25d16` `4f5a026` `cb78b79` `4214e5a` `4605693` (0001–0007) | `4605693` |
| `dan-maio/elf32_read_parse-new` | `master` | `6dce250` (0001) | `6dce250` (SCL's submodule) |

Three were changed on the way up (the files in `patches/` are the
versions before); the board tests (PiZero, Pico 2, both roots) ran on
the commits above:
- kernel 0006 tests `scheduler::started ()` instead of a new global flag;
- Cortex-M 0001 checks only with the MPU on (`MPU_CTRL.ENABLE`): without
  it `TTT` reports no region for any address, and every thread without
  privilege would be ended at its first switch;
- SCL 0006 points the `common-elf-reader` submodule at `6dce250`, the
  commit on GitHub (the patch pointed at a local commit).

A clone made before (on `tlb-smmu-local`) makes `clone-deps.sh` warn "not
built on the pinned commit": delete `build/xpacks` and run it again. The
bases in Section 1 and the steps in Section 2 are those of before.

# 1. Why there are patches

The project builds on three outside repositories, cloned under
`build/xpacks/` and never edited by hand:

| Clone | Folder | Branch / base |
|---|---|---|
| µOS++ IIIe kernel (SMP) | `build/xpacks/@micro-os-plus/micro-os-plus-iii` | `smp-2026-11-27`, base `5ceef2e8` |
| SCL, the Shared-Code Loader (`scl::reloc` links the `.ELF` apps and `.lib` libraries) | `build/xpacks/@dan-maio/SCL-shared-new` | `master`, base `83dfa1b` |
| common-elf-reader (SCL's submodule: ELF parsing, the ARM relocation applier) | `.../SCL-shared-new/common-elf-reader` | base `e891244` |
| µOS++ RISC-V port | `build/xpacks/@micro-os-plus/micro-os-plus-iii-riscv` | `smp`, base `eb91a03` |
| µOS++ Cortex-M port | `build/xpacks/@micro-os-plus/micro-os-plus-iii-cortexm` | `smp`, base `9a29944` |

(The other clone, `micro-os-plus-iii-devices-rp2xxx` `45fb301`, on branch
`smp`, is used as it is.)

These are fixed commits, not branch tips: `clone-deps.sh` checks out
exactly them (`UOS_*_COMMIT`, `SCL_COMMIT`), so a fresh checkout builds
what was tested. The µOS++ ones are the commits dan-maio's
`micro-os-plus-iii-suite` (branch `smp`) pins as its submodules; this
project needs only these four of the suite's packages. No dan-maio
branch contains these patches (on 24 December 2026), so they stay here.

What the OS needs and these repositories don't have, or have wrong, is
kept here as patch files, one change per file, in `git format-patch`
form:

```
patches/micro-os-plus-iii/      8 patches (kernel, board files)
patches/micro-os-plus-iii-riscv/ 2 patches (trap entry: user mode, stack guard)
patches/micro-os-plus-iii-cortexm/ 2 patches (context switch: user mode; scheduler::locked ())
patches/SCL-shared-new/         7 patches (scl::reloc)
patches/elf32_read_parse-new/   1 patch   (common-elf-reader)
```

So the outside repositories stay untouched, every local change is
visible and reviewable as a file in this repository, and a fresh
checkout builds the same thing.

## 1.1 Where the SMP µOS++ comes from

The original µOS++ IIIe (Liviu Ionescu, `micro-os-plus/micro-os-plus-iii`
and its suite) is single-core. The SMP version is dan-maio's work, on
GitHub as forks and new repositories:

1. It was first developed in one repository, `dan-maio/micro-os-plus-iii-smp2`
   (the kernel and the device packages as folders, the ports as submodules).
2. The kernel was pushed to the fork `dan-maio/micro-os-plus-iii`, branch
   `smp-2026-11-27` (4 December 2026): the tag `ilg-2026-10-08` plus the
   SMP commits (`git describe` of the pinned commit:
   `ilg-2026-10-08-70-g5ceef2e8`, 70 commits, 19 December 2026).
3. The ports are on branch `smp` of `dan-maio/micro-os-plus-iii-cortexm`
   and `-riscv`; the RP2350 device package became its own repository,
   `dan-maio/micro-os-plus-iii-devices-rp2xxx` (cut out of smp2 with
   `git subtree split`, history kept).
4. `dan-maio/micro-os-plus-iii-suite`, branch `smp` (a fork of the
   upstream suite), points its submodules at these repositories, at exact
   commits: the record of which commits work together. How it was made and
   kept up to date: `SMP-SUITE-FROM-UPSTREAM.md` in that suite.

This project does not clone the suite (it needs 4 of its packages): it
clones those repositories at the commits the suite records, then adds
its own patches.

# 2. How a patch is applied (in this tree only a new one, for a trial; in mmu-pico2 until 30 December 2026)

In this tree this is about the patches directly in `patches/<repository>/`;
those in the `merged/` folders are not applied (first section).

`scripts/clone-deps.sh` (in this tree run by the CMake configure, so at
each build; before, by `shell.sh` when the kernel clone was missing, or by
hand) does it:

1. clones each repository at its branch and checks out the pinned
   commit (SCL with its submodules, for common-elf-reader); a clone
   already there is left alone, with a warning if it is not built on the
   pinned commit;
2. creates the local branch **`tlb-smmu-local`** in the kernel and the
   two ports (in this tree; SCL and common-elf-reader too, until 30
   December 2026);
3. applies the patches of its folder in file-name order with `git am`,
   so each one is a commit (`git log` in the clone shows them);
4. on a re-run, compares the patches' subjects with the commits on
   `tlb-smmu-local` and applies only the missing ones. A clone that is
   already patched is left alone.

The order matters: SCL 0004 → 0007 build on each other (0007 adds the
streamed loader to the split-set code of 0004 and 0005), so they apply
only in sequence.

To start over: delete `build/xpacks` and run `scripts/clone-deps.sh`.
CMake stops with "run scripts/clone-deps.sh first" when a clone is
missing.

**Check that a clone matches `patches/`:** the commits after the base
must be exactly the patch files, nothing more:

```sh
git -C build/xpacks/@micro-os-plus/micro-os-plus-iii log --oneline 5ceef2e8..tlb-smmu-local   # 8
git -C build/xpacks/@micro-os-plus/micro-os-plus-iii-riscv log --oneline eb91a03..tlb-smmu-local  # 2
git -C build/xpacks/@micro-os-plus/micro-os-plus-iii-cortexm log --oneline 9a29944..tlb-smmu-local  # 2 (and the 8.1 commit)
git -C build/xpacks/@dan-maio/SCL-shared-new log --oneline 83dfa1b..tlb-smmu-local            # 7
git -C build/xpacks/@dan-maio/SCL-shared-new/common-elf-reader log --oneline e891244..tlb-smmu-local  # 1
```

An extra local commit in a clone changes the build without showing in
this repository (this happened once, in the PSRAM repository's SCL clone: an unused
commit, moved to the clone branch `code-ptr-hook-unused` on 23 December
2026).

**Moving to a newer commit:** set the new `UOS_*_COMMIT` / `SCL_COMMIT`
in `clone-deps.sh`, delete `build/xpacks`, re-run it (the patches must
still apply), rebuild, run the board tests, and update the bases here.
The kernel moved from `5facd5fa` to `5ceef2e8` on 24 December 2026 (the
suite's pin; that commit changes only the kernel's own test targets and
docs): same image, same board results.

**Changing a patch:** commit the change in the clone on
`tlb-smmu-local`, then `git format-patch -1` it (or re-export the whole
series) into the patch folder, and check as above.

The "When" columns give the date and the commit, in the PSRAM
repository `cortex-m33-pico2` (where the patches were made), that first
needed each patch; this repository started from that work.

# 3. The kernel patches (`patches/micro-os-plus-iii/`)

| # | What | Why | When (first used) | Used now |
|---|---|---|---|---|
| 0001 | `scheduler::cpu_online (cpu, on)`: takes a CPU out of thread scheduling and back, without touching any thread's affinity; an offline CPU runs only its idle thread | RP2350 Core 1 leaves µOS++ while it runs a guest of the other ISA (Hazard3 on the ARM root, Cortex-M33 on the RISC-V root). Pinning every thread to Core 0 instead would change the threads' own affinities | 16 Dec 2026, the first CMake build (`d8ac51c`) | yes: `main.cpp`, every guest start and stop (`cpu_online (1, false)` / `true`) |
| 0002 | SMP wake placement: a woken thread goes to an idle CPU (IPI) instead of the CPU that woke it | all timeouts expire on the CPU that runs the clock, so every thread woken from a sleep landed there, and light periodic threads all ran on one core | 16 Dec 2026 (`d8ac51c`) | yes, in the kernel (every wake-up); measured: a 2-thread app ran on Core 1 in 23 of 25 steps, 5 of 25 before |
| 0003 | PSRAM driver (both platforms): no `++` on a `volatile` loop counter | C++20 deprecates it (`-Wvolatile`); the build uses C++20 and warnings matter. Same delay, same code | 17 Dec 2026, Step 2 (`506ed2f`) | ARM root: compiled only (`cmake/board-rp2350-arm.cmake` builds `glue/psram.cpp`, but `PICO2_NO_PSRAM` skips `psram::init`); without the patch the C++20 build warns. RISC-V root: not compiled |
| 0004 | Cortex-M PSRAM driver: really drain the direct-mode RX FIFO | `(void) reg (QMI_DIRECT_RX);` does not read a volatile register in C++, so a byte stayed in the FIFO after each reset command and after the ID read's header. The RISC-V driver already read it correctly | 17 Dec 2026, Step 2 (`506ed2f`) | compiled only (no PSRAM: `psram::init` is not called) |
| 0005 | Cortex-M multicore: no `++` on a `volatile` guard counter | C++20 `-Wvolatile`, as 0003 | 17 Dec 2026, growing heaps (`24c7dee`) | yes: ARM root, Core 1 launch |
| 0006 | a mutex constructed before the scheduler takes no kernel lock | a static mutex is built before `main()`; its constructor entered the scheduler's critical section (on SMP the hardware spinlock), which Core 1, still in its boot ROM, can hold: the boot deadlocked in the first static mutex | 17 Dec 2026, Steps 3–5 (`575537e`), with the first static mutexes of the flash writer | yes: every boot |
| 0007 | hooks at a context switch: `os_rtos_thread_switch_out_hook`, `os_rtos_thread_switch_in_hook`; `thread::acquired_mutexes ()` | a thread with a damaged stack stopped the whole system; now the application may send it to a clean end, and set the stack limit register (`PSPLIM`) of the next one. The weak defaults do what the kernel did before | 25 Dec 2026 | yes: `app_end.hpp` (faults, `kill -9`), every context switch |
| 0008 | RISC-V platform for the RP2350: Core 1 starts with `mscratch` = 0 | the trap entry (next table) reads there whether the core was in U-mode | 25 Dec 2026 | yes: RISC-V root, Core 1 launch |

The RISC-V port has its own folder, `patches/micro-os-plus-iii-riscv/`:

| # | What | Why | When (first used) | Used now |
|---|---|---|---|---|
| 0001 | with `RISCV_USER_MODE`: a trap from U-mode puts its frame on the thread's M-mode stack (`mscratch`), `sp` is saved in the frame, and `riscv_port_switch_in_hook` is called at each switch. Without the define the port is as before | an app in user mode has a stack the OS must not trust, and its PMP entries must follow the thread | 25 Dec 2026 | yes: `user_mode.hpp`, RISC-V root |
| 0002 | `riscv_port_switch_in_hook (thread, frame)` returns the frame, which it may move; the trap return sets `mscratch` to the top of a frame's area whenever the frame is not just below the thread's saved `sp` | the stack guard of an app in M-mode: its trap frames go below the guard, not on the stack that overflowed into it | 26 Dec 2026 | yes: `user_mode.hpp` (`guard_set`), RISC-V root |

The Cortex-M port has its own folder, `patches/micro-os-plus-iii-cortexm/`:

| # | What | Why | When (first used) | Used now |
|---|---|---|---|---|
| 0001 | RP2350 `PendSV_Handler`: for a thread without privilege, `TTT` checks that the 100 bytes the switch saves below its `PSP` (r4-r11, lr, s16-s31) are in one MPU region it may write; if not, nothing is saved and the thread goes back to `0xF0000000`, where it faults | the save runs with privilege: an app in user mode that put its `PSP` at the start of one of its blocks made the OS write below the block | 28 Dec 2026 | yes: `user_mode.hpp`, ARM root (`guard spblk`) |
| 0002 | RP2350 `scheduler::locked ()` reads the core number and `lock_state[]` with interrupts off, as the RISC-V port does | a thread that moved to the other core between the two reads got that core's lock state: the assertion in `sleep_for ()` failed and the system stopped | 31 Dec 2026 | yes: the kernel, ARM root |

# 4. The SCL patches (`patches/SCL-shared-new/`)

SCL's `scl::reloc` links an `ET_REL` object (`gcc -r`) at a chosen
address. The OS uses it for every `exec`: the app and its libraries are
linked as one group, the code straight into a flash extent of the app
store, the writable data into RAM.

| # | What | Why | When (first used) | Used now |
|---|---|---|---|---|
| 0001 | `load_no_init()` (load without running `.init_array`) and `section_ranges()` (run address and size of `.init_array` / `.fini_array`) | the constructors and destructors must run in the app's own thread (what they allocate belongs to the process), not in the thread that loads | 16 Dec 2026, step 1 of the C++ apps (`b29c2db`) | `section_ranges()` yes (`main.cpp`, the app's constructors and destructors); `load_no_init()` no longer (the RAM loader that used it was removed on 22 Dec 2026) |
| 0002 | `module::used` is the real end of what `load()` put in the arena | `load()` wrote the sorted `.ARM.exidx` table past `used`; a caller using the arena after it overwrote the table and the first `throw` failed | 16 Dec 2026, C++ exceptions (`be4c4a8`) | no: only `load()` / `load_no_init()`, which the OS no longer calls; kept so the series applies in order |
| 0003 | RISC-V (RV32) relocatable objects: a header-only applier (`riscv-reloc.hpp`) for the `SHT_RELA` relocations of `-mcmodel=medany -mno-relax` objects; `module::machine` | SCL took only ARM objects. The loader is pure data work, so either root can link either ISA (an ARM OS placing a RISC-V guest, and the other way round) | 16 Dec 2026, apps as `.ELF` on both ISAs (`c6bb015`) | yes: every RISC-V app and library, on both roots |
| 0004 | `load_split_no_init()`: code and data in two areas, each with a buffer and a run address | code must be linked for memory it cannot be written in place (flash) while its globals go to RAM; the unwind table is placed with the code and registered by the caller (`exidx_base`, `exidx_count`, `data_used`) | 16 Dec 2026, elf-opt step 1 (`f4c1fb1`; then code in PSRAM, later flash) | the function no longer; its split layout, `module` fields and run-address rules are what 0005 and 0007 use |
| 0005 | `load_split_set_no_init()`: a group of modules that import each other (cycles too), in two areas; `MAX_SET` 4 → 16; `sym()` answers exports only; `DL_EXIDX_MAX` 8 → 16 and settable | an app and its libraries are linked together at `exec`, and a static symbol of one module must not answer another module's import | 17 Dec 2026, libraries stage A (`bdeffdd`) | `module_set`, `MAX_SET`, `sym()` and `DL_EXIDX_MAX` yes (the build sets `DL_EXIDX_MAX` = 4 × `MAX_PROC_SLOTS` = 64, `cmake/os-config.cmake`); the RAM function itself no longer |
| 0006 | `ext_first`: an import goes to the caller's resolver first, then to the group | what the OS gives (its exports, libraries already linked elsewhere) must win over a library in the group that defines the same name | 17 Dec 2026, shared libraries (`7492450`) | yes: both calls pass `ext_first = true` (`main.cpp`) |
| 0007 | streamed split-set loader: `measure_split_set_no_init()` and `load_split_set_stream_no_init()`; sources are `byte_source` views, the code is relocated one scratch-sized chunk at a time and handed to a sink at its run address; `MAX_SECTIONS` 48 → 64; a host test comparing it byte-for-byte with the RAM loader | link an app straight from the SD card into a flash extent, without holding the file or its code in RAM (big apps, `bigcpp`, `huge`) | 19 Dec 2026, streamed relocation (`37c1dd4`) | yes: every link (`app_link_stream`, the library units); since 22 Dec 2026 the only link path |

# 5. The common-elf-reader patch (`patches/elf32_read_parse-new/`)

| # | What | Why | When (first used) | Used now |
|---|---|---|---|---|
| 0001 | `R_ARM_THM_JUMP24` to a Thumb function is not interworking: mask the Thumb bit and write the branch; test added | a Thumb `B.W` (a tail call) to a Thumb function has the Thumb bit set in S, the normal case, and `apply()` refused it as interworking, like an ARM `B`. Any ARM app with a tail call to another function failed to link | 16 Dec 2026, apps as `.ELF` (`c6bb015`) | yes: every ARM app and library |

# 6. Both repositories

The PSRAM repository (`cortex-m33-pico2`, Waveshare RP2350-PiZero) uses
the same 19 patch files, byte for byte, applied the same way. There
0003 and 0004 run at every boot (PSRAM detection), and the writable data
of linked apps goes to PSRAM instead of this repository's 24 KB SRAM
cache-globals region.
