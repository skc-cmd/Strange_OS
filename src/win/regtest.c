/*
 * regtest.c -> REGTEST.EXE
 *
 * 64 位 Windows 程序，通过 kernel32.dll 的 Reg* API 读 Strange OS 的
 * 应用注册表。用来验证「兼容层 API -> 系统调用 -> VFS -> REGISTRY.DAT」
 * 整条链路，而不只是 shell 的 reg 命令。
 */
#include <stdio.h>

typedef void* HKEY;
typedef unsigned long DWORD;
typedef long LONG;

extern LONG RegOpenKeyExA(HKEY h, const char* sub, DWORD opt,
                          DWORD sam, HKEY* out);
extern LONG RegQueryValueExA(HKEY h, const char* name, DWORD* reserved,
                             DWORD* type, unsigned char* data, DWORD* size);
extern LONG RegCloseKey(HKEY h);

int main(void)
{
    HKEY h = 0;
    char val[128];
    DWORD sz = (DWORD)sizeof(val), type = 0;
    LONG r;

    r = RegOpenKeyExA((HKEY)0, "HKLM\\SOFTWARE\\StrangeOS", 0, 0, &h);
    if (r != 0) {
        printf("RegOpenKeyExA failed (%ld)\n", r);
        return 1;
    }
    r = RegQueryValueExA(h, "ProductName", (DWORD*)0, &type,
                         (unsigned char*)val, &sz);
    if (r != 0)
        printf("RegQueryValueExA failed (%ld)\n", r);
    else
        printf("registry ProductName = %s\n", val);
    RegCloseKey(h);
    return 0;
}
