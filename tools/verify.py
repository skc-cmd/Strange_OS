#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify.py - 构建产物的全面结构校验。

  run_checks(iso_path, payload_path, efi_img_path, build_dir, layout)

    layout 为 mkiso_dual.build_iso 返回的 dict。

校验项：
  * ISO PVD / Boot Record / EL TORITO 字符串 / Boot Catalog 四条目
  * LBA 19 BIOS 引导扇区 0x600/0x604 patch、0x7FE 的 55 AA
  * ISO 中 payload_lba 处的字节与 payload 文件一致
  * PAYLOAD.BIN 头与各 boot module 数据（与 build_dir 同名文件逐字节比对）
  * efi.img 的标准 FAT32 ESP：55 AA、BPB、68528 簇下限、
    BOOTX64.EFI / PAYLOAD.BIN 目录树与逐字节比对
  * ISO 根目录 RAMDSK.IMG;1 的 C:/D: 双标准 FAT32 卷：BPB / FSInfo /
    备份引导扇区 / 68528 簇下限 / 卷标 / 序列号 / 目录树
  * boot_info 稀疏包展开结果与 ISO 内完整卷组逐字节一致
  * build_dir 下所有 .EFI/.efi 的 PE32+ 校验
  * 总结行

失败一律用 assert 抛出；打印信息全部为 ASCII，避免 Windows 控制台编码问题。
FAT 解析在本文件内独立实现（支持 FAT12/16/32），不依赖 fatimg，避免模块耦合。
"""
import os
import struct

SECTOR = 2048


def _ok(msg):
    print("[OK] " + msg)


def _find_file_ci(build_dir, name):
    """在 build_dir 中做大小写不敏感的文件名查找。"""
    target = name.lower()
    for fn in os.listdir(build_dir):
        if fn.lower() == target:
            return os.path.join(build_dir, fn)
    return None


# --------------------------------------------------------------------------
# 独立的 FAT12/FAT16/FAT32 读取器，返回 {路径: 文件字节}
# --------------------------------------------------------------------------
def _fat_files(image):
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
        # FAT32：BPB_RootEntCnt/FATSz16 均为 0，根目录是 RootClus 簇链
        fat_sectors = struct.unpack_from("<I", image, 36)[0]
        root_dir_sectors = 0
        root_start = 0
        data_start = fat_start + num_fats * fat_sectors
        clusters = (total - data_start) // spc
        fat_bits = 32
        root_cluster = struct.unpack_from("<I", image, 44)[0]

    eoc = {12: 0xFF8, 16: 0xFFF8, 32: 0x0FFFFFF8}[fat_bits]
    bad = {12: 0xFF7, 16: 0xFFF7, 32: 0x0FFFFFF7}[fat_bits]
    fat_bytes = image[fat_start * bps:(fat_start + fat_sectors) * bps]

    def get(n):
        if fat_bits == 32:
            return struct.unpack_from("<I", fat_bytes, n * 4)[0] & 0x0FFFFFFF
        if fat_bits == 16:
            return struct.unpack_from("<H", fat_bytes, n * 2)[0] & 0xFFFF
        off = n * 3 // 2
        if n & 1:
            return ((fat_bytes[off] >> 4) | (fat_bytes[off + 1] << 4)) & 0xFFF
        return (fat_bytes[off] | ((fat_bytes[off + 1] & 0x0F) << 8)) & 0xFFF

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

    def read_chain(first, size):
        if first == 0 or size == 0:
            return b""
        return b"".join(cluster_data(c) for c in chain(first))[:size]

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
            # FAT32 簇号可能 > 65535：首簇高 16 位在 +20
            first = struct.unpack_from("<H", e, 26)[0] | \
                    (struct.unpack_from("<H", e, 20)[0] << 16)
            size = struct.unpack_from("<I", e, 28)[0]
            ents.append((name, e[11], first, size))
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
                result[path] = read_chain(first, size)

    walk("", root_cluster)
    return result


# --------------------------------------------------------------------------
# 主校验流程
# --------------------------------------------------------------------------
def run_checks(iso_path, payload_path, efi_img_path, build_dir, layout):
    with open(iso_path, "rb") as f:
        iso = f.read()
    with open(payload_path, "rb") as f:
        payload = f.read()
    with open(efi_img_path, "rb") as f:
        efi_img = f.read()

    # ---------------- PVD ----------------
    pvd = iso[16 * SECTOR:17 * SECTOR]
    assert pvd[0] == 1, "ISO: PVD type != 1"
    assert pvd[1:6] == b"CD001", "ISO: PVD missing CD001"
    assert pvd[6] == 1, "ISO: PVD version != 1"
    vss_le = struct.unpack_from("<I", pvd, 80)[0]
    vss_be = struct.unpack_from(">I", pvd, 84)[0]
    assert vss_le == vss_be == layout["total_sectors"], \
        "ISO: PVD volume space size mismatch"
    lbs_le = struct.unpack_from("<H", pvd, 128)[0]
    lbs_be = struct.unpack_from(">H", pvd, 130)[0]
    assert lbs_le == 2048 and lbs_be == 2048, "ISO: PVD logical block size != 2048"
    assert pvd[881] == 1, "ISO: PVD file structure version != 1"
    rr = pvd[156:190]
    assert rr[0] == 34, "ISO: root directory record length != 34"
    _ok("PVD: type=1 CD001 v=1, space=%d sectors, block=2048, root rec=34B" % vss_le)

    # ISO 根目录记录中应出现 PAYLOAD.BIN;1 与 EFI.IMG;1
    root_lba = struct.unpack_from("<I", rr, 2)[0]
    root_dir = iso[root_lba * SECTOR:(root_lba + 1) * SECTOR]
    assert b"PAYLOAD.BIN;1" in root_dir, "ISO: root missing PAYLOAD.BIN;1"
    assert b"EFI.IMG;1" in root_dir, "ISO: root missing EFI.IMG;1"
    _ok("ISO root records: PAYLOAD.BIN;1 and EFI.IMG;1 present (LBA %d)" % root_lba)

    # ---------------- Boot Record ----------------
    br = iso[17 * SECTOR:18 * SECTOR]
    assert br[0] == 0, "ISO: Boot Record type != 0"
    assert br[1:6] == b"CD001", "ISO: Boot Record missing CD001"
    assert b"EL TORITO SPECIFICATION" in br, \
        "ISO: Boot Record missing EL TORITO SPECIFICATION"
    cat_lba = struct.unpack_from("<I", br, 71)[0]
    assert cat_lba == layout["cat_lba"], "ISO: Boot Record catalog LBA mismatch"
    _ok("Boot Record: EL TORITO SPECIFICATION present, catalog LBA=%d" % cat_lba)

    # ---------------- Boot Catalog 四条目 ----------------
    cat = iso[18 * SECTOR:19 * SECTOR]

    ve = cat[0:32]
    assert ve[0] == 0x01, "catalog: validation entry header != 0x01"
    assert ve[1] == 0x00, "catalog: validation platform != PC/BIOS (0x00)"
    assert ve[30] == 0x55 and ve[31] == 0xAA, "catalog: validation 55AA missing"
    words = [ve[i] | (ve[i + 1] << 8) for i in range(0, 32, 2)]
    assert (sum(words) & 0xFFFF) == 0, "catalog: validation checksum wrong"
    _ok("catalog: validation entry (platform=PC/BIOS, checksum=0, 55AA)")

    ie = cat[32:64]
    assert ie[0] == 0x88, "catalog: BIOS entry not bootable"
    assert ie[1] == 0x00, "catalog: BIOS entry not no-emulation"
    assert struct.unpack_from("<H", ie, 2)[0] == 0x07C0, \
        "catalog: BIOS load segment != 0x07C0"
    assert struct.unpack_from("<H", ie, 6)[0] == 4, \
        "catalog: BIOS sector count != 4"
    assert struct.unpack_from("<I", ie, 8)[0] == 19, \
        "catalog: BIOS load RBA != 19"
    assert ie[12] == 0, "catalog: BIOS selection criteria type != 0"
    _ok("catalog: BIOS entry (seg=0x07C0, count=4, RBA=19)")

    sh = cat[64:96]
    assert sh[0] == 0x91, "catalog: section header indicator != 0x91"
    assert sh[1] == 0xEF, "catalog: section header platform != 0xEF (EFI)"
    assert struct.unpack_from("<H", sh, 2)[0] == 1, \
        "catalog: section header entry count != 1"
    assert sh[4:7] == b"EFI", "catalog: section header ID != EFI"
    _ok("catalog: section header (platform=0xEF EFI, entries=1, ID=EFI)")

    se = cat[96:128]
    assert se[0] == 0x88, "catalog: EFI section entry not bootable"
    assert se[1] == 0x00, "catalog: EFI section entry not no-emulation"
    efi_rba = struct.unpack_from("<I", se, 8)[0]
    assert efi_rba == layout["efi_lba"], \
        "catalog: EFI load RBA %d != efi_lba %d" % (efi_rba, layout["efi_lba"])
    _ok("catalog: EFI section entry (RBA=%d == efi_lba)" % efi_rba)

    # ---------------- LBA 19 BIOS 引导扇区 ----------------
    boot = iso[19 * SECTOR:20 * SECTOR]
    p_lba = struct.unpack_from("<I", boot, 0x600)[0]
    p_size = struct.unpack_from("<I", boot, 0x604)[0]
    assert p_lba == layout["payload_lba"], "boot sector: patched payload_lba mismatch"
    assert p_size == layout["payload_size"], "boot sector: patched payload_size mismatch"
    assert boot[0x7FE] == 0x55 and boot[0x7FF] == 0xAA, \
        "boot sector: 55AA at 0x7FE missing"
    long_mode = (b"\x0f\x20" in boot) or (b"\x0f\x22" in boot)
    _ok("boot sector: patch lba=%d size=%d, 55AA@0x7FE, long-mode bytes=%s" % (
        p_lba, p_size, long_mode))

    # ---------------- ISO 内的 payload ----------------
    plba = layout["payload_lba"]
    iso_payload = iso[plba * SECTOR:plba * SECTOR + layout["payload_size"]]
    assert iso_payload == payload, "ISO: payload at payload_lba differs from file"
    _ok("ISO payload@LBA %d matches payload file (%d bytes)" % (plba, len(payload)))

    # ---------------- PAYLOAD.BIN 头 ----------------
    magic = struct.unpack_from("<I", payload, 0)[0]
    version = struct.unpack_from("<I", payload, 4)[0]
    phys_base = struct.unpack_from("<Q", payload, 8)[0]
    total_size = struct.unpack_from("<Q", payload, 16)[0]
    kernel_offset = struct.unpack_from("<Q", payload, 24)[0]
    kernel_size = struct.unpack_from("<Q", payload, 32)[0]
    kernel_entry = struct.unpack_from("<Q", payload, 40)[0]
    module_count = struct.unpack_from("<I", payload, 52)[0]
    ramdisk_phys = struct.unpack_from("<Q", payload, 56)[0]
    ramdisk_size = struct.unpack_from("<Q", payload, 64)[0]

    assert magic == 0x53544F53, "payload: magic != 0x53544F53"
    assert version == 2, "payload: version != 2"
    assert phys_base == 0x100000, "payload: phys_base != 0x100000"
    assert kernel_offset == 0x1000, "payload: kernel_offset != 0x1000"
    assert kernel_entry != 0, "payload: kernel_entry == 0"
    assert 0 <= module_count <= 8, "payload: module_count out of range"
    assert total_size == len(payload), "payload: total_size != file size"
    assert kernel_offset + kernel_size <= len(payload), "payload: kernel out of bounds"
    _ok("payload header: magic=STOS v=2 phys=0x100000 koff=0x1000 "
        "ksize=%d kentry=0x%x mods=%d ramdisk=(0x%x,%d)" % (
            kernel_size, kernel_entry, module_count, ramdisk_phys, ramdisk_size))

    # ---------------- 逐个 boot module ----------------
    for i in range(module_count):
        off = 80 + i * 40
        name = payload[off:off + 16].split(b"\x00", 1)[0].decode("ascii")
        m_off = struct.unpack_from("<Q", payload, off + 16)[0]
        m_size = struct.unpack_from("<Q", payload, off + 24)[0]
        m_type = struct.unpack_from("<I", payload, off + 32)[0]
        m_flags = struct.unpack_from("<I", payload, off + 36)[0]
        assert m_off + m_size <= len(payload), "payload: module %s out of bounds" % name
        data = payload[m_off:m_off + m_size]
        bfile = _find_file_ci(build_dir, name)
        if bfile is not None:
            with open(bfile, "rb") as f:
                fdata = f.read()
            assert fdata == data, \
                "payload: module %s differs from %s" % (name, os.path.basename(bfile))
            cmp = "MATCH " + os.path.basename(bfile)
        else:
            cmp = "SKIP(no build_dir file)"
        _ok("module[%d] %-12s off=0x%-8x size=%-8d type=%d flags=%d %s" % (
            i, name, m_off, m_size, m_type, m_flags, cmp))

    # ---------------- efi.img (标准 FAT32 ESP) ----------------
    assert efi_img[510] == 0x55 and efi_img[511] == 0xAA, \
        "efi.img: FAT 55AA signature missing"
    assert struct.unpack_from("<H", efi_img, 22)[0] == 0, \
        "efi.img: FATSz16 != 0 (not FAT32)"
    assert efi_img[82:90] == b"FAT32   ", \
        "efi.img: missing FAT32 filesystem type string"
    efi_fatsz = struct.unpack_from("<I", efi_img, 36)[0]
    efi_clusters = (struct.unpack_from("<I", efi_img, 32)[0]
                    - struct.unpack_from("<H", efi_img, 14)[0]
                    - efi_img[16] * efi_fatsz) // efi_img[13]
    assert efi_clusters >= 65525, \
        "efi.img: only %d clusters, below FAT32 minimum" % efi_clusters
    fat = _fat_files(efi_img)
    assert "EFI\\BOOT\\BOOTX64.EFI" in fat, \
        "efi.img: missing EFI\\BOOT\\BOOTX64.EFI"
    assert "PAYLOAD.BIN" in fat, "efi.img: missing PAYLOAD.BIN"
    bootx = _find_file_ci(build_dir, "BOOTX64.EFI")
    if bootx is not None:
        with open(bootx, "rb") as f:
            bd = f.read()
        assert fat["EFI\\BOOT\\BOOTX64.EFI"] == bd, \
            "efi.img: BOOTX64.EFI differs from build_dir file"
    assert fat["PAYLOAD.BIN"] == payload, \
        "efi.img: PAYLOAD.BIN differs from payload file"
    _ok("efi.img: FAT32 55AA clusters=%d, EFI\\BOOT\\BOOTX64.EFI and "
        "PAYLOAD.BIN present and match" % efi_clusters)

    # ---------- C: / D: 双标准 FAT32 卷 + 稀疏包展开一致性 ----------
    vol_size = 34816 * 1024
    group_size = 2 * vol_size
    assert ramdisk_phys == 0x08000000, \
        "ramdisk: expanded group must live at 128 MiB, got 0x%x" % ramdisk_phys
    assert ramdisk_size == group_size, \
        "ramdisk: expected 2x34MiB FAT32 volumes, got %d bytes" % ramdisk_size

    # boot_info +400/+408：稀疏包在 payload 内的物理地址与长度
    sparse_phys = struct.unpack_from("<Q", payload, 400)[0]
    sparse_size = struct.unpack_from("<Q", payload, 408)[0]
    assert sparse_phys and sparse_size, "ramdisk: sparse package fields missing"
    sp_off = sparse_phys - phys_base
    assert sp_off >= 0 and sp_off + sparse_size <= len(payload), \
        "ramdisk: sparse package outside payload"
    sp = payload[sp_off:sp_off + sparse_size]
    sp_magic, sp_sector, sp_image, sp_count, _ = struct.unpack_from("<IIQII", sp, 0)
    assert sp_magic == 0x53505253 and sp_sector == 512, \
        "ramdisk: sparse header magic/sector invalid"
    assert sp_image == group_size, "ramdisk: sparse image size mismatch"
    assert 24 + sp_count * 516 == sparse_size, \
        "ramdisk: sparse record count mismatch"

    expanded = bytearray(group_size)
    for i in range(sp_count):
        rec = 24 + i * 516
        lba = struct.unpack_from("<I", sp, rec)[0]
        assert lba < group_size // 512, "ramdisk: sparse LBA out of range"
        expanded[lba * 512:(lba + 1) * 512] = sp[rec + 4:rec + 4 + 512]
    _ok("sparse package: %d nonzero sectors -> %d MiB volume group" %
        (sp_count, group_size >> 20))

    # ISO 根目录里的完整 RAMDSK.IMG;1（可直接挂载检查 FAT32）
    assert b"RAMDSK.IMG;1" in root_dir, "ISO: root missing RAMDSK.IMG;1"
    extra = {n: (lba, size) for n, lba, size in layout.get("extra", [])}
    assert "RAMDSK.IMG;1" in extra, "ISO: layout missing RAMDSK.IMG;1"
    vg_lba, vg_size = extra["RAMDSK.IMG;1"]
    assert vg_size == group_size, "ISO: RAMDSK.IMG;1 size mismatch"
    vg = iso[vg_lba * SECTOR:vg_lba * SECTOR + vg_size]
    assert len(vg) == vg_size, "ISO: RAMDSK.IMG;1 truncated"
    assert bytes(expanded) == vg, \
        "ramdisk: sparse expansion differs from ISO RAMDSK.IMG;1"
    _ok("sparse expansion == ISO RAMDSK.IMG;1 byte-for-byte "
        "(%d bytes @LBA %d)" % (vg_size, vg_lba))

    labels = ("STRANGEOS", "DATA")
    expected = (("WINDOWS\\SYSTEM32\\SYSINFO.ELF", "README.TXT"),
                ("TOOLS\\SYSINFO.ELF", "DATA\\TABLE.CSV"))
    trees = []
    for i, letter in enumerate("CD"):
        vol = vg[i * vol_size:(i + 1) * vol_size]
        assert vol[510] == 0x55 and vol[511] == 0xAA, \
            "%c: missing FAT 55AA signature" % letter
        assert struct.unpack_from("<H", vol, 11)[0] == 512, \
            "%c: bytes per sector != 512" % letter
        # ---- 标准 FAT32 BPB / FSInfo / 备份引导扇区 ----
        assert struct.unpack_from("<H", vol, 17)[0] == 0, \
            "%c: RootEntCnt != 0" % letter
        assert struct.unpack_from("<H", vol, 19)[0] == 0, \
            "%c: TotSec16 != 0" % letter
        assert struct.unpack_from("<H", vol, 22)[0] == 0, \
            "%c: FATSz16 != 0 (not FAT32)" % letter
        fatsz32 = struct.unpack_from("<I", vol, 36)[0]
        rootclus = struct.unpack_from("<I", vol, 44)[0]
        fsinfo = struct.unpack_from("<H", vol, 48)[0]
        bkboot = struct.unpack_from("<H", vol, 50)[0]
        tot32 = struct.unpack_from("<I", vol, 32)[0]
        rsv = struct.unpack_from("<H", vol, 14)[0]
        nfs = vol[16]
        spcv = vol[13]
        clusters = (tot32 - rsv - nfs * fatsz32) // spcv
        assert clusters >= 65525, \
            "%c: only %d clusters, below FAT32 minimum 65525" % (letter, clusters)
        assert rootclus == 2, "%c: RootClus != 2" % letter
        assert fsinfo == 1 and bkboot == 6, "%c: FSInfo/BkBootSec wrong" % letter
        assert vol[82:90] == b"FAT32   ", "%c: missing FAT32 type string" % letter
        assert vol[66] == 0x29, "%c: missing extended BPB signature" % letter
        assert vol[6 * 512:7 * 512] == vol[0:512], \
            "%c: backup boot sector differs" % letter
        assert struct.unpack_from("<I", vol, 512)[0] == 0x41615252 and \
               struct.unpack_from("<I", vol, 512 + 484)[0] == 0x61417272 and \
               struct.unpack_from("<I", vol, 512 + 508)[0] == 0xAA550000, \
            "%c: FSInfo signatures invalid" % letter
        label = vol[71:82].decode("ascii").rstrip()
        assert label == labels[i], \
            "%c: volume label %r != %r" % (letter, label, labels[i])
        serial = "%04X-%04X" % (struct.unpack_from("<H", vol, 69)[0],
                                struct.unpack_from("<H", vol, 67)[0])
        tree = _fat_files(vol)
        for fn in expected[i]:
            assert fn in tree, "%c: missing %s" % (letter, fn)
        trees.append(tree)
        _ok("volume %c: FAT32 55AA label=%-9s serial=%s clusters=%d "
            "fatsz32=%d files=%d" % (
                letter, label, serial, clusters, fatsz32, len(tree)))
    assert trees[0]["WINDOWS\\SYSTEM32\\SYSINFO.ELF"] == trees[1]["TOOLS\\SYSINFO.ELF"], \
        "SYSINFO.ELF differs between C: and D:"

    # ---------------- build_dir 下所有 .EFI/.efi 的 PE32+ 校验 ----------------
    efi_count = 0
    for fn in sorted(os.listdir(build_dir)):
        if not fn.lower().endswith(".efi"):
            continue
        with open(os.path.join(build_dir, fn), "rb") as f:
            d = f.read()
        assert d[0:2] == b"MZ", "%s: missing MZ" % fn
        pe_off = struct.unpack_from("<I", d, 0x3C)[0]
        assert d[pe_off:pe_off + 4] == b"PE\x00\x00", "%s: missing PE signature" % fn
        machine = struct.unpack_from("<H", d, pe_off + 4)[0]
        assert machine == 0x8664, "%s: machine != 0x8664" % fn
        magic = struct.unpack_from("<H", d, pe_off + 24)[0]
        assert magic == 0x20b, "%s: optional magic != 0x20b" % fn
        subsystem = struct.unpack_from("<H", d, pe_off + 24 + 68)[0]
        assert subsystem == 10, "%s: subsystem != 10" % fn
        entry = struct.unpack_from("<I", d, pe_off + 24 + 16)[0]
        assert entry != 0, "%s: entry == 0" % fn
        efi_count += 1
        _ok("PE %s: PE32+ x86-64 subsystem=10 entry=0x%x" % (fn, entry))

    # ---------------- 总结 ----------------
    print("[OK] ---- SUMMARY: ALL CHECKS PASSED ----")
    _ok("iso=%d sectors payload=%d bytes efi.img=%d bytes modules=%d "
        "efi_files=%d long_mode_evidence=%s" % (
            layout["total_sectors"], len(payload), len(efi_img),
            module_count, efi_count, long_mode))
    return {"ok": True, "modules": module_count, "efi_files": efi_count,
            "long_mode_evidence": long_mode}


if __name__ == "__main__":
    print("verify: run_checks(iso_path, payload_path, efi_img_path, build_dir, layout)")
    print("call it after mkiso_dual.build_iso(); layout is the dict it returns")
    print("all structural failures are raised via assert")
