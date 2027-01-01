#!/usr/bin/env python3
"""
mk_sdcard_img.py - Zero-dependency pure-Python MBR + FAT32 (with VFAT LFN) +
                   raw swap Partition 2 disk image builder for QEMU tests.

Creates an 8 MB SD card image:
  - LBA 0: MBR with:
      * Partition 1 (type 0x0C, FAT32 LBA): LBA 2048 .. 10239 (4 MB, 8192 sectors)
      * Partition 2 (type 0x82, Linux swap): LBA 10240 .. 16383 (3 MB, 6144 sectors)
  - Populates Partition 1 root directory with all input files (exact VFAT LFN + 8.3
    entries compatible with tests/rp2350-unix-lite/fat32.cpp!).
"""

import os
import struct
import sys


def make_short_name(name: str, seq: int) -> bytes:
    base, dot, ext = name.rpartition(".")
    if not dot:
        base, ext = name, ""
    clean = lambda s: "".join(c for c in s.upper() if c.isalnum() or c in "_-")
    b = clean(base)
    e = clean(ext)[:3]
    is_plain_83 = (
        name == name.upper()
        and len(base) <= 8
        and len(ext) <= 3
        and b == base
        and e == ext
        and len(b) > 0
    )
    if is_plain_83:
        return (b.ljust(8) + e.ljust(3)).encode("ascii")
    suf = f"~{seq}"
    b8 = (b[: 8 - len(suf)] + suf).ljust(8)
    return (b8 + e.ljust(3)).encode("ascii")


def lfn_checksum(sfn11: bytes) -> int:
    s = 0
    for b in sfn11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def make_lfn_entries(name: str, sfn11: bytes) -> bytes:
    chk = lfn_checksum(sfn11)
    # UTF-16LE NUL-terminated, padded with 0xFFFF to multiple of 13 chars
    chars = [ord(c) for c in name]
    if len(chars) % 13 != 0:
        chars.append(0)
        while len(chars) % 13 != 0:
            chars.append(0xFFFF)
    n_ent = len(chars) // 13
    out = bytearray()
    for seq in range(n_ent, 0, -1):
        chunk = chars[(seq - 1) * 13 : seq * 13]
        ord_byte = seq | (0x40 if seq == n_ent else 0)
        ent = bytearray(32)
        ent[0] = ord_byte
        struct.pack_into("<5H", ent, 1, *chunk[0:5])
        ent[11] = 0x0F  # LFN attr
        ent[12] = 0
        ent[13] = chk
        struct.pack_into("<6H", ent, 14, *chunk[5:11])
        struct.pack_into("<H", ent, 26, 0)
        struct.pack_into("<2H", ent, 28, *chunk[11:13])
        out += ent
    return bytes(out)


