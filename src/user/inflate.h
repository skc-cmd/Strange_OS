#ifndef INFLATE_H
#define INFLATE_H
#include "ulib.h"
/* 解压 RFC1951 raw DEFLATE 流（无 zlib 头、无 Adler32）。
   src/slen = 压缩数据；dst/dcap = 输出缓冲。
   返回解压出的字节数，失败返回 -1。 */
int fnt_inflate(const u8* src, u32 slen, u8* dst, u32 dcap);
#endif
