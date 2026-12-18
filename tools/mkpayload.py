#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mkpayload.py - 生成 PAYLOAD.BIN（引导信息头 + 内核 flat binary + boot modules）。

  build_payload(kernel_flat_path, entry_addr, modules, out_path) -> dict

    kernel_flat_path : pe2flat 产出的内核 flat binary
    entry_addr       : 内核入口的绝对地址，写入 boot_info.kernel_entry
    modules          : [(name, data_bytes, mod_type), ...]
                       name 为 8.3 大写字符串，mod_type 见 MOD_TYPE_*
    out_path         : PAYLOAD.BIN 输出路径

布局（严格按 src/include/osdefs.h 的 struct boot_info，全部字段用 '<' 打包，
无自动 padding）：
    +0x0000 struct boot_info  (512 字节，reserved[112] 补齐)
    +0x1000 内核 flat binary
    +...    每个 module 4KB 对齐依次放置
"""
import struct

# --- 与 osdefs.h 保持一致的常量 ---
PAYLOAD_MAGIC = 0x53544F53
PAYLOAD_VERSION = 2
PAYLOAD_PHYS_BASE = 0x100000
PAYLOAD_HDR_SIZE = 0x1000
MODULE_MAX = 8
MOD_NAME_MAX = 16

MOD_TYPE_MODULE = 1
MOD_TYPE_RAMDISK = 2
MOD_TYPE_DATA = 3

RAMDISK_PHYS_BASE = 0x08000000

_ALIGN = 0x1000


def _align_up(v, a):
    return (v + a - 1) // a * a


def build_payload(kernel_flat_path, entry_addr, modules, out_path,
                  ramdisk_expanded_size=0):
    with open(kernel_flat_path, "rb") as f:
        kernel = f.read()

    assert len(modules) <= MODULE_MAX, "too many boot modules (max %d)" % MODULE_MAX

    kernel_offset = PAYLOAD_HDR_SIZE
    kernel_size = len(kernel)

    # 预排布，得到各 module 的偏移
    cur = _align_up(kernel_offset + kernel_size, _ALIGN)
    layout = []
    for name, data, mtype in modules:
        data = bytes(data)
        off = cur
        layout.append({
            "name": name,
            "offset": off,
            "size": len(data),
            "type": mtype,
            "data": data,
        })
        cur = _align_up(off + len(data), _ALIGN)
    total_size = cur

    # ramdisk：取第一个 MOD_TYPE_RAMDISK 的 module。
    # ramdisk_expanded_size > 0 时该 module 是稀疏包：boot_info 的
    # ramdisk_phys/size 指向展开后的真实 FAT32 卷组，稀疏包地址另存新字段。
    ramdisk_offset = 0
    ramdisk_size = 0
    ramdisk_phys = 0
    sparse_phys = 0
    sparse_size = 0
    for m in layout:
        if m["type"] == MOD_TYPE_RAMDISK:
            ramdisk_offset = m["offset"]
            sparse_phys = PAYLOAD_PHYS_BASE + ramdisk_offset
            sparse_size = m["size"]
            if ramdisk_expanded_size:
                ramdisk_phys = RAMDISK_PHYS_BASE
                ramdisk_size = ramdisk_expanded_size
            else:
                ramdisk_phys = sparse_phys
                ramdisk_size = m["size"]
            break

    # ---------- 512 字节 boot_info 头（'<': 无 padding） ----------
    # I I Q Q Q Q Q I I Q Q Q  -> 偏移 0..80
    # 8 * (16s Q Q I I)        -> 偏移 80..400
    # 112s                     -> 偏移 400..512
    fmt = "<IIQQQQQIIQQQ" + "16sQQII" * MODULE_MAX + "QQ96s"
    args = [
        PAYLOAD_MAGIC,          # +0   magic
        PAYLOAD_VERSION,        # +4   version
        PAYLOAD_PHYS_BASE,      # +8   phys_base
        total_size,             # +16  total_size
        kernel_offset,          # +24  kernel_offset
        kernel_size,            # +32  kernel_size
        entry_addr,             # +40  kernel_entry
        0,                      # +48  boot_mode（由引导器运行时填）
        len(modules),           # +52  module_count
        ramdisk_phys,           # +56  ramdisk_phys
        ramdisk_size,           # +64  ramdisk_size
        0,                      # +72  mem_upper_kb
    ]
    for i in range(MODULE_MAX):
        if i < len(layout):
            m = layout[i]
            args.extend([
                m["name"].encode("ascii")[:MOD_NAME_MAX],
                m["offset"],
                m["size"],
                m["type"],
                0,              # flags
            ])
        else:
            args.extend([b"", 0, 0, 0, 0])
    args.extend([sparse_phys, sparse_size])
    args.append(b"\x00" * 96)   # reserved[96]
    header = struct.pack(fmt, *args)
    assert len(header) == 512, "boot_info header size %d != 512" % len(header)

    # ---------- 组装镜像 ----------
    image = bytearray(total_size)
    image[0:512] = header
    image[kernel_offset:kernel_offset + kernel_size] = kernel
    for m in layout:
        image[m["offset"]:m["offset"] + m["size"]] = m["data"]

    with open(out_path, "wb") as f:
        f.write(image)

    return {
        "size": total_size,
        "modules": [
            {"name": m["name"], "offset": m["offset"],
             "size": m["size"], "type": m["type"]}
            for m in layout
        ],
        "ramdisk_offset": ramdisk_offset,
        "ramdisk_size": ramdisk_size,
    }


if __name__ == "__main__":
    import os
    import tempfile

    d = tempfile.gettempdir()
    kf = os.path.join(d, "mkpayload_kernel.bin")
    pf = os.path.join(d, "mkpayload_payload.bin")
    with open(kf, "wb") as f:
        f.write(b"\x90" * 512 + b"KERNEL-FLAT")
    mods = [
        ("CONSOLE.ELF", b"CONSOLE-DATA", MOD_TYPE_MODULE),
        ("RAMDSK.IMG", b"RAMDISK-CONTENT", MOD_TYPE_RAMDISK),
    ]
    info = build_payload(kf, PAYLOAD_PHYS_BASE + PAYLOAD_HDR_SIZE, mods, pf)
    data = open(pf, "rb").read()
    magic = struct.unpack_from("<I", data, 0)[0]
    print("PAYLOAD self-test: size=%d magic=0x%08X modules=%d ramdisk_off=0x%x" % (
        info["size"], magic, len(info["modules"]), info["ramdisk_offset"]))
    os.remove(kf)
    os.remove(pf)
