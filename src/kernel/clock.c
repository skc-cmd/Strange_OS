/*
 * clock.c - 墙上时钟（CMOS RTC）与 Unix 时间
 *
 * 内核维护一条连续的时间线：
 *     现在时刻 = 基准时刻 + (当前 tick - 基准 tick) / 100
 * PIT 是 100 Hz，所以 100 个 tick = 1 秒。SETTIME 只是把基准点挪一下，
 * 时间线不会跳变，tick 记账也不受影响。
 *
 * 两条引导链的时间来源不同：
 *   UEFI —— 固件的 GetTime 由 efiload.c 写进 boot_info.boot_unix_time；
 *   BIOS —— 内核自己读 CMOS 0x00..0x09（BCD，24 小时制）。
 * 两条链最终都是 UTC，QEMU 的 mc146818 也按 UTC 走。
 */
#include "kernel.h"
#include "datetime.h"

u64 g_unix_at_boot;        /* 基准 Unix 秒 */
u64 g_tick_at_boot;        /* 基准 tick */

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static u8 cmos_read(u8 reg)
{
    port_out(CMOS_ADDR, reg);
    return (u8)port_in(CMOS_DATA);
}

static u8 cmos_read_stable(u8 reg)
{
    u8 a = cmos_read(reg), b;
    do { b = cmos_read(reg); } while (a != b);
    return b;
}

static void cmos_write(u8 reg, u8 val)
{
    port_out(CMOS_ADDR, reg);
    port_out(CMOS_DATA, val);
}

static int bcd2bin(u8 v)
{
    return (int)((v & 0x0F) + (((v >> 4) & 0x0F) * 10));
}

static u8 bin2bcd(int v)
{
    return (u8)(((v / 10) << 4) | (v % 10));
}

/* 读 CMOS RTC，返回 UTC Unix 秒。 */
u64 rtc_read_unix(void)
{
    u8 r_sec, r_min, r_hour, r_day, r_mon, r_year, stb;
    int sec, min, hour, day, mon, year;

    stb   = cmos_read(0x0B);
    r_sec = cmos_read_stable(0x00);
    r_min = cmos_read_stable(0x02);
    r_hour= cmos_read_stable(0x04);
    r_day = cmos_read_stable(0x07);
    r_mon = cmos_read_stable(0x08);
    r_year= cmos_read_stable(0x09);

    sec  = bcd2bin(r_sec);
    min  = bcd2bin(r_min);
    hour = bcd2bin((u8)(r_hour & 0x7F));
    if (!(stb & 0x02)) {                 /* 12 小时制：bit7 是 PM */
        if (r_hour & 0x80) hour += 12;
    }
    day  = bcd2bin(r_day);
    mon  = bcd2bin(r_mon);
    year = 2000 + bcd2bin(r_year);

    if (mon < 1 || mon > 12) mon = 1;
    if (day < 1 || day > 31) day = 1;

    return (u64)make_unix(year, (unsigned)mon, (unsigned)day,
                          (unsigned)hour, (unsigned)min, (unsigned)sec);
}

/* 把 UTC Unix 秒写回 CMOS RTC。 */
void rtc_write_unix(u64 t)
{
    int y; unsigned mo, d, h, mi, s;

    split_unix((long long)t, &y, &mo, &d, &h, &mi, &s);
    cmos_write(0x0B, 0x02 | 0x04);        /* 24 小时制 + BCD */
    cmos_write(0x0D, 0x00);               /* 开始更新 */
    cmos_write(0x00, bin2bcd((int)s));
    cmos_write(0x02, bin2bcd((int)mi));
    cmos_write(0x04, bin2bcd((int)h));
    cmos_write(0x07, bin2bcd((int)d));
    cmos_write(0x08, bin2bcd((int)mo));
    cmos_write(0x09, bin2bcd(y % 100));
    cmos_write(0x0D, 0x80);               /* 结束更新 */
}

/* 当前墙上时钟（Unix 秒） */
u64 kernel_now_unix(void)
{
    u64 dt = (g_cpu_ticks - g_tick_at_boot) / 100ULL;
    return g_unix_at_boot + dt;
}

/* 初始化时间基准。
 * 两条引导链都直接读 CMOS RTC（QEMU 的 CMOS 端口对 guest 直通，
 * UEFI 模式下也能读写），这样 BIOS/UEFI 两条链的时间完全一致。
 * UEFI 固件的 RuntimeServices.GetTime 也能给时间，但 OVMF 的运行时
 * 服务表布局与规范不一致（表首并非 GetTime），不值得为它冒险。
 * 读出来的时间明显不靠谱时（RTC 没电池、寄存器全 0xFF）就当作
 * "系统时钟未设置"，用户可以用 time hh:mm:ss 手动对时。 */
void clock_init(struct boot_info* bi)
{
    u64 t = rtc_read_unix();
    if (t > 1000000000ULL && t < 4102444800ULL)   /* 2001-01-01 .. 2100-01-01 */
        bi->boot_unix_time = t;
    g_unix_at_boot = bi->boot_unix_time;
    g_tick_at_boot = g_cpu_ticks;
}

/* 对时：挪基准点，不改 CMOS（BIOS 链才需要写 RTC） */
void clock_set_unix(u64 t)
{
    u64 dt = (g_cpu_ticks - g_tick_at_boot) / 100ULL;
    g_unix_at_boot = t - dt;
}
