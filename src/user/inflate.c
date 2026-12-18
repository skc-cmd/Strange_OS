/*
 * inflate.c - RFC1951 raw DEFLATE 解压器（freestanding / 无 libc）
 *
 * 供 ring3 console 服务加载压缩字库。无 malloc、无静态可写缓冲、
 * 无标准库头文件；仅依赖 ulib.h 暴露的 memcpy 与基础类型。
 *
 * 算法取自 Mark Adler 的 puff.c（public domain）：LSB-first 位流、
 * canonical Huffman 构造、code/first/index 逐位解码。所有查找表均为
 * 函数内局部 const 数组，解码表与码长临时缓冲均在栈上，故可重入。
 */
#include "inflate.h"

#define MAXBITS 15          /* Huffman 码最大长度 */

/* canonical Huffman 解码表：cnt[l] = 长度 l 的码个数，
   sym[] 按 canonical 顺序存放符号。 */
struct huffman {
    u16 cnt[MAXBITS + 1];
    u16 sym[288];
};

/* LSB-first 位流。bitbuf 的低 bitcnt 位有效（0 <= bitcnt <= 7），
   pos 指向下一个尚未加载的字节，故清空 bitbuf 即对齐到字节边界。 */
struct bitstream {
    const u8* src;
    u32 slen;
    u32 pos;
    u32 bitbuf;
    int bitcnt;
};

