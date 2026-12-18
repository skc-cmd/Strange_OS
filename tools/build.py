#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build.py - StrangeOS 微内核操作系统总构建脚本

架构（一句话）：
    BIOS 引导扇区 ┐
                  ├─> 同一份 PAYLOAD.BIN @0x100000 ─> 同一个微内核
    UEFI 加载器   ┘                                   ├─ ring0: pmm/vmm/sched/ipc/irq
                                                     └─ ring3: console/vfs/shell/idle + C:/D: 双 FAT32 卷上的 ELF64 程序

流程：
  1. 汇编 BIOS 16 位实模式引导扇区（.code16 -> .code32 -> .code64）
  2. 编译 PE32+ UEFI 加载器 BOOTX64.EFI
  3. 编译微内核 -> PE32+ -> pe2flat 转成可裸机执行的 flat binary
  4. 编译 ring3 系统服务与文件系统工具（PE32+ EFI）
  5. 生成 C: / D: 两个 34 MiB 标准 FAT32 卷（RAMDSK.IMG）+ 稀疏包，
     以及同样为标准 FAT32 的 34 MiB EFI 系统分区
  6. 打包 PAYLOAD.BIN（boot_info + kernel + boot modules）
  7. 生成 ISO9660 + El Torito 双启动镜像（BIOS no-emulation + EFI）
  8. 全面结构校验

