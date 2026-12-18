#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
pe2flat.py - 把 PE32+ (x86-64) 可执行映像转换成可直接放入物理内存执行的
flat binary。

  pe_to_flat(pe_path, out_path) -> dict

解析 DOS/PE/COFF/PE32+ optional header 与节表，按 RVA 相对最小 RVA 的偏移
放置各 section 的原始字节，RVA 之间空洞与 BSS 部分补 0，整体 16 字节对齐。

返回:
    {
      "load_addr"    : image_base + min_rva,
      "entry"        : image_base + entry_rva,
      "entry_offset" : entry_rva - min_rva,
      "size"         : len(flat),
      "image_base"   : 映像基址,
      "sections"     : 节数,
    }

注意：flat binary 的第一个字节不一定是入口；入口由 entry_offset 指定，
构建脚本会据此把绝对入口地址写进 boot_info.kernel_entry。
"""
import struct


def pe_to_flat(pe_path, out_path):
    with open(pe_path, "rb") as f:
        d = f.read()

    assert d[0:2] == b"MZ", "PE: missing MZ signature"
    pe_off = struct.unpack_from("<I", d, 0x3C)[0]
    assert d[pe_off:pe_off + 4] == b"PE\x00\x00", "PE: missing PE signature"

    coff = pe_off + 4
    machine = struct.unpack_from("<H", d, coff + 0)[0]        # Machine
    nsec = struct.unpack_from("<H", d, coff + 2)[0]            # NumberOfSections
    size_opt = struct.unpack_from("<H", d, coff + 16)[0]       # SizeOfOptionalHeader

    opt = pe_off + 24
    magic = struct.unpack_from("<H", d, opt + 0)[0]            # PE32+ magic
    entry_rva = struct.unpack_from("<I", d, opt + 16)[0]       # AddressOfEntryPoint
    image_base = struct.unpack_from("<Q", d, opt + 24)[0]      # ImageBase (u64)

    assert machine == 0x8664, "PE: machine 0x%x != 0x8664 (x86-64)" % machine
    assert magic == 0x20b, "PE: optional header magic 0x%x != 0x20b (PE32+)" % magic
    assert nsec > 0, "PE: no sections"

    sec_tab = opt + size_opt
    sections = []
    for i in range(nsec):
        s = sec_tab + i * 40
        virtual_size = struct.unpack_from("<I", d, s + 8)[0]   # VirtualSize
        va = struct.unpack_from("<I", d, s + 12)[0]            # VirtualAddress
        raw_size = struct.unpack_from("<I", d, s + 16)[0]      # SizeOfRawData
        raw_ptr = struct.unpack_from("<I", d, s + 20)[0]       # PointerToRawData
        sections.append((va, virtual_size, raw_size, raw_ptr))

    min_rva = min(sec[0] for sec in sections)
    max_end = max(sec[0] + max(sec[1], sec[2]) for sec in sections)

    # 入口 RVA 必须落在某个 section 内
    assert any(
        sec[0] <= entry_rva < sec[0] + max(sec[1], sec[2], 1)
        for sec in sections
    ), "PE: entry RVA 0x%x not inside any section" % entry_rva

    size = max_end - min_rva
    size = (size + 15) & ~15                                   # 16 字节对齐
    if size <= 0:
        size = 16
    flat = bytearray(size)

    for va, virtual_size, raw_size, raw_ptr in sections:
        off = va - min_rva
        assert off >= 0, "PE: negative section offset"
        if raw_ptr and raw_size > 0:
            avail = max(0, len(d) - raw_ptr)
            n = min(raw_size, avail, max(0, size - off))
            if n > 0:
                flat[off:off + n] = d[raw_ptr:raw_ptr + n]
        # virtual_size > raw_size 的 BSS 部分保持为 0（bytearray 默认 0）

    with open(out_path, "wb") as f:
        f.write(flat)

    return {
        "load_addr": image_base + min_rva,
        "entry": image_base + entry_rva,
        "entry_offset": entry_rva - min_rva,
        "size": len(flat),
        "image_base": image_base,
        "sections": nsec,
    }


if __name__ == "__main__":
    print("pe2flat: pe_to_flat(pe_path, out_path) -> dict")
    print("parses PE32+ (x86-64) and emits a 16-byte aligned flat binary")
    print("use the returned entry_offset to compute the runtime kernel_entry")
