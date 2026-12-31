---
title: "patches/: which folders the build uses"
---

`scripts/clone-deps.sh`, run at each CMake configure, applies the `*.patch`
files that are directly in the three `micro-os-plus-iii*` folders, and nothing
else. The other files are kept as history, and are **never applied**: the
commits that `clone-deps.sh` pins already hold them.

| Folder | Applied at each build | History, not used by the build |
|---|---|---|
| `micro-os-plus-iii/` | 0007, 0008, 0009 | `merged/`: 0001 to 0006, in the kernel's `smp-development-8.1` |
| `micro-os-plus-iii-cortexm/` | 0001 | `merged/`: 0002, in the port's `smp-development-8.1` |
| `micro-os-plus-iii-riscv/` | 0001, 0002 | none |
| `SCL-shared-new/` | none | all 7, on SCL's `master` |
| `elf32_read_parse-new/` | none | 0001, on its `master` |

When µOS++ takes in another patch, move its file to `merged/` in the same
commit as the new pin in `clone-deps.sh`, then rename or delete
`build/xpacks` so that the next build clones again. Do not delete the file.

What each patch does, why, and its commit in µOS++: `../patches.md`.
