/*
 * ulib.h - StrangeOS 用户态（ring3）最小 C 运行库
 *
 *  freestanding / 无 libc：所有字符串、内存、格式化函数自带实现。
 *  所有可执行文件共用本库的 ulib.o（内含唯一入口 _start）。
 */
#ifndef ULIB_H
#define ULIB_H

#include "osdefs.h"

/* 每个用户程序必须提供 int main(void)，由 ulib.c 的 _start 调用 */
extern int main(void);

/* ---------------- 内存 ---------------- */
void* memcpy(void* dst, const void* src, u64 n);
void* memset(void* dst, int c, u64 n);
void* memmove(void* dst, const void* src, u64 n);
int   memcmp(const void* a, const void* b, u64 n);

/* ---------------- 字符串 ---------------- */
u64   strlen(const char* s);
u64   strnlen(const char* s, u64 max);
int   strcmp(const char* a, const char* b);
int   strncmp(const char* a, const char* b, u64 n);
int   strcasecmp(const char* a, const char* b);
int   strncasecmp(const char* a, const char* b, u64 n);
char* strcpy(char* dst, const char* src);
char* strncpy(char* dst, const char* src, u64 n);
char* strcat(char* dst, const char* src);
char* strchr(const char* s, int c);
char* strstr(const char* hay, const char* needle);
char* strrchr(const char* s, int c);
void  str_upper(char* s);

/* ---------------- 字符分类 / 转换 ---------------- */
int   toupper(int c);
int   tolower(int c);
int   isspace(int c);
int   isdigit(int c);

/* ---------------- 数值格式化 ---------------- */
char* itoa10(i64 v, char* buf);            /* 有符号十进制 */
char* utoa10(u64 v, char* buf);            /* 无符号十进制 */
char* utoa16(u64 v, char* buf, int upper); /* 无符号十六进制，无前缀 */

/* ---------------- 格式化输出 ---------------- */
int   vsnprintf(char* buf, u64 size, const char* fmt, __builtin_va_list ap);
int   snprintf(char* buf, u64 size, const char* fmt, ...);
int   printf(const char* fmt, ...);
int   puts(const char* s);
/* 把 len 字节按 IPC_DATA_MAX 分片，通过 sys_write 完整送出 */
int   write_all(int fd, const char* buf, u64 len);

/* ---------------- 命令行 ---------------- */
/* 内核在 0x580000 的参数页里放好启动者给出的命令行（可能为空串）。 */
const char* cmd_line(void);            /* 原始命令行，不含程序名 */
u64   cmd_strlen(void);
int   cmd_argc(void);                  /* 按空格切分的参数个数 */
const char* cmd_argv(int i);           /* 第 i 个参数（0 起），越界返回 "" */
char* cmd_argv_copy(int i, char* dst, u64 cap);  /* 带拷出的版本，去掉引号 */

/* ---------------- 杂项 ---------------- */
void  msleep_simple(u64 n);               /* 简易忙等延时 */

/* ---------------- IPC 辅助（内联，依赖 osdefs.h 的 sys_call*） ---------------- */
static inline void zero_msg(struct ipc_msg* m)
{
    u8* p = (u8*)m;
    u32 i;
    for (i = 0; i < (u32)IPC_MSG_SIZE; ++i) p[i] = 0;
}

/*
 * 回复一条请求。from_tid 必须是收到消息时保存下来的 m->from（发送者 tid）。
 * ipc_reply() 会用服务自身 tid 覆盖 m->from，但不影响这里唤醒的目标。
 */
static inline void reply_ok(struct ipc_msg* m, u32 from_tid, i64 ret)
{
    m->ret = ret;
    sys_call2(SYS_IPC_REPLY, from_tid, (u64)m);
}

/* 便捷：直接用消息里现存的 m->from 回复 */
static inline void reply_to(struct ipc_msg* m, i64 ret)
{
    u32 from = m->from;
    m->ret = ret;
    sys_call2(SYS_IPC_REPLY, from, (u64)m);
}

#endif /* ULIB_H */