/* 返回 n 位（0..16），输入耗尽返回 -1。n == 0 时返回 0 且不消耗位。 */
static int bits(struct bitstream* s, int n)
{
    u32 val;
    while (s->bitcnt < n) {
        if (s->pos >= s->slen) return -1;
        s->bitbuf |= (u32)s->src[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    val = s->bitbuf & (((u32)1 << n) - 1u);
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return (int)val;
}

/* 由码长数组构造 canonical Huffman 表（puff.c construct）。
   返回 0 成功，-1 失败（码长非法 / 过订阅）；无码的空表视为合法。
   left > 0 的 incomplete 码是 DEFLATE 允许的，不判失败。 */
static int huff_build(struct huffman* h, const u8* length, int n)
{
    u16 offs[MAXBITS + 1];
    int left;
    int i;

    for (i = 0; i <= MAXBITS; ++i) h->cnt[i] = 0;
    for (i = 0; i < n; ++i) {
        if (length[i] > MAXBITS) return -1;
        h->cnt[length[i]]++;
    }
    if (h->cnt[0] == n) return 0;   /* 空表：无码，合法 */

    left = 1;
    for (i = 1; i <= MAXBITS; ++i) {
        left <<= 1;
        left -= h->cnt[i];
        if (left < 0) return -1;    /* over-subscribed */
    }

    offs[1] = 0;
    for (i = 1; i < MAXBITS; ++i)
        offs[i + 1] = offs[i] + h->cnt[i];
    for (i = 0; i < n; ++i)
        if (length[i] != 0)
            h->sym[offs[length[i]]++] = (u16)i;

    return 0;
}

/* 逐位解码一个符号（puff.c decode 的 code/first/index 循环，长度 1..15）。
   失败（输入耗尽 / 非法码）返回 -1。 */
static int decode_sym(struct bitstream* s, const struct huffman* h)
{
    int code = 0;
    int first = 0;
    int index = 0;
    int len;

    for (len = 1; len <= MAXBITS; ++len) {
        int b = bits(s, 1);
        int count;
        if (b < 0) return -1;
        code |= b;
        count = h->cnt[len];
        if (code - count < first)              /* code < first + count */
            return h->sym[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;                                  /* 超过 15 位的非法码 */
}

/* type 0 stored block */
static int stored_block(struct bitstream* s, u8* dst, u32 dcap, u32* ppos)
{
    u32 pos = *ppos;
    u32 len, nlen;

    s->bitbuf = 0;                             /* 丢弃当前字节剩余位，对齐 */
    s->bitcnt = 0;

    if (s->slen - s->pos < 4) return -1;
    len  = (u32)s->src[s->pos] | ((u32)s->src[s->pos + 1] << 8);
    nlen = (u32)s->src[s->pos + 2] | ((u32)s->src[s->pos + 3] << 8);
    s->pos += 4;
    if ((len ^ 0xffffu) != nlen) return -1;   /* NLEN 必须是 LEN 的反码 */
    if (len > s->slen - s->pos) return -1;
    if (len > dcap - pos) return -1;
    memcpy(dst + pos, s->src + s->pos, len);
    s->pos += len;
    *ppos = pos + len;
    return 0;
}

/* type 1 fixed Huffman 表 */
static int fixed_tables(struct huffman* lencode, struct huffman* distcode)
{
    u8 lengths[288 + 30];
    int i;

    for (i = 0; i <= 143; ++i) lengths[i] = 8;
    for (; i <= 255; ++i) lengths[i] = 9;
    for (; i <= 279; ++i) lengths[i] = 7;
    for (; i <= 287; ++i) lengths[i] = 8;
    for (i = 0; i < 30; ++i) lengths[288 + i] = 5;

    if (huff_build(lencode, lengths, 288) < 0) return -1;
    if (huff_build(distcode, lengths + 288, 30) < 0) return -1;
    return 0;
}

/* type 2 dynamic Huffman 表 */
static int dynamic_tables(struct bitstream* s,
                          struct huffman* lencode, struct huffman* distcode)
{
    const u8 order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    u8 clen[19];
    u8 lengths[320];                            /* HLIT+HDIST <= 286+32 */
    struct huffman clh;
    int hlit, hdist, hclen, nlen, idx, i, sym;

    hlit  = bits(s, 5);
    hdist = bits(s, 5);
    hclen = bits(s, 4);
    if (hlit < 0 || hdist < 0 || hclen < 0) return -1;
    hlit  += 257;
    hdist += 1;
    hclen += 4;
    if (hlit > 286) return -1;                  /* 287/288 保留 */

    for (i = 0; i < 19; ++i) clen[i] = 0;
    for (i = 0; i < hclen; ++i) {
        int v = bits(s, 3);
        if (v < 0) return -1;
        clen[order[i]] = (u8)v;
    }
    if (huff_build(&clh, clen, 19) < 0) return -1;

    nlen = hlit + hdist;
    idx = 0;
    while (idx < nlen) {
        sym = decode_sym(s, &clh);
        if (sym < 0) return -1;
        if (sym < 16) {
            lengths[idx++] = (u8)sym;
        } else {
            u8 prev = 0;
            int rep = 0;
            int v;
            if (sym == 16) {
                if (idx == 0) return -1;       /* 无可复制的前值 */
                prev = lengths[idx - 1];
                v = bits(s, 2);
                if (v < 0) return -1;
                rep = 3 + v;
            } else if (sym == 17) {
                v = bits(s, 3);
                if (v < 0) return -1;
                rep = 3 + v;
            } else if (sym == 18) {
                v = bits(s, 7);
                if (v < 0) return -1;
                rep = 11 + v;
            } else {
                return -1;                      /* clh 只有符号 0..18 */
            }
            if (idx + rep > nlen) return -1;
            while (rep--) lengths[idx++] = prev;
        }
    }

    if (huff_build(lencode, lengths, hlit) < 0) return -1;
    if (huff_build(distcode, lengths + hlit, hdist) < 0) return -1;
    return 0;
}

/* 解码一个压缩块的 literal/length/distance 流，直到 end-of-block(256)。*/
static int codes(struct bitstream* s, const struct huffman* lencode,
                 const struct huffman* distcode, u8* dst, u32 dcap, u32* ppos)
{
    const u16 lens[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,
        67,83,99,115,131,163,195,227,258
    };
    const u16 lext[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    const u16 dists[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    const u16 dext[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };
    u32 pos = *ppos;

    for (;;) {
        int sym = decode_sym(s, lencode);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (pos >= dcap) return -1;
            dst[pos++] = (u8)sym;
        } else if (sym == 256) {
            break;
        } else {
            u32 len, dist;
            int e, dsym, de;
            sym -= 257;
            if (sym >= 29) return -1;           /* 286/287 非法 */
            e = bits(s, lext[sym]);
            if (e < 0) return -1;
            len = (u32)lens[sym] + (u32)e;

            dsym = decode_sym(s, distcode);
            if (dsym < 0 || dsym >= 30) return -1;
            de = bits(s, dext[dsym]);
            if (de < 0) return -1;
            dist = (u32)dists[dsym] + (u32)de;

            if (dist > pos) return -1;         /* 引用超出已输出数据 */
            if (len > dcap - pos) return -1;
            while (len--) {                     /* 逐字节，正确处理重叠 */
                dst[pos] = dst[pos - dist];
                pos++;
            }
        }
    }
    *ppos = pos;
    return 0;
}

int fnt_inflate(const u8* src, u32 slen, u8* dst, u32 dcap)
{
    struct bitstream s;
    u32 pos = 0;
    int last;

    if (src == NULL || dst == NULL) return -1;

    s.src = src;
    s.slen = slen;
    s.pos = 0;
    s.bitbuf = 0;
    s.bitcnt = 0;

    do {
        int type;
        struct huffman lencode, distcode;
        last = bits(&s, 1);
        if (last < 0) return -1;
        type = bits(&s, 2);
        if (type < 0) return -1;

        if (type == 0) {
            if (stored_block(&s, dst, dcap, &pos) < 0) return -1;
        } else if (type == 1) {
            if (fixed_tables(&lencode, &distcode) < 0) return -1;
            if (codes(&s, &lencode, &distcode, dst, dcap, &pos) < 0) return -1;
        } else if (type == 2) {
            if (dynamic_tables(&s, &lencode, &distcode) < 0) return -1;
            if (codes(&s, &lencode, &distcode, dst, dcap, &pos) < 0) return -1;
        } else {
            return -1;                          /* type 3 = reserved */
        }
    } while (!last);

    if (pos > 0x7fffffffu) return -1;           /* 无法用 int 表示 */
    return (int)pos;
}
