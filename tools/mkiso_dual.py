#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mkiso_dual.py - 生成 ISO9660 + El Torito 双启动（BIOS + EFI）镜像。

  build_iso(bios_boot_path, payload_path, efi_img_path, out_path) -> dict

LBA 布局（扇区 = 2048 字节）：
    16  Primary Volume Descriptor
    17  Boot Record（含 "EL TORITO SPECIFICATION"，指向 Boot Catalog）
    18  Boot Catalog（校验项 / BIOS 启动项 / EFI Section Header / EFI Section Entry）
    19  BIOS 引导扇区（2048 字节，no emulation，patch 后写入）
    20  PAYLOAD.BIN（连续、2048 对齐）
    ..  efi.img（标准 FAT32 镜像）
    ..  根目录记录区
    ..  路径表

Boot Catalog 含四条 32 字节启动路径，实现 BIOS 与 EFI 双启动：
    offset 0   Validation Entry (platform PC/BIOS)
    offset 32  Initial/Default Entry (BIOS, no emulation, RBA=19)
    offset 64  Section Header Entry (platform EFI, 1 entry)
    offset 96  Section Entry (EFI, no emulation, RBA=efi_lba)

BIOS 引导扇区偏移 0x600/0x604 分别 patch 为 payload_lba / payload_size_bytes；
只修改内存中的副本，不改动磁盘上的原 bios_boot 文件。
"""
import struct

SECTOR = 2048

PVD_LBA = 16
BOOT_RECORD_LBA = 17
CAT_LBA = 18
BIOS_LBA = 19
PAYLOAD_LBA = 20


def _make_record(name, extent, size, is_dir):
    """构造 ISO9660 目录记录（33 字节头 + 文件名，偶数长度补 0）。"""
    fi = name
    len_fi = len(fi)
    L = 33 + len_fi
    if L % 2 == 1:
        L += 1
    rec = bytearray(L)
    rec[0] = L                                    # length of directory record
    rec[1] = 0                                   # extended attribute length
    struct.pack_into("<I", rec, 2, extent)       # extent LBA (LE)
    struct.pack_into(">I", rec, 6, extent)       # extent LBA (BE)
    struct.pack_into("<I", rec, 10, size)        # data length (LE)
    struct.pack_into(">I", rec, 14, size)        # data length (BE)
    # rec[18:25] 记录日期时间（7 字节），置 0
    rec[25] = 0x02 if is_dir else 0x00           # file flags
    rec[26] = 0                                  # file unit size
    rec[27] = 0                                  # interleave gap size
    struct.pack_into("<H", rec, 28, 1)           # volume seq (LE)
    struct.pack_into(">H", rec, 30, 1)           # volume seq (BE)
    rec[32] = len_fi                             # length of file identifier
    rec[33:33 + len_fi] = fi
    return bytes(rec)


def _make_pvd(total_sectors, root_lba, pt_lba, pt_size):
    pvd = bytearray(SECTOR)
    pvd[0] = 1                                   # type = primary
    pvd[1:6] = b"CD001"
    pvd[6] = 1                                   # version
    pvd[8:8 + len(b"STRANGEOS")] = b"STRANGEOS"  # system identifier
    pvd[40:72] = b"STRANGEOS".ljust(32, b" ")    # volume identifier
    struct.pack_into("<I", pvd, 80, total_sectors)   # volume space size (LE)
    struct.pack_into(">I", pvd, 84, total_sectors)   # volume space size (BE)
    struct.pack_into("<H", pvd, 120, 1)          # volume set size (LE)
    struct.pack_into(">H", pvd, 122, 1)          # volume set size (BE)
    struct.pack_into("<H", pvd, 124, 1)          # volume seq number (LE)
    struct.pack_into(">H", pvd, 126, 1)          # volume seq number (BE)
    struct.pack_into("<H", pvd, 128, SECTOR)     # logical block size (LE)
    struct.pack_into(">H", pvd, 130, SECTOR)     # logical block size (BE)
    struct.pack_into("<I", pvd, 132, pt_size)    # path table size (LE)
    struct.pack_into(">I", pvd, 136, pt_size)    # path table size (BE)
    struct.pack_into("<I", pvd, 140, pt_lba)     # L path table location (LE)
    struct.pack_into(">I", pvd, 148, pt_lba)     # M path table location (BE)

    rr = bytearray(34)
    rr[0] = 34
    rr[1] = 0
    struct.pack_into("<I", rr, 2, root_lba)
    struct.pack_into(">I", rr, 6, root_lba)
    struct.pack_into("<I", rr, 10, SECTOR)       # root dir data length
    struct.pack_into(">I", rr, 14, SECTOR)
    rr[25] = 0x02                                # directory
    struct.pack_into("<H", rr, 28, 1)
    struct.pack_into(">H", rr, 30, 1)
    rr[32] = 1                                   # file id length
    rr[33] = 0                                   # root file id = 0x00
    pvd[156:190] = rr
    pvd[881] = 1                                 # file structure version
    return bytes(pvd)


def _make_boot_record(cat_lba):
    br = bytearray(SECTOR)
    br[0] = 0                                    # boot record
    br[1:6] = b"CD001"
    br[6] = 1
    spec = b"EL TORITO SPECIFICATION"
    br[7:7 + len(spec)] = spec                   # boot system identifier (BP 7)
    struct.pack_into("<I", br, 71, cat_lba)     # boot catalog LBA
    return bytes(br)


def _make_catalog(efi_lba):
    cat = bytearray(SECTOR)

    # --- offset 0: Validation Entry ---
    ve = bytearray(32)
    ve[0] = 0x01                                 # header indicator
    ve[1] = 0x00                                 # platform = PC/BIOS
    sid = b"STRANGEOS"
    ve[4:4 + len(sid)] = sid                     # ID string (bytes 4..27)
    ve[30] = 0x55                                # 55 AA 属于校验范围，须先写入
    ve[31] = 0xAA
    s = 0
    for i in range(0, 32, 2):
        if i == 28:                              # skip checksum word itself
            continue
        s += ve[i] | (ve[i + 1] << 8)
    chk = (-s) & 0xFFFF
    ve[28] = chk & 0xFF
    ve[29] = (chk >> 8) & 0xFF
    cat[0:32] = ve

    # --- offset 32: Initial/Default Entry (BIOS) ---
    ie = bytearray(32)
    ie[0] = 0x88                                 # bootable
    ie[1] = 0x00                                 # no emulation
    struct.pack_into("<H", ie, 2, 0x07C0)       # load segment
    ie[4] = 0                                    # system type
    struct.pack_into("<H", ie, 6, 4)            # sector count = 4 (2048 bytes)
    struct.pack_into("<I", ie, 8, BIOS_LBA)     # load RBA = 19
    ie[12] = 0                                   # selection criteria type
    cat[32:64] = ie

    # --- offset 64: Section Header Entry (EFI) ---
    sh = bytearray(32)
    sh[0] = 0x91                                 # last section header
    sh[1] = 0xEF                                 # platform = EFI
    struct.pack_into("<H", sh, 2, 1)            # number of section entries
    sh[4:7] = b"EFI"                             # ID string
    cat[64:96] = sh

    # --- offset 96: Section Entry (EFI) ---
    se = bytearray(32)
    se[0] = 0x88                                 # bootable
    se[1] = 0x00                                 # no emulation
    struct.pack_into("<H", se, 2, 0)            # load segment = 0
    se[4] = 0                                    # system type
    struct.pack_into("<H", se, 6, 1)            # sector count = 1
    struct.pack_into("<I", se, 8, efi_lba)      # load RBA = efi_lba
    cat[96:128] = se

    return bytes(cat)


def build_iso(bios_boot_path, payload_path, efi_img_path, out_path,
              extra_files=None):
    """extra_files: [(ISO 文件名 bytes, 文件字节), ...]，排在 efi.img 之后。

    用于把完整的 FAT32 卷组镜像也放进 ISO，方便用外部工具挂载检查；
    El Torito 的两个启动项与 BIOS 引导扇区都不依赖这些额外文件。
    """
    with open(payload_path, "rb") as f:
        payload = f.read()
    with open(efi_img_path, "rb") as f:
        efi = f.read()
    with open(bios_boot_path, "rb") as f:
        bios = f.read()

    payload_size = len(payload)
    efi_size = len(efi)
    payload_sectors = (payload_size + SECTOR - 1) // SECTOR
    efi_sectors = (efi_size + SECTOR - 1) // SECTOR
    extras = [(name, bytes(data)) for name, data in (extra_files or [])]

    payload_lba = PAYLOAD_LBA
    efi_lba = payload_lba + payload_sectors
    cur = efi_lba + efi_sectors
    extra_layout = []
    for name, data in extras:
        extra_layout.append((name, cur, len(data)))
        cur += (len(data) + SECTOR - 1) // SECTOR
    root_lba = cur
    pt_lba = root_lba + 1
    total_sectors = pt_lba + 1

    image = bytearray(total_sectors * SECTOR)

    # 描述符区
    image[PVD_LBA * SECTOR:(PVD_LBA + 1) * SECTOR] = \
        _make_pvd(total_sectors, root_lba, pt_lba, 10)
    image[BOOT_RECORD_LBA * SECTOR:(BOOT_RECORD_LBA + 1) * SECTOR] = \
        _make_boot_record(CAT_LBA)
    image[CAT_LBA * SECTOR:(CAT_LBA + 1) * SECTOR] = _make_catalog(efi_lba)

    # BIOS 引导扇区（patch 后的 2048 字节，不改动原文件）
    boot = bytearray(SECTOR)
    n = min(len(bios), SECTOR)
    boot[0:n] = bios[:n]
    struct.pack_into("<I", boot, 0x600, payload_lba)
    struct.pack_into("<I", boot, 0x604, payload_size)
    boot[0x7FE] = 0x55                           # 扇区末尾签名
    boot[0x7FF] = 0xAA
    image[BIOS_LBA * SECTOR:(BIOS_LBA + 1) * SECTOR] = boot

    # PAYLOAD.BIN 与 efi.img
    image[payload_lba * SECTOR:payload_lba * SECTOR + payload_size] = payload
    image[efi_lba * SECTOR:efi_lba * SECTOR + efi_size] = efi
    for name, lba, size in extra_layout:
        data = next(d for n, d in extras if n == name)
        image[lba * SECTOR:lba * SECTOR + size] = data

    # 根目录记录区（"." / ".." / 各文件）
    root = bytearray(SECTOR)
    recs = b"".join([
        _make_record(b"\x00", root_lba, SECTOR, True),          # "."
        _make_record(b"\x01", root_lba, SECTOR, True),          # ".."
        _make_record(b"PAYLOAD.BIN;1", payload_lba, payload_size, False),
        _make_record(b"EFI.IMG;1", efi_lba, efi_size, False),
    ] + [
        _make_record(name, lba, size, False) for name, lba, size in extra_layout
    ])
    root[0:len(recs)] = recs
    image[root_lba * SECTOR:(root_lba + 1) * SECTOR] = root

    # 路径表（仅根目录一项）
    pt = bytearray(SECTOR)
    pt[0] = 1                                    # dir identifier length
    pt[1] = 0                                    # ext attr length
    struct.pack_into("<I", pt, 2, root_lba)     # extent LBA (LE)
    struct.pack_into("<H", pt, 6, 1)            # parent dir number
    pt[8] = 0                                    # root dir identifier
    pt[9] = 0                                    # pad
    image[pt_lba * SECTOR:(pt_lba + 1) * SECTOR] = pt

    with open(out_path, "wb") as f:
        f.write(image)

    return {
        "payload_lba": payload_lba,
        "payload_size": payload_size,
        "efi_lba": efi_lba,
        "bios_lba": BIOS_LBA,
        "cat_lba": CAT_LBA,
        "total_sectors": total_sectors,
        "extra": [(n.decode("ascii"), lba, size)
                  for n, lba, size in extra_layout],
    }


if __name__ == "__main__":
    print("mkiso_dual: build_iso(bios_boot_path, payload_path, efi_img_path, out_path)")
    print("generates an ISO9660 + El Torito dual-boot (BIOS + EFI) image")
    print("returns a layout dict; pass it to verify.run_checks()")
