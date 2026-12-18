#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mkfonts.py - 用 Pillow/FreeType 把 Windows 字体栅格化成 StrangeOS 点阵字库。

产出（写到 build/fonts/）：
  ASCII0.FNT .. ASCII6.FNT   7 种字体各自的 8x16 ASCII 点阵（256 字符）
  HANZI.FNT                  共享的 16x16 简体中文点阵（GB2312 汉字区 6768 槽位）
  UNICODE.FNT                UTF-8/Unicode -> GB2312 点阵索引映射表（6768 项，未压缩）
  HANZI.FNZ                  HANZI.FNT 点阵区的 raw DEFLATE 压缩版（给 PAYLOAD 瘦身）
  ASCII.ALL                  7 个 ASCII?.FNT 整文件拼接后的 raw DEFLATE 压缩版（给 PAYLOAD 瘦身）

.FNT 文件格式（小端，全部定长，便于 ring3 console 直接 mmap 使用）：
  header 32 字节:
    +0  u32 magic  = 0x314E4654 ("FNT1")
    +4  u32 kind   = 0(ASCII) / 1(HANZI)
    +8  u32 count  = 256(ASCII) / 6768(HANZI)
    +12 u32 bpr    = 每行字节数: ASCII=1, HANZI=2
    +16 u32 cell_h = 16
    +20 u32 cell_w = 8(ASCII) / 16(HANZI)
    +24 u8  name[8]  字体短名（ASCII 文件用）
  bitmap:
    ASCII: 256 * 16 字节，每字节 8 像素(bit7=最左)
    HANZI: 6768 * 32 字节，每行 2 字节(bit15=最左)
           index = (lead-0xB0)*94 + (trail-0xA1)，lead 0xB0..0xF7, trail 0xA1..0xFE

