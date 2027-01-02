---
title: "Agy-SymDB: Persistent SD-Card Symbol Database for Agy-ShLib"
subtitle: "Architectural analysis and Mini-LSM design (Sorted Hash Index + Append-Only Delta Log) for indexing all non-local symbols of shared libraries and applications across the PSRAM and non-PSRAM tlb-smmu projects"
date: "2 January 2027"
---

# 1. Executive Summary & Design Goals

This document analyzes the feasibility, data structures, on-disk format, synchronization strategy, and loader integration for a **persistent on-SD-card exported symbol database (`agy::sym_db`)** serving the `agy-shlib` single-copy relocation loader (`agy::reloc`, evolved from `scl::reloc`) across both RP2350 `tlb-smmu` projects:

- **Non-PSRAM repository (Pico 2 / WeAct):** `mmu-pico2-smp-8.x` (base branch `agy-tlb-smmu-shared-8.x`, commit `a78a62f`)
- **PSRAM repository (RP2350 + 8 MB QMI PSRAM):** `cortex-m33-pico2-smp-8.x` (base branch `agy-tlb-smmu-shared-8.x`, commit `2d90cc5`)
- **Development branch:** `agy-tlb-smmu-symdb-8.x` in both repositories, made from `agy-tlb-smmu-shared-8.x`.

A direct diff between both repositories confirms that `agy-shlib/loader/` and `agy-shlib/core/` (excluding ~20 lines in `core/main.cpp`) are **100% identical**, meaning `agy::sym_db` and its loader hooks can be implemented cleanly as a shared subsystem across both projects.

## 1.1 Requirements-to-Architecture Summary

| Requirement | Concrete `Agy-SymDB` Design |
|---|---|
| **Index ALL non-local symbols of libs & apps** | Extracts every defined non-local ELF `.symtab` symbol (`bind != STB_LOCAL && shndx != SHN_UNDEF && st_name != 0`) from both `*.lib` and `*.elf` files — functions (`STT_FUNC`), data/vtables/RTTI (`STT_OBJECT`), `STT_NOTYPE`, `SHN_ABS`, `SHN_COMMON`, `STB_GLOBAL`, and `STB_WEAK`. |
| **List of all libs & apps per symbol** | Maps each symbol name to a contiguous, priority-sorted **posting list** of `(module_id, sym_type, sym_bind)` covering every `.lib` and `.elf` on the SD card that exports it. |
| **On-SD structure** | **Per-ISA Mini-LSM (Sorted Hash Index + Append-Only Delta Log)** stored in 3 plain 8.3 FAT32 root files per architecture: `SYMA_A.IDX`, `SYMA_B.IDX`, `SYMA.LOG` (ARM `EM_ARM=40`) and `SYMR_A.IDX`, `SYMR_B.IDX`, `SYMR.LOG` (RISC-V `EM_RISCV=243`). Both DBs coexist cleanly on one microSD card. |
| **Filesystem compatibility** | Uses the existing bare-metal FAT32 driver (`tests/rp2350-unix-lite/fat32.h`) directly via `fat32_fh_*` and `fat32_list_root`; requires **no** FAT32 `rename()` and **no** RTC/`mtime`. |
| **Firmware + External PC writes** | Firmware deletes (`rm`) and the files that the board test writes update `SYM{A\|R}.LOG` immediately; external PC edits are caught automatically via fast mount-time `(name, size, first_clus)` diff plus lazy exact-`CRC32` validation on open. |
| **Last-resort loader fallback** | Preserves `agy::reloc`'s fast resolution path first (runtime → attached libs → resident Flash XIP → CLI-named libs / loading app), querying `sym_db` **last** and picking the first eligible provider. |
| **Scale & RAM budget** | Optimized for **tens of libs/apps** (scales smoothly to **256 modules per ISA**, with automatic fallback if a card exceeds 256 files). Runtime lookup uses **~4–9 KB RAM** (the module table takes about 3 KB for each 32 modules, only as far as it is needed) and **2–3 SD sector reads**; compaction uses fast single-pass in-RAM merge on PSRAM boards or a **buffered dynamic 4/8/16-bucket streaming merge** (2 KB sequential read buffers + per-bucket in-RAM string pools + 512 B buffered section bursts) on SRAM-only Pico 2. |

---

# 2. Audit of the Current `agy-shlib` Codebase

## 2.1 How `agy::reloc` Currently Resolves Symbols

In `agy-shlib/loader/agy_reloc.cpp`, both `loader_engine::load_app()` and `loader_engine::find_deps()` perform symbol-driven dependency discovery without any manifest files:

1. **Firmware runtime exports:** `cfg_.runtime.find(ctx, name, addr)` (exceptions, `malloc`/`new`, `printf`, µOS++ RTOS primitives).
2. **Already-attached dependencies:** `attached[]` (for apps) or `work.deps[]` (for libraries currently being linked).
3. **Already-resident Flash XIP shared libraries:** `shlibs_[]` checked via `find_obj_export()` (XIP memory reads, zero SD I/O).
4. **CLI-named libraries & loading-app probe:** libraries listed inside `(...)` (`run app_work p1 p2 (libwork)` or `app_work (libwork)`) are separated from `main()` execution parameters (`p1 p2`) and hoisted to `card_[0..card_named_-1]` via `listed_first()`. Inside `find_deps()`, if an undefined symbol is not in named libraries but is defined strongly by the currently loading app (`cur_app_has_`), the search stops so Lib→App veneers/data slots bind to the app. **Now these named libraries are asked before steps 2 and 3,** so a library that is loaded already does not win against one that you name. When a module is linked, `settle_names()` also looks up each name that it takes from a library: if another library has it as a strong symbol and none was named, `loader_config::ambiguous` is called and the shell prints a warning (`cpp-agy.md`, section 13.7).
5. **Slow SD-card linear fallback (the bottleneck):** For any remaining undefined symbol, the loader iterates through every remaining `.lib` file in `card_[]` and calls `lib_defines(card_[c].name, nm, has)`.

**Why Step 5 is expensive today:**

- Each cold call to `lib_defines()` invokes `cfg_.catalog.open()` (`sd_open_file` in `core/main.cpp`), which reads the **entire `.lib` file** over SPI0 to compute its IEEE CRC32 before parsing `.symtab`/`.strtab`.
- Although `card_lib` builds an ephemeral per-load Bloom filter in RAM after the first open, that filter is **discarded when `load_app()` finishes** (`card_scope::~card_scope()`).
- On a cold load with 32 libraries on the SD card (such as `app_many` + 32 `libmany_*` modules), the loader must open, CRC-scan, and parse up to dozens of `.lib` files over SPI0 just to locate a handful of providers.
- Additionally, `list_card()` only enumerates `-arm.lib` / `-riscv.lib` — `.elf` application exports are not indexed on the SD card at all.

