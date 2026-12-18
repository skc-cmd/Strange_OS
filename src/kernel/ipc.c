/*
 * ipc.c - 同步消息传递（微内核的核心原语）
 *
 * endpoint 是服务进程的固定名字（EP_CONSOLE / EP_VFS / ...）。
 * SYS_IPC_CALL = 发送 + 阻塞等回复；SYS_IPC_RECV = 阻塞接收；
 * SYS_IPC_REPLY = 唤醒等待者。消息先到时进入内核小队列，
 * 服务再 RECV 时立即取回。单核 + 内核态关中断，无需锁。
 */
#include "kernel.h"

#define MSGQ_MAX 64

typedef struct {
    int  used;
    u32  ep;
    struct ipc_msg m;
} msg_slot;

static msg_slot g_queue[MSGQ_MAX];

/* 队列里是否已有同 endpoint、同 code 的消息（用于可合并消息的去重，
   避免 IRQ/定时器风暴把全局队列塞满、挤丢 shell 的输出消息） */
int ipc_queued(u32 ep, u32 code)
{
    u32 i;
    for (i = 0; i < MSGQ_MAX; ++i)
        if (g_queue[i].used && g_queue[i].ep == ep && g_queue[i].m.code == code)
            return 1;
    return 0;
}

void ipc_init(void)
{
    memset(g_queue, 0, sizeof(g_queue));
}

void ipc_endpoint_bind(u32 ep, u32 tid)
{
    if (ep < EP_MAX) g_endpoint_owner[ep] = tid;
}

/* 唤醒一个线程并把回复直接写进它的陷阱帧 / 用户缓冲 */
void wake_with_msg(struct thread* t, const struct ipc_msg* m)
{
    u32 len = m->len;
    if (!t || !m) return;
    if (len > IPC_DATA_MAX) len = IPC_DATA_MAX;

    switch (t->copy_mode) {
    case COPY_MSG:
        if (t->user_buf)
            copy_to_user(t, t->user_buf, m, IPC_MSG_SIZE);
        break;
    case COPY_DATA:
        if (t->user_buf && len) {
            u32 n = len < t->user_len ? len : t->user_len;
            copy_to_user(t, t->user_buf, m->data, n);
        }
        break;
    default:
        break;
    }

    if (t->tf) t->tf->rax = (u64)m->ret;
    t->copy_mode = COPY_NONE;
    t->user_buf  = 0;
    t->wait_ep   = 0;
    t->wait_tid  = 0;
    t->wait_irq  = 0;
    t->has_inbox = 0;
    sched_ready(t);
}

/* 向 endpoint 投递消息：若服务正阻塞在 RECV 上则立刻投递，否则排队 */
int ipc_deliver(u32 ep, const struct ipc_msg* m)
{
    u32 i;
    if (ep >= EP_MAX) return 0;

    if (g_endpoint_owner[ep]) {
        struct thread* s = proc_find(g_endpoint_owner[ep]);
        if (s && s->state == PROC_STATE_BLOCKED && s->wait_ep == ep
            && !s->wait_irq) {
            wake_with_msg(s, m);
            return 1;
        }
    }

    for (i = 0; i < MSGQ_MAX; ++i) {
        if (!g_queue[i].used) {
            g_queue[i].used = 1;
            g_queue[i].ep   = ep;
            g_queue[i].m    = *m;
            return 1;
        }
    }
    {
        static int drops;
        if (++drops <= 12 || drops % 50 == 0)
            kprintf("[ipcq] FULL #%d ep=%u code=0x%x from=%u\r\n",
                    drops, ep, m->code, m->from);
    }
    return 0;
}

int ipc_try_recv(u32 ep, struct ipc_msg* m)
{
    u32 i;
    for (i = 0; i < MSGQ_MAX; ++i) {
        if (g_queue[i].used && g_queue[i].ep == ep) {
            *m = g_queue[i].m;
            g_queue[i].used = 0;
            return 1;
        }
    }
    return 0;
}

int ipc_reply(u32 tid, struct ipc_msg* m, u32 sender_tid)
{
    struct thread* t = proc_find(tid);
    if (!t) return -1;
    m->from = sender_tid;        /* 内核覆盖，服务不能伪造发送者 */
    wake_with_msg(t, m);
    return 0;
}
