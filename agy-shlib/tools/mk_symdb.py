#!/usr/bin/env python3
"""
mk_symdb.py - Offline host builder for per-architecture Agy-SymDB (SYMA_A.IDX / SYMR_A.IDX).

Generates a bit-identical Mini-LSM base index file (format version 1) for a
chosen ISA (`arm` -> SYMA_A.IDX, `riscv` -> SYMR_A.IDX) from ET_REL *.lib and
*.elf modules so SD cards and QEMU images boot with a warm symbol database.

Usage:
    python3 mk_symdb.py --isa arm|riscv <out_SYM{A|R}_A.IDX> <file1> [file2 ...]
"""

import os
import struct
import sys
import zlib

IDX_MAGIC = 0x444D5953  # "SYMD"
DB_VERSION = 1
ET_REL = 1
EM_ARM = 40
EM_RISCV = 243
SHT_SYMTAB = 2
SHN_UNDEF = 0
STB_LOCAL = 0
STB_WEAK = 2
MAX_SYM_NAME = 384
NAME_MAX = 64


def fnv1a_32(data: bytes) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h if h != 0 else 1


def hash2_32(data: bytes) -> int:
    h = 0x9747B28C
    for b in data:
        k = (b * 0xCC9E2D51) & 0xFFFFFFFF
        k = (((k << 15) | (k >> 17)) & 0xFFFFFFFF)
        k = (k * 0x1B873593) & 0xFFFFFFFF
        h ^= k
        h = ((((h << 13) | (h >> 19)) & 0xFFFFFFFF) * 5 + 0xE6546B64) & 0xFFFFFFFF
    return h


def posting_tier(kind: int, bind: int) -> int:
    is_lib = kind == 1
    is_weak = bind == STB_WEAK
    if is_lib and not is_weak:
        return 0
    if is_lib and is_weak:
        return 1
    if not is_lib and not is_weak:
        return 2
    return 3


def classify(fname: str) -> int:
    low = fname.lower()
    if low in ("syma_a.idx", "syma_b.idx", "syma.log", "symr_a.idx", "symr_b.idx", "symr.log"):
        return 0
    if low.endswith(".lib"):
        return 1
    if low.endswith(".elf"):
        return 2
    return 0


def parse_elf_exports(data: bytes):
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        return None
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_type != ET_REL or e_machine not in (EM_ARM, EM_RISCV):
        return None
    shoff = struct.unpack_from("<I", data, 32)[0]
    shentsize, shnum = struct.unpack_from("<HH", data, 46)
    if shnum == 0 or shentsize < 40 or shoff + shnum * shentsize > len(data):
        return None

    symtab = None
    strtab = None
    for i in range(shnum):
        sh = struct.unpack_from("<10I", data, shoff + i * shentsize)
        if sh[1] == SHT_SYMTAB:
            symtab = sh
            if sh[6] >= shnum:
                return None
            strtab = struct.unpack_from("<10I", data, shoff + sh[6] * shentsize)
            break
    if symtab is None:
        return None

    sym_off, sym_sz, sym_stride = symtab[4], symtab[5], max(symtab[9], 16)
    str_off, str_sz = strtab[4], strtab[5]
    nsyms = sym_sz // sym_stride
    exports = []
    for i in range(1, nsyms):
        st_name, _val, _sz, st_info, _oth, st_shndx = struct.unpack_from(
            "<IIIBBH", data, sym_off + i * sym_stride
        )
        bind = st_info >> 4
        stype = st_info & 0x0F
        if bind == STB_LOCAL or st_shndx == SHN_UNDEF or st_name == 0 or st_name >= str_sz:
            continue
        end = data.find(b"\x00", str_off + st_name, str_off + str_sz)
        if end <= str_off + st_name:
            continue
        name = data[str_off + st_name : end]
        if len(name) > MAX_SYM_NAME:
            continue
        exports.append((name, stype, bind))
    return e_machine, exports