## 2.2 Measured Symbol Footprint on Real Modules

To ground the database sizing in real numbers rather than guesses, all 20 built ARM `ET_REL` modules in `agy-shlib/tests/build_host/` were scanned for defined non-local symbols (`bind != STB_LOCAL && shndx != SHN_UNDEF && st_name != 0`):

| Module | `STB_GLOBAL` | `STB_WEAK` | Total Non-Local | String Bytes | Max Name Len |
|---|---:|---:|---:|---:|---:|
| `app_alpha-arm.elf` | 8 | 5 | 13 | 288 B | 32 B |
| `app_cxx1-arm.elf` | 2 | 72 | 74 | 5,934 B | 291 B |
| `app_cxx2-arm.elf` | 2 | 72 | 74 | 5,934 B | 291 B |
| `libdsp-arm.lib` | 14 | 5 | 19 | 484 B | 50 B |
| `libbroker-arm.lib` | 29 | 14 | 43 | 1,609 B | 74 B |
| `libcompute-arm.lib` | 11 | 10 | 21 | 828 B | 124 B |
| `libcxx-arm.lib` | 270 | 6 | 276 | 6,729 B | 80 B |
| **All 20 ARM modules combined** | **404** | **261** | **665** | **25,772 B** | **291 B** |

**Key empirical takeaways:**

1. **Compact total size:** For tens of modules (e.g., 20–80 files across both ARM and RISC-V), the database holds only **~700 to ~3,000 unique symbols** and **~30–150 KB** total on the SD card.
2. **Long C++ mangled names are real:** `app_cxx1` and `app_cxx2` already produce 291-byte symbol names (STL templates/lambdas). Any fixed-width inline string key (e.g., 64 B) would truncate or fail; variable-length names in a dedicated string pool (up to 384+ bytes, matching `agy_reloc.cpp`) are mandatory.
3. **Many weak duplicates across C++ modules:** Nearly 40% of exports are `STB_WEAK` (inline methods, template instantiations, vtables, RTTI) repeated across multiple apps and libraries. Recording `sym_bind` and `sym_type` per posting is essential for ODR-correct resolution.

## 2.3 Verification of "Export ALL Non-Local Symbols"

Checking `agy-shlib/CMakeLists.txt`, `agy-shlib/tests/Makefile`, `agy-shlib/libcxx/mk_libcxx.py`, and `agy-shlib/loader/agy_reloc.cpp`:

- **Build pipeline:** Both `.lib` and `.elf` modules are compiled with `-fno-pic -r -Wl,--force-group-allocation` and stripped with `objcopy --strip-unneeded -R .comment ...`. GNU `objcopy --strip-unneeded` **never removes** defined `STB_GLOBAL` or `STB_WEAK` symbols (only unreferenced local/debug symbols). No `-fvisibility=hidden` is used.
- **`libcxx` special case:** `mk_libcxx.py` explicitly runs `--localize-symbol=<h>` only on private compiler arithmetic helpers that must not shadow firmware runtime exports — turning them into `STB_LOCAL`, which naturally excludes them from non-local exports.
- **Flash XIP export table (`write_exports` in `agy_reloc.cpp`):** Already emits every symbol satisfying `bind != kStbLocal && shndx != kShnUndef && no != 0u` for both `flash_kind::shlib` and `flash_kind::app`.
- **`agy::sym_db` rule:** Uses the exact same predicate (`bind != STB_LOCAL && shndx != SHN_UNDEF && st_name != 0`) across **both** `*.lib` and `*.elf` files, preserving `STT_FUNC`, `STT_OBJECT`, `STT_NOTYPE`, `SHN_ABS`, and `SHN_COMMON`.

## 2.4 Audit of `fat32.h` Capabilities & Constraints

Inspecting `tests/rp2350-unix-lite/fat32.h` reveals two critical constraints that shape the storage engine:

1. **Full random-access file I/O is already present:**
   - `fat32_fh_open(vol, name, FAT32_O_WRITE | FAT32_O_CREAT | FAT32_O_TRUNC, &fh)`
   - `fat32_fh_read(&fh, off, dst, len)` / `fat32_fh_write(&fh, off, src, len)` (supports random write and append at `off == fh.size`)
   - `fat32_fh_sync(&fh)` / `fat32_fh_close(&fh)` / `fat32_remove_file(vol, name)`
2. **No `fat32_rename_file()` and no `mtime` field:**
   - `fat32_dirent_info_t` exposes `{ char name[64]; uint32_t size; uint32_t first_clus; uint8_t attr; }`.
   - RP2350 has no battery-backed RTC, and `mk_sdcard_img.py` leaves FAT32 timestamps zeroed.
   - Therefore:
     - **Atomic updates** must NOT depend on `rename()` — instead, we use **A/B ping-pong base files** (`SYMA_A.IDX` / `SYMA_B.IDX` for ARM, `SYMR_A.IDX` / `SYMR_B.IDX` for RISC-V), mirroring `flash_store`'s proven dual-copy superblock design.
     - **External change detection** uses `(name, size, first_clus)` at mount time plus full IEEE `file_crc` stored in the module table.

---

# 3. Data Structure Study for SD-Card Block Storage

SD cards perform I/O in **512-byte sectors** over SPI0 (~0.5–1.2 ms per random sector read) while RP2350 SRAM is shared tightly with `libtlb_smmu` frames. Five candidate structures were evaluated against these constraints:

| Candidate Structure | Lookup SD Reads | Write / Update Cost | Peak Runtime SRAM | Code Size | Power-Loss Safety | Assessment |
|---|---:|---|---:|---:|---|---|
| **1. On-disk Hash Table** (4 KB buckets + string/posting pool) | **1–2** ($O(1)$) | Fast append; requires global rehash when load > 70% (or extendible directory) | ~4–8 KB | ~250–400 LOC | Medium (in-place bucket mutation risks half-written chain) | Fast lookup, but in-place updates are fragile on power loss |
| **2. Hash-Keyed B+Tree** (8 B `hash64` keys, 4 KB pages) | **2–3** ($O(\log_B N)$, root cached → 1–2) | Clean incremental insert/delete, no global rebuild | ~8–12 KB (2–3 page buffers) | ~700–1,200 LOC | Complex (requires WAL or copy-on-write page shadow tree) | Strong for thousands of frequent writes; over-engineered for tens of modules |
| **3. Sorted Hash Index + Append Delta Log (Mini-LSM)** | **2–3** (coarse RAM index + binary search + tiny delta) | **Fastest & safest** (append-only WAL; periodic A/B compaction) | **~4–6 KB** lookup; ~16 KB compact | **~350–500 LOC** | **Excellent** (immutable A/B base + CRC32-framed WAL) | **Selected — ideal fit for `fat32.h`, RP2350 SRAM, and tens of modules** |
| **4. String-Keyed B-Tree** (raw names in internal nodes) | 3–5 (low fanout from 200–300 B C++ names) | Incremental | ~12–16 KB | ~900+ LOC | Complex | Poor fanout for C++ mangled names; prefix range queries not needed |
| **5. On-disk Trie / Radix Tree** | Many small random reads (pointer chasing) | Hard to mutate or reclaim space | High if cached | ~600+ LOC | Poor | Unsuitable for 512-byte block storage |

## 3.1 Why Dual-Hash Keying Beats Raw-String Keys

Rather than sorting or indexing raw variable-length C++ symbol names directly, `agy::sym_db` keys every index record by the **exact same 80-bit composite fingerprint** already used in `agy::reloc::sym_index` (`insert()`, `find()` and `second_hash()` in `loader/agy_reloc.cpp`):

- `hash1 = fnv1a_32(name)` (FNV-1a 32-bit, non-zero)
- `hash2 = second_hash(name)` (Murmur3-style avalanche mix, independent of FNV-1a)
- `name_len = uint16_t(name.size())`

**Benefits:**

- Fixed **20-byte** index records regardless of whether a symbol is `main` (4 B) or a 291-byte C++ lambda mangling.
- Sorting by `(hash1, hash2, name_len)` makes binary search and K-way merge trivial and cache-friendly (25 entries per 512-byte SD sector).
- **Zero false positives:** Once `(hash1, hash2, name_len)` matches, the lookup reads `name_len` bytes from the String Pool at `name_off` and performs an exact `memcmp` (scanning adjacent equal-key entries if a collision ever occurred).

---

# 4. Mini-LSM On-Disk Format & Algorithms

## 4.1 Per-Architecture File Set on FAT32 Partition 1

To strictly distinguish **ARM Cortex-M33 (`EM_ARM = 40`)** from **RISC-V Hazard3 (`EM_RISCV = 243`)** when both ISAs share the same microSD card, each architecture maintains its own isolated 3-file Mini-LSM in plain 8.3 uppercase filenames (1 FAT32 root entry each, zero VFAT LFN overhead):

```text
FAT32 Root Directory (RP2350DATA)
├── SYMA_A.IDX     ARM (EM_ARM=40)    Base sorted hash index — Copy A
├── SYMA_B.IDX     ARM (EM_ARM=40)    Base sorted hash index — Copy B
├── SYMA.LOG       ARM (EM_ARM=40)    Append-only CRC32-framed delta log
├── SYMR_A.IDX     RISC-V (EM_RISCV)  Base sorted hash index — Copy A
├── SYMR_B.IDX     RISC-V (EM_RISCV)  Base sorted hash index — Copy B
└── SYMR.LOG       RISC-V (EM_RISCV)  Append-only CRC32-framed delta log
```

**Why separate per-architecture DBs are superior:**

- **Strict ELF `e_machine` isolation:** Both `db_header::machine` and `log_header::machine` encode the target ISA (`40` or `243`), validated on mount; every indexed ELF is checked for `e_machine == machine_`, and opposite-ISA suffixed files (`-riscv.*` on ARM, `-arm.*` on RISC-V) are skipped without opening over SPI0.
- **2× module capacity & 2× smaller files:** Each ISA gets its own full `256`-module table (`kMaxModules = 256`), halving index size, lookup time, and compaction memory when both ARM and RISC-V binaries (plus coexisting `unix-lite` binaries) live on the same card. If a card exceeds 256 files for one ISA, `complete()` becomes false and `agy::reloc` transparently falls back to scanning SD `.lib` files so nothing ever fails to link.

On mount, `agy::sym_db::init(io, machine)` reads the 64-byte header of both `SYM{A|R}_A.IDX` and `SYM{A|R}_B.IDX`, verifies magic + `version` + `machine` + `header_crc32` + `body_crc32`, and picks the copy with the **higher valid `generation`** as the active base. If `SYM{A|R}.LOG` exists and its `machine` and `base_gen` match, valid CRC32-framed delta records are replayed; any torn trailing record from a power cut is safely ignored and healed via immediate compaction.

## 4.2 Base Index File Layout (`SYMA_A.IDX` / `SYMA_B.IDX` and `SYMR_A.IDX` / `SYMR_B.IDX`)

```text
+-----------------------------------------------------------------------+
| Offset 0x0000: db_header (64 bytes)                                   |
|   magic="SYMD", version=1, generation, module_count, sym_count,       |
|   posting_count, modules_off, index_off, postings_off, strings_off,   |
|   total_bytes, body_crc32, header_crc32                               |
+-----------------------------------------------------------------------+
| Section 1: Module Table (module_count * 84 bytes)                     |
|   db_module_rec[0 .. module_count - 1]  (ARM & RISC-V, LIB & APP)     |
+-----------------------------------------------------------------------+
| Section 2: Sorted Hash Index (sym_count * 20 bytes)                   |
|   db_sym_rec[0 .. sym_count - 1]  sorted by (hash1, hash2, name_len)  |
+-----------------------------------------------------------------------+
| Section 3: Posting Lists (posting_count * 4 bytes)                    |
|   db_posting_rec[0 .. posting_count - 1]                              |
|   Each symbol owns slice [posting_off .. posting_off + posting_count) |
|   pre-sorted: LIB+GLOBAL > LIB+WEAK > APP+GLOBAL > APP+WEAK           |
+-----------------------------------------------------------------------+
| Section 4: String Pool (variable bytes)                               |
|   NUL-terminated full symbol names (supports 384+ byte C++ names)     |
+-----------------------------------------------------------------------+
```

### Exact C++20 On-Disk Record Structures

