/*
 * stpp_host.h - 让 src/user/stpp.c 能在开发机上编译的垫片
 *
 * 只供 tools/hosttest 使用，不参与 OS 镜像构建。
 * 提供：整数类型别名、最小字符串/格式化函数声明、命令行入口。
 */
#ifndef STPP_HOST_H
#define STPP_HOST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   i8;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;

/* ulib 里的三个数值格式化函数由 stpp_host.c 提供 */
char* itoa10(i64 v, char* buf);
char* utoa10(u64 v, char* buf);
char* utoa16(u64 v, char* buf, int upper);

/* 命令行：由 stpp_host.c 从真实 argv 填入 */
int  st_argc(void);
const char* st_argv(int i);
void host_set_args(int argc, char** argv);

int stpp_main(void);

#endif
