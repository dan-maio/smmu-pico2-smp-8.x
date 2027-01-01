#!/usr/bin/env python3
"""
mk_libcxx.py - Build libcxx-<arm|riscv>.lib, the shared C++ library of agy.

It takes the parts that symbols.txt asks for, and what those parts need, from
the compiler's own libraries (libstdc++, libc_nano, libm, libgcc), and links them
into one .lib. What the firmware already gives (the AGY_EXP list: exceptions, new,
malloc, printf, ...) is never taken: there must be one copy of it in the system.
The result needs nothing but the firmware; if not, the build stops here.

usage: mk_libcxx.py --cxx G++ --isa arm|riscv --out FILE -- <compiler flags>
"""
import argparse
import bisect
import fnmatch
import os
import re
import struct
import subprocess
import sys
import tempfile

# Arithmetic helpers of the compiler: a private second copy does no harm.
ARITH = re.compile(r"^__(aeabi_[a-z0-9]+|[a-z]+[sdt][fi][sdt]?[fi]?[23]?)$")

HERE = os.path.dirname(os.path.abspath(__file__))


def run(*cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        sys.exit(f"mk_libcxx: {' '.join(cmd)[:200]}\n{r.stderr}")
    return r.stdout


def firmware_exports(paths, isa):
    """Names of the firmware's list, as the board build sees them."""
    known = {"AGY_HW_BUILD", "__arm__" if isa == "arm" else "__riscv"}
    names, stack = set(), []
    for path, line in [(p, l) for p in paths for l in open(p, encoding="utf-8")]:
        s = line.strip()
        m = re.match(r"#\s*if(?:def\s+|\s+(!?)defined\s*\(?\s*)(\w+)", s)
        if m:
            stack.append((m.group(2) in known) != bool(m.group(1)))
        elif re.match(r"#\s*if", s):
            sys.exit(f"mk_libcxx: {path}: this #if is not understood: {s}")
        elif re.match(r"#\s*else", s):
            stack[-1] = not stack[-1]
        elif re.match(r"#\s*endif", s):
            stack.pop()
        elif all(stack):
            names |= set(re.findall(r'AGY_EXP\("([^"]+)"', s))
            names |= set(re.findall(r'\bX\("([^"]+)",', s))
            if not s.startswith("#define AGY_C") or "_SYMS" in s or "_ISA_" in s:
                names |= {n for n in re.findall(r"\bX\((\w+)\)", s) if n != "X"}
    if "malloc" not in names or "__cxa_throw" not in names:
        sys.exit(f"mk_libcxx: no firmware functions found in {paths}")
    return names


def read_archive(nm, path):
    """member -> (strong names, weak names, needed names)"""
    members, cur = {}, None
    for line in run(nm, path).splitlines():
        m = re.match(r"^(\S.*\.o):$", line)
        if m:
            if m.group(1) in members:
                sys.exit(f"mk_libcxx: {path}: two members {m.group(1)}")
            cur = members.setdefault(m.group(1), (set(), set(), set()))
            continue
        f = line.split()
        if cur is None or len(f) < 2:
            continue
        kind, name = f[-2], f[-1]
        if kind == "U":
            cur[2].add(name)
        elif kind in "VWu":
            cur[1].add(name)
        elif kind.isupper():
            cur[0].add(name)
    return members


def frames(path, used=None):
    """The unwind table of an object (.eh_frame, RISC-V only): check it, and with
    @p used (names of sections) take out the entries of all other functions.

    The linker must not do this: with -r and --gc-sections it shortens the table, but
    leaves the relocations at the old places, and an exception then ends in a trap.
    """
    d = bytearray(open(path, "rb").read())
    shoff, = struct.unpack_from("<I", d, 32)
    shentsize, shnum, strndx = struct.unpack_from("<HHH", d, 46)
    sh = [struct.unpack_from("<10I", d, shoff + i * shentsize) for i in range(shnum)]
    text = lambda at: d[at:d.index(0, at)].decode()
    names = [text(sh[strndx][4] + s[0]) for s in sh]
    for i, s in enumerate(sh):
        if names[i] != ".eh_frame":
            continue
        tab, rela = bytes(d[s[4]:s[4] + s[5]]), [k for k, r in enumerate(sh) if r[1] == 4 and r[7] == i]
        recs = [struct.unpack_from("<IIi", d, sh[k][4] + o) for k in rela for o in range(0, sh[k][5], 12)]
        bad = any(r[0] >= len(tab) for r in recs)
        by_entry, starts, at = {}, [], 0
        while at + 8 <= len(tab) and struct.unpack_from("<I", tab, at)[0]:
            starts.append(at)
            at += 4 + struct.unpack_from("<I", tab, at)[0]
        bad |= at != len(tab)
        for r in recs:
            by_entry.setdefault(starts[max(bisect.bisect(starts, r[0]) - 1, 0)] if starts else 0, []).append(r)
        keep, cies = [], set()
        for at in starts:
            back, = struct.unpack_from("<I", tab, at + 4)
            if back == 0:
                continue
            pc = [r for r in by_entry.get(at, []) if r[0] == at + 8 and r[1] & 255 == 57]
            bad |= len(pc) != 1 or at + 4 - back not in starts
            if bad:
                break
            symtab = sh[sh[rela[0]][6]]
            shndx, = struct.unpack_from("<H", d, symtab[4] + 16 * (pc[0][1] >> 8) + 14)
            if used is not None and (shndx >= shnum or names[shndx] not in used):
                continue
            keep.append(at)
            cies.add(at + 4 - back)
        if bad:
            sys.exit(f"mk_libcxx: the unwind table of {os.path.basename(path)} is damaged")
        if used is None:
            continue
        new, new_recs, moved = bytearray(), [], {}
        for at in sorted(cies | set(keep)):
            moved[at] = len(new)
            new += tab[at:at + 4 + struct.unpack_from("<I", tab, at)[0]]
            if at not in cies:
                back, = struct.unpack_from("<I", tab, at + 4)
                struct.pack_into("<I", new, moved[at] + 4, moved[at] + 4 - moved[at + 4 - back])
            new_recs += [(o - at + moved[at], inf, add) for o, inf, add in by_entry.get(at, [])]
        d[s[4]:s[4] + len(new)] = new
        struct.pack_into("<I", d, shoff + i * shentsize + 20, len(new))
        for n, k in enumerate(rela):
            part = b"".join(struct.pack("<IIi", *r) for r in new_recs) if n == 0 else b""
            d[sh[k][4]:sh[k][4] + len(part)] = part
            struct.pack_into("<I", d, shoff + k * shentsize + 20, len(part))
        open(path, "wb").write(d)


def slim(path):
    """Drop what the loader skips: RISC-V relax hints, and the names of inner labels."""
    d = bytearray(open(path, "rb").read())
    shoff, = struct.unpack_from("<I", d, 32)
    machine, = struct.unpack_from("<H", d, 18)
    shentsize, shnum = struct.unpack_from("<HH", d, 46)
    for i in range(shnum):
        at = shoff + i * shentsize
        kind, _, _, off, size = struct.unpack_from("<5I", d, at + 4)
        if kind == 2:  # .symtab: local names without a type
            for s in range(off, off + size, 16):
                if d[s + 12] == 0:
                    struct.pack_into("<I", d, s, 0)
        elif kind == 4 and machine == 243:  # .rela of RISC-V: NONE, ALIGN, RELAX
            recs = [d[r:r + 12] for r in range(off, off + size, 12) if d[r + 4] not in (0, 43, 51)]
            d[off:off + 12 * len(recs)] = b"".join(recs)
            struct.pack_into("<I", d, at + 20, 12 * len(recs))
    open(path, "wb").write(d)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cxx", required=True)
    ap.add_argument("--isa", required=True, choices=("arm", "riscv"))
    ap.add_argument("--out", required=True)
    ap.add_argument("--exports", help="also write the firmware's function names here (for the PC tests)")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("flags", nargs="+")
    a = ap.parse_args()
    tool = lambda t: re.sub(r"g\+\+$", t, a.cxx)
    arch = [f for f in a.flags if f.startswith(("-m", "-mcpu"))]
    fw = firmware_exports([os.path.join(HERE, "..", "core", f) for f in ("cpp_runtime.cpp", "atomic_rt.hpp")], a.isa)

    if a.exports:
        with open(a.exports, "w", encoding="utf-8") as f:
            f.write("\n".join(sorted(fw)) + "\n")

    libs = []
    for name in ("libstdc++.a", "libc_nano.a", "libm.a"):
        libs.append(run(a.cxx, *arch, "-print-file-name=" + name).strip())
    libs.append(run(a.cxx, *arch, "-print-libgcc-file-name").strip())
    for p in libs:
        if not os.path.isfile(p):
            sys.exit(f"mk_libcxx: not found: {p}")
    parts = [read_archive(tool("nm"), p) for p in libs]
    where = {}
    for strength in (0, 1):  # a strong definition first
        for li, members in enumerate(parts):
            for mem, sym in members.items():
                for s in sym[strength]:
                    where.setdefault(s, (li, mem))

    with tempfile.TemporaryDirectory() as tmp:
        own, have, need = [], set(), []
        for name in ("glue", "tls", "stdcpp"):
            own.append(os.path.join(tmp, name + ".o"))
            run(a.cxx, *a.flags, "-isystem", os.path.join(HERE, "include"), "-fno-builtin",
                "-ffunction-sections", "-fdata-sections", "-c", os.path.join(HERE, name + ".cpp"), "-o", own[-1])
            for line in run(tool("nm"), own[-1]).splitlines():
                f = line.split()
                (need.append if f[-2] == "U" else have.add)(f[-1])

        roots = []
        for line in open(os.path.join(HERE, "symbols.txt"), encoding="utf-8"):
            s = line.split("#")[0].strip()
            if ":" in s:
                isa, s = s.split(":", 1)
                if isa != a.isa:
                    continue
            if not s:
                continue
            hits = [s] if s in where or s in have else \
                [w for w in where if fnmatch.fnmatchcase(w, s)] if "*" in s or "?" in s else []
            if not hits:
                sys.exit(f"mk_libcxx: symbols.txt: the compiler's libraries have no {s}")
            roots += [h for h in hits if h not in fw]

        why = {r: "symbols.txt" for r in roots}
        need += roots
        taken, missing, seen, hide = [], {}, set(), set()
        while need:
            s = need.pop()
            if s in seen or s in have or s in fw:
                continue
            seen.add(s)
            if s not in where:
                missing[s] = why.get(s, "glue.cpp")
                continue
            li, mem = where[s]
            if (li, mem) in taken:
                continue
            strong, _, needs = parts[li][mem]
            twice = {n for n in strong & (fw | have) if not ARITH.match(n) or n in have}
            if twice:  # never a second copy; an error below if it is really used
                missing[s] = f"{why.get(s, 'glue.cpp')}; {mem} would be a second copy of {sorted(twice)[0]}"
                continue
            hide |= strong & fw
            taken.append((li, mem))
            need += needs
            for n in needs:
                why.setdefault(n, mem)

        objs = []
        for li, mem in sorted(taken):
            d = os.path.join(tmp, str(li))
            os.makedirs(d, exist_ok=True)
            subprocess.run([os.path.abspath(tool("ar")) if os.sep in a.cxx else tool("ar"), "x", libs[li], mem], check=True, cwd=d)
            objs.append(os.path.join(d, mem))
        if a.verbose:
            print("parts:", " ".join(m for _, m in sorted(taken)))

        # Only what symbols.txt asks for, and what that needs, stays.
        full = os.path.join(tmp, "full.o")
        keep = [f"-Wl,-u,{r}" for r in roots]
        link = [a.cxx, *arch, "-nostdlib", "-r", "-Wl,--force-group-allocation", "-Wl,--gc-sections",
                f"-Wl,-e,{roots[0]}", *keep, "-T", os.path.join(HERE, "..", "ld", "agy_et_rel.ld"),
                *own, *objs, "-o", full]
        # First link: which sections does the library need? The others lose their unwind entries.
        mapfile = os.path.join(tmp, "first.map")
        run(*link, f"-Wl,-Map,{mapfile}")
        used = {}
        for sec, size, obj in re.findall(r"^ (\.\S+)\s+0x\w+\s+0x(\w+) (\S+)$",
                                         open(mapfile).read().split("Linker script and memory map")[1], re.M):
            if int(size, 16):
                used.setdefault(obj, set()).add(sec)
        for o in [*own, *objs]:
            frames(o, used.get(o, set()))
            # Under this name the linker copies the table as it is.
            run(tool("objcopy"), "--rename-section", ".eh_frame=.agy_eh_frame", o)
        run(*link)
        # Optional names that nobody has are 0, as in a normal link.
        none = [l.split()[-1] for l in run(tool("nm"), "-u", full).splitlines() if l.split()[0] in "wv"]
        run(*link, *[f"-Wl,--defsym={n}=0" for n in none if n not in fw])
        frames(full)
        slim(full)
        run(tool("objcopy"), "--strip-unneeded", "-R", ".comment", "-R", ".ARM.attributes",
            "-R", ".riscv.attributes", *[f"--localize-symbol={h}" for h in sorted(hide)], full, a.out)
        left = {f[-1] for f in map(str.split, run(tool("nm"), "-u", a.out).splitlines()) if f[0] == "U"} - fw
        if left:
            os.remove(a.out)
            sys.exit("mk_libcxx: neither the firmware nor the compiler's libraries have:\n  " +
                     "\n  ".join(f"{s} (asked by {missing.get(s, '?')})" for s in sorted(left)))
        if a.verbose:
            print(run(tool("size"), a.out))


if __name__ == "__main__":
    main()