```cpp
namespace agy::symdb {

inline constexpr uint32_t kIdxMagic     = 0x444D5953u; // "SYMD"
inline constexpr uint32_t kLogMagic     = 0x4C4D5953u; // "SYML"
inline constexpr uint16_t kDbVersion    = 1u;
inline constexpr uint32_t kMaxSymName   = 384u;

enum class mod_kind : uint8_t { unknown = 0, lib = 1, app = 2 };

struct db_header {
    uint32_t magic;          // kIdxMagic
    uint16_t version;        // kDbVersion
    uint16_t machine;        // Target ELF e_machine (EM_ARM=40 or EM_RISCV=243)
    uint32_t generation;     // monotonic commit counter (A/B winner)
    uint32_t next_module_id; // monotonic module ID allocator
    uint32_t module_count;
    uint32_t sym_count;
    uint32_t posting_count;
    uint32_t modules_off;
    uint32_t index_off;
    uint32_t postings_off;
    uint32_t strings_off;
    uint32_t total_bytes;
    uint32_t body_crc32;     // IEEE CRC32 of [modules_off .. total_bytes)
    uint32_t reserved[2];
    uint32_t header_crc32;   // IEEE CRC32 of bytes [0 .. 60)
};
static_assert(sizeof(db_header) == 64);

struct db_module_rec {
    uint16_t module_id;      // 1..65535 (0 = invalid)
    uint16_t machine;        // EM_ARM (40) or EM_RISCV (243)
    uint8_t  kind;           // mod_kind::lib (1) or mod_kind::app (2)
    uint8_t  flags;          // bit 0 = active
    uint16_t reserved;
    uint32_t file_size;
    uint32_t first_clus;     // FAT32 start cluster (fast external-edit detector)
    uint32_t file_crc;       // IEEE CRC32 of entire ELF file
    char     name[64];       // FAT32_NAME_MAX (NUL-terminated)
};
static_assert(sizeof(db_module_rec) == 84);

struct db_sym_rec {
    uint32_t hash1;          // fnv1a_32(name)
    uint32_t hash2;          // second_hash(name)
    uint32_t name_off;       // byte offset inside Section 4 (String Pool)
    uint32_t posting_off;    // element index inside Section 3 (Posting Lists)
    uint16_t name_len;       // exact byte length (excluding NUL)
    uint16_t posting_count;  // number of modules exporting this symbol
};
static_assert(sizeof(db_sym_rec) == 20);

struct db_posting_rec {
    uint16_t module_id;      // references db_module_rec::module_id
    uint8_t  sym_type;       // ELF st_info & 0x0F (STT_FUNC, STT_OBJECT, ...)
    uint8_t  sym_bind;       // ELF st_info >> 4   (STB_GLOBAL, STB_WEAK, ...)
};
static_assert(sizeof(db_posting_rec) == 4);

} // namespace agy::symdb
```

## 4.3 Append-Only Delta Log (`SYM{A|R}.LOG`)

`SYM{A|R}.LOG` begins with a 32-byte header `{ magic = "SYML", version = 1, machine, base_gen, reserved[5] }` followed by self-framed, CRC32-protected records:

```text
Record Type 1 — REC_DEL_MODULE (16 bytes):
  { uint8_t type=1, uint8_t pad[3], uint32_t body_len=4,
    uint16_t module_id, uint16_t pad2, uint32_t rec_crc32 }

Record Type 2 — REC_ADD_MODULE (variable length):
  { uint8_t type=2, uint8_t pad[3], uint32_t body_len,
    db_module_rec mod (84 B),
    uint32_t sym_count,
    repeated sym_count times:
      { uint32_t hash1, uint32_t hash2, uint16_t name_len,
        uint8_t sym_type, uint8_t sym_bind, char name[name_len] },
    uint32_t rec_crc32 }
```

- **Saving/overwriting a file:** If `name` already exists in the active Module Table with `old_id`, append `REC_DEL_MODULE(old_id)`, then parse the ELF's `.symtab`/`.strtab` and append `REC_ADD_MODULE(new_id, ...)` + `fat32_fh_sync()`.
- **Deleting a file (`rm`):** Append a single 16-byte `REC_DEL_MODULE(old_id)` + `fat32_fh_sync()`.

## 4.4 Lookup Algorithm & I/O Cost

To keep lookups to **2–3 SD sector reads** with minimal SRAM:

1. **Coarse in-RAM directory (64 × 16 = 1,024 bytes):** At mount/compact time, sample 64 evenly spaced `(hash1, hash2)` pivots from `Section 2` (`Sorted Hash Index`).
2. **Base index probe:**
   - Binary-search the 64 RAM pivots to narrow `Section 2` to a small slice `[lo, hi)` (for 2,000 symbols, only ~32 entries = **640 bytes = 1–2 SD sectors**).
   - Read that slice into the sector cache, locate matching `(hash1, hash2, name_len)`.
   - Read `name_len` bytes from `Section 4` (`String Pool`) to verify exact string equality.
   - Read `posting_count * 4` bytes from `Section 3` (`Posting Lists`), filtering out any `module_id` marked dead in the delta tombstone set or mismatched on `machine`.
3. **Delta log overlay check:**
   - Scan active `in_log` modules in `SYM{A|R}.LOG` (for newly saved files not yet compacted), comparing `(hash1, hash2, name_len)` first and verifying exact symbol bytes only on a hash match.
4. **Priority sort & return:** Sort/deduplicate merged postings by `(tier, module_id)` and return the full candidate list (with index `0` being "pick the first").

## 4.5 Compaction: PSRAM vs. Non-PSRAM Strategy

Compaction triggers automatically when `SYM{A|R}.LOG` exceeds a configurable threshold (default: `> 48 KB` or `> 8` delta operations) or explicitly via `symdb compact`:

1. **Select inactive base file:** If active base is `SYM{A|R}_A.IDX`, open `SYM{A|R}_B.IDX` with `FAT32_O_WRITE | FAT32_O_CREAT | FAT32_O_TRUNC` (leaving the active base + `SYM{A|R}.LOG` completely intact until the new base is synced!).
2. **Merge live Base entries + live Delta entries:**
   - **Fast single-pass path (PSRAM or small DBs):** Pre-reads the active base `[index_off..total_bytes)` and `SYM{A|R}.LOG` sequentially into `mem_tier::any` (zero random SD seeks), sorts in memory ($O(N \log N)$), deduplicates identical symbol names into contiguous priority-sorted posting lists, streams Sections 1–4 through a **512 B `buf_writer`** computing streaming `body_crc32`, writes the finalized header at offset 0, and calls `fat32_fh_sync()`.
   - **Low-SRAM buffered bucketed path (Pico 2 SRAM-only with large cards, e.g. 8,000+ symbols):** When `base_buf` or `log_buf` does not fit in free SRAM, `compact_bucketed()` partitions the keyspace by the top 4 bits of `hash1` (`hash1 >> 28`) using **2 KB sequential `buf_reader` windows**, dynamically selects **4, 8, or 16 bucket groups** to match available SRAM, copies each bucket's symbol names into an in-RAM per-bucket string pool (eliminating all random FAT32 cluster-chain re-walks during sorting and emission), and streams each bucket's index, postings, and string slices in 3 contiguous **512 B `buf_writer`** bursts. On an SRAM-only Pico 2 with ~8,000 symbols over 12 MHz SPI0, this cuts cold compaction time from ~155 s down to **~15 s** while keeping peak SRAM well within budget.
