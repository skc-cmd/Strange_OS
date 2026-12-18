/*
 * win32.h - Win32 兼容层共用定义
 *
 * Strange OS 上的「类 Wine」兼容层：让 Windows 格式的 .exe 也能跑起来。
 * 做法与 Wine 类似但小得多——
 *   * 内核能按 PE 自己的 ImageBase 装载映像，并解析导入表/导出表；
 *   * msvcrt.dll / kernel32.dll 这两个兼容库用 MinGW 编译成真正的
 *     PE 动态库，放在 C:\WINDOWS\SYSTEM32 下；
 *   * 程序从导入表里找到这两个 DLL，内核把导出函数填进它的 IAT。
 *
 * 支持范围：64 位控制台程序。暂不支持 GUI、注册表、异常处理、多线程。
 */
#ifndef WIN32_H
#define WIN32_H

/* ---- Windows 类型（x64 版） ---- */
typedef void*           HANDLE;
typedef void*           HMODULE;
typedef void*           HINSTANCE;
typedef void*           LPVOID;
typedef void*           LPCVOID;
typedef char            CHAR;
typedef const char*     LPCSTR;
typedef char*           LPSTR;
typedef int             BOOL;
typedef int             INT;
typedef unsigned int    UINT;
typedef unsigned short  WORD;
typedef unsigned long   DWORD;
typedef unsigned long long ULONGLONG;
typedef long            LONG;
typedef unsigned long long SIZE_T;

#define TRUE            1
#define FALSE           0
#define WINAPI
#define CALLBACK
#define __declspec(dllexport) __declspec(dllexport)

/* 标准句柄 */
#define STD_INPUT_HANDLE       ((DWORD)-10)
#define STD_OUTPUT_HANDLE      ((DWORD)-11)
#define STD_ERROR_HANDLE       ((DWORD)-12)

#define INVALID_HANDLE_VALUE   ((HANDLE)(long)-1)

/* 文件打开标志（与 OS 内部一致） */
#define WIN_OPEN_READONLY      0x00000000
#define WIN_OPEN_WRITEONLY     0x00000001
#define WIN_OPEN_READWRITE     0x00000002
#define WIN_OPEN_CREATE        0x00000040
#define WIN_OPEN_TRUNCATE      0x00000200

/* 内存分配 */
#define MEM_COMMIT             0x1000
#define MEM_RESERVE            0x2000
#define MEM_RELEASE            0x8000
#define PAGE_READWRITE         0x04

/* 文件 seek */
#define FILE_BEGIN             0
#define FILE_CURRENT           1
#define FILE_END               2

/* 导出标记 */
#ifndef EXPORT
#define EXPORT __declspec(dllexport)
#endif

#endif /* WIN32_H */
