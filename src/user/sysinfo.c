/*
 * sysinfo.c -> SYSINFO.ELF
 *
 * 系统信息工具。它不在 PAYLOAD.BIN 里，而是 FAT 文件系统中的一个
 * 普通可执行文件：WINDOWS\SYSTEM32\SYSINFO.ELF。
 * shell 的 RUN 命令经 VFS 从磁盘映像读出 ELF64 文件，内核再用
 * SYS_SPAWN_IMAGE 把它装入一个全新的 ring3 地址空间执行。
 */
#include "ulib.h"

int main(void)
{
    struct boot_info bi;
    struct proc_info procs[16];
    u64 mem[2], cpu[3];
    i64 n;
    unsigned idle_pct;
    const char* mode;

    sys_call1(SYS_BOOTINFO, (u64)&bi);
    sys_call1(SYS_MEMINFO, (u64)mem);
    sys_call1(SYS_CPUINFO, (u64)cpu);
    n = sys_call2(SYS_PSLIST, (u64)procs, 16);

    mode = (bi.boot_mode == BOOT_MODE_BIOS) ? "BIOS (legacy)" :
           (bi.boot_mode == BOOT_MODE_UEFI) ? "UEFI" : "unknown";

    printf("\nStrange OS System Information\n");
    printf("=============================\n");
    printf("Boot mode   : %s\n", mode);
    printf("Kernel      : microkernel, x86-64 long mode\n");
    printf("Executable  : ELF64 x86-64 static, Linux ABI (syscall/int 0x80)\n");
    printf("Volumes     : C: system (FAT32, 34 MiB), D: data (FAT32, 34 MiB)\n");
    printf("Paths       : '\\' and '/' both accepted; drive letters C: D:\n");
    printf("Processes   : %d\n", (int)(n < 0 ? 0 : n));
    printf("Memory      : %llu KiB total, %llu KiB free\n",
           (unsigned long long)(mem[0] * 4ULL),
           (unsigned long long)(mem[1] * 4ULL));
    printf("CPU ticks   : %llu total, %llu idle, %llu busy\n",
           (unsigned long long)cpu[0], (unsigned long long)cpu[1],
           (unsigned long long)cpu[2]);
    idle_pct = cpu[0] ? (unsigned)(cpu[1] * 100ULL / cpu[0]) : 0;
    printf("CPU idle    : %u percent\n", idle_pct);
    printf("This program was loaded from the FAT filesystem.\n\n");

    sys_exit(0);
    return 0;
}