3. **Commit & reset log:** Once the alternate `SYM{A|R}_{A|B}.IDX` is synced with `generation = old_gen + 1`, truncate `SYM{A|R}.LOG` with the new `base_gen` and sync. If power fails before step 3 finishes, the old `SYM{A|R}_{A|B}.IDX` + `SYM{A|R}.LOG` remain 100% valid; if power fails after step 2 but before step 3, the new `SYM{A|R}_{A|B}.IDX` wins because its `generation` is higher and the stale `SYM{A|R}.LOG` (`base_gen == old_gen`) is ignored!

## 4.6 Memory & Storage Budget Estimate

| Scenario | Unique Symbols | `SYM{A\|R}_*.IDX` on SD | Lookup RAM (`mem_tier::any`) | Compact Peak RAM (SRAM-only / PSRAM) |
|---|---:|---:|---:|---:|
| 20 modules (current ARM suite) | ~500 | ~38 KB | ~3.5 KB | ~12 KB / ~40 KB |
| 63 modules (ARM + `libcxx` + 32-lib suite) | ~2,400 | ~222 KB | ~5.5 KB | ~45 KB / ~260 KB |
| 130+ modules (incl. `huge-*.elf` stress ELF) | ~8,000 | ~460 KB | ~9.0 KB | ~85 KB (4-bucket) or ~22 KB (16-bucket) / ~650 KB |

---

# 5. Synchronization Model: Firmware Saves & External PC Edits

Because users both save/delete modules via the firmware **and** copy/modify/delete files externally by inserting the microSD card into a PC, `agy::sym_db` uses a **3-layer synchronization model**:

### Layer 1 — Immediate Firmware Hook (Zero Drift on Firmware Operations)
- The shell's `rm` calls `on_file_removed(name)` after it deletes a file. The board test calls `on_file_saved(name)` for each module that it writes to the card, and `on_file_removed(name)` for each one that it takes away.
- Each call immediately appends `REC_DEL_MODULE` / `REC_ADD_MODULE` to `SYM{A|R}.LOG` (and auto-compacts if the threshold is crossed).

### Layer 2 — Fast Mount-Time Sync (`sym_db::sync_sd()`)
- Called once right after `fat32_mount(&s_fs)` in `main.cpp` (and on demand via `symdb sync`).
- Performs **one `fat32_list_root()` scan** over all `*.lib` and `*.elf` files and compares `(name, size, first_clus)` against the DB's Module Table:
  - **Unchanged card:** 0 ELF opens, 0 extra sector reads (~1–2 ms total).
  - **New file copied on PC:** Opens that file once, computes `file_crc`, extracts all non-local exports, appends `REC_ADD_MODULE`.
  - **File deleted on PC:** Appends `REC_DEL_MODULE(old_id)`.
  - **File overwritten on PC (size or start cluster changed):** Appends `REC_DEL_MODULE(old_id)` + `REC_ADD_MODULE(new_id)`.

### Layer 3 — Lazy Exact-CRC Catch (In-Place Same-Size PC Edits)
- On the rare chance an external PC overwrites a file **in place** with the exact same byte length and starting cluster, `sd_open_file()` already computes the full IEEE `file_crc` whenever `agy::reloc` opens that candidate module.
- If that CRC is not the one that `module_crc(name)` gives, `agy::reloc` immediately calls `sym_db::reindex_open_file(name, first_clus, src, size, crc)`, and looks again — guaranteeing **100% consistency** with zero mount-time CRC overhead.
- If the file that the database names cannot be read, the loader calls `on_file_unreadable(name)`; if the library does not have the symbol after all, `on_file_saved(name)`, which reads the file again.
- An optional explicit command `symdb sync --crc` performs a full CRC audit of every module on the card.
- Optional host helper `agy-shlib/tools/mk_symdb.py` (`--isa arm|riscv <out> <files...>`) can also pre-build `SYMA_A.IDX` / `SYMR_A.IDX` on the PC so freshly created SD images boot with a warm DB immediately.

### When the Database Cannot Be Trusted: `complete()`

The loader may take "not in the database" for an answer only if the database holds every module of the card. `complete()` says so. It is true only after a `sync_sd()` in which every step worked. It becomes false when

- a write fails, for example because **the card is full**;
- the base file, the log or the folder of the card cannot be read;
- there is not enough memory, or there are more than 256 modules.

The loader then searches all `.lib` files itself, as it does without a database: slower, and right. The boot text and `symdb status` say `NOT COMPLETE`. The next sync that works (`symdb sync`, or a restart) makes the database complete again. A module that was deleted or changed is never offered again, also when the card has no room for the record about it: it is marked dead in the SRAM first.

A `.lib` that is not a library (a damaged copy, another kind of file) has no symbols; it does not make the database incomplete.

Two limits stay. Symbols with a name longer than 384 characters are not in the database. And a file changed on the PC **with the same size and the same first cluster** looks unchanged to the quick sync: use `symdb sync --crc`.

---

# 6. Integration with `agy::reloc` (Last-Resort Fallback Semantics)

## 6.1 End-to-End Resolution Pipeline

```text
Undefined symbol `S` (in app or .lib being loaded)
   │
   ├─ 1. Firmware runtime table (cfg_.runtime.find)          ──► hit → bind directly
   ├─ 2. Already-attached deps (attached[] / work.deps[])    ──► hit → bind directly
   ├─ 3. Already-resident Flash XIP shlibs (shlibs_[])       ──► hit → attach + bind
   ├─ 4. CLI-named libs (card_[0..card_named_-1])            ──► hit → ensure + attach
   │     (and for .lib imports: cur_app_has_(S) stops scan   ──► hit → Lib->App veneer/data)
   │
   └─ 5. LAST RESORT: SD-card Symbol DB (cfg_.sym_db->find(machine, S))
            │  (replaces brute-force O(N_files) lib_defines() card scan)
            ├─ Posting list pre-sorted by priority:
            │    Tier 1: LIB + STB_GLOBAL  (strong library export)
            │    Tier 2: LIB + STB_WEAK    (weak library export: templates/vtables/RTTI)
            │    Tier 3: APP + STB_GLOBAL  (strong app export)
            │    Tier 4: APP + STB_WEAK    (weak app export)
            │  (within same tier: first registered wins; skip `self` & inactive modules)
            │
            ├─ First eligible match is a `.lib`:
            │    ► Auto-load via ensure_member() / ensure_shlib_impl()
            │      (preserves Tarjan SCC cyclic linking & tell_not_named())
            │
            └─ Only `.elf` app(s) export `S` (no `.lib` match):
                 ► If already active (or currently loading): resolve against its Flash exports
                 ► If unloaded `.elf`: do NOT auto-boot app; report clear diagnostic
                   (e.g., "symbol 'S' not in any .lib; exported by unloaded app 'foo-arm.elf'")
```

