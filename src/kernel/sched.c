/*
 * sched.c - 抢占式轮转调度
 *
 * 时钟中断（IRQ0）只在 ring3 到达（内核态永远 IF=0），因此内核里的
 * 队列操作天然原子。切换只做三件事：换 RSP、换 CR3、换 TSS.RSP0，
 * 真正的寄存器恢复由 start.S 的 isr_common 完成。
 */
#include "kernel.h"

static struct thread* rq_head;
static struct thread* rq_tail;

void sched_init(void)
{
    rq_head = (struct thread*)0;
    rq_tail = (struct thread*)0;
}

static int in_queue(struct thread* t)
{
    struct thread* x;
    for (x = rq_head; x; x = x->qnext)
        if (x == t) return 1;
    return 0;
}

void sched_ready(struct thread* t)
{
    if (!t || t->state == PROC_STATE_DEAD) return;
    /* PID 0 系统空闲进程不参与轮转：它不是普通任务，只在队列为空时被选中 */
    if (t == g_idle) return;
    /* 防止重复入队造成链表自环 */
    if (t->state == PROC_STATE_READY && in_queue(t)) return;
    t->state  = PROC_STATE_READY;
    t->qnext  = (struct thread*)0;
    if (!rq_head) {
        rq_head = rq_tail = t;
    } else {
        rq_tail->qnext = t;
        rq_tail = t;
    }
}

void sched_block_current(u32 copy_mode, u64 user_buf, u32 user_len)
{
    struct thread* t = g_current;
    if (!t) return;
    t->state     = PROC_STATE_BLOCKED;
    t->copy_mode = copy_mode;
    t->user_buf  = user_buf;
    t->user_len  = user_len;
}

/*
 * 决定下一个要恢复的 trap_frame。
 * cur_tf 是当前线程刚保存好的陷阱帧；返回值可能指向另一个线程的内核栈。
 */
struct trap_frame* sched_pick(struct trap_frame* cur_tf)
{
    struct thread* cur = g_current;
    struct thread* n;

    if (cur) {
        cur->tf = cur_tf;                    /* 保存当前上下文 */
        /* GS 基址是每 CPU 的，但每个线程的 TEB 不同，
           所以切线程时要跟着换（Win32 兼容层靠它访问 TEB/PEB）。 */
        cur->gs_base = rdmsr((u32)MSR_GS_BASE);
        if (cur->state == PROC_STATE_RUNNING) {
            if (cur->timeslice > 0)
                return cur_tf;                /* 时间片没用完，继续跑 */
            cur->timeslice = 5;
            sched_ready(cur);                /* 放回就绪队列尾 */
        }
    }

    n = (struct thread*)0;
    while (rq_head) {
        struct thread* x = rq_head;
        rq_head = x->qnext;
        if (!rq_head) rq_tail = (struct thread*)0;
        x->qnext = (struct thread*)0;
        if (x->state == PROC_STATE_READY) { n = x; break; }
    }
    if (!n) n = g_idle;
    if (!n) return cur_tf;

    n->state     = PROC_STATE_RUNNING;
    n->timeslice = 5;
    g_current    = n;
    g_tss_rsp0   = n->kstack_top;           /* ring3 -> ring0 的内核栈 */
    write_cr3(n->cr3);
    wrmsr((u32)MSR_GS_BASE, n->gs_base);
    return n->tf;
}
