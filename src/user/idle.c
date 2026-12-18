/*
 * idle.c -> IDLE.ELF
 *
 * System Idle Process（PID 0）。内核把它登记为 is_idle=1 的线程，
 * 不放入就绪队列，只在没有其它可运行任务时由调度器兜底选中；
 * 落在它上面的每个时钟 tick 都计入全局空闲时间。
 *
 * pause 降低自旋功耗，SYS_IDLE 主动让出 CPU，并保证时钟中断
 * 始终在 ring3 到达（内核态永远关中断）。
 */
#include "ulib.h"

int main(void)
{
    for (;;) {
        __asm__ volatile("pause");
        sys_call0(SYS_IDLE);
    }
    return 0;
}