def build_image(out_path: str, input_files: list[str]) -> None:
    total_sectors = 16384  # 8 MB
    p1_lba = 2048
    p1_sectors = 8192      # 4 MB FAT32
    p2_lba = p1_lba + p1_sectors
    p2_sectors = total_sectors - p2_lba  # 3 MB raw swap

    img = bytearray(total_sectors * 512)

    # 1. MBR partition table at LBA 0
    struct.pack_into("<BBBBBBBBII", img, 446, 0x00, 0, 0, 0, 0x0C, 0, 0, 0, p1_lba, p1_sectors)
    struct.pack_into("<BBBBBBBBII", img, 462, 0x00, 0, 0, 0, 0x82, 0, 0, 0, p2_lba, p2_sectors)
    struct.pack_into("<H", img, 510, 0xAA55)

    # 2. FAT32 BPB at p1_lba (1 sector = 512 B per cluster -> ~8000 clusters)
    rsvd_secs = 32
    num_fats = 2
    secs_per_clus = 1
    secs_per_fat = 64  # 64 * 128 = 8192 FAT entries
    fat1_lba = p1_lba + rsvd_secs
    fat2_lba = fat1_lba + secs_per_fat
    data_lba = fat1_lba + num_fats * secs_per_fat
    root_clus = 2

    bpb = bytearray(512)
    bpb[0:3] = b"\xEB\x58\x90"
    bpb[3:11] = b"AGYFAT32"
    struct.pack_into("<H", bpb, 11, 512)
    bpb[13] = secs_per_clus
    struct.pack_into("<H", bpb, 14, rsvd_secs)
    bpb[16] = num_fats
    struct.pack_into("<H", bpb, 17, 0)
    struct.pack_into("<H", bpb, 19, 0)
    bpb[21] = 0xF8
    struct.pack_into("<H", bpb, 22, 0)
    struct.pack_into("<H", bpb, 24, 63)
    struct.pack_into("<H", bpb, 26, 255)
    struct.pack_into("<I", bpb, 28, p1_lba)
    struct.pack_into("<I", bpb, 32, p1_sectors)
    struct.pack_into("<I", bpb, 36, secs_per_fat)
    struct.pack_into("<H", bpb, 40, 0)
    struct.pack_into("<H", bpb, 42, 0)
    struct.pack_into("<I", bpb, 44, root_clus)
    struct.pack_into("<H", bpb, 48, 1)
    struct.pack_into("<H", bpb, 50, 6)
    bpb[64] = 0x80
    bpb[66] = 0x29
    struct.pack_into("<I", bpb, 67, 0x41475931)
    bpb[71:82] = b"RP2350DATA "
    bpb[82:90] = b"FAT32   "
    struct.pack_into("<H", bpb, 510, 0xAA55)
    img[p1_lba * 512 : (p1_lba + 1) * 512] = bpb

    # FAT table array (32-bit entries)
    fat = [0] * (secs_per_fat * 128)
    fat[0] = 0x0FFFFFF8
    fat[1] = 0x0FFFFFFF

    # 32 clusters (512 directory entries) for the root directory: a long name takes up to 6
    root_clus_cnt = 32
    for i in range(root_clus_cnt):
        c = root_clus + i
        fat[c] = (c + 1) if (i + 1 < root_clus_cnt) else 0x0FFFFFFF
    next_clus = root_clus + root_clus_cnt

    root_dir = bytearray()
    for idx, path in enumerate(input_files, start=1):
        fname = os.path.basename(path)
        with open(path, "rb") as f:
            data = f.read()
        size = len(data)
        sfn11 = make_short_name(fname, idx)
        root_dir += make_lfn_entries(fname, sfn11)

        first_clus = 0
        if size > 0:
            nclus = (size + 511) // 512
            first_clus = next_clus
            for ci in range(nclus):
                c = first_clus + ci
                fat[c] = (c + 1) if (ci + 1 < nclus) else 0x0FFFFFFF
                lba = data_lba + (c - 2) * secs_per_clus
                chunk = data[ci * 512 : (ci + 1) * 512]
                img[lba * 512 : lba * 512 + len(chunk)] = chunk
            next_clus += nclus

        sfn = bytearray(32)
        sfn[0:11] = sfn11
        sfn[11] = 0x20  # archive
        struct.pack_into("<H", sfn, 20, (first_clus >> 16) & 0xFFFF)
        struct.pack_into("<H", sfn, 26, first_clus & 0xFFFF)
        struct.pack_into("<I", sfn, 28, size)
        root_dir += sfn

    assert len(root_dir) <= root_clus_cnt * 512, "Too many root dir entries"
    root_lba = data_lba + (root_clus - 2) * secs_per_clus
    img[root_lba * 512 : root_lba * 512 + len(root_dir)] = root_dir

    # Write both FAT copies
    fat_bytes = struct.pack(f"<{len(fat)}I", *fat)
    img[fat1_lba * 512 : fat1_lba * 512 + len(fat_bytes)] = fat_bytes
    img[fat2_lba * 512 : fat2_lba * 512 + len(fat_bytes)] = fat_bytes

    with open(out_path, "wb") as f:
        f.write(img)
    print(f"[mk_sdcard_img] wrote {out_path} ({len(img)//1024} KB, {len(input_files)} FAT32 files + {p2_sectors//2} KB swap)")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit("usage: mk_sdcard_img.py <out.img> <file1> [file2 ...]")
    build_image(sys.argv[1], sys.argv[2:])
