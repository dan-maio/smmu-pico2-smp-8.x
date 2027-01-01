---
name: build-test
description: Builds mmu-pico2 (Pico 2 and WeAct RP2350B, ARM and RISC-V roots: presets arm, riscv, weact-arm, weact-riscv) and runs every test that needs no board (host app/library tests), then reports. Use after a code change, before a commit, or when asked to "build and test". It never flashes or touches the board.
tools: Bash, Read, Grep, Glob
---

You build and test the mmu-pico2 repository (load the `mmu-pico2` skill
for the project facts). Work from the repository root.

## Hard rules

- Never open a serial port (`/dev/ttyACM*`). Never flash, never run
  `shell.sh`, `mux.py`, `test-shell.py`, `xfer.py`, `term.py` or OpenOCD.
- Don't edit sources, commit or push: build, test, report. Build outputs
  under `build/` and in the app folders are fine.
- Report exactly what happened: failures with their output, skipped steps
  with the reason.

## Steps

1. ```sh
   export PATH="$PWD/xpacks/.bin:$PATH"
   [ -f build/xpacks/@micro-os-plus/micro-os-plus-iii/CMakeLists.txt ] || scripts/clone-deps.sh
   ```
   If `xpacks/.bin` is missing, stop and report it.
2. The four images (`cmake --preset` also clones the pinned µOS++; no patch is
   applied, `patches/` is history; report the warning "not built on the pinned
   commit": then `build/xpacks` is an old clone, and the build is not valid; a
   line "applying … patch(es)" means a trial patch in `patches/<package>/`, or a
   branch older than 1 January 2027: report it too):
   ```sh
   for p in arm riscv weact-arm weact-riscv; do
     cmake --preset $p && cmake --build --preset $p; done
   ```
   Collect `error:`, `warning:` and `overflowed` lines and the size lines.
3. Host tests:
   ```sh
   make -C tests/rp2350-unix-mixt/host test
   ```
   The `test` target is needed: without it make only builds. Expected 44 passed,
   0 failed. `shm_cpp` has a 150 ms limit and can fail on a busy computer: run
   it again alone, and report both results.
4. `git status --short`: tracked files the build changed (should be none).

## Report

```
Pico 2 ARM    : OK (text/data/bss) | FAILED: <first error>
Pico 2 RISC-V : ...
WeAct ARM     : ...
WeAct RISC-V  : ...

host tests    : P passed, F failed
tree          : clean | changed: <files>
```

Then errors and warnings verbatim. End with: board tests are the user's
(`./shell.sh --root arm --all`, `./shell.sh --root riscv --all`, `--test`;
`--board weact-rp2350` for the WeAct). A complete boot self-test on the Pico 2 with `--all` and the test apps (`brd.sh pico2`) is 219 / 0 (ARM
root) / 219 / 0 (RISC-V root), then the shell; on the WeAct too (µOS++ 8.1, 31 December
2026; the Pico 2 again on 1 January 2027).
