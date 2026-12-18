#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
fatimg.py - 生成合法的 FAT12 / FAT16 / FAT32 文件系统镜像。

  build_fat_image(files, out_path, size_kb=4096, fat32=False) -> out_path

    files   : [(path, data_bytes), ...]，path 用反斜杠分隔，支持任意级子目录
    size_kb : 镜像容量（4096 -> FAT16；34816 -> FAT32）
    fat32   : True 时强制生成标准 FAT32（要求簇数 >= 65525，即 >= 32 MiB）
    返回    : out_path

FAT32 与 FAT12/16 的关键差异（全部按微软 FAT 规范实现）：
  * BPB: RootEntCnt=0, TotSec16=0, FATSz16=0；FATSz32@+36、RootClus@+44、
    FSInfo@+48、BkBootSec@+50；卷序列号@+67、卷标@+71、文件系统类型@+82。
  * 根目录不再是固定目录区，而是 RootClus 指向的普通簇链。
  * FAT 表项为 32 位（有效 28 位），EOC = 0x0FFFFFFF。
  * 扇区 1 为 FSInfo（RRaA / rrAa / 0xAA550000），扇区 6 为引导扇区备份。
  * 目录项首簇号高 16 位在 +20（簇号可能 > 65535），必须合并读取。

镜像末尾（引导扇区偏移 510）带 55 AA 签名，输出大小恰好 size_kb*1024 字节。
"""
import struct

BPS = 512  # bytes per sector
FAT32_MIN_CLUSTERS = 65525


# --------------------------------------------------------------------------
# 8.3 短文件名
# --------------------------------------------------------------------------
def _encode83(name):
    """返回 (base8, ext3) 两个 bytes，均为大写、空格补齐。"""
    if name == ".":
        return b".       ", b"   "
    if name == "..":
        return b"..      ", b"   "
    if "." in name:
        base, ext = name.split(".", 1)
    else:
        base, ext = name, ""
    b = base.upper()[:8].ljust(8, " ").encode("ascii")
    e = ext.upper()[:3].ljust(3, " ").encode("ascii")
    return b, e


def _path_key(path):
    """把输入路径转换成镜像内存储的 8.3 大写路径键。"""
    parts = [p for p in path.replace("/", "\\").split("\\") if p]
    out = []
    for p in parts:
        b, e = _encode83(p)
        bs = b.decode("ascii").rstrip()
        es = e.decode("ascii").rstrip()
        out.append(bs + ("." + es if es else ""))
    return "\\".join(out)


def _make_entry(name, is_dir, first_cluster, size):
    """构造一个 32 字节 FAT 目录项。

    FAT12/16 的首簇高 16 位恒为 0；FAT32 簇号可超过 65535，
    所以高 16 位（DIR_FstClusHI @ +20）必须按实际值写入。
    """
    base, ext = _encode83(name)
    e = bytearray(32)
    e[0:8] = base
    e[8:11] = ext
    e[11] = 0x10 if is_dir else 0x20
    struct.pack_into("<H", e, 20, (first_cluster >> 16) & 0xFFFF)
    struct.pack_into("<H", e, 26, first_cluster & 0xFFFF)
    struct.pack_into("<I", e, 28, size & 0xFFFFFFFF)
    return bytes(e)


# --------------------------------------------------------------------------
# FAT 项读写（FAT12 为 12-bit 打包，FAT16 为 16-bit，FAT32 为 32-bit）
# --------------------------------------------------------------------------
def _set_fat12(buf, n, value):
    off = n * 3 // 2
    v = value & 0xFFF
    if n & 1:
        buf[off] = (buf[off] & 0x0F) | ((v & 0x0F) << 4)
        buf[off + 1] = (v >> 4) & 0xFF
    else:
        buf[off] = v & 0xFF
        buf[off + 1] = (buf[off + 1] & 0xF0) | ((v >> 8) & 0x0F)


def _get_fat12(buf, n):
    off = n * 3 // 2
    if n & 1:
        return ((buf[off] >> 4) | (buf[off + 1] << 4)) & 0xFFF
    return (buf[off] | ((buf[off + 1] & 0x0F) << 8)) & 0xFFF


# --------------------------------------------------------------------------
# 容量 -> BPB 几何参数（固定点迭代求 fat_sectors / 簇数）
# --------------------------------------------------------------------------
def _fat_bytes(nentries, fat_bits):
    if fat_bits == 32:
        return nentries * 4
    if fat_bits == 16:
        return nentries * 2
    return (nentries * 3 + 1) // 2


def _geom(total_sectors, spc, reserved, num_fats, root_entries, fat_bits):
    root_dir_sectors = (root_entries * 32 + BPS - 1) // BPS
    fat_sectors = 1
    for _ in range(256):
        data_sectors = total_sectors - reserved - num_fats * fat_sectors - root_dir_sectors
        if data_sectors < spc:
            return None
        clusters = data_sectors // spc
        needed = (_fat_bytes(clusters + 2, fat_bits) + BPS - 1) // BPS
        if needed == fat_sectors:
            return {
                "spc": spc,
                "root_dir_sectors": root_dir_sectors,
                "fat_sectors": fat_sectors,
                "clusters": clusters,
                "data_start": reserved + num_fats * fat_sectors + root_dir_sectors,
                "data_sectors": data_sectors,
            }
        fat_sectors = needed
    return None


def _select_geometry(total_sectors, fat32=False):
    if fat32:
        # 32 个保留扇区（0 引导 / 1 FSInfo / 6 备份引导 / 7 备份 FSInfo），
        # 2 份 FAT，每簇 1 扇区，无根目录区。
        reserved, num_fats, spc = 32, 2, 1
        g = _geom(total_sectors, spc, reserved, num_fats, 0, 32)
        if g is None or g["clusters"] < FAT32_MIN_CLUSTERS:
            n = g["clusters"] if g else 0
            raise RuntimeError(
                "FAT32: volume too small (%d clusters, need >= %d)" %
                (n, FAT32_MIN_CLUSTERS))
        return 32, g, reserved, num_fats, 0

    reserved = 1
    num_fats = 2
    spc = 1
    while spc <= 128:
        g12 = _geom(total_sectors, spc, reserved, num_fats, 224, 12)
        g16 = _geom(total_sectors, spc, reserved, num_fats, 512, 16)
        probe = g16 or g12
        clusters = probe["clusters"] if probe else (1 << 30)
        if clusters < 4085:
            if g12 is not None and g12["clusters"] < 4085:
                return 12, g12, reserved, num_fats, 224
        else:
            if g16 is not None and 4085 <= g16["clusters"] <= 65525:
                return 16, g16, reserved, num_fats, 512
        spc *= 2
    raise RuntimeError("cannot determine FAT geometry for %d sectors" % total_sectors)


# --------------------------------------------------------------------------
# 镜像构建器
# --------------------------------------------------------------------------
class _FatBuilder:
    def __init__(self, total_sectors, fat_bits, geom, reserved, num_fats, root_entries):
        self.total_sectors = total_sectors
        self.fat_bits = fat_bits
        self.spc = geom["spc"]
        self.reserved = reserved
        self.num_fats = num_fats
        self.root_entries = root_entries
        self.root_dir_sectors = geom["root_dir_sectors"]
        self.fat_sectors = geom["fat_sectors"]
        self.clusters = geom["clusters"]
        self.fat_start = reserved
        self.root_start = self.fat_start + num_fats * self.fat_sectors
        self.data_start = geom["data_start"]
        self.image = bytearray(total_sectors * BPS)
        self.eoc = {12: 0xFFF, 16: 0xFFFF, 32: 0x0FFFFFFF}[fat_bits]
        self.fat = [0] * (self.clusters + 2)
        self.fat[0] = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[fat_bits]
        self.fat[1] = self.eoc

        # FAT32 根目录占用 cluster 2，簇链分配从 3 开始。
        # 按规范 FAT32 根目录不含 "." / ".." 目录项。
        self.root_cluster = 2 if fat_bits == 32 else 0
        self.next_free = 3 if fat_bits == 32 else 2
        if fat_bits == 32:
            self.fat[2] = self.eoc
        self.dirtbl = {0: []}
        if fat_bits != 32:
            self.dirtbl[0] = [
                {"name": ".", "is_dir": True, "cluster": 0, "size": 0},
                {"name": "..", "is_dir": True, "cluster": 0, "size": 0},
            ]

    def _alloc_cluster(self):
        c = self.next_free
        if c >= self.clusters + 2:
            raise RuntimeError("FAT: out of clusters")
        self.next_free += 1
        self.fat[c] = self.eoc
        return c

    def _alloc_chain(self, count):
        chain = [self._alloc_cluster() for _ in range(count)]
        for i in range(count - 1):
            self.fat[chain[i]] = chain[i + 1]
        return chain

    def _cluster_offset(self, c):
        return (self.data_start + (c - 2) * self.spc) * BPS

    def get_or_create_dir(self, parent, name):
        for e in self.dirtbl[parent]:
            if e["name"] == name and e["is_dir"]:
                return e["cluster"]
        cl = self._alloc_cluster()
        self.dirtbl[cl] = [
            {"name": ".", "is_dir": True, "cluster": cl, "size": 0},
            {"name": "..", "is_dir": True,
             "cluster": parent if parent != 0 else 0, "size": 0},
        ]
        self.dirtbl[parent].append(
            {"name": name, "is_dir": True, "cluster": cl, "size": 0})
        return cl

    def add_file(self, parent, name, data):
        cluster_bytes = self.spc * BPS
        ncl = (len(data) + cluster_bytes - 1) // cluster_bytes if data else 0
        first = 0
        if ncl:
            chain = self._alloc_chain(ncl)
            first = chain[0]
            for i, c in enumerate(chain):
                off = self._cluster_offset(c)
                chunk = data[i * cluster_bytes:(i + 1) * cluster_bytes]
                self.image[off:off + len(chunk)] = chunk
        self.dirtbl[parent].append(
            {"name": name, "is_dir": False, "cluster": first, "size": len(data)})

    def _write_boot(self):
        b = bytearray(BPS)
        if self.fat_bits == 32:
            b[0:3] = b"\xEB\x58\x90"
            b[3:11] = b"MSDOS5.0"
            struct.pack_into("<H", b, 11, BPS)                 # bytes/sector
            b[13] = self.spc                                   # sectors/cluster
            struct.pack_into("<H", b, 14, self.reserved)       # 32 reserved
            b[16] = self.num_fats
            struct.pack_into("<H", b, 17, 0)                   # RootEntCnt = 0
            struct.pack_into("<H", b, 19, 0)                   # TotSec16 = 0
            b[21] = 0xF8                                       # media
            struct.pack_into("<H", b, 22, 0)                   # FATSz16 = 0
            struct.pack_into("<H", b, 24, 63)                  # sectors/track
            struct.pack_into("<H", b, 26, 255)                 # heads
            struct.pack_into("<I", b, 28, 0)                   # hidden sectors
            struct.pack_into("<I", b, 32, self.total_sectors)  # TotSec32
            struct.pack_into("<I", b, 36, self.fat_sectors)    # FATSz32
            struct.pack_into("<H", b, 40, 0)                   # ExtFlags
            struct.pack_into("<H", b, 42, 0)                   # FSVer = 0
            struct.pack_into("<I", b, 44, self.root_cluster)   # RootClus = 2
            struct.pack_into("<H", b, 48, 1)                   # FSInfo sector
            struct.pack_into("<H", b, 50, 6)                   # BkBootSec
            b[64] = 0x80                                       # drive number
            b[66] = 0x29                                       # boot signature
            struct.pack_into("<I", b, 67, 0x12345678)          # volume serial
            b[71:82] = b"STRANGEOS  "                          # volume label
            b[82:90] = b"FAT32   "                             # filesystem type
        else:
            b[0:3] = b"\xEB\x3C\x90"
            b[3:11] = b"MSDOS5.0"
            struct.pack_into("<H", b, 11, BPS)
            b[13] = self.spc
            struct.pack_into("<H", b, 14, self.reserved)
            b[16] = self.num_fats
            struct.pack_into("<H", b, 17, self.root_entries)
            if self.total_sectors <= 0xFFFF:
                struct.pack_into("<H", b, 19, self.total_sectors)
                struct.pack_into("<I", b, 32, 0)
            else:
                struct.pack_into("<H", b, 19, 0)
                struct.pack_into("<I", b, 32, self.total_sectors)
            b[21] = 0xF8
            struct.pack_into("<H", b, 22, self.fat_sectors)
            struct.pack_into("<H", b, 24, 63)
            struct.pack_into("<H", b, 26, 255)
            struct.pack_into("<I", b, 28, 0)
            b[36] = 0x80
            b[38] = 0x29
            struct.pack_into("<I", b, 39, 0x12345678)
            b[43:54] = b"STRANGEOS  "
            b[54:62] = b"FAT12   " if self.fat_bits == 12 else b"FAT16   "
        b[510] = 0x55
        b[511] = 0xAA
        self.image[0:BPS] = b

    def _write_fs_info(self):
        """FAT32 FSInfo 扇区（1）与其备份（7）。"""
        b = bytearray(BPS)
        struct.pack_into("<I", b, 0, 0x41615252)      # FSI_LeadSig "RRaA"
        struct.pack_into("<I", b, 484, 0x61417272)    # FSI_StrucSig "rrAa"
        struct.pack_into("<I", b, 488, 0xFFFFFFFF)    # 空闲簇数未知
        struct.pack_into("<I", b, 492, 0xFFFFFFFF)    # 下一空闲簇未知
        struct.pack_into("<I", b, 508, 0xAA550000)    # FSI_TrailSig
        self.image[BPS:2 * BPS] = b
        self.image[7 * BPS:8 * BPS] = b

    def _serialize_fat(self):
        buf = bytearray(self.fat_sectors * BPS)
        if self.fat_bits == 32:
            for n, v in enumerate(self.fat):
                struct.pack_into("<I", buf, n * 4, v & 0x0FFFFFFF)
        elif self.fat_bits == 16:
            for n, v in enumerate(self.fat):
                struct.pack_into("<H", buf, n * 2, v & 0xFFFF)
        else:
            for n, v in enumerate(self.fat):
                _set_fat12(buf, n, v)
        return buf

    def _write_subdir(self, first_cluster, entries):
        cluster_bytes = self.spc * BPS
        buf = bytearray()
        for e in entries:
            buf += _make_entry(e["name"], e["is_dir"], e["cluster"], e["size"])
        buf += b"\x00" * 32  # 目录结束标志
        ncl = max(1, (len(buf) + cluster_bytes - 1) // cluster_bytes)
        chain = [first_cluster]
        while len(chain) < ncl:
            nxt = self._alloc_cluster()
            self.fat[chain[-1]] = nxt
            chain.append(nxt)
        self.fat[chain[-1]] = self.eoc
        for i, c in enumerate(chain):
            off = self._cluster_offset(c)
            chunk = buf[i * cluster_bytes:(i + 1) * cluster_bytes]
            self.image[off:off + len(chunk)] = chunk

    def finalize(self):
        # 子目录内容可能额外分配簇，必须先于 FAT 表序列化
        for cl, entries in list(self.dirtbl.items()):
            if cl != 0:
                self._write_subdir(cl, entries)
        if self.fat_bits == 32:
            self._write_subdir(self.root_cluster, self.dirtbl[0])
        self._write_boot()
        if self.fat_bits == 32:
            self._write_fs_info()
            self.image[6 * BPS:7 * BPS] = self.image[0:BPS]   # 备份引导扇区
        fat_bytes = self._serialize_fat()
        for copy in range(self.num_fats):
            base = (self.fat_start + copy * self.fat_sectors) * BPS
            self.image[base:base + len(fat_bytes)] = fat_bytes
        root = bytearray(self.root_dir_sectors * BPS)
        pos = 0
        if self.fat_bits != 32:
            for e in self.dirtbl[0]:
                root[pos:pos + 32] = _make_entry(
                    e["name"], e["is_dir"], e["cluster"], e["size"])
                pos += 32
        roff = self.root_start * BPS
        self.image[roff:roff + len(root)] = root
        return bytes(self.image)


# --------------------------------------------------------------------------
# 独立的 FAT 读取器（用于自检：通过簇链还原全部文件字节）
# --------------------------------------------------------------------------
def _parse_fat(image):
    bps = struct.unpack_from("<H", image, 11)[0]
    spc = image[13]
    reserved = struct.unpack_from("<H", image, 14)[0]
    num_fats = image[16]
    root_entries = struct.unpack_from("<H", image, 17)[0]
    total16 = struct.unpack_from("<H", image, 19)[0]
    fatsz16 = struct.unpack_from("<H", image, 22)[0]
    total32 = struct.unpack_from("<I", image, 32)[0]
    total = total16 if total16 else total32
    fat_start = reserved

    if fatsz16:
        # FAT12 / FAT16：根目录是固定目录区
        fat_sectors = fatsz16
        root_dir_sectors = (root_entries * 32 + bps - 1) // bps
        root_start = fat_start + num_fats * fat_sectors
        data_start = root_start + root_dir_sectors
        clusters = (total - data_start) // spc
        fat_bits = 12 if clusters < 4085 else 16
        root_cluster = 0
    else:
        # FAT32：根目录是 RootClus 指向的普通簇链
        fat_sectors = struct.unpack_from("<I", image, 36)[0]
        root_dir_sectors = 0
        root_start = 0
        data_start = fat_start + num_fats * fat_sectors
        clusters = (total - data_start) // spc
        fat_bits = 32
        root_cluster = struct.unpack_from("<I", image, 44)[0]

    eoc = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[fat_bits]
    bad = 0xFF7 if fat_bits == 12 else (0xFFF7 if fat_bits == 16 else 0x0FFFFFF7)
    fat_bytes = image[fat_start * bps:fat_start * bps + fat_sectors * bps]

    def get(n):
        if fat_bits == 32:
            return struct.unpack_from("<I", fat_bytes, n * 4)[0] & 0x0FFFFFFF
        if fat_bits == 16:
            return struct.unpack_from("<H", fat_bytes, n * 2)[0] & 0xFFFF
        return _get_fat12(fat_bytes, n)

    def chain(first):
        out, c, seen = [], first, set()
        while 2 <= c <= clusters + 1 and c not in seen:
            seen.add(c)
            out.append(c)
            nxt = get(c)
            if nxt >= eoc or nxt == 0 or nxt == bad:
                break
            c = nxt
        return out

    def cluster_data(c):
        off = (data_start + (c - 2) * spc) * bps
        return image[off:off + spc * bps]

    def dir_entries(cl):
        if fat_bits != 32 and cl == 0:
            raw = image[root_start * bps:root_start * bps + root_dir_sectors * bps]
        else:
            raw = b"".join(cluster_data(c) for c in chain(cl))
        ents, pos = [], 0
        while pos + 32 <= len(raw):
            e = raw[pos:pos + 32]
            pos += 32
            if e[0] == 0x00:
                break
            if e[0] == 0xE5 or e[11] == 0x0F:
                continue
            base = e[0:8].decode("ascii", "replace").rstrip()
            ext = e[8:11].decode("ascii", "replace").rstrip()
            name = base + ("." + ext if ext else "")
            # 首簇号是 16+16 位，必须合并 +20 的高 16 位
            ents.append((name, e[11],
                         struct.unpack_from("<H", e, 26)[0]
                         | (struct.unpack_from("<H", e, 20)[0] << 16),
                         struct.unpack_from("<I", e, 28)[0]))
        return ents

    result = {}

    def walk(prefix, cl):
        for name, attr, first, size in dir_entries(cl):
            if name in (".", ".."):
                continue
            path = prefix + "\\" + name if prefix else name
            if attr & 0x10:
                walk(path, first)
            else:
                result[path] = b"".join(cluster_data(c) for c in chain(first))[:size]

    walk("", root_cluster)
    return result


# --------------------------------------------------------------------------
# 对外接口
# --------------------------------------------------------------------------
def build_fat_image(files, out_path, size_kb=4096, fat32=False):
    size_bytes = size_kb * 1024
    assert size_bytes % BPS == 0, "size_kb must be a multiple of 512 bytes"
    total_sectors = size_bytes // BPS
    fat_bits, geom, reserved, num_fats, root_entries = \
        _select_geometry(total_sectors, fat32)
    fb = _FatBuilder(total_sectors, fat_bits, geom, reserved, num_fats, root_entries)

    for path, data in files:
        parts = [p for p in path.replace("/", "\\").split("\\") if p]
        assert parts, "empty file path"
        parent = 0
        for d in parts[:-1]:
            parent = fb.get_or_create_dir(parent, d)
        fb.add_file(parent, parts[-1], bytes(data))

    image = fb.finalize()
    assert len(image) == size_bytes, "image size mismatch"
    assert image[510] == 0x55 and image[511] == 0xAA, "boot signature missing"

    if fat_bits == 32:
        assert geom["clusters"] >= FAT32_MIN_CLUSTERS, "FAT32 cluster count too low"
        assert image[82:90] == b"FAT32   ", "FAT32 filesystem type string missing"
        assert struct.unpack_from("<I", image, 508 + BPS)[0] == 0xAA550000, \
            "FAT32 FSInfo trailing signature missing"
        assert image[6 * BPS:6 * BPS + 3] == image[0:3], \
            "FAT32 backup boot sector missing"

    # 自检：所有文件字节都能通过簇链还原
    parsed = _parse_fat(image)
    for path, data in files:
        key = _path_key(path)
        assert key in parsed, "FAT self-check: missing %s" % key
        assert parsed[key] == bytes(data), "FAT self-check: content differs %s" % key

    with open(out_path, "wb") as f:
        f.write(image)
    return out_path


if __name__ == "__main__":
    import os
    import tempfile

    sample = [
        ("README.TXT", b"FAT self-test data\r\n"),
        ("EFI\\BOOT\\BOOTX64.EFI", bytes(range(256)) * 9),
        ("EFI\\BOOT\\PAYLOAD.BIN", b"PAYLOAD" * 100),
    ]
    for kb, is32 in ((256, False), (4096, False), (34816, True)):
        p = os.path.join(tempfile.gettempdir(), "fatimg_selftest_%d.img" % kb)
        build_fat_image(sample, p, size_kb=kb, fat32=is32)
        d = open(p, "rb").read()
        fs = struct.unpack_from("<H", d, 22)[0] or struct.unpack_from("<I", d, 36)[0]
        print("FAT self-test size_kb=%d fat_bits=%d: %d bytes, sig %02X %02X, "
              "fat_sectors=%d" % (
                  kb, 32 if is32 else 16, len(d), d[510], d[511], fs))
        os.remove(p)