## 6.2 Recommended Answer for Handling `.lib` vs. `.elf` Matches

Because `agy-shlib` runs single-copy `FK_SHLIB` libraries in shared Flash XIP (with per-ASID CoW globals at `0x61B01000+`) while `FK_APP` applications own private `tlb-smmu` address spaces, SRAM globals, heap, stack, and `app_entry`:

1. **Auto-loading `.lib` matches on demand (Recommended = YES):**
   - Matches `agy::reloc`'s existing symbol-driven discovery model (`ensure_member()` / `ensure_shlib_impl()`), including Tarjan SCC cyclic library groups (`link_group()`), Flash caching, and `tell_not_named()` notifications.
   - Replaces dozens of slow SPI full-file opens with a single 2–3 sector DB lookup — dramatically accelerating cold loads without changing user workflow (`run app_many` works fast even without listing 32 libraries on the command line).
2. **Priority ordering ("pick the first"):**
   - **Strong `LIB` (`STB_GLOBAL`) > Weak `LIB` (`STB_WEAK`) > Strong `APP` > Weak `APP`**, with insertion order breaking ties within each tier.
   - This respects ELF/C++ ODR semantics (a strong definition in a library never loses to a weak template instantiation in another module) while keeping "pick the first" completely deterministic.
3. **Unloaded `.elf` app matches (Recommended = Index + Active-App Resolve + Diagnostics, Do NOT Auto-Spawn):**
   - Indexing **all** non-local symbols of every `.elf` app in `sym_db` is valuable for:
     - **Active-app / Lib→App resolution** (knowing `STT_OBJECT` vs `STT_FUNC` and exact provider without rescanning `.symtab`).
     - **Full system visibility** via `symdb find <symbol>` (shows every `.lib` and `.elf` exporting a symbol, immediately revealing duplicate/ODR collisions).
     - **Actionable link errors** when a symbol is only defined in an unloaded `.elf`.
   - Auto-loading an unloaded `.elf` app just to borrow a symbol would be unsafe in `agy-shlib` because that `.elf` has uninitialized app globals, no ASID, no heap, and its own `main`/`app_entry`. *(If cross-app code/data sharing between two apps is ever needed, moving the shared code into a `.lib` — or explicitly opting into a read-only symbol-provider mode — keeps isolation intact.)*
