#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
hex2elf.py - 从 QEMU 串口日志里还原 Strange OS 上 DUMP 出来的文件

用法：
    python tools/hex2elf.py build/qemu_bios_serial.log build/hello.elf
    python tools/hex2elf.py build/qemu_bios_serial.log build/hello.elf --name D:/SRC/HELLO

配合 Strange OS 里的 DUMP 命令使用：

    C:\\> STPP D:\\SRC\\HELLO.CPP
    C:\\> DUMP D:\\SRC\\HELLO

DUMP 会按下面这种格式输出（屏幕和串口各一份）：

    #HEXDUMP D:/SRC/HELLO
    00000000 7F 45 4C 46 02 01 01 00 00 00 00 00 00 00 00 00
    00000010 ...
    #END 00002035

本脚本按行解析，重新拼出二进制文件。串口日志里可能夹杂内核日志和
shell 回显，因此只认 "#HEXDUMP" ... "#END" 之间、且行首是 8 位十六进制
偏移的那些行。
"""
import argparse
import re
import sys

LINE_RE = re.compile(r"^([0-9A-Fa-f]{8})\s+((?:[0-9A-Fa-f]{2}\s+)*)\s*$")
END_RE = re.compile(r"^#END\s+([0-9A-Fa-f]+)\s*$")
START_RE = re.compile(r"^#HEXDUMP\s+(\S+)\s*$")


def extract(lines, want_name=None):
    data = {}
    order = []
    in_block = False
    cur_name = None
    for raw in lines:
        line = raw.rstrip("\r\n")
        m = START_RE.match(line)
        if m:
            in_block = True
            cur_name = m.group(1)
            if cur_name not in data:
                data[cur_name] = {}
                order.append(cur_name)
            continue
        if not in_block:
            continue
        m = END_RE.match(line)
        if m:
            in_block = False
            cur_name = None
            continue
        m = LINE_RE.match(line)
        if not m:
            continue
        off = int(m.group(1), 16)
        hexs = m.group(2).replace(" ", "")
        # 一行最多 16 字节；日志里可能被换行截断，按出现顺序拼接
        b = bytes.fromhex(hexs)
        data[cur_name][off] = b
    if not data:
        return None, None
    name = order[0]
    if want_name:
        for n in order:
            if want_name.lower() in n.lower():
                name = n
                break
    chunks = data[name]
    end = max(o + len(v) for o, v in chunks.items())
    buf = bytearray(end)
    for o, v in chunks.items():
        buf[o:o + len(v)] = v
    return bytes(buf), name


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log", help="QEMU serial log file")
    ap.add_argument("out", help="output binary file")
    ap.add_argument("--name", default=None,
                    help="pick a specific #HEXDUMP block (substring match)")
    args = ap.parse_args()

    with open(args.log, "r", encoding="utf-8", errors="replace") as f:
        lines = f.readlines()

    blob, name = extract(lines, args.name)
    if blob is None:
        raise SystemExit("no #HEXDUMP block found in %s" % args.log)

    with open(args.out, "wb") as f:
        f.write(blob)
    print("[OK] %s  <-  %s  (%d bytes)" % (args.out, name, len(blob)))
    if blob[:4] == b"\x7fELF":
        print("     ELF64 x86-64, entry=0x%x" %
              int.from_bytes(blob[24:32], "little"))
        print("     -> copy to Linux, chmod +x, then run it")


if __name__ == "__main__":
    main()