字体切换只换 ASCII 点阵指针 + 字体名；中文点阵全局共享一份 HANZI.FNT。
这样 7 种字体的 ASCII 字形差异立即可见，而中文开销只算一次。
"""
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BUILD = os.path.join(ROOT, "build")
OUT = os.path.join(BUILD, "fonts")

MAGIC = 0x314E4654
HDR = 32

# (短名, TTF/TTC 路径, ttc index, 显示名)
FONTS = [
    ("CASCADIA", r"C:\Windows\Fonts\CascadiaMono.ttf", 0, "Cascadia Mono"),
    ("CASCODE",  r"C:\Windows\Fonts\CascadiaCode.ttf", 0, "Cascadia Code"),
    ("CONSOLA",  r"C:\Windows\Fonts\consola.ttf",      0, "Consolas"),
    ("MSGOTHIC", r"C:\Windows\Fonts\msgothic.ttc",     0, "MS Gothic"),
    ("KAITI",    r"C:\Windows\Fonts\simkai.ttf",       0, "KaiTi"),
    ("FANGSONG", r"C:\Windows\Fonts\simfang.ttf",      0, "FangSong"),
    ("SIMSUN",   r"C:\Windows\Fonts\simsun.ttc",       0, "SimSun"),
]
# 中文点阵统一用新宋体（衬线、笔画清晰，最接近传统 CMD 中文观感）
HANZI_FONT = (r"C:\Windows\Fonts\simsun.ttc", 0)


def pil():
    from PIL import Image, ImageDraw, ImageFont
    return Image, ImageDraw, ImageFont, ImageFont.Layout.BASIC


def newfont(path, idx, size=16):
    Image, ImageDraw, ImageFont, BASIC = pil()
    return ImageFont.truetype(path, size, index=idx, layout_engine=BASIC)


def glyph_ascii(font, ch, w=8, h=16):
    """把单个字符栅格化成 w x h 的 1bpp 位图，返回按行的字节列表。

    关键：不能把墨迹 bbox 拉伸填满整个格子 —— 那样每个字母都占满
    8 列，字母之间没有空隙，屏幕上看起来就是一片糊在一起的重影。
    这里按字体自然比例渲染到固定 8x16 画布，用 descent 对齐基线，
    让字形左右/上下都留出正常留白。
    """
    Image, ImageDraw, ImageFont, _BASIC = pil()
    # 直接用 baseline anchor('ls') 把字形渲染进 8x16 格，不做任何缩放。
    # 之前的 bbox+LANCZOS 方案会因重采样产生横向振铃伪影，屏幕上看起来
    # 每个字母都带一条重影；直接渲染则笔画干净、字母比例自然。
    tmp = Image.new("L", (w, h), 0)
    d = ImageDraw.Draw(tmp)
    baseline = h - 3                      # 基线放在第 13 行， capitals 落在中段
    try:
        d.text((0, baseline), ch, font=font, fill=255, anchor="ls")
    except Exception:
        try:
            d.text((0, 1), ch, font=font, fill=255)
        except Exception:
            return [0] * h
    px = tmp.load()
    out = []
    for y in range(h):
        byte = 0
        for x in range(w):
            if px[x, y] >= 128:
                byte |= 0x80 >> x
        out.append(byte)
    return out


def glyph_hanzi(font, ch, w=16, h=16):
    Image, ImageDraw, ImageFont, _BASIC = pil()
    tmp = Image.new("L", (64, 64), 0)
    d = ImageDraw.Draw(tmp)
    try:
        d.text((4, 2), ch, font=font, fill=255)
    except Exception:
        return [0, 0] * h
    bb = tmp.getbbox()
    if not bb:
        return [0, 0] * h
    crop = tmp.crop(bb)
    crop = crop.resize((w, h), Image.LANCZOS)
    px = crop.load()
    out = []
    for y in range(h):
        hi = lo = 0
        for x in range(8):
            if px[x, y] >= 96:
                hi |= 0x80 >> x
            if px[x + 8, y] >= 96:
                lo |= 0x80 >> x
        out += [hi, lo]
    return out


def write_font(path, kind, count, bpr, cw, name, rows_list):
    Image, ImageDraw, ImageFont, _BASIC = pil()
    import struct
    hdr = bytearray(HDR)
    struct.pack_into("<IIIII", hdr, 0, MAGIC, kind, count, bpr, 16)
    struct.pack_into("<I", hdr, 20, cw)
    if isinstance(name, bytes):
        nb = name[:8].ljust(8, b"\0")
    else:
        nb = name.encode("ascii")[:8].ljust(8, b"\0")
    hdr[24:32] = nb
    with open(path, "wb") as f:
        f.write(hdr)
        for rows in rows_list:
            f.write(bytes(rows))


def build_ascii(short, path, idx):
    out = os.path.join(OUT, "ASCII%d.FNT" % [f[0] for f in FONTS].index(short))
    # v5：baseline anchor 直接渲染，无缩放、无 LANCZOS 重影
    cache_sig = "v5|%s|%d|%d" % (path, idx, os.path.getmtime(path))
    sig_path = out + ".sig"
    if os.path.exists(out) and os.path.exists(sig_path) and \
            open(sig_path, encoding="utf-8").read() == cache_sig:
        print("  [cache] %-9s %s" % (short, os.path.basename(out)))
        return
    font = newfont(path, idx, 16)
    rows_list = []
    for c in range(256):
        rows_list.append(glyph_ascii(font, chr(c)))
    write_font(out, 0, 256, 1, 8, short, rows_list)
    open(sig_path, "w", encoding="utf-8").write(cache_sig)
    print("  [ok]    %-9s %s (%d bytes)" %
          (short, os.path.basename(out), os.path.getsize(out)))


def build_hanzi():
    out = os.path.join(OUT, "HANZI.FNT")
    path, idx = HANZI_FONT
    cache_sig = "%s|%d|%d" % (path, idx, os.path.getmtime(path))
    sig_path = out + ".sig"
    if os.path.exists(out) and os.path.exists(sig_path) and \
            open(sig_path, encoding="utf-8").read() == cache_sig:
        print("  [cache] HANZI     %s" % os.path.basename(out))
        return
    font = newfont(path, idx, 16)
    rows_list = []
    n = 0
    t0 = time.time()
    for lead in range(0xB0, 0xF8):
        for trail in range(0xA1, 0xFF):
            try:
                ch = bytes([lead, trail]).decode("gb2312")
                if ch == "\u3000" or not ch.isprintable():
                    rows_list.append([0, 0] * 16)
                else:
                    rows_list.append(glyph_hanzi(font, ch))
            except Exception:
                rows_list.append([0, 0] * 16)
            n += 1
    assert n == 6768, n
    write_font(out, 1, 6768, 2, 16, b"HANZI", rows_list)
    open(sig_path, "w", encoding="utf-8").write(cache_sig)
    print("  [ok]    HANZI     %s (%d bytes, %.1fs)" %
          (os.path.basename(out), os.path.getsize(out), time.time() - t0))


def build_unicode():
    """生成 UNICODE.FNT：UTF-8/Unicode 码点 -> GB2312 点阵索引映射表。

    格式（小端、定长）：32 字节头 + 6768 项 (u16 codepoint, u16 gb_index)。
    项按 codepoint 升序排列，便于 console 对 UTF-8 解码出的码点做二分查找，
    再用 gb_index 去 HANZI.FNT 点阵区取字模。

    gb_index 即 HANZI.FNT 里 0 基下标 (lead-0xB0)*94+(trail-0xA1)。
    codepoint 由 bytes([lead,trail]).decode("gb2312") 得到；解码失败、
    非单字符、非 BMP(>0xFFFF)、落在 ASCII(<0x80) 或不可打印的码位一律
    跳过，填 (0xFFFF, 0xFFFF) 占位以保持 6768 项总数不变。占位 codepoint
    最大，排序后自然落到表尾。
    """
    import struct
    out = os.path.join(OUT, "UNICODE.FNT")
    # 不依赖任何外部字体，只依赖本生成逻辑；改逻辑时记得 bump 版本号。
    cache_sig = "u8v1|unicode"
    sig_path = out + ".sig"
    if os.path.exists(out) and os.path.exists(sig_path) and \
            open(sig_path, encoding="utf-8").read() == cache_sig:
        print("  [cache] UNICODE  %s (%d bytes)" %
              (os.path.basename(out), os.path.getsize(out)))
        return

    entries = []
    for lead in range(0xB0, 0xF8):
        for trail in range(0xA1, 0xFF):
            gb_index = (lead - 0xB0) * 94 + (trail - 0xA1)
            cp = None
            try:
                ch = bytes([lead, trail]).decode("gb2312")
                if len(ch) == 1 and ch.isprintable():
                    v = ord(ch)
                    if 0x80 <= v <= 0xFFFF:
                        cp = v
            except Exception:
                cp = None
            if cp is None:
                entries.append((0xFFFF, 0xFFFF))
            else:
                entries.append((cp, gb_index))
    assert len(entries) == 6768, len(entries)
    entries.sort(key=lambda e: e[0])

    hdr = bytearray(32)
    struct.pack_into("<IIIIII", hdr, 0,
                     0x324E4655,   # magic（小端）
                     2,            # kind
                     6768,         # count
                     0, 0, 0)      # reserved x3
    hdr[24:32] = b"UNICODE\0"
    body = bytearray()
    for cp, gi in entries:
        body += struct.pack("<HH", cp, gi)
    with open(out, "wb") as f:
        f.write(hdr)
        f.write(body)
    open(sig_path, "w", encoding="utf-8").write(cache_sig)
    print("  [ok]    UNICODE  %s (%d bytes)" %
          (os.path.basename(out), os.path.getsize(out)))


def build_hanzi_fnz():
    """生成 HANZI.FNZ：HANZI.FNT 点阵区（不含 32 字节 FNT 头）的 DEFLATE 压缩版。

    格式（小端）：16 字节头 + raw DEFLATE 流（无 zlib 头、无 Adler32，wbits=-15）。
      +0 u32 magic = 0x315A4E46, +4 raw_len, +8 comp_len, +12 reserved=0
    生成后必须用 zlib.decompress(comp, -15) 校验还原结果与原 6768*32 点阵
    数据逐字节一致，否则抛异常。
    """
    import struct
    import zlib
    fnt = os.path.join(OUT, "HANZI.FNT")
    out = os.path.join(OUT, "HANZI.FNZ")
    raw_len = 6768 * 32
    cache_sig = "u8v1|fnz|%d" % os.path.getmtime(fnt)
    sig_path = out + ".sig"
    if os.path.exists(out) and os.path.exists(sig_path) and \
            open(sig_path, encoding="utf-8").read() == cache_sig:
        print("  [cache] HANZI.FNZ %s" % os.path.basename(out))
        return

    with open(fnt, "rb") as f:
        f.read(32)                 # 跳过 FNT 头，只取纯点阵区
        raw = f.read()
    assert len(raw) == raw_len, len(raw)

    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    comp = co.compress(raw) + co.flush()

    if zlib.decompress(comp, -15) != raw:
        raise RuntimeError("HANZI.FNZ deflate round-trip mismatch")

    hdr = bytearray(16)
    struct.pack_into("<IIII", hdr, 0,
                     0x315A4E46, raw_len, len(comp), 0)
    with open(out, "wb") as f:
        f.write(hdr)
        f.write(comp)
    open(sig_path, "w", encoding="utf-8").write(cache_sig)
    print("  [ok]    HANZI.FNZ %s (%d bytes, %d -> %d, %.1f%%)" %
          (os.path.basename(out), os.path.getsize(out), raw_len,
           len(comp), 100.0 * len(comp) / raw_len))


def build_ascii_all():
    """生成 ASCII.ALL：把 ASCII0.FNT .. ASCII6.FNT 整文件（含各自 32 字节
    FNT 头）按顺序直接拼接，再做 raw DEFLATE 压缩（给 PAYLOAD 瘦身）。

    console 端用 fnt_inflate() 解压后，按 4128 字节步长切出各套字体，
    因此这里必须保留每个 FNT 的头，不能只拼点阵区。

    格式（小端）：16 字节头 + raw DEFLATE 流（无 zlib 头、无 Adler32，wbits=-15）。
      +0 u32 magic    = 0x315A5341（小端字节 "ASZ1"）
      +4 u32 raw_len  = 7*4128 = 28896
      +8 u32 comp_len = 压缩后字节数
      +12 u32 count   = 7
    生成后必须用 zlib.decompressobj(-15) 校验还原结果与拼接的整文件字节流
    逐字节一致，否则抛异常。
    """
    import struct
    import zlib
    out = os.path.join(OUT, "ASCII.ALL")
    n = len(FONTS)
    per = HDR + 256 * 16          # 32 + 4096 = 4128，整文件大小（含 FNT 头）
    raw_len = n * per             # 7 * 4128 = 28896
    fnt_paths = [os.path.join(OUT, "ASCII%d.FNT" % i) for i in range(n)]
    # 独立缓存 sig：前缀 "asz1" 标明生成逻辑版本，逻辑改动时 bump 前缀即可
    # 强制重生成；再叠加 7 个 FNT 的 mtime，任一字体重新栅格化也会触发重生成。
    mtimes = "|".join(str(os.path.getmtime(p)) for p in fnt_paths)
    cache_sig = "asz1|%d|%s" % (raw_len, mtimes)
    sig_path = out + ".sig"
    if os.path.exists(out) and os.path.exists(sig_path) and \
            open(sig_path, encoding="utf-8").read() == cache_sig:
        print("  [cache] ASCII.ALL %s" % os.path.basename(out))
        return

    raw = bytearray()
    for p in fnt_paths:
        with open(p, "rb") as f:
            raw += f.read()
    assert len(raw) == raw_len, len(raw)

    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    comp = co.compress(raw) + co.flush()

    dco = zlib.decompressobj(-15)
    if dco.decompress(comp) + dco.flush() != bytes(raw):
        raise RuntimeError("ASCII.ALL deflate round-trip mismatch")

    hdr = bytearray(16)
    struct.pack_into("<IIII", hdr, 0,
                     0x315A5341, raw_len, len(comp), n)
    with open(out, "wb") as f:
        f.write(hdr)
        f.write(comp)
    open(sig_path, "w", encoding="utf-8").write(cache_sig)
    print("  [ok]    ASCII.ALL %s (%d bytes, %d -> %d, %.1f%%)" %
          (os.path.basename(out), os.path.getsize(out), raw_len,
           len(comp), 100.0 * len(comp) / raw_len))


def main():
    os.makedirs(OUT, exist_ok=True)
    print("mkfonts: rasterizing %d fonts (ASCII 8x16) + shared HANZI (16x16)" % len(FONTS))
    for i, (short, path, idx, disp) in enumerate(FONTS):
        if not os.path.exists(path):
            # 系统字体被卸载/缺失时，直接复用已生成的点阵缓存，
            # 不让整条构建链因一个可选字体而中断。
            out = os.path.join(OUT, "ASCII%d.FNT" % i)
            if os.path.exists(out) and os.path.exists(out + ".sig"):
                print("  [cache] %-9s %s (font file absent)" %
                      (short, os.path.basename(out)))
                continue
            raise SystemExit("font not found: %s (and no cached glyphs)" % path)
        build_ascii(short, path, idx)
    build_ascii_all()
    build_hanzi()
    build_unicode()
    build_hanzi_fnz()
    total = sum(os.path.getsize(os.path.join(OUT, f))
                for f in os.listdir(OUT) if f.endswith(".FNT"))
    print("mkfonts: total %d bytes (.FNT) in %s" % (total, OUT))
    uni = os.path.join(OUT, "UNICODE.FNT")
    fnz = os.path.join(OUT, "HANZI.FNZ")
    if os.path.exists(uni):
        print("mkfonts: UNICODE.FNT %d bytes (6768 UTF-8->GB2312 mappings)" %
              os.path.getsize(uni))
    if os.path.exists(fnz):
        import struct
        with open(fnz, "rb") as f:
            h = f.read(16)
        raw_len, comp_len = struct.unpack_from("<II", h, 4)
        ratio = 100.0 * comp_len / raw_len
        print("mkfonts: HANZI.FNZ  %d bytes (raw %d -> deflate %d = %.1f%%, saved %.1f%%)" %
              (os.path.getsize(fnz), raw_len, comp_len, ratio, 100.0 - ratio))
    allp = os.path.join(OUT, "ASCII.ALL")
    if os.path.exists(allp):
        import struct
        with open(allp, "rb") as f:
            h = f.read(16)
        raw_len, comp_len = struct.unpack_from("<II", h, 4)
        ratio = 100.0 * comp_len / raw_len
        print("mkfonts: ASCII.ALL  %d bytes (raw %d -> deflate %d = %.1f%%, saved %.1f%%)" %
              (os.path.getsize(allp), raw_len, comp_len, ratio, 100.0 - ratio))


if __name__ == "__main__":
    main()