4. **Bonus synergy — Cyclic Lib ↔ Lib Data/RTTI (`shlib-cpp.md` #10):**
   - Because every `db_posting_rec` stores `sym_type` (`STT_OBJECT` vs `STT_FUNC`), `agy::reloc` immediately knows whether an external symbol exported by another `.lib` is data/RTTI vs. a function in $O(1)$, without extra SD card reads.
5. **Graceful fallback when `sym_db` is absent:**
   - If `cfg_.sym_db == nullptr` or the SD card is mounted read-only without a DB, `agy::reloc` seamlessly falls back to its existing `card_[]` + `lib_defines()` scan.

---

# 7. Public C++20 API & Interactive Shell Commands

## 7.1 `agy::sym_db` Interface (`core/sym_db.hpp`)

To run identically on **Host Linux unit tests**, **QEMU ARM Cortex-M33**, and **RP2350 hardware (ARM & RISC-V, SRAM-only & PSRAM)**, `agy::sym_db` uses an abstract `sym_db_io` callback table (just like `flash_ops` and `file_catalog`):

```cpp
namespace agy::symdb {

struct sym_db_io {
    bool    (*list_root)(void* ctx,
                         void (*cb)(const char* name, uint32_t size,
                                    uint32_t first_clus, void* u),
                         void* u) noexcept = nullptr;
    void*   (*open_rw)(void* ctx, const char* name, unsigned mode) noexcept = nullptr;
    int32_t (*read)(void* ctx, void* fh, uint32_t off, void* dst, uint32_t len) noexcept = nullptr;
    int32_t (*write)(void* ctx, void* fh, uint32_t off,
                     const void* src, uint32_t len) noexcept = nullptr;
    bool    (*sync)(void* ctx, void* fh) noexcept = nullptr;
    void    (*close)(void* ctx, void* fh) noexcept = nullptr;
    bool    (*remove)(void* ctx, const char* name) noexcept = nullptr;
    uint32_t (*file_size)(void* ctx, void* fh) noexcept = nullptr;
    // Reuse loader's cached ELF reader for extracting .symtab/.strtab + CRC32
    bool    (*open_elf)(void* ctx, const char* name, loader::byte_source*& out_src,
                        uint32_t& out_size, uint32_t& out_crc, void*& out_tok) noexcept = nullptr;
    void    (*close_elf)(void* ctx, void* tok) noexcept = nullptr;
    void*   ctx{nullptr};
};

struct lookup_hit {
    char     module_name[64];
    uint16_t module_id;
    uint16_t machine;
    mod_kind kind;
    uint8_t  sym_type;
    uint8_t  sym_bind;
    uint32_t file_crc;
};

struct db_stats {
    uint16_t machine;         // 40 = ARM, 243 = RISC-V
    uint32_t base_gen;
    char     active_base;     // 'A', 'B', or '-'
    uint32_t module_count;
    uint32_t lib_count;
    uint32_t app_count;
    uint32_t base_symbols;
    uint32_t delta_bytes;
    uint32_t delta_ops;
    uint32_t lookups;
    uint32_t hits;
    uint32_t compactions;
};

class sym_db {
public:
    bool init(const sym_db_io& io, uint16_t machine) noexcept;
    void shutdown() noexcept;
    bool ready() const noexcept;
    uint16_t machine() const noexcept;
    const char* active_base_filename() const noexcept;

    /// Stream every live symbol and its posting list (returns false from cb to stop early).
    using dump_cb_t = bool (*)(std::string_view sym_name,
                               const lookup_hit* hits, uint32_t nhits,
                               void* user) noexcept;
    bool for_each_symbol(dump_cb_t cb, void* user) noexcept;
    bool module_at(uint32_t slot, db_module_rec& out) const noexcept;

    /// Mount-time / manual sync against FAT32 root (verify_crc=true forces full CRC check).
    bool sync_sd(bool verify_crc = false) noexcept;

    /// Firmware hooks when a .lib or .elf is saved or deleted on the SD card.
    bool on_file_saved(const char* name) noexcept;
    bool on_file_removed(const char* name) noexcept;
    void on_file_unreadable(const char* name) noexcept; // Loader: the file cannot be read
    bool module_crc(const char* name, uint32_t& out_crc) const noexcept;

    /// Lazy re-index if loader detects an in-place external CRC mismatch.
    bool reindex_open_file(const char* name, uint32_t first_clus,
                           loader::byte_source& src, uint32_t size, uint32_t crc) noexcept;

    /// True when the database holds every module of the card: only then does "not found" count.
    bool complete() const noexcept;

    /// Find ALL matching providers (priority: LIB+GLOBAL > LIB+WEAK > APP+GLOBAL > APP+WEAK).
    /// Pass machine=0 to query across all architectures (used by `symdb find`).
    uint32_t find(uint16_t machine, std::string_view sym_name,
                  lookup_hit* out_hits, uint32_t max_hits) noexcept;

    /// Convenience: pick the first eligible provider (skipping optional exclude_name).
    bool find_first(uint16_t machine, std::string_view sym_name,
                    const char* exclude_name, bool libs_only,
                    lookup_hit& out_hit) noexcept;

    bool compact() noexcept;
    bool rebuild() noexcept;
    void set_compact_thresholds(uint32_t max_bytes, uint32_t max_ops) noexcept; // For the tests
    void set_force_bucketed(bool force) noexcept;                               // For the tests
    db_stats stats() const noexcept;
};

} // namespace agy::symdb
```

### Wiring into `agy::reloc::loader_config`

```cpp
struct loader_config {
    // ... existing fields unchanged ...
    symdb::sym_db* sym_db{nullptr}; // Optional persistent SD-card symbol DB (last-resort fallback)
};
```

## 7.2 New `agy_shell` CLI Commands

| Command | Behavior |
|---|---|
| `symdb` / `symdb status` | Prints target ISA (`ARM`/`RISC-V`), active base (`SYMA_*.IDX` / `SYMR_*.IDX`), generation, module counts (`.lib` + `.elf`), unique symbol count, delta log bytes/ops, lookup hit stats, and compaction count. |
| `symdb dump` (`list`/`show`) | Displays the complete DB contents on the terminal — header summary, all indexed modules (`#id`, `LIB`/`APP`, size, CRC32), and every exported non-local symbol with its priority-sorted provider list (`name[LGF]`: library or app, `GLOBAL` or `WEAK`, `F`unction, `O`bject or `?`) — **pausing every 30 lines** (`-- More (Enter/Space: continue, q: quit) --`). |
| `symdb find <symbol>` | Queries `sym_db` for the running architecture and prints the `.lib` and `.elf` files (up to 16) exporting `<symbol>` along with ISA (`ARM`/`RV32`), binding (`GLOBAL`/`WEAK`), and type (`FUNC`/`OBJ`/`OTH`). |
| `symdb sync [--crc]` | Runs `sync_sd()` against FAT32 root to index externally added/modified/removed files for the active ISA (`--crc` also catches same-size in-place overwrites). |
| `symdb compact` | Forces immediate A/B compaction of `SYM{A\|R}.LOG` into the alternate `SYM{A\|R}_{A\|B}.IDX`. |
| `symdb rebuild` | Rebuilds the active architecture's symbol database cleanly from all matching `.lib` and `.elf` files currently on the SD card. |

## 7.3 Interactive Shell-Only Startup (Skip Auto-Run Tests)

To boot directly into the interactive shell (`agy-arm:/#` / `agy-riscv:/#`) after mounting the SD card and syncing `sym_db` — without running boot demos or the board test suite:

- **RP2350 Hardware (both repositories, CMake `-DAGY_SHELL_ONLY=ON`):**
  ```sh
  cd agy-shlib
  cmake --preset agy-shell-arm   && cmake --build --preset agy-shell-arm
  cmake --preset agy-shell-riscv && cmake --build --preset agy-shell-riscv
  ```
- **QEMU Cortex-M33 Emulation (interactive terminal, no hardware needed):**
  ```sh
  make -C agy-shlib/tests qemu-shell        # SRAM-only (32 MB VRAM)
  make -C agy-shlib/tests qemu-shell-psram  # 8 MB PSRAM (256 MB VRAM)
  ```

---

# 8. Branching, Repository Impact & Verification Plan

## 8.1 Files Added / Updated in Both Repositories

Both `mmu-pico2-smp-8.x` (non-PSRAM) and `cortex-m33-pico2-smp-8.x` (PSRAM) are branched from `agy-tlb-smmu-shared-8.x` onto **`agy-tlb-smmu-symdb-8.x`**:

| File | Action | Purpose |
|---|---|---|
| `agy-shlib/core/sym_db.hpp` | **Add** | `agy::symdb::sym_db` public API, per-ISA binary record definitions, `sym_db_io` hooks |
| `agy-shlib/core/sym_db.cpp` | **Add** | Mini-LSM engine: ELF non-local extractor, sorted A/B base reader, CRC-framed delta log, buffered single-pass + dynamic 4/8/16-bucket compaction, FAT32 sync |
| `agy-shlib/loader/agy_reloc.hpp` | **Modify** | Add optional `symdb::sym_db* sym_db{nullptr}` to `loader_config` |
| `agy-shlib/loader/agy_reloc.cpp` | **Modify** | Query `cfg_.sym_db` as Step 5 last-resort fallback in `load_app()` & `find_deps()` with lazy CRC re-index + `complete()` / `lib_defines()` fallback |
| `agy-shlib/core/agy_shell.hpp`, `agy_shell.cpp` | **Modify** | Add `sym_db*` + `read_char` to `shell_env`, wire `rm` → `on_file_removed()`, add `symdb` shell commands with 30-line pager |
| `agy-shlib/core/main.cpp` | **Modify** | Wire `sym_db_io` to `fat32.h`, run `sync_sd()` on boot, attach `sym_db` to `loader_config` & `shell_env`, support `AGY_SHELL_ONLY` |
| `agy-shlib/CMakeLists.txt`, `CMakePresets.json` | **Modify** | Add `core/sym_db.cpp`, `AGY_SHELL_ONLY` option, and `agy-shell-arm` / `agy-shell-riscv` presets |
| `agy-shlib/tools/mk_symdb.py` | **Add** | Optional host generator producing `SYMA_A.IDX` / `SYMR_A.IDX` (`--isa arm\|riscv`) |
| `agy-shlib/tests/test_agy_loader.cpp` | **Modify** | Full host unit + integration tests for `sym_db` and cold-load SD-open benchmarks |
| `agy-shlib/tests/Makefile`, `qemu/qemu_main.cpp`, `board/board_test.cpp` | **Modify** | Wire `sym_db` into QEMU (`qemu-test`, `qemu-shell`, `qemu-shell-psram`) and RP2350 hardware board tests |

## 8.2 Verification Matrix

1. **Host unit & integration tests (`make -C agy-shlib/tests test`):**
   - Verify **all** non-local symbols (`STB_GLOBAL` + `STB_WEAK`, `STT_FUNC` + `STT_OBJECT` + `SHN_ABS`) are indexed for both `.lib` and `.elf` (both ARM and RISC-V).
   - Verify posting-list priority (`LIB+GLOBAL > LIB+WEAK > APP+GLOBAL > APP+WEAK`), multi-provider lists, and synthetic hash-collision exact-name verification.
   - Verify append-only delta log updates (`on_file_saved`, `on_file_removed`, overwrite), auto-compaction A/B generation flip, and **simulated power cuts** (truncated `SYM{A|R}.LOG` record, interrupted alternate `SYM{A|R}_B.IDX` write).
   - Verify **external PC edit simulation**: added file, deleted file, size/cluster-changed file (caught by `sync_sd()`), and same-size in-place modified file (caught lazily by CRC mismatch on open).
   - Verify **buffered bucketed low-SRAM compaction** under constrained SRAM-only memory manager vs. PSRAM fast path.
   - **Cold-load benchmark:** Measure `sim_sd_catalog::opens` when loading `app_work` and `app_many` (with 32+ libraries on SD) with `sym_db` enabled vs. disabled, proving $O(1)$ library discovery instead of $O(N_{\text{files}})$ card scans.
2. **QEMU Cortex-M33 emulation (`make -C agy-shlib/tests qemu-test`):**
   - Run both `qemu_sram.elf` and `qemu_psram.elf` against the real `fat32.cpp` driver + MBR disk image exercising `symdb` commands, live app runs, and `rm` + re-sync.
3. **RP2350 Hardware Firmware Builds & Live Board Tests (both repositories):**
   - Build all presets (`agy-arm`, `agy-riscv`, `agy-shell-arm`, `agy-shell-riscv`, `agy-weact-arm`, `agy-psram-arm`, and `AGY_BOARD_TEST=ON`) and verify live hardware board tests on Raspberry Pi Pico 2 (SRAM-only) and Waveshare RP2350-PiZero (8 MB PSRAM) for both ARM Cortex-M33 and RISC-V Hazard3.

---

# 9. Measured Verification Results

- **Host Unit & Real `ET_REL` Suite (`make -C agy-shlib/tests test`):** **1,844 passed, 0 failed** across both ARM Cortex-M33 and RISC-V Hazard3:
  - Cold-load SD opens for `app_work` on a 33-library card: **37 → 4 opens** (**9.25× reduction** on both ARM and RISC-V).
  - Cold-load SD opens for `app_many` (32 libraries, 16-library cyclic ring): **191 → 126 opens** (65 redundant full-file SPI opens eliminated).
  - Verified simultaneous coexistence of `SYMA_A.IDX` (ARM) and `SYMR_A.IDX` (RISC-V) on the same SD card, single-pass and 16-bucket compaction A/B flips, simulated power-cut recovery (torn WAL tail + corrupted inactive base), external PC add/delete sync, 30-line `symdb dump` pager (`Space` continue + `'q'` quit), and **0 bytes** leaked SRAM.
  - Verified a **full card**: a new library that does not fit makes the database `NOT COMPLETE`, a deleted one is no longer offered, `app_work` still starts (by the search of all libraries), and the next sync with free room completes the database. Verified 75 libraries, so more than one block of the module table, also after a restart.
- **Live ARM Cortex-M33 QEMU Suite (`make -C agy-shlib/tests qemu-test`, 74 real ARM modules on real `fat32.cpp`):**
  - **SRAM-only (32 MB VRAM):** **115 passed, 0 failed** (`SYMA_A.IDX` = 222 KB for 74 modules and 2,499 symbols, A→B compact, `symdb dump` 30-line pager, 0 leaked SRAM).
  - **8 MB PSRAM (256 MB VRAM + Tiered Swap):** **117 passed, 0 failed**, more than 2 KB of the main stack never used.
- **Live RP2350 Hardware Board Self-Test Suite (`-DAGY_BOARD_TEST=ON`, 2 January 2027, verified over OpenOCD SWD on real FAT32 microSD cards holding ~138 coexisting `agy-shlib` + `unix-lite` binaries including `huge-*.elf`):**

| Board | ISA | Result | Main Stack Never Used (of 12,288 B) |
|---|---|---|---:|
| **Raspberry Pi Pico 2** (4 MB Flash, SRAM-only) | ARM Cortex-M33 | **84 passed, 0 failed** (85 after a restart) | **6,508 B** (after a restart) |
| **Raspberry Pi Pico 2** (4 MB Flash, SRAM-only) | RISC-V Hazard3 | **83 passed, 0 failed** (84 after a restart) | **3,072 B** |
| **WeAct RP2350B** (16 MB Flash, SRAM-only) | ARM Cortex-M33 | **84 passed, 0 failed** | **3,644 B** |
| **WeAct RP2350B** (16 MB Flash, SRAM-only) | RISC-V Hazard3 | **83 passed, 0 failed** | **3,072 B** |
| **Waveshare RP2350-PiZero** (16 MB Flash, 8 MB PSRAM) | ARM Cortex-M33 | **84 passed, 0 failed** | **3,644 B** |
| **Waveshare RP2350-PiZero** (16 MB Flash, 8 MB PSRAM) | RISC-V Hazard3 | **83 passed, 0 failed** | **3,072 B** |

*(ARM includes one extra hardware check over RISC-V: `LDREX`/`STREX` reservation across virtual memory. All 6 hardware configurations passed with 0 bytes SRAM leaked and ~15 s cold buffered bucketed compaction on SRAM-only Pico 2.)*
