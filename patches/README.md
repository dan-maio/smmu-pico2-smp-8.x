---
title: "patches/: history, the build uses none of them"
---

**The build applies no patch.** Since 1 January 2027 the commits that
`scripts/clone-deps.sh` pins hold all of these changes. The files stay here as
history: do not delete them, and do not move them out of `merged/`, because then
they would be applied a second time.

| Folder | Files | Where the changes are |
|---|---|---|
| `micro-os-plus-iii/merged/` | 0001 to 0009 | the kernel's `smp-development-8.1` |
| `micro-os-plus-iii-cortexm/merged/` | 0001, 0002 | the port's `smp-development-8.1` |
| `micro-os-plus-iii-riscv/merged/` | 0001, 0002 | the port's `smp-development-8.1` |
| `SCL-shared-new/` | 0001 to 0007 | SCL's `master` |
| `elf32_read_parse-new/` | 0001 | its `master` |

A new change to µOS++ can still be tried here first: a `*.patch` file put
directly in one of the three `micro-os-plus-iii*` folders is applied at the next
build. When µOS++ takes it in, move its file to `merged/` in the same commit as
the new pin in `clone-deps.sh`, then rename or delete `build/xpacks` so that the
next build clones again.

What each patch does, why, and its commit in µOS++: `../patches.md`.
