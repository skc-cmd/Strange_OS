#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
pe2elf.py - 把 PE32+ (EFI_APPLICATION) 映像转成 ELF64 静态可执行

为什么需要它：
    MinGW 的 gcc 只能产出 PE/COFF，没法直接链接 ELF。但 Strange OS 的
    用户态程序本来就跟内核约定「ImageBase 固定 0x400000、免重定位、
    代码全部 RIP 相对」，所以 PE32+ 映像在内存里的字节布局搬进 ELF
    之后完全不用改一个字节 —— 只需要把「文件怎么装进内存」这件事
    换一种描述方式。

转换结果：
    ELF64 / ET_EXEC / EM_X86_64
    PE 的每个节 -> 一个 PT_LOAD：
      vaddr = 0x400000 + RVA（PE 的 SectionAlignment 已经是 0x1000，
      所以段地址天然页对齐，RIP 相对寻址一个字都不用改）
      filesz = 该节在文件里真实占的字节数（.bss 为 0）
      memsz  = 该节的虚拟大小（.bss 交给加载器清零）
      flags  = 由 PE 节 Characteristics 换算
    文件偏移同样按 0x1000 对齐，与 vaddr 同余，Linux 内核与
    Strange OS 的装载器都能直接接受。

这样同一个二进制：
  * 在 Strange OS 里被内核 ELF 装载器装进 0x400000，行为与 PE 版一致；
  * 拿到 Linux 上直接 chmod +x 就能跑。
"""
import struct
import sys

IMAGE_BASE = 0x400000
PAGE = 0x1000

PF_X, PF_W, PF_R = 1, 2, 4


def _u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def _u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def _align(v, a):
    return (v + a - 1) & ~(a - 1)


def _sec_flags(ch):
    f = 0
    if ch & 0x40000000:
        f |= PF_R
    if ch & 0x80000000:
        f |= PF_W
    if ch & 0x20000000:
        f |= PF_X
    return f or PF_R


def pe_to_elf(pe_path, elf_path):
    data = open(pe_path, "rb").read()
    if data[:2] != b"MZ":
        raise SystemExit("%s is not a PE image" % pe_path)

    lfanew = _u32(data, 0x3C)
    if data[lfanew:lfanew + 4] != b"PE\0\0":
        raise SystemExit("%s has no PE signature" % pe_path)

    coff = lfanew + 4
    machine = _u16(data, coff)
    nsec = _u16(data, coff + 2)
    optsz = _u16(data, coff + 16)
    if machine != 0x8664:
        raise SystemExit("%s is not x86-64" % pe_path)

    opt = coff + 20
    if _u16(data, opt) != 0x20B:
        raise SystemExit("%s is not PE32+" % pe_path)

    entry_rva = _u32(data, opt + 16)
    image_base = _u64(data, opt + 24)
    size_of_image = _u32(data, opt + 56)
    if image_base != IMAGE_BASE:
        raise SystemExit("%s ImageBase=0x%x, expected 0x%x"
                         % (pe_path, image_base, IMAGE_BASE))

    # 收集各节：RVA / 虚拟大小 / 文件字节 / 权限
    segs = []
    sec = opt + optsz
    for i in range(nsec):
        s = sec + i * 40
        name = data[s:s + 8].rstrip(b"\x00").decode("latin1")
        vsize = _u32(data, s + 8)
        vaddr = _u32(data, s + 12)
        rsize = _u32(data, s + 16)
        rptr = _u32(data, s + 20)
        chars = _u32(data, s + 36)
        if vsize == 0 and rsize == 0:
            continue
        payload = b""
        if rsize and rptr + rsize <= len(data):
            payload = data[rptr:rptr + rsize]
        if len(payload) < rsize:
            payload += b"\x00" * (rsize - len(payload))
        segs.append({
            "name": name,
            "vaddr": vaddr,
            "vsize": vsize,
            "data": payload,
            "flags": _sec_flags(chars),
        })

    segs.sort(key=lambda x: x["vaddr"])

    # 文件偏移：每段页对齐，且与 vaddr 同余（vaddr 也是页对齐的）
    off = PAGE
    for g in segs:
        g["off"] = off
        off += _align(len(g["data"]), PAGE)

    total = off
    out = bytearray(total)

    ehsize = 64
    phentsize = 56
    phnum = len(segs)
    out[0:4] = b"\x7fELF"
    out[4] = 2                      # ELFCLASS64
    out[5] = 1                      # ELFDATA2LSB
    out[6] = 1                      # EV_CURRENT
    struct.pack_into("<H", out, 0x10, 2)                 # ET_EXEC
    struct.pack_into("<H", out, 0x12, 62)                # EM_X86_64
    struct.pack_into("<I", out, 0x14, 1)                 # e_version
    struct.pack_into("<Q", out, 0x18, image_base + entry_rva)
    struct.pack_into("<Q", out, 0x20, ehsize)            # e_phoff
    struct.pack_into("<H", out, 0x34, ehsize)            # e_ehsize
    struct.pack_into("<H", out, 0x36, phentsize)         # e_phentsize
    struct.pack_into("<H", out, 0x38, phnum)             # e_phnum

    for i, g in enumerate(segs):
        ph = ehsize + i * phentsize
        struct.pack_into("<I", out, ph + 0x00, 1)        # PT_LOAD
        struct.pack_into("<I", out, ph + 0x04, g["flags"])
        struct.pack_into("<Q", out, ph + 0x08, g["off"])
        struct.pack_into("<Q", out, ph + 0x10, image_base + g["vaddr"])
        struct.pack_into("<Q", out, ph + 0x18, image_base + g["vaddr"])
        struct.pack_into("<Q", out, ph + 0x20, len(g["data"]))
        struct.pack_into("<Q", out, ph + 0x28, max(g["vsize"], len(g["data"])))
        struct.pack_into("<Q", out, ph + 0x30, PAGE)
        if g["data"]:
            out[g["off"]:g["off"] + len(g["data"])] = g["data"]

    open(elf_path, "wb").write(bytes(out))
    return {
        "entry": image_base + entry_rva,
        "size": total,
        "segments": phnum,
        "image_size": size_of_image,
    }


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: pe2elf.py <in.pe> <out.elf>")
    info = pe_to_elf(sys.argv[1], sys.argv[2])
    print("[OK] %s -> %s  entry=0x%x, %d bytes, %d segments" %
          (sys.argv[1], sys.argv[2], info["entry"], info["size"],
           info["segments"]))


if __name__ == "__main__":
    main()