def build_symdb(target_machine: int, input_files: list[str],
                first_clus_map: dict[str, int] | None = None) -> bytes:
    modules = []
    sym_map: dict[bytes, list[tuple[int, int, int, int]]] = {}  # name -> [(tier, mod_id, stype, bind)]

    next_mod_id = 1
    for path in input_files:
        fname = os.path.basename(path)
        kind = classify(fname)
        if kind == 0 or len(fname.encode("ascii", "ignore")) >= NAME_MAX:
            continue
        with open(path, "rb") as f:
            data = f.read()
        parsed = parse_elf_exports(data)
        if parsed is None:
            continue
        machine, exports = parsed
        if machine != target_machine:
            continue
        mod_id = next_mod_id
        next_mod_id += 1
        fcrc = zlib.crc32(data) & 0xFFFFFFFF
        fclus = (first_clus_map or {}).get(fname, 0)
        modules.append((mod_id, machine, kind, 1, 0, len(data), fclus, fcrc, fname.encode("ascii")))

        seen_in_mod: dict[bytes, tuple[int, int, int]] = {}
        for sname, stype, bind in exports:
            t = posting_tier(kind, bind)
            if sname not in seen_in_mod or t < seen_in_mod[sname][0]:
                seen_in_mod[sname] = (t, stype, bind)
        for sname, (t, stype, bind) in seen_in_mod.items():
            sym_map.setdefault(sname, []).append((t, mod_id, stype, bind))

    # Sort symbols by (hash1, hash2, name_len, exact_name)
    sym_entries = []
    for sname, plist in sym_map.items():
        plist.sort(key=lambda x: (x[0], x[1]))
        sym_entries.append((fnv1a_32(sname), hash2_32(sname), len(sname), sname, plist))
    sym_entries.sort(key=lambda x: (x[0], x[1], x[2], x[3]))

    mod_bytes = bytearray()
    for mod_id, machine, kind, flags, rsvd, fsz, fclus, fcrc, nbytes in modules:
        padded = nbytes[: NAME_MAX - 1].ljust(NAME_MAX, b"\x00")
        mod_bytes += struct.pack("<HHBBHIII", mod_id, machine, kind, flags, rsvd, fsz, fclus, fcrc)
        mod_bytes += padded

    idx_bytes = bytearray()
    post_bytes = bytearray()
    str_bytes = bytearray()

    post_cursor = 0
    for h1, h2, nlen, sname, plist in sym_entries:
        name_off = len(str_bytes)
        idx_bytes += struct.pack("<IIIIHH", h1, h2, name_off, post_cursor, nlen, len(plist))
        for _t, mod_id, stype, bind in plist:
            post_bytes += struct.pack("<HBB", mod_id, stype, bind)
        post_cursor += len(plist)
        str_bytes += sname + b"\x00"

    body = bytes(mod_bytes + idx_bytes + post_bytes + str_bytes)
    modules_off = 64
    index_off = modules_off + len(mod_bytes)
    postings_off = index_off + len(idx_bytes)
    strings_off = postings_off + len(post_bytes)
    total_bytes = strings_off + len(str_bytes)
    body_crc = zlib.crc32(body) & 0xFFFFFFFF

    hdr_wo_crc = struct.pack(
        "<IHHIIIIIIIIIII2I",
        IDX_MAGIC,
        DB_VERSION,
        target_machine,
        1,  # generation
        next_mod_id,
        len(modules),
        len(sym_entries),
        post_cursor,
        modules_off,
        index_off,
        postings_off,
        strings_off,
        total_bytes,
        body_crc,
        0,
        0,
    )
    hdr_crc = zlib.crc32(hdr_wo_crc) & 0xFFFFFFFF
    return hdr_wo_crc + struct.pack("<I", hdr_crc) + body


def main() -> None:
    if len(sys.argv) < 5 or sys.argv[1] != "--isa" or sys.argv[2] not in ("arm", "riscv"):
        sys.exit("usage: mk_symdb.py --isa arm|riscv <out_SYM{A|R}_A.IDX> <file1> [file2 ...]")
    target = EM_ARM if sys.argv[2] == "arm" else EM_RISCV
    out_path = sys.argv[3]
    blob = build_symdb(target, sys.argv[4:])
    with open(out_path, "wb") as f:
        f.write(blob)
    print(f"[mk_symdb] wrote {out_path} ({sys.argv[2]}, {len(blob)} bytes)")


if __name__ == "__main__":
    main()
