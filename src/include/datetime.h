/*
 * datetime.h - 公历与「天数」的互转，以及 Unix 时间戳的拆装
 *
 * 采用 Howard Hinnant 的 days_from_civil / civil_from_days 算法：
 * 无查表、跨 1900/2100 闰年边界都正确。内核、UEFI 加载器与 shell
 * 都用这一份，保证三边算出来的年月日时分秒完全一致。
 *
 * Unix 时间戳 = 1970-01-01 00:00:00 UTC 起的秒数（不考虑闰秒）。
 */
#ifndef DATETIME_H
#define DATETIME_H

/* y-m-d -> 1970-01-01 起的天数 */
static inline long days_from_civil(int y, unsigned m, unsigned d)
{
    long era, doe;
    unsigned yoe, doy, mp;

    y -= (m <= 2);
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);              /* [0, 399] */
    doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    doe = (long)yoe * 365 + (long)yoe / 4 - (long)yoe / 100 + (long)doy;
    return era * 146097L + doe - 719468L;
}

/* 1970-01-01 起的天数 -> y-m-d */
static inline void civil_from_days(long z, int* py, unsigned* pm, unsigned* pd)
{
    long era, yy;
    unsigned doe, yoe, doy, mp, dd, mm;

    z += 719468L;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);            /* [0, 146096] */
    yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    yy  = (long)yoe + era * 400;
    doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    mp  = (5u * doy + 2u) / 153u;
    dd  = doy - (153u * mp + 2u) / 5u + 1u;
    mm  = mp + (mp < 10u ? 3u : (unsigned)-9);
    *py = (int)(yy + (mm <= 2u));
    *pm = mm;
    *pd = dd;
}

/* 年月日时分秒 -> Unix 秒（UTC） */
static inline long long make_unix(int y, unsigned mo, unsigned d,
                                  unsigned h, unsigned mi, unsigned s)
{
    long days = days_from_civil(y, mo, d);
    return (long long)days * 86400LL + (long long)h * 3600LL
           + (long long)mi * 60LL + (long long)s;
}

/* Unix 秒 -> 年月日时分秒 */
static inline void split_unix(long long t, int* py, unsigned* pmo, unsigned* pd,
                              unsigned* ph, unsigned* pmi, unsigned* ps)
{
    long days = (long)(t / 86400LL);
    long rem  = (long)(t % 86400LL);
    if (rem < 0) { rem += 86400; days -= 1; }
    civil_from_days(days, py, pmo, pd);
    *ph  = (unsigned)(rem / 3600);
    *pmi = (unsigned)((rem % 3600) / 60);
    *ps  = (unsigned)(rem % 60);
}

/* 本地时区：UTC+8（中国标准时间）。内核时钟与 NTP 都存 UTC 秒，
   显示给用户时用 local_* 包装转成当地时间，避免 UTC 直接上屏。 */
#define LOCAL_TZ_OFFSET  28800LL      /* 8 * 3600 */

/* Unix 秒(UTC) -> 本地年月日时分秒 */
static inline void split_local(long long t, int* py, unsigned* pmo, unsigned* pd,
                               unsigned* ph, unsigned* pmi, unsigned* ps)
{
    split_unix(t + LOCAL_TZ_OFFSET, py, pmo, pd, ph, pmi, ps);
}

/* 本地年月日时分秒 -> Unix 秒(UTC) */
static inline long long make_local(int y, unsigned mo, unsigned d,
                                   unsigned h, unsigned mi, unsigned s)
{
    return make_unix(y, mo, d, h, mi, s) - LOCAL_TZ_OFFSET;
}

/* 该年该月的天数（闰年规则：能被 4 整除且不被 100 整除，或能被 400 整除） */
static inline unsigned days_in_month(int y, unsigned m)
{
    static const unsigned dm[13] = { 0,31,28,31,30,31,30,31,31,30,31,30,31 };
    if (m < 1 || m > 12) return 30;
    if (m == 2) {
        int leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
        return leap ? 29u : 28u;
    }
    return dm[m];
}

#endif /* DATETIME_H */
