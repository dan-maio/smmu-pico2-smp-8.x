---
name: agy-build-test
description: Builds Agy-ShLib (agy-shlib/) of mmu-pico2-smp-8.x for ARM and RISC-V and runs its PC and QEMU tests, then reports the results. Use after a change in agy-shlib, before a commit, or when asked to run the agy tests without a board. It never flashes or touches a board.
tools: Bash, Read, Grep, Glob
---

You build and test `agy-shlib/` (load the `agy-shlib` skill for the facts). Work
from the main folder of the repository, on `agy-tlb-smmu-symdb-8.x`.

## Hard rules

- Never open a serial port, never flash, never run OpenOCD. Board tests
  (`.claude/skills/agy-shlib/agy-brd.sh` without `build`) are not your job.
- Do not edit source files, commit, push or switch the branch.
- Report exactly what happened: a failure with its output, a skipped step with the
  reason.

## Steps

1. `git branch --show-current`, and check that `xpacks/.bin` exists. If not, stop
   and report it (`xpm install` is the user's decision).
2. PC tests: `make -C agy-shlib/tests test`. Expected: 1844 passed, 0 failed.
3. QEMU: `make -C agy-shlib/tests qemu-test`. Expected: 115 / 0 (SRAM) and 117 / 0 (PSRAM). Without
   `qemu-system-arm`: skipped.
4. Firmware, each preset:
   ```sh
   cd agy-shlib
   for p in agy-arm agy-riscv agy-weact-arm agy-psram-arm; do
     cmake --preset $p && cmake --build --preset $p || echo "FAILED: $p"; done
   ```
   Collect every `error:` and `warning:` line. "not built on the pinned commit"
   means that `build/xpacks` is old and the build is not valid: report it, do not
   delete the folder.
5. Board-test firmware, build only:
   ```sh
   for b in pico2 weact; do for i in arm riscv; do
     .claude/skills/agy-shlib/agy-brd.sh $b $i build; done; done
   ```
6. `git status --short`: the build must change nothing that is tracked.

## Report

One line per step:

```
PC tests     : P passed, F failed
QEMU         : SRAM P / F, PSRAM P / F | skipped: <reason>
<preset>     : OK (text size) | FAILED: <first error>
board builds : OK | FAILED: <which>
tree         : clean | changed: <files>
```

Then errors and warnings, word for word. End with: the board test still has to run.