产物： os.iso, build/BOOTX64.EFI, build/*.EFI, build/kernel.bin,
       build/PAYLOAD.BIN, build/efi.img, build/RAMDSK.IMG
"""
import os
import sys
import shutil
import struct
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SRC = os.path.join(ROOT, "src")
BUILD = os.path.join(ROOT, "build")
OBJ = os.path.join(BUILD, "obj")
sys.path.insert(0, HERE)

import fatimg
import pe2flat
import pe2elf
import mkpayload
import mkiso_dual
import mkfonts
import verify

CC = "x86_64-w64-mingw32-gcc"
AS = "as"
LD = "ld"
OBJCOPY = "objcopy"

CFLAGS = ["-ffreestanding", "-fno-builtin", "-fno-stack-protector",
          "-mno-stack-arg-probe", "-m64", "-Wall", "-Wno-unused", "-O2", "-c"]
INCS = ["-I", os.path.join(SRC, "include"),
        "-I", os.path.join(SRC, "kernel"),
        "-I", os.path.join(SRC, "user"),
        "-I", SRC]

KERNEL_C = ["util.c", "pmm.c", "vmm.c", "ipc.c", "sched.c",
            "proc.c", "irq.c", "syscall.c", "clock.c", "klog.c", "dev.c", "main.c"]
KERNEL_S = ["start.S"]
USER_PROGRAMS = ["console", "vfs", "shell", "idle", "sysinfo", "netd",
                 "texte", "stpp", "get"]
# 额外编译单元：console 需要 DEFLATE 解压器加载压缩字库；
# 网络服务由驱动 / 协议栈 / 服务主循环三个单元组成。
USER_EXTRA_SOURCES = {
    "console": ["inflate.c"],
    "netd": ["netdrv.c", "netstack.c"],
}

# BIOS 链现在用"32 KiB 弹跳缓冲 + 保护模式搬运"分段读取 PAYLOAD，
# 不再受实模式 0x10000..0x9F000（572 KiB）限制。真正的上限是
# payload 不能碰到 0x300000（长模式入口栈）以及后续的 PMM 堆：
# 保守取 1.9 MiB，已含余量。
BIOS_STAGE_LIMIT = 1900 * 1024


def run(cmd):
    print(">>> " + " ".join(cmd))
    r = subprocess.run(cmd, capture_output=True)
    if r.stdout:
        sys.stdout.buffer.write(r.stdout)
        sys.stdout.buffer.flush()
    if r.stderr:
        sys.stderr.buffer.write(r.stderr)
        sys.stderr.buffer.flush()
    if r.returncode != 0:
        raise SystemExit("command failed (exit %d): %s" % (r.returncode, " ".join(cmd)))
    return r


def c(src, obj, extra=None):
    run([CC] + CFLAGS + INCS + (extra or []) + ["-o", obj, src])
    return obj


def asm(src, obj):
    run([AS, "--64", "-o", obj, src])
    return obj


def link_efi(objs, out, entry, image_base):
    run([CC, "-nostdlib", "-nodefaultlibs", "-m64",
         "-Wl,--subsystem,10", "-Wl,-e," + entry,
         "-Wl,--image-base," + image_base, "-o", out] + objs)
    return out



# ------------------------------------------------------------
# Win32 兼容层：msvcrt.dll / kernel32.dll
#
# 用 MinGW 编成真正的 PE32+ 动态库，放进 C:/WINDOWS/SYSTEM32。
# Windows 格式的 exe 从导入表里找到这两个 DLL，内核把导出函数
# 填进它的 IAT，程序就能像在 Windows 上一样跑起来。
# ------------------------------------------------------------
WIN_DLLS = [("msvcrt",  "0x180000000"),
            ("kernel32", "0x181000000")]


def build_win_dlls():
    print("\n== 4b) Win32 兼容层动态库 ==")
    out = {}
    wsys = asm(os.path.join(SRC, "win", "winsys.S"),
                os.path.join(OBJ, "win_winsys.o"))
    for name, base in WIN_DLLS:
        src = os.path.join(SRC, "win", name + ".c")
        obj = c(src, os.path.join(OBJ, "win_" + name + ".o"),
                extra=["-I", os.path.join(SRC, "win")])
        out_path = os.path.join(BUILD, name + ".DLL")
        run([CC, "-shared", "-nostdlib", "-nodefaultlibs", "-m64",
             "-Wl,--entry,DllMain",
             "-Wl,--image-base," + base,
             "-Wl,--export-all-symbols",
             "-Wl,--kill-at",
             "-o", out_path, obj, wsys])
        out[name.upper() + ".DLL"] = out_path
        print("[OK] %-12s %6d bytes (PE32+ DLL, ImageBase=%s)" %
              (name.upper() + ".DLL", os.path.getsize(out_path), base))
    return out


def build_crash_test():
    """生成一个最小 ELF64，入口就是 ud2 —— 用来真实验证崩溃转储。"""
    img = bytearray(0x1000 + 16)
    img[0:16] = b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 8
    struct.pack_into("<HHIQQQIHHHHHH", img, 16,
                     2, 62, 1,              # ET_EXEC / x86-64 / version
                     0x401000, 64, 0,       # entry / phoff / shoff
                     0, 64, 56, 1, 0, 0, 0)
    struct.pack_into("<IIQQQQQQ", img, 64,
                     1, 5,                  # PT_LOAD, R|X
                     0x1000, 0x401000, 0x401000,
                     16, 16, 0x1000)
    img[0x1000:0x1002] = b"\x0f\x0b"     # ud2 -> #UD
    out_path = os.path.join(BUILD, "BOOM.ELF")
    with open(out_path, "wb") as f:
        f.write(img)
    print("[OK] %-12s %6d bytes (ELF64 ud2 crash test)" %
          ("BOOM.ELF", len(img)))
    return out_path


def build_wow64_dlls():
    """32 位 SysWOW64 版 kernel32.dll / msvcrt.dll（真 PE32 动态库）。

    本机 MinGW 只有 64 位 CRT 库，但 gcc -m32 -c 能生成 COFF 对象，
    再用 ld -m i386pe --shared + .def 别名即可得到导出标准 Windows
    API 名的 PE32 DLL。地址必须落在 4 GiB 以下的用户窗口内。
    """
    out_dir = os.path.join(BUILD, "syswow64")
    os.makedirs(out_dir, exist_ok=True)
    result = {}
    for dllname, srcname, defname, base in (
            ("KERNEL32.DLL", "k32.c", "k32.def", "0x440000"),
            ("MSVCRT.DLL", "mcrt32.c", "mcrt32.def", "0x460000")):
        obj = os.path.join(OBJ, "wow_" + srcname.replace(".", "_") + ".o")
        out = os.path.join(out_dir, dllname)
        run([CC, "-m32", "-O1", "-ffreestanding", "-fno-builtin",
             "-fno-stack-protector", "-mno-stack-arg-probe", "-fno-pic",
             "-c", "-o", obj, os.path.join(SRC, "win", srcname)])
        run([LD, "-m", "i386pe", "--shared", "--image-base", base,
             "-e", "_DllMain", "--kill-at", "-o", out, obj,
             os.path.join(SRC, "win", defname)])
        result[dllname] = out
        print("[OK] %-12s %6d bytes (32-bit SysWOW64 DLL @%s)" %
              (dllname, os.path.getsize(out), base))
    return result


def build_wow64_crttest(wow64):
    """用 32 位 C 源码编一个带标准导入表的 PE32 程序，验证 WOW64 CRT 闭环。"""
    src = os.path.join(SRC, "win", "crttest.c")
    obj = os.path.join(OBJ, "wow_crttest.o")
    out = os.path.join(BUILD, "CRTTEST.EXE")
    run([CC, "-m32", "-O1", "-ffreestanding", "-fno-builtin",
         "-fno-stack-protector", "-mno-stack-arg-probe", "-fno-pic",
         "-c", "-o", obj, src])
    run([LD, "-m", "i386pe", "--image-base", "0x400000",
         "-e", "_crtmain", "-o", out, obj,
         wow64["KERNEL32.DLL"], wow64["MSVCRT.DLL"]])
    print("[OK] %-12s %6d bytes (32-bit C program importing KERNEL32/MSVCRT)" %
          ("CRTTEST.EXE", os.path.getsize(out)))
    return out


def build_win32_dll():
    """32 位 PE32 动态库（W32.DLL），ImageBase 固定在 2 MiB 用户窗口内。"""
    src = os.path.join(SRC, "win", "w32.S")
    deff = os.path.join(SRC, "win", "w32.def")
    obj = os.path.join(OBJ, "win_w32.o")
    out = os.path.join(BUILD, "W32.DLL")
    run([AS, "--32", "-o", obj, src])
    run([LD, "-m", "i386pe", "--shared", "--image-base", "0x420000",
         "-e", "DllMain", "--kill-at", "-o", out, obj, deff])
    print("[OK] %-12s %6d bytes (32-bit PE32 DLL)" %
          ("W32.DLL", os.path.getsize(out)))
    return out


def build_win32_dll_sample(dll):
    """带导入表的 32 位 exe，验证 DLL 装载与 4 字节 IAT。"""
    src = os.path.join(SRC, "win", "hello32dll.S")
    obj = os.path.join(OBJ, "win_hello32dll.o")
    out = os.path.join(BUILD, "DLLTEST.EXE")
    run([AS, "--32", "-o", obj, src])
    run([LD, "-m", "i386pe", "--image-base", "0x400000",
         "-e", "_start", "-o", out, obj, dll])
    print("[OK] %-12s %6d bytes (32-bit PE32 exe with imports)" %
          ("DLLTEST.EXE", os.path.getsize(out)))
    return out


def build_win32_sample():
    """编一个真正的 32 位 Windows exe（PE32），验证 WOW64 兼容模式。"""
    src = os.path.join(SRC, "win", "hello32.S")
    obj = os.path.join(OBJ, "win_hello32.o")
    out_path = os.path.join(BUILD, "HELLO32.EXE")
    run([AS, "--32", "-o", obj, src])
    run([LD, "-m", "i386pe", "--image-base", "0x400000",
         "-e", "_start", "-o", out_path, obj])
    print("[OK] %-12s %6d bytes (Windows PE32 exe, compat mode)" %
          ("HELLO32.EXE", os.path.getsize(out_path)))
    return out_path


def build_reg_test():
    """64 位 Windows 程序，通过 kernel32.dll 的 Reg* API 读注册表。"""
    src = os.path.join(SRC, "win", "regtest.c")
    obj = os.path.join(OBJ, "win_regtest.o")
    out_path = os.path.join(BUILD, "REGTEST.EXE")
    run([CC, "-O1", "-c", "-o", obj, src])
    run([LD, "-m", "i386pep", "--image-base", "0x400000",
         "-e", "main", "-o", out_path, obj,
         os.path.join(BUILD, "kernel32.DLL"),
         os.path.join(BUILD, "msvcrt.DLL")])
    print("[OK] %-12s %6d bytes (Windows exe using Reg* API)" %
          ("REGTEST.EXE", os.path.getsize(out_path)))
    return out_path


def build_win_sample():
    """编一个真正的 Windows exe（PE32+），放进系统盘验证兼容层。"""
    src = os.path.join(SRC, "win", "hello.c")
    out_path = os.path.join(BUILD, "HELLO.EXE")
    run([CC, "-O1", "-o", out_path, src])
    print("[OK] %-12s %6d bytes (Windows PE32+ exe)" %
          ("HELLO.EXE", os.path.getsize(out_path)))
    return out_path


def makedirs():
    for d in [BUILD, OBJ, os.path.join(OBJ, "kernel"),
              os.path.join(OBJ, "loader"), os.path.join(OBJ, "user"),
              os.path.join(OBJ, "boot")]:
        os.makedirs(d, exist_ok=True)


def build_bios_boot():
    print("\n== 1) BIOS 实模式引导扇区 ==")
    o = asm(os.path.join(SRC, "boot", "biosboot.S"),
            os.path.join(OBJ, "boot", "biosboot.o"))
    b = os.path.join(BUILD, "biosboot.bin")
    run([OBJCOPY, "-O", "binary", o, b])
    with open(b, "rb") as f:
        d = f.read()
    assert len(d) == 2048, "BIOS 引导扇区必须是 2048 字节，实际 %d" % len(d)
    assert d[0x7FE:0x800] == b"\x55\xAA", "引导扇区缺少 55 AA"
    assert d.find(b"\x66\xEA") >= 0, "缺少 32 位 far jump"
    assert d.count(b"\x0F\x32") >= 1 and d.count(b"\x0F\x30") >= 1, \
        "缺少 EFER MSR 设置（长模式）"
    print("[OK] 2048 字节：A20 / INT13 EDD / 保护模式 / 4GiB 页表 / EFER.LME / 64 位跳转")
    return b


def build_efi_loader():
    print("\n== 2) UEFI 加载器 BOOTX64.EFI ==")
    o = c(os.path.join(SRC, "loader", "efiload.c"),
          os.path.join(OBJ, "loader", "efiload.o"))
    out = os.path.join(BUILD, "BOOTX64.EFI")
    # 加载器必须避开 0x100000：那是 PAYLOAD/内核的固定目标地址。
    # 若两者重叠，ExitBootServices 后搬运 PAYLOAD 会覆盖正在执行的
    # efi_main 代码（实机表现为复制循环里 #PF）。
    # 放 0x300000：PAYLOAD 上限从 1 MiB 放宽到 2 MiB（内核曾涨到
    # 0x102000 把 0x200000 的加载器盖掉，固件直接 #PF）。
    link_efi([o], out, "efi_main", "0x300000")
    return out


def build_kernel():
    print("\n== 3) 微内核（ring0） ==")
    objs = []
    for f in KERNEL_C:
        objs.append(c(os.path.join(SRC, "kernel", f),
                      os.path.join(OBJ, "kernel", f[:-2] + ".o")))
    for f in KERNEL_S:
        objs.append(asm(os.path.join(SRC, "kernel", f),
                        os.path.join(OBJ, "kernel", f[:-2] + ".o")))
    pe = os.path.join(BUILD, "kernel.pe")
    link_efi(objs, pe, "_start", "0x100000")

    flat = os.path.join(BUILD, "kernel.bin")
    info = pe2flat.pe_to_flat(pe, flat)
    entry = mkpayload.PAYLOAD_PHYS_BASE + mkpayload.PAYLOAD_HDR_SIZE \
        + info["entry_offset"]
    assert info["image_base"] == 0x100000
    print("[OK] kernel.bin %d 字节, load_addr=0x%x, entry=0x%x" %
          (info["size"], info["load_addr"], entry))
    return flat, entry


# 所有 ring3 程序都转成 ELF64：引导链上的服务从 PAYLOAD 里直接装载，
# 用户程序从 FAT 卷读出后 RUN，两条路都走同一套 ELF 装载器。
# .EFI/PE32+ 只保留给 UEFI 固件用的 BOOTX64.EFI 加载器本身。
ELF_USER_PROGRAMS = {"console", "vfs", "shell", "idle", "netd",
                     "sysinfo", "texte", "stpp", "get"}

# mbedTLS 2.28.3（用户库目录），编译为 freestanding 静态对象，
# 链接进 GET.ELF（HTTPS 下载器）
MBEDTLS_DIR = r"D:\项目\库\mbedtls-2.28.3"
MBEDTLS_SRCS = [
    "aes.c", "asn1parse.c", "asn1write.c", "base64.c", "bignum.c",
    "cipher.c", "cipher_wrap.c", "constant_time.c", "ctr_drbg.c",
    "ecdh.c", "ecdsa.c", "ecp.c", "ecp_curves.c", "entropy.c",
    "entropy_poll.c", "gcm.c", "md.c", "md5.c", "oid.c", "pem.c",
    "pk.c", "pk_wrap.c", "pkparse.c", "platform.c", "platform_util.c",
    "rsa.c", "rsa_internal.c", "sha1.c", "sha256.c",
    "ssl_cache.c", "ssl_ciphersuites.c", "ssl_cli.c", "ssl_cookie.c",
    "ssl_msg.c", "ssl_ticket.c", "ssl_tls.c", "x509.c", "x509_crt.c",
]


def build_mbedtls():
    objs = []
    odir = os.path.join(OBJ, "mbedtls")
    os.makedirs(odir, exist_ok=True)
    inc = ["-I", os.path.join(MBEDTLS_DIR, "include"),
           "-I", os.path.join(MBEDTLS_DIR, "library"),
           "-I", os.path.join(SRC, "user")]
    cfg = ["-DMBEDTLS_CONFIG_FILE=\"mbedtls_os.h\"",
           "-include", "limits.h", "-include", "stdint.h"]
    for s in MBEDTLS_SRCS:
        obj = os.path.join(odir, s[:-2] + ".o")
        run([CC] + CFLAGS + inc + cfg + ["-o", obj,
             os.path.join(MBEDTLS_DIR, "library", s)])
        objs.append(obj)
    return objs


def build_user():
    print("\n== 4) 用户态服务与程序（ring3） ==")
    common = os.path.join(SRC, "user", "ulib.c")
    ulib_o = c(common, os.path.join(OBJ, "user", "ulib.o"))
    mbedtls_objs = build_mbedtls() if "get" in USER_PROGRAMS else []
    out = {}
    for name in USER_PROGRAMS:
        src = os.path.join(SRC, "user", name + ".c")
        extra_inc = []
        if name == "get":
            extra_inc = ["-I", os.path.join(MBEDTLS_DIR, "include"),
                         "-I", os.path.join(MBEDTLS_DIR, "library"),
                         "-DMBEDTLS_CONFIG_FILE=\"mbedtls_os.h\""]
        objs = [ulib_o, c(src, os.path.join(OBJ, "user", name + ".o"),
                          extra=extra_inc)]
        # 网络服务 / console 的额外编译单元
        for extra in USER_EXTRA_SOURCES.get(name, []):
            esrc = os.path.join(SRC, "user", extra)
            eobj = os.path.join(OBJ, "user", extra.replace(".c", ".o"))
            objs.append(c(esrc, eobj))
        if name == "get":
            objs.append(c(os.path.join(SRC, "user", "umalloc.c"),
                          os.path.join(OBJ, "user", "umalloc.o")))
            objs.append(c(os.path.join(SRC, "user", "mbedtls_os.c"),
                          os.path.join(OBJ, "user", "mbedtls_os.o")))
            objs += mbedtls_objs
        efi_name = {"console": "CONSOLE.ELF", "vfs": "VFS.ELF",
                    "shell": "SHELL.ELF", "idle": "IDLE.ELF",
                    "sysinfo": "SYSINFO.ELF", "netd": "NETD.ELF",
                    "texte": "TEXTE.ELF", "stpp": "STPP.ELF",
                    "get": "GET.ELF"}[name]
        path = os.path.join(BUILD, efi_name)
        link_efi(objs, path, "_start", "0x400000")
        out[efi_name] = path
        if name in ELF_USER_PROGRAMS:
            elf_name = efi_name[:-4] + ".ELF"
            elf_path = os.path.join(BUILD, elf_name)
            info = pe2elf.pe_to_elf(path, elf_path)
            out[elf_name] = elf_path
            print("[OK] %-12s %6d bytes (ELF64 x86-64, entry=0x%x)" %
                  (elf_name, info["size"], info["entry"]))
        else:
            print("[OK] %-12s %6d bytes (PE32+ EFI_APPLICATION, ImageBase=0x400000)" %
                  (efi_name, os.path.getsize(path)))
    return out


VOLUME_KB = 34816          # 34 MiB/卷 -> 68528 簇，满足 FAT32 的 65525 簇下限
SPARSE_MAGIC = 0x53505253  # "SPRS"，与 osdefs.h 一致

# D:\SRC 下的示例程序：用 STPP 直接编译，产物是 Linux/Strange OS 通用的 ELF64
SAMPLE_CPP = (
    b'void println(char* s);\r\n'
    b'\r\n'
    b'int main(void) {\r\n'
    b'    println("Hello from st++ !");\r\n'
    b'    println("STPP HELLO.CPP   -> HELLO");\r\n'
    b'    return 0;\r\n'
    b'}\r\n'
)

SAMPLE_FIB = (
    b'void print(char* s);\r\n'
    b'void putint(int v);\r\n'
    b'void println(char* s);\r\n'
    b'\r\n'
    b'int fib(int n) {\r\n'
    b'    if (n < 2) return n;\r\n'
    b'    return fib(n - 1) + fib(n - 2);\r\n'
    b'}\r\n'
    b'\r\n'
    b'int main(void) {\r\n'
    b'    int i;\r\n'
    b'    println("fib(1..12):");\r\n'
    b'    for (i = 1; i <= 12; i = i + 1) {\r\n'
    b'        putint(fib(i));\r\n'
    b'        print(" ");\r\n'
    b'    }\r\n'
    b'    println("");\r\n'
    b'    return 0;\r\n'
    b'}\r\n'
)


def patch_volume_bpb(path, label, serial):
    """写扩展 BPB 的卷标与序列号。

    FAT12/16：+38 boot sig / +39 序列号 / +43 卷标。
    FAT32    ：+66 boot sig / +67 序列号 / +71 卷标，并同步扇区 6 的备份。
    """
    d = bytearray(open(path, "rb").read())
    if struct.unpack_from("<H", d, 22)[0] == 0:      # FATSz16 == 0 -> FAT32
        d[66] = 0x29
        struct.pack_into("<I", d, 67, serial)
        d[71:82] = label.encode("ascii").ljust(11)[:11]
        d[6 * 512:7 * 512] = d[0:512]               # 备份引导扇区
    else:
        d[38] = 0x29
        struct.pack_into("<I", d, 39, serial)
        d[43:54] = label.encode("ascii").ljust(11)[:11]
    with open(path, "wb") as f:
        f.write(bytes(d))


def make_sparse(image, out_path):
    """把完整卷组镜像压成「非零扇区」流，供内核开机展开。

    格式：struct sparse_hdr(24B) + count * (u32 lba + 512B 扇区数据)。
    未分配簇、空闲 FAT 项、目录尾部全是 0，展开时统一清零即可。
    """
    zero = b"\x00" * 512
    out = bytearray(struct.pack("<IIQII", SPARSE_MAGIC, 512,
                                len(image), 0, 0))
    nz = 0
    for lba in range(len(image) // 512):
        s = image[lba * 512:(lba + 1) * 512]
        if s != zero:
            out += struct.pack("<I", lba) + s
            nz += 1
    struct.pack_into("<I", out, 16, nz)
    with open(out_path, "wb") as f:
        f.write(bytes(out))
    return nz, len(out)


def build_ramdisk(user_efis, win_dlls=None, win_exe=None, win32_exe=None,
                  boom_elf=None, w32_dll=None, dlltest_exe=None,
                  regtest_exe=None, wow64=None, crttest_exe=None):
    print("\n== 5) C: / D: 双 FAT32 卷（各 34 MiB，标准簇数） ==")
    # 字体点阵字库（C:\FONTS）：
    #   ASCII.ALL      7 套 8x16 ASCII 点阵合并 DEFLATE（FONT 命令运行时切换）
    #   HANZI.FNZ      DEFLATE 压缩的 16x16 汉字点阵
    #   UNICODE.FNT    UTF-8 码点 -> GB2312 索引映射表
    # 只打包这三个文件；未压缩的 ASCII<n>.FNT / HANZI.FNT 与 .sig 都不进镜像，
    # 否则 PAYLOAD.BIN 会超出 BIOS 实模式暂存区。
    print("   -- 字体点阵字库（Pillow/FreeType + DEFLATE 压缩） --")
    mkfonts.main()
    font_files = []
    fontdir = os.path.join(BUILD, "fonts")
    for fn in ("ASCII.ALL", "HANZI.FNZ", "UNICODE.FNT"):
        p = os.path.join(fontdir, fn)
        if not os.path.exists(p):
            raise SystemExit("compressed font missing: " + p)
        font_files.append(("FONTS\\" + fn, open(p, "rb").read()))
    readme = (
        "Strange OS\r\n"
        "==========\r\n"
        "Boot: BIOS (real mode -> long mode) OR UEFI (EFI loader).\r\n"
        "Kernel: microkernel. Only pmm / vmm / scheduler / IPC / IRQ.\r\n"
        "Drivers, FAT filesystem and CMD-like shell are ring3 servers.\r\n"
        "PID 0 is the System Idle Process; PS shows per-process CPU time.\r\n"
        "Volumes: C: system, D: data. Both are FAT32.\r\n"
        "Paths accept '\\' and '/', e.g. dir C:/WINDOWS or dir C:\\WINDOWS.\r\n"
        "Type D: to switch drive; cd /D D:\\DATA switches both.\r\n"
        "\r\n"
        "Commands: dir cd type cls echo ver vol run texte stpp mem cpu fps ps\r\n"
        "  clip font chcp login logout whoami userlist date time ntp\r\n"
        "  ln readlink rm lock locks fsck devlist devinfo devreg devev devirq pci\r\n"
        "  res / setres <W>x<H>  Show or change the screen resolution\r\n"
        "  lang [zh|en]        Interface language, follows the logged-in user\r\n"
        "login [user pass]  Log in; each user gets a private home directory\r\n"
        "  under C:\\USERS and may only write inside it.\r\n"
        "  Accounts live in C:\\USERS\\ACCOUNTS.TXT; useradd/userdel edit it.\r\n"
        "date / time        System clock; ntp syncs it from time.baidu.com\r\n"
        "  at boot (C:\\ETC\\NTPSRV.TXT lists the servers; ntp /set host).\r\n"
        "Scripts: sh C:/SCRIPTS/DEMO.SH [args] runs a .SH batch file.\r\n"
        "  log shows the kernel ring log; crash shows the last exception.\r\n"
        "  reg lists/queries the application registry (REGISTRY.DAT).\r\n"
        "  crash /save writes C:/SYSTEM/CRASH.DMP.\r\n"
        "  set/if exist/goto/for/echo/rem, %vars% and %1..%9 work.\r\n"
        "FS: ln [-s] <target> <link> makes hard / symbolic links;\r\n"
        "  readlink / rm / lock / locks / fsck inspect and check the volume.\r\n"
        "Display: the CMD shell runs directly on the framebuffer. Boot loaders\r\n"
        "  auto-scan every VBE / GOP mode and pick the largest 32bpp widescreen\r\n"
        "  linear framebuffer; both BIOS and UEFI chains fill the whole screen.\r\n"
        "  res shows the current size; setres <W>x<H> changes it at runtime\r\n"
        "  through the Bochs/QEMU VBE registers (no reboot needed).\r\n"
        "Devices: devlist [/events|/irqs], devinfo <name>, devreg, devev,\r\n"
        "  devirq <line> <endpoint> <name> [on|off] binds an IRQ to a driver.\r\n"
        "  The device table lives in the kernel; hotplug/IRQ events are logged.\r\n"
        "  IRQ1/12/11 (keyboard/mouse/eth0) are counted on every real interrupt.\r\n"
        "  pci scans the real PCI bus: B:D.F, vendor:device, class, IRQ, BAR0.\r\n"
        "  The ethernet controller's real IRQ/BAR are applied to eth0 at boot.\r\n"
        "Shell features: > file redirects output, | pipes one command into\r\n"
        "  the next, & runs in the background (jobs lists them).\r\n"
        "shutdown / halt / reboot   Power off or restart the machine.\r\n"
        "Win32 compatibility layer: Windows PE32+ (64-bit) executables run\r\n"
        "  natively. kernel32.dll and msvcrt.dll are provided, so real\r\n"
        "  Windows programs work: run C:\\WINDOWS\\SYSTEM32\\HELLO.EXE\r\n"
        "  32-bit PE32 programs run in WOW64 compat mode (IA-32e compatibility).\r\n"
        "  C:/WINDOWS/SYSWOW64 holds 32-bit kernel32.dll + msvcrt.dll, so real\r\n"
        "  32-bit C programs using printf/puts/malloc/WriteFile work:\r\n"
        "  Try: run C:/WINDOWS/SYSWOW64/CRTTEST.EXE\r\n"
        "  Also: run C:\\WINDOWS\\SYSTEM32\\DLLTEST.EXE  /  REGTEST.EXE\r\n"
        "  Application registry: reg [get|set|del], kernel32 Reg* API works.\r\n"
        "texte [file]  vim-style full screen editor (i insert, ESC normal,\r\n"
        "  :w :q :wq, hjkl, dd yy p, /search). Saves to the FAT volume.\r\n"
        "stpp file.cpp    st++ C++ compiler (x86-64 C++ subset).\r\n"
        "  Default output is a Linux-compatible ELF64 static executable:\r\n"
        "  copy it to Linux and run it directly, or run it here.\r\n"
        "  --efi emits a PE32+ EFI application instead (Strange OS only).\r\n"
        "  Try: stpp D:\\SRC\\HELLO.CPP  then  run D:\\SRC\\HELLO\r\n"
        "dump file        Print a file as hex so the host can rebuild it:\r\n"
        "  dump D:\\SRC\\HELLO  ->  python tools/hex2elf.py <serial.log> out.elf\r\n"
        "  ipconfig ping ping6 arp route netstat nslookup socket connect\r\n"
        "  send recv close httpget\r\n"
        "Text encoding: UTF-8 (code page 65001) is the system default.\r\n"
        "  chcp shows the active code page; chcp 936 switches to GBK legacy.\r\n"
        "font: switch console font. font lists available fonts; font <name> selects.\r\n"
        "Fonts live in C:\\FONTS: ASCII.ALL (7 fonts, DEFLATE),\r\n"
        "  HANZI.FNZ (DEFLATE), UNICODE.FNT (UTF-8 -> GB2312 index).\r\n"
        "Network: ring3 e1000 driver + IPv4/IPv6, ARP/NDP, ICMP/ICMPv6,\r\n"
        "  TCP, UDP, DHCP, DNS, sockets. netd.elf owns EP_NET.\r\n"
        "Clipboard: Ctrl+C copy, Ctrl+V paste, Ctrl+X cut, Ctrl+A copy screen.\r\n"
        "CMD caret: Left/Right Home/End Up/Down(history) Insert(overtype).\r\n"
        "Mouse: click sets caret, drag selects+copies; right-click opens a menu\r\n"
        "  with Copy / Paste / Cut. Wheel scrolls back through output history,\r\n"
        "  middle-click pages through it. Typing or new output returns to live.\r\n"
        "Two cursors: blinking CMD text caret + software mouse pointer.\r\n"
        "Display: VESA (BIOS) or GOP (UEFI) framebuffer + 8x16 fonts.\r\n"
        "Example:  RUN D:\\TOOLS\\SYSINFO.ELF\r\n"
    ).encode("ascii")
    with open(user_efis["SYSINFO.ELF"], "rb") as f:
        sysinfo = f.read()
    with open(user_efis["TEXTE.ELF"], "rb") as f:
        texte = f.read()
    with open(user_efis["STPP.ELF"], "rb") as f:
        stpp = f.read()
    with open(user_efis["GET.ELF"], "rb") as f:
        get_img = f.read()

    kernel32_dll = b""
    hello_exe = b""
    if win_exe:
        with open(win_exe, "rb") as f:
            hello_exe = f.read()
    wow_k32_img = b""
    wow_mcrt_img = b""
    crttest_img = b""
    if wow64:
        with open(wow64["KERNEL32.DLL"], "rb") as f:
            wow_k32_img = f.read()
        with open(wow64["MSVCRT.DLL"], "rb") as f:
            wow_mcrt_img = f.read()
    if crttest_exe:
        with open(crttest_exe, "rb") as f:
            crttest_img = f.read()
    regtest_img = b""
    if regtest_exe:
        with open(regtest_exe, "rb") as f:
            regtest_img = f.read()
    w32_img = b""
    if w32_dll:
        with open(w32_dll, "rb") as f:
            w32_img = f.read()
    dlltest_img = b""
    if dlltest_exe:
        with open(dlltest_exe, "rb") as f:
            dlltest_img = f.read()
    boom_img = b""
    if boom_elf:
        with open(boom_elf, "rb") as f:
            boom_img = f.read()
    hello32_exe = b""
    if win32_exe:
        with open(win32_exe, "rb") as f:
            hello32_exe = f.read()
    msvcrt_dll = b""
    if win_dlls:
        with open(win_dlls["KERNEL32.DLL"], "rb") as f:
            kernel32_dll = f.read()
        with open(win_dlls["MSVCRT.DLL"], "rb") as f:
            msvcrt_dll = f.read()

    c_files = [
        ("README.TXT", readme),
        ("AUTOEXEC.BAT", b"@ECHO OFF\r\nECHO Strange OS\r\n"),
        ("CONFIG.SYS", b"device=console.elf\r\ndevice=vfs.elf\r\nshell=shell.elf\r\n"),
        ("WINDOWS\\WIN.INI", b"[windows]\r\nshell=shell.elf\r\nfilesystem=fat\r\n"),
        ("SYSTEM\\README.TXT", b"Crash dumps are saved here.\r\n"),
        ("SYSTEM\\REGISTRY.DAT",
         b"# Strange OS application registry: key|name|value\r\n"
         b"HKLM\\SOFTWARE\\StrangeOS|ProductName|Strange OS\r\n"
         b"HKLM\\SOFTWARE\\StrangeOS|Version|1.0\r\n"
         b"HKLM\\SOFTWARE\\StrangeOS|Build|20261126\r\n"
         b"HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion|ProductName|Strange OS\r\n"
         b"HKCU\\Software\\StrangeOS|Shell|SHELL.ELF\r\n"),
        ("WINDOWS\\SYSTEM32\\KERNEL32.DLL", kernel32_dll),
        ("WINDOWS\\SYSTEM32\\MSVCRT.DLL", msvcrt_dll),
        ("WINDOWS\\SYSTEM32\\HELLO.EXE", hello_exe),
        ("WINDOWS\\SYSTEM32\\HELLO32.EXE", hello32_exe),
        ("WINDOWS\\SYSTEM32\\W32.DLL", w32_img),
        ("WINDOWS\\SYSTEM32\\DLLTEST.EXE", dlltest_img),
        ("WINDOWS\\SYSTEM32\\REGTEST.EXE", regtest_img),
        ("WINDOWS\\SYSWOW64\\KERNEL32.DLL", wow_k32_img),
        ("WINDOWS\\SYSWOW64\\MSVCRT.DLL", wow_mcrt_img),
        ("WINDOWS\\SYSWOW64\\CRTTEST.EXE", crttest_img),
        ("TOOLS\\BOOM.ELF", boom_img),
        ("SCRIPTS\\DEMO.SH",
         b"rem DEMO.SH - Strange OS batch script\r\n"
         b"echo --- script start ---\r\n"
         b"set greeting=hello from a batch file\r\n"
         b"echo %greeting%\r\n"
         b"echo arg1=%1 arg2=%2\r\n"
         b"if exist C:/WINDOWS/SYSTEM32/HELLO.EXE echo found the 64-bit exe\r\n"
         b"if not exist C:/NOPE.TXT echo C:/NOPE.TXT is absent\r\n"
         b"goto after\r\n"
         b"echo this line must be skipped\r\n"
         b":after\r\n"
         b"for %i in (one two three) do echo item=%i\r\n"
         b"echo --- script done ---\r\n"),
        ("SCRIPTS\\FSDEMO.SH",
         b"rem FSDEMO.SH - links, locks, fsck and the device table\r\n"
         b"echo --- symbolic link ---\r\n"
         b"ln -s C:/BOOTLOG.TXT C:/TOOLS/BOOT.LNK\r\n"
         b"readlink C:/TOOLS/BOOT.LNK\r\n"
         b"type C:/TOOLS/BOOT.LNK\r\n"
         b"echo --- hard link ---\r\n"
         b"ln C:/BOOTLOG.TXT C:/TOOLS/BOOT2.TXT\r\n"
         b"type C:/TOOLS/BOOT2.TXT\r\n"
         b"echo --- file lock ---\r\n"
         b"lock D:/SRC/HELLO.CPP exclusive\r\n"
         b"locks\r\n"
         b"lock D:/SRC/HELLO.CPP off\r\n"
         b"echo --- fsck ---\r\n"
         b"fsck\r\n"
         b"echo --- devices ---\r\n"
         b"devlist\r\n"
         b"devinfo eth0\r\n"
         b"echo --- pci bus ---\r\n"
         b"pci\r\n"),
        ("SCRIPTS\\WOWDEMO.SH",
         b"rem WOWDEMO.SH - WOW64, SysWOW64 CRT and IRQ routing\r\n"
         b"echo --- 32-bit C program with kernel32 + msvcrt ---\r\n"
         b"run C:/WINDOWS/SYSWOW64/CRTTEST.EXE\r\n"
         b"echo --- 32-bit DLL (4-byte IAT) ---\r\n"
         b"run C:/WINDOWS/SYSTEM32/DLLTEST.EXE\r\n"
         b"echo --- 64-bit Windows program ---\r\n"
         b"run C:/WINDOWS/SYSTEM32/HELLO.EXE\r\n"
         b"echo --- IRQ routing table ---\r\n"
         b"devlist /irqs\r\n"
         b"echo --- device events ---\r\n"
         b"devlist /events\r\n"),
        ("WINDOWS\\SYSTEM32\\NOTEPAD.EXE", b"MZ" + b"\x00" * 30),
        ("WINDOWS\\SYSTEM32\\SYSINFO.ELF", sysinfo),
        ("WINDOWS\\SYSTEM32\\TEXTE.ELF", texte),
        ("WINDOWS\\SYSTEM32\\STPP.ELF", stpp),
        ("TOOLS\\GET.ELF", get_img),
        ("USERS\\PUBLIC\\NOTES.TXT", b"Microkernel: IPC is the only way to talk.\r\n"),
        # C: 是系统盘：这些根目录文件让 DIR 的清单明显超过一条 IPC 消息，
        # 用于实机验证 READDIR 的游标分页不会截断长输出。
        ("IO.SYS", b"StrangeOS I/O subsystem stub\r\n"),
        ("MSDOS.SYS", b"StrangeOS compatibility stub\r\n"),
        ("BOOT.INI", b"[boot loader]\r\ndefault=strangeos\r\n"),
        ("NTLDR", b"MZ" + b"\x00" * 62 + b"STRANGEOS LOADER"),
        ("COMMAND.COM", b"MZ" + b"\x00" * 62 + b"SHELL=SHELL.ELF"),
        ("HIMEM.SYS", b"DEVICE=HIMEM.SYS\r\n"),
        ("SMARTDRV.EXE", b"MZ" + b"\x00" * 30),
        ("EDIT.COM", b"MZ" + b"\x00" * 30),
        ("SYSTEM.INI", b"[386Enh]\r\nVirtualHDIRQ=off\r\n"),
        ("PROTOCOL.INI", b"[network]\r\nDriver=none\r\n"),
        ("PAGEFILE.SYS", b"\x00" * 64),
        ("BOOTLOG.TXT", b"BOOT: OK\r\nKERNEL: OK\r\nSHELL: OK\r\n"),
        ("TEMP\\README.TXT",
         b"scratch area: shell pipes and output redirection write here.\r\n"),
        ("USERS\\ACCOUNTS.TXT",
         b"# Strange OS accounts: name:password:uid:home\r\n"
         b"admin:admin:0:C:\\USERS\\ADMIN\r\n"
         b"guest:guest:1000:C:\\USERS\\GUEST\r\n"),
        ("USERS\\ADMIN\\README.TXT",
         b"You are logged in as admin (uid 0).\r\n"
         b"Administrators may write anywhere on C: and D:.\r\n"),
        ("USERS\\GUEST\\README.TXT",
         b"You are logged in as guest (uid 1000).\r\n"
         b"Guests may only write inside C:\\USERS\\GUEST.\r\n"),
        ("ETC\\NTPSRV.TXT",
         b"# NTP servers, one per line; the first that answers wins.\r\n"
         b"time.baidu.com\r\n"
         b"ntp.aliyun.com\r\n"
         b"time.windows.com\r\n"
         b"ntp.ntsc.org.cn\r\n"),
        ("FONTS.DAT", b"FONT8X16\r\n"),
        ("LICENSE.TXT", b"Strange OS\r\n"),
        ("SETUPLOG.TXT", b"Setup completed successfully.\r\n"),
        ("DRIVERS.BIN", b"\x00" * 48),
    ]
    c_files += font_files
    c_files += [
        ("DOCS\\TEXTE.TXT",
         b"texte - Strange OS vim-style full screen editor\r\n"
         b"Usage: texte [file]   e.g. texte C:/DOCS/NOTE.TXT\r\n"
         b"Modes: NORMAL (default) / INSERT (i a I A o O, ESC back) / COMMAND (: or /)\r\n"
         b"NORMAL: h j k l (arrows) | 0 ^ $ | w b | gg G | :<n> jump\r\n"
         b"        x | dd | yy | p P | u (one level) | J (join next line)\r\n"
         b"        /text search, n repeat, :noh clears the highlight\r\n"
         b"COMMAND: :w  :w <file>  :q  :q!  :wq (:x)  :e <file>  :<n>  :noh  :help\r\n"
         b"INSERT: printable chars, Enter, Backspace, Delete, Tab (4 cols), ESC\r\n"
         b"Limits: 80x25, 23 text rows, 200 lines x 160 bytes, single-level undo.\r\n"),
    ]
    d_files = [
        ("README.TXT",
         b"Drive D: - DATA volume\r\n"
         b"======================\r\n"
         b"Try: dir, cd data, TYPE DATA\\TABLE.CSV, VOL\r\n"
         b"     RUN D:\\TOOLS\\SYSINFO.ELF (loads a program from this drive)\r\n"),
        ("DATA\\TABLE.CSV", b"ID,NAME,VALUE\r\n1,IPC,256\r\n2,PAGE,4096\r\n3,VOLUMES,2\r\n"),
        ("DATA\\NOTES.TXT", b"Data files live on a separate volume.\r\n"),
        ("USERS\\PUBLIC\\NOTES.TXT", b"Public documents on drive D:.\r\n"),
        ("TOOLS\\SYSINFO.ELF", sysinfo),
        ("SRC\\HELLO.CPP", SAMPLE_CPP),
        ("SRC\\FIB.CPP", SAMPLE_FIB),
        ("TEMP\\EMPTY.TXT", b""),
    ]

    c_img = os.path.join(BUILD, "VOL_C.IMG")
    d_img = os.path.join(BUILD, "VOL_D.IMG")
    fatimg.build_fat_image(c_files, c_img, size_kb=VOLUME_KB, fat32=True)
    fatimg.build_fat_image(d_files, d_img, size_kb=VOLUME_KB, fat32=True)
    patch_volume_bpb(c_img, "STRANGEOS", 0x1A2B3C4D)
    patch_volume_bpb(d_img, "DATA", 0x5E6F7A8B)

    c = open(c_img, "rb").read()
    d = open(d_img, "rb").read()
    assert len(c) == len(d) == VOLUME_KB * 1024, "两个卷必须等长"
    group = c + d
    p = os.path.join(BUILD, "RAMDSK.IMG")
    with open(p, "wb") as f:
        f.write(group)

    sp = os.path.join(BUILD, "RAMDSK.SPZ")
    nz, spsz = make_sparse(group, sp)
    print("[OK] RAMDSK.IMG %d 字节 = C: 34MiB (STRANGEOS) + D: 34MiB (DATA)" %
          len(group))
    print("     标准 FAT32：每卷 68528 簇 (>=65525), 512B/簇, 2 份 FAT, FSInfo+备份引导扇区")
    print("[OK] RAMDSK.SPZ %d 字节 = %d 个非零扇区（PAYLOAD.BIN 只装这个）" %
          (spsz, nz))
    return p, sp, len(group), nz


def build_payload(kernel_flat, entry, user_efis, sparse, expanded_size):
    print("\n== 6) 打包 PAYLOAD.BIN ==")
    mods = []
    for n in ["CONSOLE.ELF", "VFS.ELF", "SHELL.ELF", "IDLE.ELF", "NETD.ELF"]:
        with open(user_efis[n], "rb") as f:
            mods.append((n, f.read(), mkpayload.MOD_TYPE_MODULE))
    with open(sparse, "rb") as f:
        mods.append(("RAMDSK.SPZ", f.read(), mkpayload.MOD_TYPE_RAMDISK))
    p = os.path.join(BUILD, "PAYLOAD.BIN")
    info = mkpayload.build_payload(kernel_flat, entry, mods, p,
                                   ramdisk_expanded_size=expanded_size)
    size = info["size"]
    print("[OK] PAYLOAD.BIN %d 字节, %d 个 boot module" % (size, len(mods)))
    for m in info["modules"]:
        print("      %-12s offset=0x%06x size=%7d type=%d" %
              (m["name"], m["offset"], m["size"], m["type"]))
    assert size <= BIOS_STAGE_LIMIT, \
        "PAYLOAD.BIN 太大 (%d > %d)，BIOS 实模式暂存区放不下" % (size, BIOS_STAGE_LIMIT)
    return p


def build_efi_partition(payload_path, user_efis):
    print("\n== 7) 标准 FAT32 EFI 系统分区镜像 ==")
    with open(payload_path, "rb") as f:
        payload = f.read()
    files = [("EFI\\BOOT\\BOOTX64.EFI",
              open(os.path.join(BUILD, "BOOTX64.EFI"), "rb").read()),
             ("PAYLOAD.BIN", payload),
             ("README.TXT",
              b"StrangeOS UEFI boot partition.\r\n"
              b"BOOTX64.EFI loads PAYLOAD.BIN and enters the microkernel.\r\n")]
    for n, p in user_efis.items():
        if n.endswith(".ELF"):
            continue        # ring3 程序只在 C:/D: 与 PAYLOAD 里，ESP 只留引导链
        with open(p, "rb") as f:
            files.append((n, f.read()))
    out = os.path.join(BUILD, "efi.img")
    # UEFI 规范推荐 ESP 为 FAT32；与 C:/D: 用同一套标准 FAT32 生成器。
    fatimg.build_fat_image(files, out, size_kb=VOLUME_KB, fat32=True)
    print("[OK] efi.img %d 字节 (FAT32, 68528 簇), "
          "\\EFI\\BOOT\\BOOTX64.EFI + PAYLOAD.BIN" % os.path.getsize(out))
    return out


def main():
    makedirs()
    print("StrangeOS 2.0 - dual-boot (BIOS + UEFI) microkernel build")
    print("toolchain: %s %s" % (CC, subprocess.run(
        [CC, "--version"], capture_output=True).stdout.split(b"\n")[0].decode("ascii", "replace")))

    bios = build_bios_boot()
    build_efi_loader()
    kernel_flat, entry = build_kernel()
    user_efis = build_user()
    win_dlls = build_win_dlls()
    regtest_exe = build_reg_test()
    win_exe = build_win_sample()
    win32_exe = build_win32_sample()
    w32_dll = build_win32_dll()
    dlltest_exe = build_win32_dll_sample(w32_dll)
    wow64 = build_wow64_dlls()
    crttest_exe = build_wow64_crttest(wow64)
    boom_elf = build_crash_test()
    ramdisk, sparse, expanded, nz = build_ramdisk(user_efis, win_dlls, win_exe,
                                                  win32_exe, boom_elf,
                                                  w32_dll, dlltest_exe,
                                                  regtest_exe, wow64,
                                                  crttest_exe)
    payload = build_payload(kernel_flat, entry, user_efis, sparse, expanded)
    efi_img = build_efi_partition(payload, user_efis)

    print("\n== 8) ISO9660 + El Torito 双启动镜像 ==")
    iso = os.path.join(ROOT, "os.iso")
    with open(ramdisk, "rb") as f:
        full_group = f.read()
    layout = mkiso_dual.build_iso(
        bios, payload, efi_img, iso,
        extra_files=[(b"RAMDSK.IMG;1", full_group)])
    print("[OK] ISO 内含完整 RAMDSK.IMG;1（%d 字节，可直接挂载检查 FAT32）" %
          len(full_group))
    print("[OK] os.iso %d 字节, BIOS LBA=%d, PAYLOAD LBA=%d, EFI LBA=%d" %
          (os.path.getsize(iso), layout["bios_lba"],
           layout["payload_lba"], layout["efi_lba"]))

    print("\n== 9) 结构校验 ==")
    verify.run_checks(iso, payload, efi_img, BUILD, layout)

    print("\n=== BUILD OK ===")
    print("  os.iso                 UEFI 从 EFI 启动项引导 / BIOS 从 LBA %d 引导" %
          layout["bios_lba"])
    print("  build/BOOTX64.EFI     PE32+ UEFI 加载器")
    print("  build/biosboot.bin    2048 字节 16 位实模式引导扇区")
    print("  build/kernel.bin      微内核 flat binary (entry 0x%x)" % entry)
    print("  build/*.ELF           ring3 服务与程序（ELF64 x86-64）")
    print("  三个标准 FAT32 卷: ESP(34MiB) / C: 系统卷(34MiB) / D: 数据卷(34MiB)")
    print("  盘符: '\\' 与 '/' 路径分隔符通用；完整卷组镜像见 ISO 根目录 RAMDSK.IMG;1")
    print("  测试: qemu-system-x86_64 -cdrom os.iso -m 256M -serial stdio")
    print("        (UEFI 测试再加 -bios OVMF.fd；BIOS 测试用默认 SeaBIOS)")
    print("  shell: D:  VOL  DIR D:\\DATA  CD /D D:\\DATA  RUN D:\\TOOLS\\SYSINFO.ELF")


if __name__ == "__main__":
    main()
