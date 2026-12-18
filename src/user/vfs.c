/*
 * vfs.c -> VFS.ELF
 *
 * 用户态文件系统 + POSIX 服务，绑定 EP_VFS。
 *   - 内核启动期把稀疏包展开成完整的 C:/D: 双 FAT32 卷组，并只为 VFS
 *     进程建立 4 GiB 以上的 2 MiB 大页窗口（RAMDISK_IO_BASE）。68 MiB
 *     卷组远大于 6..8 MiB 的 SYS_MAP_IO 小窗口，故这里直接访问大页窗口；
 *     每个盘有独立当前目录，'\' 与 '/' 等价，盘符大小写不敏感。
 *   - 自己解析 FAT12/FAT16/FAT32（只读）：目录查找、簇链遍历、8.3 名字；
 *     FAT32 根目录按 RootClus 簇链遍历，目录项首簇号合并 +20 高 16 位。
 *   - 内核把 <0x100 的 POSIX 系统调用原样打包成 IPC 消息投递到 EP_VFS，
 *     VFS 是这些调用的唯一实现；每条请求用 SYS_IPC_REPLY(m.from, &m) 回复。
 *   - fd 0/1/2 转发给 EP_CONSOLE；fd>=3 走内存 fd 表。
 *
 *  注意：VFS 自身绝不调用 printf / sys_write（那会经内核再投递到 EP_VFS，
 *  造成自己等自己的死锁）；VFS 也不产生任何控制台输出。
 */
#include "ulib.h"

/* ---------------- 小端读 ---------------- */
static u16 rd16(const u8* p)
{
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}
static u32 rd32(const u8* p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* ---------------- FAT 全局状态 ---------------- */
static u8*  img;              /* FAT 镜像在进程地址空间的基址（含页内偏移） */
static u16  bps;              /* 每扇区字节 */
static u8   spc;              /* 每簇扇区 */
static u16  reserved;         /* 保留扇区数 */
static u8   nfats;            /* FAT 份数 */
static u16  root_entries;     /* 根目录项数（FAT12/16） */
static u32  total_sectors;
static u16  fat_size;         /* 每份 FAT 扇区数 */
static u32  root_dir_off;     /* 根目录区字节偏移 */
static u32  data_start_off;   /* 数据区字节偏移 */
static u32  bpc;              /* 每簇字节 */
static u8*  fat;              /* FAT 表指针 */
static int  fat12;
static int  fat32;
static u32  eoc;              /* 簇链结束阈值 */
static u32  nclusters;        /* 本卷簇总数：簇号合法上限 */
static u32  root_cluster;     /* FAT32 根目录首簇；FAT12/16 为 0 */

/*
 * 多卷状态：C: / D: 两个 FAT 卷首尾拼接在同一个映射窗口里。
 * VFS 单线程串行处理请求，所以 FAT 派生量（img / fat / bpc / ...）
 * 只需在切换驱动器时重新绑定一次，其余代码无需逐层传递卷参数。
 */
static u8*  vol_base[VOLUME_COUNT];
static int  cur_drive;                    /* 0 = C:, 1 = D: */
static char cwd_of[VOLUME_COUNT][64];     /* 每盘独立的当前目录 */

static void fat_init(u8* base);

static int drive_index(char ch)
{
    int c = (int)toupper((unsigned char)ch);
    /* 卷号从 C: 起算：C:->0, D:->1；A:/B:/E: 都会落到 volume_ready() 外 */
    if (c < 'A' || c > 'Z') return -1;
    return c - VOLUME_FIRST_LETTER;
}

static int volume_ready(int d)
{
    return d >= 0 && d < VOLUME_COUNT && vol_base[d] != (u8*)0;
}

struct open_file {
    int  used;
    int  drive;               /* 文件所在卷；读时先切回该卷 */
    u32  first_cluster;
    u64  size;
    u64  pos;
    char name[13];
    char path[96];            /* 规范化绝对路径：close 时按它释放文件锁 */
};
static struct open_file fd_table[16];   /* 0/1/2 保留给标准流 */

static void fat_init(u8* base)
{
    u16 total16;
    u32 total32;
    u16 fatsz16;
    u32 root_dir_sectors, root_dir_sector, data_sectors, clusters;

    img = base;
    total16 = rd16(img + 19);
    total32 = rd32(img + 32);

    bps          = rd16(img + 11);
    spc          = img[13];
    reserved     = rd16(img + 14);
    nfats        = img[16];
    root_entries = rd16(img + 17);   /* BPB_RootEntCnt：FAT32 恒为 0 */
    fatsz16      = rd16(img + 22);   /* BPB_FATSz16 ：FAT32 恒为 0 */
    total_sectors = total16 ? (u32)total16 : total32;

    if (bps == 0) bps = 512;
    if (spc == 0) spc = 1;

    if (fatsz16) {
        fat_size = fatsz16;
        fat32 = 0;
    } else {
        fat_size = rd32(img + 36);   /* BPB_FATSz32 */
        fat32 = 1;
    }

    root_dir_sectors = ((u32)root_entries * 32 + bps - 1) / bps;
    root_dir_sector  = (u32)reserved + (u32)nfats * (u32)fat_size;
    root_dir_off     = root_dir_sector * bps;
    data_start_off   = (root_dir_sector + root_dir_sectors) * bps;
    bpc              = (u32)spc * bps;
    fat              = img + (u32)reserved * bps;

    data_sectors = (total_sectors > (root_dir_sector + root_dir_sectors))
                 ? (total_sectors - (root_dir_sector + root_dir_sectors)) : 0;
    clusters = data_sectors / (u32)spc;
    nclusters = clusters;
    fat12 = (!fat32 && clusters < 4085);
    eoc   = fat32 ? 0x0FFFFFF8u : (fat12 ? 0xFF8u : 0xFFF8u);
    root_cluster = fat32 ? rd32(img + 44) : 0;   /* BPB_RootClus */
}

/* 绑定某一卷的 BPB / FAT / 数据区指针，不改变「当前驱动器」语义 */
static int fat_bind(int d)
{
    if (!volume_ready(d)) return -1;
    fat_init(vol_base[d]);
    return 0;
}

/* CMD 的 "D:" 命令：切换当前驱动器（每盘保留自己的当前目录） */
static int select_drive(int d)
{
    if (fat_bind(d) != 0) return -1;
    cur_drive = d;
    return 0;
}

/* 扩展 BPB 里卷标/序列号的位置：FAT32 @+71/+67，FAT12/16 @+43/+39。
   直接读目标卷自己的 BPB，不依赖「当前绑定到哪一卷」的全局状态，
   这样 VOL D: 在 C: 为当前盘时也能取到正确值。 */
static int bpb_is_fat32(const u8* bpb)
{
    return rd16(bpb + 22) == 0;      /* BPB_FATSz16 == 0 -> FAT32 */
}

static void volume_label(int d, char* out)
{
    const u8* bpb = vol_base[d];
    u32 off = bpb_is_fat32(bpb) ? 71u : 43u;
    u32 i, n = 0;
    for (i = 0; i < 11; ++i) {
        u8 ch = bpb[off + i];
        if (ch > 0x20 && ch < 0x7F) out[n++] = (char)ch;
    }
    if (n == 0) {
        const char* s = "NO LABEL";
        while (*s) out[n++] = *s++;
    }
    out[n] = 0;
}

static void hex4(char* p, u16 v)
{
    static const char h[] = "0123456789ABCDEF";
    p[0] = h[(v >> 12) & 15]; p[1] = h[(v >> 8) & 15];
    p[2] = h[(v >> 4) & 15]; p[3] = h[v & 15];
}

static void volume_serial(int d, char* out)
{
    const u8* bpb = vol_base[d];
    u32 off = bpb_is_fat32(bpb) ? 67u : 39u;
    hex4(out, rd16(bpb + off + 2));   /* 序列号高 16 位 */
    out[4] = '-';
    hex4(out + 5, rd16(bpb + off));   /* 低 16 位 */
    out[9] = 0;
}

static u32 fat_entry(u32 n)
{
    if (fat32)
        return rd32(fat + (u64)n * 4) & 0x0FFFFFFFu;   /* 28 位有效簇号 */
    if (fat12) {
        u32 off = n + (n >> 1);
        u16 v = (u16)((u16)fat[off] | ((u16)fat[off + 1] << 8));
        return (n & 1) ? (u32)(v >> 4) : (u32)(v & 0x0FFFu);
    }
    return (u32)((u16)fat[n * 2] | ((u16)fat[n * 2 + 1] << 8));
}

static int is_eoc(u32 v)
{
    if (v == 0) return 1;
    if (fat32) return (v >= 0x0FFFFFF8u || v == 0x0FFFFFF7u);
    if (fat12) return (v >= 0xFF8u || v == 0xFF7u);
    return (v >= 0xFFF8u || v == 0xFFF7u);
}

static u32 cluster_off(u32 c)
{
    return data_start_off + (c - 2) * bpc;
}

/* 找到文件内绝对字节偏移 pos 所在的簇，返回 0 表示越界 / 坏链 */
static u32 cluster_for_offset(u32 first, u64 pos)
{
    u64 idx = pos / bpc;
    u32 c = first;
    u64 i;
    if (first < 2) return 0;
    for (i = 0; i < idx; ++i) {
        u32 nx = fat_entry(c);
        if (is_eoc(nx)) return 0;
        c = nx;
    }
    return c;
}

/* 从文件 pos 处读最多 want 字节到 buf（want 已 <= IPC_DATA_MAX） */
static i64 fat_pread(struct open_file* f, u64 pos, u8* buf, u64 want)
{
    u64 done = 0;
    if (want > IPC_DATA_MAX) want = IPC_DATA_MAX;
    if (pos >= f->size) return 0;
    if (pos + want > f->size) want = f->size - pos;

    while (done < want) {
        u64 p = pos + done;
        u32 c = cluster_for_offset(f->first_cluster, p);
        u32 in, avail;
        u64 chunk;
        if (c == 0) break;
        in = (u32)(p % bpc);
        avail = bpc - in;
        chunk = want - done;
        if (chunk > avail) chunk = avail;
        memcpy(buf + done, img + cluster_off(c) + in, chunk);
        done += chunk;
    }
    return (i64)done;
}

/* ---------------- 目录项 ---------------- */
/* 11 字节 8.3 原始名 -> "NAME.EXT"（大写） */
static void make_83_name(const u8* raw, char* out)
{
    int base = 8, ext = 3, i, n = 0;
    while (base > 0 && raw[base - 1] == ' ') --base;
    for (i = 0; i < base; ++i) out[n++] = (char)toupper((unsigned char)raw[i]);
    while (ext > 0 && raw[8 + ext - 1] == ' ') --ext;
    if (ext > 0) {
        out[n++] = '.';
        for (i = 0; i < ext; ++i) out[n++] = (char)toupper((unsigned char)raw[8 + i]);
    }
    out[n] = 0;
}

typedef struct {
    int is_root;
    u32 first_cluster;
} LOC;

typedef struct {
    int  is_root;
    u32  root_index, root_count;
    u32  cluster;
    u32  cluster_off;
} DIR_ITER;

static void dir_iter_init(DIR_ITER* it, LOC loc)
{
    it->root_index   = 0;
    it->root_count   = root_entries;
    it->cluster_off  = 0;
    /* FAT32 没有固定根目录区：根目录就是 BPB_RootClus 指向的普通簇链。
       把它统一成「非 root 的簇链遍历」，FAT12/16 的行为保持不变。 */
    if (loc.is_root && fat32) {
        it->is_root = 0;
        it->cluster = root_cluster;
    } else {
        it->is_root = loc.is_root;
        it->cluster = loc.first_cluster;
    }
}

/* 取下一个有效 32 字节目录项；返回 0 表示结束 */
static int dir_next(DIR_ITER* it, u8* e)
{
    for (;;) {
        const u8* p;
        if (it->is_root) {
            if (it->root_index >= it->root_count) return 0;
            p = img + root_dir_off + it->root_index * 32;
            ++it->root_index;
        } else {
            if (it->cluster < 2) return 0;
            if (it->cluster_off >= bpc) {
                u32 nx = fat_entry(it->cluster);
                if (is_eoc(nx)) { it->cluster = 0; return 0; }
                it->cluster = nx;
                it->cluster_off = 0;
            }
            p = img + cluster_off(it->cluster) + it->cluster_off;
            it->cluster_off += 32;
        }
        if (p[0] == 0x00) return 0;                    /* 目录结束 */
        if (p[0] == 0xE5) continue;                    /* 已删除 */
        if ((p[11] & 0x0F) == 0x0F) continue;         /* LFN 长名项 */
        if (p[11] & 0x08) continue;                    /* 卷标 */
        memcpy(e, p, 32);
        return 1;
    }
}

static int find_child(LOC loc, const char* name, u8* e)
{
    DIR_ITER it;
    u8 tmp[32];
    char nm[16];
    dir_iter_init(&it, loc);
    while (dir_next(&it, tmp)) {
        make_83_name(tmp, nm);
        if (strcasecmp(nm, name) == 0) { memcpy(e, tmp, 32); return 1; }
    }
    return 0;
}

/* ---------------- 路径解析 ---------------- */
typedef struct {
    char comp[16][16];
    int  n;
    int  drive;               /* 解析出的卷号：0=C:, 1=D: */
    int  bad;                 /* 非法 / 不存在的盘符 */
    char abs[128];
} PATHINFO;

/* 把任意路径（C:\..\ / \..\ / 相对 / . ..）规范化成组件序列 + 绝对路径串 */
static void path_parse(const char* path, PATHINFO* pi)
{
    char raw[256];
    u32 r = 3;
    const char* s = path;
    int absolute = 0;
    int d = cur_drive;
    const char* t;
    u32 a;
    int i;

    raw[0] = (char)(VOLUME_FIRST_LETTER + d); raw[1] = ':'; raw[2] = '\\';
    pi->n = 0;
    pi->bad = 0;
    pi->drive = d;
    pi->abs[0] = 0;

    if (s[0] && s[1] == ':') {
        d = drive_index(s[0]);
        if (!volume_ready(d)) { pi->bad = 1; return; }
        pi->drive = d;
        raw[0] = (char)(VOLUME_FIRST_LETTER + d);
        absolute = 1;
        s += 2;
        while (*s == '\\' || *s == '/') ++s;
    } else if (s[0] == '\\' || s[0] == '/') {
        absolute = 1;
        while (*s == '\\' || *s == '/') ++s;
    }

    if (!absolute) {
        const char* c = cwd_of[d];
        if (c[0] && c[1] == ':') c += 2;
        while (*c == '\\' || *c == '/') ++c;
        while (*c && r < 250) raw[r++] = *c++;
        if (r > 3 && raw[r - 1] != '\\' && r < 250) raw[r++] = '\\';
    }
    while (*s && r < 250) {
        char ch = *s++;
        if (ch == '/' || ch == '\\') {
            if (raw[r - 1] != '\\') raw[r++] = '\\';
        } else {
            raw[r++] = ch;
        }
    }
    raw[r] = 0;

    /* 分词（跳过 "X:\" 前缀） */
    t = raw + 3;
    while (*t) {
        const char* st;
        u32 cl, k;
        while (*t == '\\') ++t;
        if (!*t) break;
        st = t;
        while (*t && *t != '\\') ++t;
        cl = (u32)(t - st);
        if (cl == 1 && st[0] == '.') continue;
        if (cl == 2 && st[0] == '.' && st[1] == '.') {
            if (pi->n > 0) --pi->n;
            continue;
        }
        if (cl > 15) cl = 15;
        if (pi->n < 16) {
            for (k = 0; k < cl; ++k)
                pi->comp[pi->n][k] = (char)toupper((unsigned char)st[k]);
            pi->comp[pi->n][cl] = 0;
            ++pi->n;
        }
    }

    /* 生成绝对路径 */
    a = 3;
    pi->abs[0] = (char)(VOLUME_FIRST_LETTER + d); pi->abs[1] = ':'; pi->abs[2] = '\\';
    for (i = 0; i < pi->n; ++i) {
        const char* c;
        if (i > 0 && a < 126) pi->abs[a++] = '\\';
        c = pi->comp[i];
        while (*c && a < 126) pi->abs[a++] = *c++;
    }
    pi->abs[a] = 0;
}

typedef struct {
    int  valid;
    int  is_root;
    int  is_dir;
    u32  first_cluster;
    u64  size;
    u8   attr;
    char name[16];
} NODE;

/* 目录项首簇号：低 16 位 @+26；FAT32 簇号可超过 65535，
   高 16 位 @+20（DIR_FstClusHI）必须一起合并。 */
static u32 entry_first_cluster(const u8* e)
{
    u32 lo = rd16(e + 26);
    u32 hi = fat32 ? rd16(e + 20) : 0;
    return (hi << 16) | lo;
}

static int path_lookup(PATHINFO* pi, NODE* node)
{
    LOC cur;
    int i;
    node->valid = 0;
    cur.is_root = 1;
    cur.first_cluster = fat32 ? root_cluster : 0;

    if (pi->n == 0) {
        node->valid = 1; node->is_root = 1; node->is_dir = 1;
        node->first_cluster = fat32 ? root_cluster : 0;
        node->size = fat32 ? (u64)bpc : (u64)root_entries * 32;
        node->attr = 0x10;
        node->name[0] = 0;
        return 1;
    }
    for (i = 0; i < pi->n; ++i) {
        u8 e[32];
        int isdir;
        if (!find_child(cur, pi->comp[i], e)) return 0;
        isdir = (e[11] & 0x10) ? 1 : 0;
        if (i == pi->n - 1) {
            node->valid = 1; node->is_root = 0; node->is_dir = isdir;
            node->first_cluster = entry_first_cluster(e);
            node->size = rd32(e + 28);
            node->attr = e[11];
            make_83_name(e, node->name);
            return 1;
        }
        if (!isdir) return 0;
        cur.is_root = 0;
        cur.first_cluster = entry_first_cluster(e);
        if (cur.first_cluster < 2) return 0;
    }
    return 0;
}

/* 路径解析统一入口：校验盘符 -> 切换/绑定该卷 -> 查目录。
 * follow=1 时逐级展开符号链接（实现在下面的 FS 进阶段），
 * follow=0 时只看链接本身（readlink / unlink 用）。 */
static int resolve_follow(PATHINFO* pi, NODE* node, int depth, int follow);

static int resolve(PATHINFO* pi, NODE* node)
{
    if (pi->bad || fat_bind(pi->drive) != 0) {
        node->valid = 0;
        return 0;
    }
    return resolve_follow(pi, node, 0, 1);
}

/* 从消息 data 取一条 NUL 结尾的字符串（有界） */
static void msg_string(const struct ipc_msg* m, char* out, u32 cap)
{
    u32 n = (u32)strnlen((const char*)m->data, IPC_DATA_MAX);
    u32 i;
    if (n > cap - 1) n = cap - 1;
    for (i = 0; i < n; ++i) out[i] = (char)m->data[i];
    out[n] = 0;
}

/* 取路径 basename 并转成 8.3 大写（供 SYS_SPAWN 按模块名匹配） */
static void to_83_upper(const char* src, char* dst)
{
    int i = 0;
    while (src[i] && i < 15) {
        dst[i] = (char)toupper((unsigned char)src[i]);
        ++i;
    }
    dst[i] = 0;
}

/* 检查文件簇链是否连续：连续时文件字节在 ramdisk 映射窗口里线性可读，
   可以把这段用户态地址直接交给内核按页装入新进程。 */
static int file_is_contiguous(u32 first, u64 size)
{
    u32 need = (u32)((size + bpc - 1) / bpc);
    u32 c = first, i;
    if (first < 2 || need == 0) return 0;
    if ((u64)first + need > (u64)nclusters + 2) return 0;   /* 越界链 */
    for (i = 0; i < need; ++i) {
        u32 nx;
        if (c != first + i) return 0;
        if (i + 1 < need) {
            nx = fat_entry(c);
            if (is_eoc(nx)) return 0;
            c = nx;
        }
    }
    return 1;
}

/* 碎片文件没法原地映射（内核要求映像在物理上连续），
   这里逐簇拷进一块连续缓冲再交给它。只有 RUN 走这条路，
   正常读文件不受影响。 */
static u8 g_exec_buf[MAX_EXEC_IMAGE];

/* 把无符号十进制数写进 p，返回写入的字符数 */
static u32 put_u32(char* p, u32 v)
{
    char tmp[12];
    int n = 0, i;
    if (!v) { p[0] = '0'; return 1; }
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    for (i = 0; i < n; ++i) p[i] = tmp[n - 1 - i];
    return (u32)n;
}

/* 诊断输出：直接走 console 服务，不影响正常协议 */
static void vfs_dbg(const char* tag, u32 v1, u32 v2)
{
    struct ipc_msg c;
    char buf[80];
    u32 n = 0;
    while (tag[n] && n < 40) { buf[n] = tag[n]; ++n; }
    buf[n++] = ' ';
    n += put_u32(buf + n, v1);
    buf[n++] = ' ';
    n += put_u32(buf + n, v2);
    buf[n++] = '\n';
    zero_msg(&c);
    c.code = SYS_WRITE;
    c.len = n;
    memcpy(c.data, buf, n);
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&c);
}

static u64 exec_image_addr(NODE* n)
{
    u32 need, c, k;

    if (file_is_contiguous(n->first_cluster, n->size))
        return (u64)(img + cluster_off(n->first_cluster));

    vfs_dbg("frag", n->first_cluster, (u32)n->size);
    if (n->size > (u64)sizeof(g_exec_buf)) return 0;
    need = (u32)((n->size + bpc - 1) / bpc);
    c = n->first_cluster;
    for (k = 0; k < need; ++k) {
        u64 rem = n->size - (u64)k * bpc;
        u32 m = rem > bpc ? bpc : (u32)rem;
        if (c < 2 || c >= nclusters + 2) {
            vfs_dbg("badclus", c, k);
            return 0;
        }
        memcpy(g_exec_buf + (u64)k * bpc, img + cluster_off(c), m);
        c = fat_entry(c);
    }
    return (u64)(void*)g_exec_buf;
}

/* 把字符串放进回复消息的 data（NUL 结尾，返回文本长度） */
static u32 put_reply_string(struct ipc_msg* m, const char* s, u32 maxlen){
    u32 len = (u32)strlen(s);
    u32 i;
    if (len > maxlen) len = maxlen;
    for (i = 0; i < len; ++i) m->data[i] = (u8)s[i];
    m->data[len] = 0;
    m->len = len;
    return len;
}

/* ---------------- READDIR 分页装包 ----------------
 * 单次 IPC 只有 IPC_DATA_MAX 字节，但目录清单可能远长于此。
 * 无状态游标协议：请求带「起始行号」，VFS 每次重新遍历目录、
 * 跳过前面的行，按整行装进 data，装满就把当前行留给下一包。
 * 因此行数再多也不会出现半行截断，且不需要在服务端保存会话。 */
typedef struct {
    struct ipc_msg* m;
    u32 cursor;      /* 本次起始行号 */
    u32 idx;         /* 当前正在处理的行号 */
    u32 pos;         /* data 已用字节 */
    int more;        /* 本包已满，还有剩余行 */
} DIR_PACKER;

static int emit_line(DIR_PACKER* p, const char* s)
{
    u32 len = (u32)strlen(s);
    u32 k;
    if (p->idx >= p->cursor) {
        if (p->pos + len + 1 > IPC_DATA_MAX) {
            p->more = 1;
            return 0;                 /* 当前行留给下一包 */
        }
        for (k = 0; k < len; ++k) p->m->data[p->pos + k] = (u8)s[k];
        p->pos += len;
    }
    ++p->idx;
    return 1;
}

/* ============================================================
 * 写入支持（FAT32 簇分配 / 目录项维护）
 *
 * 微内核不给文件系统任何特权：这里全部是在 ring3 直接改
 * RAMDISK 大页窗口里的 FAT32 结构。写一个文件需要三件事：
 *   1) 在 FAT 里分配空闲簇并串成链（两份 FAT 必须同步）；
 *   2) 把数据按簇写进数据区；
 *   3) 更新目录项的首簇与文件大小。
 * 只支持 8.3 短名（足够编辑器与编译器用），不支持长名、删除与目录扩展。
 * 打开标志 O_RDONLY/O_WRONLY/O_RDWR/O_CREAT/O_TRUNC 由 osdefs.h 统一定义。
 * ============================================================ */

static u32 g_fd_off[16];        /* 每个 fd 对应目录项在镜像内的字节偏移 */
static u32 g_alloc_hint = 2;

static void wr16(u8* p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8* p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

/* 簇 c 的数据区字节偏移 */
static u32 wr_cloff(u32 c)
{
    return data_start_off + (c - 2) * bpc;
}

static u32 wr_fat_get(u32 c)
{
    return rd32(fat + (u64)c * 4) & 0x0FFFFFFFu;
}

static void wr_fat_set(u32 c, u32 val)
{
    u32 i;
    for (i = 0; i < nfats; ++i) {
        u8* f = img + (u64)(reserved + i * fat_size) * bps;
        u8* p = f + (u64)c * 4;
        u32 old = rd32(p) & 0xF0000000u;
        wr32(p, old | (val & 0x0FFFFFFFu));
    }
}

/* 分配一个空闲簇。want 是"希望拿到的簇号"（上一个簇 +1），
   命中就优先用它——顺序写的文件因此保持物理连续，
   RUN 才能把簇直接映射进地址空间而不必复制。
   上界必须用本卷真实簇数，不能用 FAT 的 EOC 标记值：
   越界后 FAT 表后面读到的 0 会被当成"空闲簇"，把文件写到卷外。 */
static void vfs_dbg(const char* tag, u32 v1, u32 v2);

static u32 wr_alloc_cluster(u32 want)
{
    u32 c;
    if (want >= 2 && want < nclusters + 2 && wr_fat_get(want) == 0) {
        wr_fat_set(want, 0x0FFFFFFFu);
        if (want >= g_alloc_hint) g_alloc_hint = want + 1;
        memset(img + wr_cloff(want), 0, bpc);
        return want;
    }
    for (c = g_alloc_hint; c < nclusters + 2; ++c) {
        if (wr_fat_get(c) == 0) {
            wr_fat_set(c, 0x0FFFFFFFu);
            g_alloc_hint = c + 1;
            memset(img + wr_cloff(c), 0, bpc);
            return c;
        }
    }
    for (c = 2; c < g_alloc_hint && c < nclusters + 2; ++c) {
        if (wr_fat_get(c) == 0) {
            wr_fat_set(c, 0x0FFFFFFFu);
            memset(img + wr_cloff(c), 0, bpc);
            return c;
        }
    }
    return 0;
}

static void wr_free_chain(u32 c)
{
    while (c >= 2 && c < eoc) {
        u32 nx = wr_fat_get(c);
        wr_fat_set(c, 0);
        c = nx;
    }
}

/* 确保链上第 index 个簇存在（不够就追加），返回簇号；失败返回 0 */
static u32 wr_ensure_cluster(u32* first, u32 index)
{
    u32 c, k = 0;
    if (!*first) {
        u32 n = wr_alloc_cluster(0);
        if (!n) return 0;
        *first = n;
    }
    c = *first;
    while (k < index) {
        u32 nx = wr_fat_get(c);
        if (nx < 2 || nx >= eoc) {
            u32 n2 = wr_alloc_cluster(c + 1);   /* 优先紧邻上一簇 */
            if (!n2) return 0;
            wr_fat_set(c, n2);
            nx = n2;
        }
        c = nx;
        ++k;
    }
    return c;
}

/* 把 len 字节写到 first 链的 pos 偏移处，必要时扩展簇链 */
static i64 wr_write_data(u32* first, u64 pos, const u8* buf, u32 len)
{
    u32 done = 0;
    while (done < len) {
        u32 ci  = (u32)(pos / bpc);
        u32 off = (u32)(pos % bpc);
        u32 cl  = wr_ensure_cluster(first, ci);
        u32 n   = bpc - off;
        if (!cl) return done ? (i64)done : -1;
        if (n > len - done) n = len - done;
        memcpy(img + wr_cloff(cl) + off, buf + done, n);
        pos += n;
        done += n;
    }
    return (i64)done;
}

/* 文件名 -> 11 字节 8.3（不足补空格，超长截断） */
static void wr_name83(const char* s, u8* out)
{
    int i = 0, j = 0;
    memset(out, ' ', 11);
    while (s[i] && s[i] != '.' && j < 8) out[j++] = (u8)toupper((u8)s[i++]);
    while (s[i] && s[i] != '.') ++i;
    if (s[i] == '.') ++i;
    j = 8;
    while (s[i] && j < 11) out[j++] = (u8)toupper((u8)s[i++]);
}

/* 在目录 dir_cluster（0=根）里找 name11；返回目录项偏移，0=没找到。
   free_slot 返回可复用的空项偏移（首个 0x00 或 0xE5）。 */
static u32 wr_dir_scan(u32 dir_cluster, const u8* name11, u32* free_slot)
{
    u32 c = dir_cluster ? dir_cluster : root_cluster;
    u32 guard = 0;
    if (free_slot) *free_slot = 0;
    while (c >= 2 && c < eoc && guard++ < 8192) {
        u32 base = wr_cloff(c);
        u32 i;
        for (i = 0; i + 32 <= bpc; i += 32) {
            u8* e = img + base + i;
            if (e[0] == 0x00) {
                if (free_slot && !*free_slot) *free_slot = base + i;
                return 0;
            }
            if (e[0] == 0xE5) {
                if (free_slot && !*free_slot) *free_slot = base + i;
                continue;
            }
            if (e[11] == 0x0F) continue;         /* 长文件名项 */
            if (e[11] & 0x08) continue;          /* 卷标 */
            if (memcmp(e, name11, 11) == 0) return base + i;
        }
        c = wr_fat_get(c);
    }
    return 0;
}

static void wr_dir_set_cluster(u32 off, u32 cl)
{
    /* FAT32 目录项：@+20 = FstClusHI（高 16 位），@+26 = FstClusLO（低 16 位）。
       两个字段写反的话，读回来就是 cl<<16，文件会被当成碎片/越界。 */
    if (fat32) wr16(img + off + 20, (u16)(cl >> 16));
    wr16(img + off + 26, (u16)(cl & 0xFFFFu));
}

static void wr_dir_set_size(u32 off, u32 size)
{
    wr32(img + off + 28, size);
}

/* 把绝对路径拆成父目录与末段名字 */
static void wr_split_path(const char* abs, char* parent, u32 pcap, char* leaf, u32 lcap)
{
    int n = (int)strlen(abs), i, cut = -1;
    for (i = 0; i < n; ++i)
        if (abs[i] == '\\' || abs[i] == '/') cut = i;
    if (cut <= 0) {
        parent[0] = (char)(VOLUME_FIRST_LETTER + cur_drive);
        parent[1] = ':';
        parent[2] = '\\';
        parent[3] = 0;
        strncpy(leaf, abs, lcap - 1);
        leaf[lcap - 1] = 0;
    } else {
        u32 k = 0, s = 0;
        for (i = 0; i < cut && k < pcap - 1; ++i) parent[k++] = abs[i];
        parent[k] = 0;
        if (parent[1] == ':' && parent[2] == 0) {
            parent[2] = '\\';
            parent[3] = 0;
        }
        s = (u32)cut + 1;
        for (i = 0; s + i < (u32)n && i < (int)lcap - 1; ++i) leaf[i] = abs[s + i];
        leaf[i] = 0;
    }
}

/* 找到（或创建）一个文件的目录项。
   返回 1 表示目录项已就绪（*out_off 有效，*out_first 是当前首簇）；
   0 表示没有这个文件且不创建；-1 表示失败。 */
static int wr_locate(const char* abs, int create, u32* out_off, u32* out_first)
{
    char parent[72], leaf[16];
    u8 name11[12];
    PATHINFO pi;
    NODE pn;
    u32 dircl, slot = 0, off;

    wr_split_path(abs, parent, sizeof(parent), leaf, sizeof(leaf));
    if (!leaf[0]) return -1;
    wr_name83(leaf, name11);

    path_parse(parent, &pi);
    if (!resolve(&pi, &pn) || !pn.is_dir) return -1;
    if (fat_bind(pi.drive) != 0) return -1;

    dircl = pn.is_root ? 0 : pn.first_cluster;
    off = wr_dir_scan(dircl, name11, &slot);
    if (off) {
        *out_off = off;
        /* FAT32 目录项：@+26 = FstClusLO（低 16 位），@+20 = FstClusHI（高 16 位） */
        *out_first = ((u32)rd16(img + off + 26))
                   | ((u32)rd16(img + off + 20) << 16);
        return 1;
    }
    if (!create || !slot) return 0;

    {
        u8* e = img + slot;
        memset(e, 0, 32);
        memcpy(e, name11, 11);
        e[11] = 0x20;                    /* archive */
        e[12] = 0;
        e[13] = 0;
        wr16(e + 14, 0);                 /* 创建时间 */
        wr16(e + 16, 0x5221);            /* 创建日期：2026-01-01 之类的占位 */
        wr16(e + 18, 0x5221);            /* 访问日期 */
        wr16(e + 20, 0);                 /* 首簇低 16 位 */
        wr16(e + 22, 0x5221);            /* 写时间 */
        wr16(e + 24, 0x5221);            /* 写日期 */
        wr16(e + 26, 0);                 /* 首簇高 16 位 */
        wr32(e + 28, 0);                 /* 大小 */
    }
    *out_off = slot;
    *out_first = 0;
    return 1;
}

/* ============================================================
 * 主服务循环
 * ============================================================ */
/* 创建目录：在父目录里建一个带 DIRECTORY 属性的条目，并给它分配一个簇。
 * FAT32 的 "." / ".." 条目这里不写——本 VFS 的路径解析靠目录项里的
 * 首簇号逐级下降，FAT 里不需要这两个特殊项。 */
static int vfs_mkdir(const char* abs)
{
    PATHINFO pi;
    NODE pn;
    char parent[72], leaf[16];
    u8 name11[12];
    u32 slot = 0, off = 0, first = 0, c;

    wr_split_path(abs, parent, sizeof(parent), leaf, sizeof(leaf));
    if (!leaf[0]) return -1;
    wr_name83(leaf, name11);
    path_parse(parent, &pi);
    if (!resolve(&pi, &pn) || !pn.is_dir) return -1;
    if (fat_bind(pi.drive) != 0) return -1;

    {
        u32 dircl = pn.is_root ? 0 : pn.first_cluster;
        if (wr_dir_scan(dircl, name11, &slot)) return -2;   /* 已存在 */
    }
    c = wr_alloc_cluster(0);
    if (!c) return -1;

    if (wr_locate(abs, 1, &off, &first) != 1 || !off) {
        wr_free_chain(c);
        return -1;
    }
    wr_dir_set_cluster(off, c);
    wr_dir_set_size(off, 0);
    img[off + 11] = 0x10;                 /* DIRECTORY 属性 */
    return 0;
}


/* ============================================================
 * Win32 兼容层：装载 PE 程序依赖的动态库
 *
 * 主程序的导入表由 VFS 解析（VFS 管文件，能读 DLL），需要哪些 DLL
 * 就把哪些 DLL 读进来交给内核装进同一个地址空间并填好 IAT，
 * 全部就绪后再让程序开始跑。
 * ============================================================ */
#define DLL_DIR      "C:/WINDOWS/SYSTEM32"
/* Windows 的 32 位系统 DLL 放在 SysWOW64：与 64 位的 SYSTEM32 同名但
   内容完全不同（PE32 vs PE32+）。32 位程序只在这里找，找不到再回退
   SYSTEM32（兼容旧的 W32.DLL 单 DLL 测试程序）。 */
#define WOW64_DIR    "C:/WINDOWS/SYSWOW64"
#define DLL_BUF_SIZE (96 * 1024)

static u8 g_dll_buf[DLL_BUF_SIZE];

/* 把一个文件整个读进 buf，返回字节数（-1 失败） */
static i32 read_file_to_buf(const char* path, u8* buf, u32 cap)
{
    PATHINFO pi;
    NODE node;
    u32 c, pos = 0, n;

    path_parse(path, &pi);
    if (!resolve(&pi, &node) || !node.valid || node.is_dir) return -1;
    n = (u32)node.size;
    if (n > cap) n = cap;
    c = node.first_cluster;
    while (pos < n) {
        u32 chunk = n - pos;
        if (chunk > bpc) chunk = bpc;
        if (c < 2 || c >= nclusters + 2) break;
        memcpy(buf + pos, img + cluster_off(c), chunk);
        pos += chunk;
        c = fat_entry(c);
    }
    return (i32)pos;
}

/* 解析 PE 映像的导入表，把依赖的 DLL 名写进 names（最多 max 个），
 * 返回依赖个数（-1 表示这不是 PE 映像或解析失败） */
/* PE 的 RVA -> 文件内偏移。RVA 是相对映像基址的，文件偏移则由节表
 * 决定，两者并不相等（.idata 常常就是这样），必须换算。 */
static u32 rva_to_off(const u8* img, u32 size, u32 rva)
{
    u32 pe, optsz, nsec, i;
    const u8* opt;
    const u8* sec;

    if (size < 0x40) return rva;
    pe = *(const u32*)(img + 0x3C);
    if (pe + 24 > size) return rva;
    opt = img + pe + 24;
    optsz = *(const u16*)(img + pe + 20);
    nsec = *(const u16*)(img + pe + 6);
    if (pe + 24 + optsz + nsec * 40 > size) return rva;
    sec = opt + optsz;
    for (i = 0; i < nsec; ++i) {
        const u8* sp = sec + i * 40;
        u32 vsize = *(const u32*)(sp + 8);
        u32 vaddr = *(const u32*)(sp + 12);
        u32 rsize = *(const u32*)(sp + 16);
        u32 rptr  = *(const u32*)(sp + 20);
        u32 need = vsize > rsize ? vsize : rsize;
        if (rva >= vaddr && rva < vaddr + need)
            return rptr + (rva - vaddr);
    }
    return rva;
}

static int pe_import_list(const u8* img, u32 size, char names[8][24], int max)
{
    u32 pe, optsz, dd, nsec, import_rva, i;
    const u8* opt;

    if (size < 0x400 || img[0] != 'M' || img[1] != 'Z') return -1;
    pe = *(const u32*)(img + 0x3C);
    if (pe + 24 > size || img[pe] != 'P') return -1;
    nsec = *(const u16*)(img + pe + 6);
    optsz = *(const u16*)(img + pe + 20);
    opt = img + pe + 24;
    if (*(const u16*)(opt + 0) != 0x20B) return -1;     /* PE32+ */
    if (pe + 24 + optsz + nsec * 40 > size) return -1;

    dd = *(const u32*)(opt + 112 + 8);                   /* 数据目录[1] = 导入表 */
    import_rva = dd;
    if (!import_rva) return 0;                          /* 没有依赖 */

    {
        u32 desc_rva = import_rva;
        int cnt = 0;
        while (desc_rva && cnt < max) {
            u32 name_rva, oft, ft, doff, noff;
            u32 i2;
            /* desc_rva 是 RVA，不能直接和文件长度比；
               必须先经节表换算成文件偏移。 */
            doff = rva_to_off(img, size, desc_rva);
            if (doff + 20 > size) break;
            oft      = *(const u32*)(img + doff + 0);
            name_rva = *(const u32*)(img + doff + 12);   /* Name RVA */
            ft       = *(const u32*)(img + doff + 16);
            if (!oft && !name_rva && !ft) break;
            if (!name_rva) break;
            noff = rva_to_off(img, size, name_rva);
            if (noff + 24 > size) break;
            for (i2 = 0; i2 < 23 && img[noff + i2]; ++i2)
                names[cnt][i2] = (char)img[noff + i2];
            names[cnt][i2] = 0;
            ++cnt;
            desc_rva += 20;
        }
        return cnt;
    }
}

/* 诊断输出：直接发给 console 服务（不能给自己发 IPC，会自死锁） */
static void vfs_note(const char* s)
{
    struct ipc_msg c;
    zero_msg(&c);
    c.code = SYS_WRITE;
    c.len = (u32)strlen(s);
    if (c.len > IPC_DATA_MAX - 1) c.len = IPC_DATA_MAX - 1;
    memcpy(c.data, s, c.len);
    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&c);
}

/* ============================================================
 * WOW64：给 32 位 PE 程序装载 32 位 DLL
 *
 * PE32 的数据目录从 Optional Header +96 开始（PE32+ 是 +112），
 * 导入表描述符仍是 20 字节，但 IAT 表项是 4 字节。DLL 名解析出来后
 * 交给内核 SYS_LOAD_DLL32（它负责映射 DLL 并填 4 字节 IAT）。
 * ============================================================ */
static int pe32_import_list(const u8* img, u32 size,
                            char names[8][24], int max)
{
    u32 pe, optsz, nsec, import_rva, desc_rva;
    const u8* opt;
    int cnt = 0;

    if (size < 0x400 || img[0] != 'M' || img[1] != 'Z') return -1;
    pe = *(const u32*)(img + 0x3C);
    if (pe + 24 + 224 > size || img[pe] != 'P') return -1;
    optsz = *(const u16*)(img + pe + 20);
    nsec  = *(const u16*)(img + pe + 6);
    opt   = img + pe + 24;
    if (*(const u16*)(opt + 0) != 0x10B) return -1;      /* PE32 */
    if (pe + 24 + optsz + (u32)nsec * 40 > size) return -1;

    import_rva = *(const u32*)(opt + 96 + 8);             /* 数据目录[1] */
    if (!import_rva) return 0;
    desc_rva = import_rva;
    while (desc_rva && cnt < max) {
        u32 name_rva, oft, ft, doff, noff, i2;
        doff = rva_to_off(img, size, desc_rva);
        if (doff + 20 > size) break;
        oft      = *(const u32*)(img + doff + 0);
        name_rva = *(const u32*)(img + doff + 12);
        ft       = *(const u32*)(img + doff + 16);
        if (!oft && !name_rva && !ft) break;
        if (!name_rva) break;
        noff = rva_to_off(img, size, name_rva);
        if (noff + 24 > size) break;
        for (i2 = 0; i2 < 23 && img[noff + i2]; ++i2)
            names[cnt][i2] = (char)img[noff + i2];
        names[cnt][i2] = 0;
        ++cnt;
        desc_rva += 20;
    }
    return cnt;
}

static void win32_load_dlls32(u32 tid, const u8* img, u32 size)
{
    char names[8][24];
    int n, i;

    n = pe32_import_list(img, size, names, 8);
    if (n <= 0) {
        sys_call1(SYS_RESUME, (i64)tid);
        return;
    }
    for (i = 0; i < n; ++i) {
        char path[80];
        i32 sz;
        snprintf(path, sizeof(path), "%s/%s", WOW64_DIR, names[i]);
        sz = read_file_to_buf(path, g_dll_buf, sizeof(g_dll_buf));
        if (sz <= 0) {
            snprintf(path, sizeof(path), "%s/%s", DLL_DIR, names[i]);
            sz = read_file_to_buf(path, g_dll_buf, sizeof(g_dll_buf));
        }
        if (sz <= 0) continue;
        (void)sys_call6(SYS_LOAD_DLL32, (i64)tid,
                        (i64)(u64)(void*)g_dll_buf, (i64)sz,
                        (i64)(u64)(void*)names[i], 0, 0);
    }
    sys_call1(SYS_RESUME, (i64)tid);
}

/* 判断是不是 Windows PE 映像 */
static int is_pe_image(const u8* img, u32 size)
{
    return size >= 0x400 && img[0] == 'M' && img[1] == 'Z';
}

/* PE32（32 位）与 PE32+（64 位）的 Optional Header Magic 不同。
   32 位程序跑在兼容模式，暂时不加载 64 位 DLL（需要 32 位版本的
   kernel32.dll/msvcrt.dll），所以 VFS 跳过 DLL 装载这一步。 */
static int is_pe32_image(const u8* img, u32 size)
{
    u32 pe;
    if (size < 0x200 || img[0] != 'M' || img[1] != 'Z') return 0;
    pe = *(const u32*)(img + 0x3C);
    if (pe + 24 + 2 > size) return 0;
    return *(const u16*)(img + pe + 24) == 0x10B;
}

/* 给刚创建的进程装上依赖的 DLL，然后放行 */
static void win32_load_dlls(u32 tid, const u8* img, u32 size)
{
    char names[8][24];
    int n, i;

    n = pe_import_list(img, size, names, 8);
    if (n <= 0) {
        /* 没有依赖：直接放行 */
        sys_call1(SYS_RESUME, (i64)tid);
        return;
    }
    for (i = 0; i < n; ++i) {
        char path[80];
        i32 sz;
        u64 r;

        snprintf(path, sizeof(path), "%s/%s", DLL_DIR, names[i]);
        sz = read_file_to_buf(path, g_dll_buf, sizeof(g_dll_buf));
        if (sz <= 0) {
            /* 找不到这个 DLL：交给内核去填 IAT 时自然会失败 */
            continue;
        }
        r = (u64)sys_call6(SYS_LOAD_DLL, (i64)tid,
                           (i64)(u64)(void*)g_dll_buf, (i64)sz,
                           (i64)(u64)(void*)names[i], 0, 0);
        (void)r;
    }
    sys_call1(SYS_RESUME, (i64)tid);
}

/* ============================================================
 * 应用注册表：C:\SYSTEM\REGISTRY.DAT
 *
 * 文本格式，每行一条：key|name|value
 * VFS 负责读写（和账户库一样直接操作 FAT 簇链），内核通过
 * SYS_REG_GET / SET / DEL / LIST 把请求转发到这里。
 * ============================================================ */
#define REG_FILE   "C:\\SYSTEM\\REGISTRY.DAT"
#define REG_CACHE  2048

static char g_reg_cache[REG_CACHE];
static int  g_reg_loaded;

static void reg_load(void)
{
    i32 n;
    if (g_reg_loaded) return;
    g_reg_cache[0] = 0;
    n = read_file_to_buf(REG_FILE, (u8*)g_reg_cache, REG_CACHE - 1);
    if (n > 0) g_reg_cache[n] = 0;
    g_reg_loaded = 1;
}

static int reg_store(void)
{
    PATHINFO pi;
    NODE node;
    u32 off = 0, first = 0;
    u32 len = (u32)strlen(g_reg_cache);
    i64 w;

    path_parse(REG_FILE, &pi);
    if (fat_bind(pi.drive) != 0) return -1;
    if (resolve(&pi, &node) && node.valid && !node.is_dir) {
        u32 eoff = 0, efirst = 0;
        if (wr_locate(pi.abs, 0, &eoff, &efirst) == 1 && eoff) {
            wr_free_chain(efirst);
            wr_dir_set_cluster(eoff, 0);
            wr_dir_set_size(eoff, 0);
        }
    }
    if (wr_locate(pi.abs, 1, &off, &first) != 1) return -1;
    w = wr_write_data(&first, 0, (const u8*)g_reg_cache, len);
    if (w <= 0) return -1;
    wr_dir_set_cluster(off, first);
    wr_dir_set_size(off, (u32)w);
    g_reg_loaded = 0;
    return 0;
}

/* 把 m.data 里的多段 NUL 分隔字符串拆出来 */
static void reg_split(struct ipc_msg* m, char a[][256], u32 n)
{
    u32 k = 0, s;
    for (s = 0; s < n; ++s) {
        u32 j = 0;
        while (k < m->len && m->data[k] && j + 1 < 256)
            a[s][j++] = (char)m->data[k++];
        a[s][j] = 0;
        if (k < m->len) ++k;              /* 跳过 NUL */
    }
}

/* 键路径比较：大小写不敏感，'/' 与 '\' 等价（shell 里两种都能打） */
static char reg_norm(char c)
{
    if (c == '/') return '\\';
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

static int reg_eq(const char* a, const char* b)
{
    while (*a && *b) {
        if (reg_norm(*a) != reg_norm(*b)) return 0;
        ++a; ++b;
    }
    return *a == *b;
}

static int reg_get(const char* key, const char* name, char* out, u32 cap)
{
    char line[512];
    char* p;
    reg_load();
    out[0] = 0;
    p = g_reg_cache;
    while (*p) {
        char* e = p;
        u32 n = 0;
        char* c1;
        char* c2;
        while (*e && *e != '\n' && *e != '\r' && n < sizeof(line) - 1)
            line[n++] = *e++;
        line[n] = 0;
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
        if (!n || line[0] == '#') continue;
        c1 = strchr(line, '|');
        if (!c1) continue;
        *c1 = 0; ++c1;
        c2 = strchr(c1, '|');
        if (!c2) continue;
        *c2 = 0; ++c2;
        if (reg_eq(line, key) && strcasecmp(c1, name) == 0) {
            strncpy(out, c2, cap - 1);
            out[cap - 1] = 0;
            return (int)strlen(out);
        }
    }
    return 0;
}

/* 重建整张表：跳过 key/name 匹配的行，value 非 0 时追加新项 */
static int reg_rebuild(const char* key, const char* name, const char* value)
{
    char line[512], out[REG_CACHE];
    char tmp[512];
    char* p;
    u32 o = 0;

    reg_load();
    p = g_reg_cache;
    while (*p && o < REG_CACHE - 1) {
        char* e = p;
        u32 n = 0;
        char* c1;
        char* c2;
        while (*e && *e != '\n' && *e != '\r' && n < sizeof(line) - 1)
            line[n++] = *e++;
        line[n] = 0;
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
        if (!n) continue;
        if (line[0] == '#') {
            if (o + n + 2 < REG_CACHE) {
                memcpy(out + o, line, n); o += n; out[o++] = '\n';
            }
            continue;
        }
        strncpy(tmp, line, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = 0;
        c1 = strchr(tmp, '|');
        if (c1) {
            *c1 = 0; ++c1;
            c2 = strchr(c1, '|');
            if (c2) {
                *c2 = 0;
                if (reg_eq(tmp, key) &&
                    (!name[0] || strcasecmp(c1, name) == 0))
                    continue;             /* 删掉这一条 */
            }
        }
        if (o + n + 2 < REG_CACHE) {
            memcpy(out + o, line, n); o += n; out[o++] = '\n';
        }
    }
    if (value && key[0] && name[0] && o + 256 < REG_CACHE)
        o += (u32)snprintf(out + o, REG_CACHE - o, "%s|%s|%s\n",
                           key, name, value);
    out[o] = 0;
    strncpy(g_reg_cache, out, REG_CACHE - 1);
    g_reg_cache[REG_CACHE - 1] = 0;
    return reg_store();
}

/* ============================================================
 * 用户账户库：C:/USERS/ACCOUNTS.TXT
 *
 *   每行一个账户：name:passwd:uid:home
 *   以 # 或 ; 开头的行是注释。VFS 是文件系统与账户的守护进程，
 *   账户库由它负责读写，并据此做写权限检查：
 *   uid 0（管理员）全盘可写，其它用户只能写自己 HOME 子树。
 * ============================================================ */
#define ACC_FILE   "C:\\USERS\\ACCOUNTS.TXT"
#define ACC_CACHE  1024

static char g_acc_cache[ACC_CACHE];
static int  g_acc_loaded;

static int acc_atoi(const char* s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); ++s; }
    return v;
}

/* ============================================================
 * FS 进阶：符号链接 / 硬链接 / 文件锁 / fsck
 *
 *  FAT32 没有 symlink / hardlink 概念，这里用两条约定实现：
 *   - 符号链接：借 FAT 目录项里保留的属性位 0x40 标记，文件内容就是
 *     目标路径文本。resolve_follow() 逐级查目录时遇到它就展开目标、
 *     把剩余组件接在后面重新解析（深度上限 8，防环）。
 *   - 硬链接：多个目录项指向同一个首簇。删除/截断前用 fs_refcount()
 *     统计共享数，>1 时只删目录项、不释放簇链。
 *   - 文件锁：VFS 进程内的静态锁表（VFS 单线程串行处理，天然原子）。
 *   - fsck：递归遍历两个卷的全部目录项，检查首簇越界、簇链交叉/循环、
 *     文件大小超过链容量、FAT 里被占用却没有目录项引用的孤儿簇。
 * ============================================================ */
#define SYMLINK_ATTR   0x40
#define FSCK_BITS      (65536u / 8u)
#define MAX_FILE_LOCKS 12
#define MAX_LINK_DEPTH 8

static int fs_lock_conflict(const char* path, u32 owner, int for_write,
                            int drive, u32 first);

static u8 g_fsck_seen[FSCK_BITS];
static u32 g_fsck_firsts[1024];   /* 已出现过的首簇：同一首簇 = 合法硬链接 */
static u32 g_fsck_nfirsts;

struct file_lock {
    char path[96];
    u32  owner;
    u32  mode;               /* 0 = free, 1 = shared, 2 = exclusive */
    int  drive;              /* 文件身份：卷号 + 首簇（硬链接/符号链接共享） */
    u32  first;              /* 0 = 只有路径（文件尚不存在） */
};
static struct file_lock g_locks[MAX_FILE_LOCKS];
static int g_lock_n;

/* 从簇链读前 cap 字节 */
static u32 fs_read_chain(u32 first, u8* dst, u32 cap)
{
    u32 c = first, pos = 0;
    int guard = 0;
    while (c >= 2 && c < eoc && pos < cap && guard++ < 4096) {
        u32 n = cap - pos;
        if (n > bpc) n = bpc;
        memcpy(dst + pos, img + cluster_off(c), n);
        pos += n;
        c = fat_entry(c);
    }
    return pos;
}

/* 去掉链接目标文本两端的空白与 CR/LF/TAB（用数值避开转义麻烦） */
static void fs_trim(char* s)
{
    u32 i = 0, j = 0;
    while (s[i] == 32 || s[i] == 13 || s[i] == 10 || s[i] == 9) ++i;
    while (s[i]) s[j++] = s[i++];
    s[j] = 0;
    while (j > 0 && (s[j-1] == 32 || s[j-1] == 13 || s[j-1] == 10 ||
                     s[j-1] == 9)) s[--j] = 0;
}

/* 逐级查目录，遇到符号链接就展开。follow=0 时把链接当普通文件返回。 */
static int resolve_follow(PATHINFO* pi, NODE* node, int depth, int follow)
{
    LOC cur;
    int i;
    node->valid = 0;
    if (depth > MAX_LINK_DEPTH) return 0;
    cur.is_root = 1;
    cur.first_cluster = fat32 ? root_cluster : 0;

    if (pi->n == 0) {
        node->valid = 1; node->is_root = 1; node->is_dir = 1;
        node->first_cluster = fat32 ? root_cluster : 0;
        node->size = fat32 ? (u64)bpc : (u64)root_entries * 32;
        node->attr = 0x10;
        node->name[0] = 0;
        return 1;
    }
    for (i = 0; i < pi->n; ++i) {
        u8 e[32];
        if (!find_child(cur, pi->comp[i], e)) return 0;

        if (follow && (e[11] & SYMLINK_ATTR)) {
            char target[96], merged[192], prefix[128];
            u32 n = fs_read_chain(entry_first_cluster(e),
                                  (u8*)target, sizeof(target) - 1);
            int k, p = 0, q;
            target[n] = 0;
            fs_trim(target);
            if (!target[0]) return 0;

            /* 目标带盘符就是绝对路径；相对目标以链接所在目录为基准 */
            if (target[1] == ':') prefix[0] = 0;
            else {
                prefix[p++] = (char)(VOLUME_FIRST_LETTER + pi->drive);
                prefix[p++] = ':';
                prefix[p++] = '/';
                for (k = 0; k < i; ++k) {
                    q = 0;
                    while (pi->comp[k][q] && p + 2 < (int)sizeof(prefix))
                        prefix[p++] = pi->comp[k][q++];
                    if (p + 2 < (int)sizeof(prefix)) prefix[p++] = '/';
                }
            }
            prefix[p] = 0;
            p = 0;
            for (k = 0; prefix[k] && p + 1 < (int)sizeof(merged); ++k)
                merged[p++] = prefix[k];
            for (k = 0; target[k] && p + 1 < (int)sizeof(merged); ++k)
                merged[p++] = target[k];
            for (k = i + 1; k < pi->n; ++k) {
                q = 0;
                if (p + 1 < (int)sizeof(merged)) merged[p++] = '/';
                while (pi->comp[k][q] && p + 1 < (int)sizeof(merged))
                    merged[p++] = pi->comp[k][q++];
            }
            merged[p] = 0;
            {
                PATHINFO np;
                path_parse(merged, &np);
                if (np.bad || fat_bind(np.drive) != 0) return 0;
                return resolve_follow(&np, node, depth + 1, follow);
            }
        }

        if (i == pi->n - 1) {
            node->valid = 1; node->is_root = 0;
            node->is_dir = (e[11] & 0x10) ? 1 : 0;
            node->first_cluster = entry_first_cluster(e);
            node->size = rd32(e + 28);
            node->attr = e[11];
            make_83_name(e, node->name);
            return 1;
        }
        if (!(e[11] & 0x10)) return 0;
        cur.is_root = 0;
        cur.first_cluster = entry_first_cluster(e);
        if (cur.first_cluster < 2) return 0;
    }
    return 0;
}

/* 递归遍历一棵目录树（FAT32 根目录也是一个普通簇链） */
typedef void (*fs_walk_cb)(u8* e, u32 off, void* ctx);

static void fs_walk_tree(u32 dircl, int is_root, fs_walk_cb cb, void* ctx,
                         int depth)
{
    u32 c = (is_root && fat32) ? root_cluster : dircl;
    int guard = 0;
    if (depth > MAX_LINK_DEPTH) return;
    while (c >= 2 && c < eoc && guard++ < 4096) {
        u32 base = cluster_off(c);
        u32 i;
        for (i = 0; i + 32 <= bpc; i += 32) {
            u8* e = img + base + i;
            if (e[0] == 0x00) return;
            if (e[0] == 0xE5) continue;
            if ((e[11] & 0x0F) == 0x0F || (e[11] & 0x08)) continue;
            /* 跳过 FAT 的 "." / ".." 项：它们指回自身或父目录，
               不跳会把整棵树重复遍历，统计出成千上万个假交叉链接 */
            if (e[0] == '.' && (e[1] == ' ' || e[1] == '.')) continue;
            cb(e, base + i, ctx);
            if (e[11] & 0x10) {
                u32 sub = entry_first_cluster(e);
                if (sub >= 2) fs_walk_tree(sub, 0, cb, ctx, depth + 1);
            }
        }
        c = fat_entry(c);
    }
}

/* -------- 硬链接的引用计数 -------- */
struct ref_ctx { u32 first; int n; };

static void cb_count_ref(u8* e, u32 off, void* p)
{
    struct ref_ctx* r = (struct ref_ctx*)p;
    (void)off;
    if (!(e[11] & 0x10) && entry_first_cluster(e) == r->first) ++r->n;
}

static int fs_refcount(int drive, u32 first)
{
    struct ref_ctx r;
    if (!first || fat_bind(drive) != 0) return 1;
    r.first = first; r.n = 0;
    fs_walk_tree(0, 1, cb_count_ref, &r, 0);
    return r.n ? r.n : 1;
}

/* -------- 创建链接 -------- */
static int fs_symlink(const char* linkpath, const char* target)
{
    PATHINFO pi;
    u32 off = 0, first = 0, tlen = (u32)strlen(target);
    i64 w;

    if (!tlen || tlen > 120) return -1;
    path_parse(linkpath, &pi);
    if (pi.bad || fat_bind(pi.drive) != 0) return -1;
    if (wr_locate(pi.abs, 0, &off, &first) == 1 && off) return -2;
    if (wr_locate(pi.abs, 1, &off, &first) != 1 || !off) return -1;
    w = wr_write_data(&first, 0, (const u8*)target, tlen);
    if (w <= 0) return -1;
    wr_dir_set_cluster(off, first);
    wr_dir_set_size(off, (u32)w);
    img[off + 11] = (u8)(0x20 | SYMLINK_ATTR);
    return 0;
}

static int fs_readlink(const char* path, char* out, u32 cap)
{
    PATHINFO pi;
    NODE node;
    u32 n;
    out[0] = 0;
    path_parse(path, &pi);
    if (pi.bad || fat_bind(pi.drive) != 0) return -1;
    if (!resolve_follow(&pi, &node, 0, 0) || !node.valid) return -1;
    if (!(node.attr & SYMLINK_ATTR)) return -2;
    n = fs_read_chain(node.first_cluster, (u8*)out, cap - 1);
    out[n] = 0;
    fs_trim(out);
    return (int)strlen(out);
}

static int fs_hardlink(const char* exist, const char* newp)
{
    PATHINFO pi, np;
    NODE node;
    u32 off = 0, first = 0;

    path_parse(exist, &pi);
    if (pi.bad || !resolve(&pi, &node) || !node.valid || node.is_dir) return -1;
    if (node.attr & SYMLINK_ATTR) return -3;
    if (node.first_cluster < 2) return -1;
    path_parse(newp, &np);
    if (np.bad || np.drive != pi.drive) return -3;   /* 硬链接不能跨卷 */
    if (fat_bind(np.drive) != 0) return -1;
    if (wr_locate(np.abs, 0, &off, &first) == 1 && off) return -2;
    if (wr_locate(np.abs, 1, &off, &first) != 1 || !off) return -1;
    wr_dir_set_cluster(off, node.first_cluster);
    wr_dir_set_size(off, (u32)node.size);
    img[off + 11] = (u8)(node.attr & ~SYMLINK_ATTR);
    return 0;
}

static int fs_unlink(const char* path, u32 owner)
{
    PATHINFO pi;
    NODE node;
    u32 off = 0, first = 0;

    path_parse(path, &pi);
    if (pi.bad || fat_bind(pi.drive) != 0) return -1;
    /* follow=0：删的是链接本身，不是它指向的目标 */
    if (!resolve_follow(&pi, &node, 0, 0) || !node.valid || node.is_dir) return -1;
    if (fs_lock_conflict(pi.abs, owner, 1, pi.drive, node.first_cluster)) return -3;
    if (wr_locate(pi.abs, 0, &off, &first) != 1 || !off) return -1;
    if (fs_refcount(pi.drive, first) > 1) {
        img[off] = 0xE5;                /* 还有硬链接：只删目录项 */
        return 0;
    }
    wr_free_chain(first);
    img[off] = 0xE5;
    return 0;
}

/* -------- 文件锁 -------- */
/* 同一路径，或同一 (卷, 首簇) 都算同一个文件 —— 后者让硬链接和
   符号链接不能绕过锁（Unix 的锁本来就是加在 inode 上的）。 */
static int lock_same(const struct file_lock* l, const char* path,
                     int drive, u32 first)
{
    if (strcasecmp(l->path, path) == 0) return 1;
    if (first >= 2 && l->first == first && l->drive == drive) return 1;
    return 0;
}

static int fs_lock_conflict(const char* path, u32 owner, int for_write,
                            int drive, u32 first)
{
    int i;
    for (i = 0; i < g_lock_n; ++i) {
        struct file_lock* l = &g_locks[i];
        if (!l->mode || l->owner == owner) continue;
        if (!lock_same(l, path, drive, first)) continue;
        if (for_write || l->mode == 2) return 1;
    }
    return 0;
}

static int fs_lock_set(const char* path, u32 owner, u32 mode,
                       int drive, u32 first)
{
    int i, free_slot = -1;
    for (i = 0; i < g_lock_n; ++i) {
        struct file_lock* l = &g_locks[i];
        if (!l->mode) { if (free_slot < 0) free_slot = i; continue; }
        if (!lock_same(l, path, drive, first)) continue;
        if (!mode) {
            if (l->owner != owner) return -2;
            l->mode = 0; l->path[0] = 0;
            return 0;
        }
        if (l->owner == owner) { l->mode = mode; return 0; }
        return -2;
    }
    if (!mode) return 0;
    if (mode > 2) return -1;
    if (fs_lock_conflict(path, owner, mode == 2, drive, first)) return -2;
    if (free_slot < 0) {
        if (g_lock_n >= MAX_FILE_LOCKS) return -1;
        free_slot = g_lock_n++;
    }
    strncpy(g_locks[free_slot].path, path, sizeof(g_locks[0].path) - 1);
    g_locks[free_slot].path[sizeof(g_locks[0].path) - 1] = 0;
    g_locks[free_slot].owner = owner;
    g_locks[free_slot].mode = mode;
    g_locks[free_slot].drive = drive;
    g_locks[free_slot].first = first;
    return 0;
}

static void fs_lock_release(u32 owner, const char* path, int drive, u32 first)
{
    int i;
    for (i = 0; i < g_lock_n; ++i)
        if (g_locks[i].mode && g_locks[i].owner == owner &&
            (!path || lock_same(&g_locks[i], path, drive, first)))
            g_locks[i].mode = 0;
}

static u32 fs_lock_list(char* dst, u32 cap)
{
    u32 pos = 0;
    int i;
    dst[0] = 0;
    pos += (u32)snprintf(dst + pos, cap - pos,
                         "path                                  owner  mode\n");
    for (i = 0; i < g_lock_n; ++i) {
        struct file_lock* l = &g_locks[i];
        if (!l->mode) continue;
        pos += (u32)snprintf(dst + pos, cap - pos, "%-36s %-6u %s\n",
                             l->path, l->owner,
                             l->mode == 2 ? "exclusive" : "shared");
        if (pos + 60 >= cap) break;
    }
    return pos;
}

/* -------- fsck -------- */
struct fsck_ctx {
    u32 files, dirs, symlinks, hardlinks;
    u32 bad_first, cross, bad_size, orphan, loops, bad_name;
    u32 clusters;
};

static void cb_fsck(u8* e, u32 off, void* p)
{
    struct fsck_ctx* c = (struct fsck_ctx*)p;
    u32 first = entry_first_cluster(e);
    u32 size = rd32(e + 28);
    u32 cl = first, chain = 0;
    u32 k;
    int guard = 0;
    (void)off;

    if (e[0] < 0x20) c->bad_name++;
    if (e[11] & SYMLINK_ATTR) c->symlinks++;
    if (e[11] & 0x10) c->dirs++; else c->files++;
    if (first >= 2) {
        /* 两个目录项首簇相同 = 合法硬链接，整条链只算一次，
           否则会被误报成大片交叉链接 */
        for (k = 0; k < g_fsck_nfirsts; ++k)
            if (g_fsck_firsts[k] == first) { ++c->hardlinks; return; }
        if (g_fsck_nfirsts < 1024) g_fsck_firsts[g_fsck_nfirsts++] = first;
    }
    if (first && (first < 2 || first >= nclusters + 2)) {
        c->bad_first++;
        return;
    }
    while (cl >= 2 && cl < eoc && guard++ < 200000) {
        u32 bit = cl - 2;
        if (bit < FSCK_BITS * 8) {
            u32 by = bit >> 3, msk = 1u << (bit & 7);
            if (g_fsck_seen[by] & msk) c->cross++;
            g_fsck_seen[by] |= (u8)msk;
        }
        ++chain;
        cl = fat_entry(cl);
    }
    if (guard >= 200000) c->loops++;
    c->clusters += chain;
    if (!(e[11] & 0x10) && (u64)size > (u64)chain * bpc) c->bad_size++;
}

static u32 fs_fsck(char* dst, u32 cap)
{
    struct fsck_ctx t;
    int d, vols = 0;
    memset(&t, 0, sizeof(t));
    for (d = 0; d < VOLUME_COUNT; ++d) {
        struct fsck_ctx c;
        u32 cl;
        if (!volume_ready(d) || fat_bind(d) != 0) continue;
        ++vols;
        memset(g_fsck_seen, 0, sizeof(g_fsck_seen));
        memset(&c, 0, sizeof(c));
        g_fsck_nfirsts = 0;
        /* FAT32 根目录的簇链由 BPB_RootClus 指向，不属于任何目录项；
           先标记为已引用，否则会被当成孤儿簇 */
        {
            u32 rc = root_cluster;
            int rg = 0;
            while (rc >= 2 && rc < eoc && rg++ < 4096) {
                u32 bit = rc - 2;
                if (bit < FSCK_BITS * 8)
                    g_fsck_seen[bit >> 3] |= (u8)(1u << (bit & 7));
                rc = fat_entry(rc);
            }
        }
        fs_walk_tree(0, 1, cb_fsck, &c, 0);
        for (cl = 2; cl < nclusters + 2 && cl - 2 < FSCK_BITS * 8; ++cl) {
            u32 bit = cl - 2;
            if (wr_fat_get(cl) != 0 &&
                !(g_fsck_seen[bit >> 3] & (1u << (bit & 7)))) ++c.orphan;
        }
        t.files += c.files; t.dirs += c.dirs; t.symlinks += c.symlinks;
        t.hardlinks += c.hardlinks;
        t.bad_first += c.bad_first; t.cross += c.cross;
        t.bad_size += c.bad_size; t.orphan += c.orphan;
        t.loops += c.loops; t.bad_name += c.bad_name;
        t.clusters += c.clusters;
    }
    return (u32)snprintf(dst, cap,
        "fsck: %d volumes, %u files, %u dirs, %u symlinks, %u hardlinks\n"
        "  clusters referenced : %u\n"
        "  bad first-cluster : %u\n"
        "  cross-linked/loop : %u\n"
        "  size > chain      : %u\n"
        "  orphan clusters   : %u\n"
        "  suspicious names  : %u\n"
        "  %s\n",
        vols, t.files, t.dirs, t.symlinks, t.hardlinks, t.clusters,
        t.bad_first, t.cross + t.loops, t.bad_size, t.orphan, t.bad_name,
        (t.bad_first || t.cross || t.loops || t.bad_size || t.orphan ||
         t.bad_name) ? "result: problems found" : "result: clean");
}

/* 从 IPC 消息里取两条 NUL 分隔的字符串 */
static void msg_pair(const struct ipc_msg* m, char* a, u32 acap,
                     char* b, u32 bcap)
{
    u32 k = 0, i = 0;
    while (k < m->len && m->data[k] && i + 1 < acap) a[i++] = (char)m->data[k++];
    a[i] = 0;
    while (k < m->len && m->data[k] == 0) ++k;
    i = 0;
    while (k < m->len && m->data[k] && i + 1 < bcap) b[i++] = (char)m->data[k++];
    b[i] = 0;
}

/* 把整个账户库读进缓存 */
static void acc_load(void)
{
    PATHINFO pi;
    NODE node;
    u32 c, pos = 0, n;

    if (g_acc_loaded) return;
    g_acc_cache[0] = 0;
    path_parse(ACC_FILE, &pi);
    if (resolve(&pi, &node) && node.valid && !node.is_dir) {
        n = (u32)node.size;
        if (n > ACC_CACHE - 1) n = ACC_CACHE - 1;
        c = node.first_cluster;
        while (pos < n) {
            u32 chunk = n - pos;
            if (chunk > bpc) chunk = bpc;
            if (c < 2 || c >= nclusters + 2) break;
            memcpy(g_acc_cache + pos, img + cluster_off(c), chunk);
            pos += chunk;
            c = fat_entry(c);
        }
    }
    g_acc_cache[pos] = 0;
    g_acc_loaded = 1;
}

/* 把缓存写回文件（先截断再重写） */
static int acc_store(void)
{
    PATHINFO pi;
    NODE node;
    u32 off = 0, first = 0;
    u32 len = (u32)strlen(g_acc_cache);
    i64 w;

    path_parse(ACC_FILE, &pi);
    if (fat_bind(pi.drive) != 0) return -1;
    if (resolve(&pi, &node) && node.valid && !node.is_dir) {
        u32 eoff = 0, efirst = 0;
        if (wr_locate(pi.abs, 0, &eoff, &efirst) == 1 && eoff) {
            wr_free_chain(efirst);
            wr_dir_set_cluster(eoff, 0);
            wr_dir_set_size(eoff, 0);
        }
    }
    if (wr_locate(pi.abs, 1, &off, &first) != 1) return -1;
    w = wr_write_data(&first, 0, (const u8*)g_acc_cache, len);
    if (w <= 0) return -1;
    wr_dir_set_cluster(off, first);
    wr_dir_set_size(off, (u32)w);
    g_acc_loaded = 0;                 /* 内容变了，下次重新读 */
    return 0;
}

/* 解析一行：name:passwd:uid:home */
static int acc_parse_line(char* line, char* name, u32 ncap,
                          char* passwd, u32 pcap, u32* uid,
                          char* home, u32 hcap)
{
    char* p = line;
    u32 k = 0;

    while (*p && *p != ':' && k + 1 < ncap) { name[k++] = *p++; }
    name[k] = 0;
    if (*p != ':') return -1;
    ++p;
    k = 0;
    while (*p && *p != ':' && k + 1 < pcap) { passwd[k++] = *p++; }
    passwd[k] = 0;
    if (*p != ':') return -1;
    ++p;
    *uid = (u32)acc_atoi(p);
    while (*p && *p != ':') ++p;
    if (*p == ':') ++p;
    k = 0;
    while (*p && *p != '\r' && *p != '\n' && k + 1 < hcap) { home[k++] = *p++; }
    home[k] = 0;
    return (name[0] ? 0 : -1);
}

/* 查账户；found 非 0 时返回 1；口令不符返回 -1 */
static int acc_lookup(const char* name, char* passwd, u32 pcap,
                      u32* uid, char* home, u32 hcap, int check_pass)
{
    char line[192];
    char* p = g_acc_cache;
    int found = 0;

    acc_load();
    while (*p) {
        char* e = p;
        u32 n = 0;
        while (*e && *e != '\n' && *e != '\r' && n < sizeof(line) - 1) {
            line[n++] = *e++;
        }
        line[n] = 0;
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
        if (!n || line[0] == '#' || line[0] == ';') continue;
        {
            char nm[32], pw[32], hm[64];
            u32 id = 0;
            if (acc_parse_line(line, nm, sizeof(nm), pw, sizeof(pw),
                               &id, hm, sizeof(hm)) != 0) continue;
            if (strcasecmp(nm, name) != 0) continue;
            if (check_pass && strcmp(pw, passwd) != 0) return -1;
            if (uid) *uid = id;
            if (home) { strncpy(home, hm, hcap - 1); home[hcap - 1] = 0; }
            if (passwd) { strncpy(passwd, pw, pcap - 1); passwd[pcap - 1] = 0; }
            found = 1;
            break;
        }
    }
    return found;
}

/* 列出所有账户（不含口令）到 buf */
static int acc_list(char* buf, u32 cap)
{
    char line[192];
    char* p = g_acc_cache;
    u32 out = 0;

    acc_load();
    buf[0] = 0;
    while (*p) {
        char* e = p;
        u32 n = 0;
        while (*e && *e != '\n' && *e != '\r' && n < sizeof(line) - 1) {
            line[n++] = *e++;
        }
        line[n] = 0;
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
        if (!n || line[0] == '#' || line[0] == ';') continue;
        {
            char nm[32], pw[32], hm[64];
            u32 id = 0;
            if (acc_parse_line(line, nm, sizeof(nm), pw, sizeof(pw),
                               &id, hm, sizeof(hm)) != 0) continue;
            if (out + n + 2 < cap)
                out += (u32)snprintf(buf + out, cap - out, "%s:%u:%s\n",
                                     nm, id, hm);
        }
    }
    return (int)out;
}

/* 追加一个账户 */
static int acc_add(const char* name, const char* passwd, u32 uid,
                   const char* home)
{
    u32 len;
    acc_load();
    len = (u32)strlen(g_acc_cache);
    if (len + 128 > ACC_CACHE - 1) return -1;
    len += (u32)snprintf(g_acc_cache + len, ACC_CACHE - len, "%s:%s:%u:%s\n",
                         name, passwd, uid, home);
    return acc_store();
}

/* 删除一个账户 */
static int acc_del(const char* name)
{
    char line[192];
    char out[ACC_CACHE];
    char* p = g_acc_cache;
    u32 o = 0;
    int hit = 0;

    acc_load();
    out[0] = 0;
    while (*p) {
        char* e = p;
        u32 n = 0;
        while (*e && *e != '\n' && *e != '\r' && n < sizeof(line) - 1) {
            line[n++] = *e++;
        }
        line[n] = 0;
        while (*e == '\n' || *e == '\r') ++e;
        p = e;
        if (!n || line[0] == '#' || line[0] == ';') {
            if (!hit && o + n + 2 < ACC_CACHE) {
                memcpy(out + o, line, n);
                o += n;
                out[o++] = '\n';
            }
            continue;
        }
        {
            char nm[32], pw[32], hm[64];
            u32 id = 0;
            if (acc_parse_line(line, nm, sizeof(nm), pw, sizeof(pw),
                               &id, hm, sizeof(hm)) == 0 &&
                strcasecmp(nm, name) == 0) {
                hit = 1;
                continue;                    /* 跳过这一行 */
            }
        }
        if (o + n + 2 < ACC_CACHE) {
            memcpy(out + o, line, n);
            o += n;
            out[o++] = '\n';
        }
    }
    if (!hit) return -1;
    out[o] = 0;
    strncpy(g_acc_cache, out, ACC_CACHE - 1);
    g_acc_cache[ACC_CACHE - 1] = 0;
    return acc_store();
}

/* 查 tid 这个调用者的 uid 与 home（home 从账户库按 uid 反查） */
static int acc_of_tid(u32 tid, u32* uid, char* home, u32 hcap)
{
    struct proc_info procs[16];
    i64 n = sys_call2(SYS_PSLIST, (u64)procs, 16);
    i64 k;

    for (k = 0; k < n; ++k)
        if ((u32)procs[k].tid == tid) {
            if (uid) *uid = procs[k].sess_uid ? procs[k].sess_uid
                                               : procs[k].uid;
            if (home) {
                char line[192];
                char* p = g_acc_cache;
                u32 id = procs[k].sess_uid ? procs[k].sess_uid : procs[k].uid;
                home[0] = 0;
                acc_load();
                while (*p) {
                    char* e = p;
                    u32 n2 = 0;
                    while (*e && *e != '\n' && *e != '\r' && n2 < sizeof(line) - 1) {
                        line[n2++] = *e++;
                    }
                    line[n2] = 0;
                    while (*e == '\n' || *e == '\r') ++e;
                    p = e;
                    if (!n2 || line[0] == '#' || line[0] == ';') continue;
                    {
                        char nm[32], pw[32], hm[64];
                        u32 lid = 0;
                        if (acc_parse_line(line, nm, sizeof(nm), pw, sizeof(pw),
                                           &lid, hm, sizeof(hm)) != 0) continue;
                        if (lid == id) {
                            strncpy(home, hm, hcap - 1);
                            home[hcap - 1] = 0;
                            break;
                        }
                    }
                }
            }
            return 1;
        }
    return 0;
}

/* 写权限：uid 0 全盘可写；其它用户只能写自己 HOME 子树 */
static int acc_can_write(u32 tid, const char* abs_path)
{
    u32 uid = 0;
    char home[64];

    /* acc_of_tid 取的是「会话身份」（登录用户），没有登录时是进程属主 */
    if (!acc_of_tid(tid, &uid, home, sizeof(home))) return 1;  /* 查不到就放行 */
    if (uid == 0) return 1;
    if (!home[0]) return 0;
    {
        u32 i = 0;
        u32 hl = (u32)strlen(home);
        while (i < hl && home[i] && abs_path[i] &&
               toupper((unsigned char)home[i]) ==
               toupper((unsigned char)abs_path[i])) ++i;
        if (i != hl) return 0;
        if (abs_path[i] == '\\' || abs_path[i] == '/') return 1;
        return 0;
    }
}

int main(void)
{
    struct boot_info bi;
    struct ipc_msg m;
    int i;

    sys_call1(SYS_BOOTINFO, (u64)&bi);

    /* 内核启动期已把稀疏包展开到 RAMDISK_PHYS_BASE，并只为 VFS 进程
       建立 4 GiB 以上的 2 MiB 大页窗口（见 proc.c / vmm.c）。68 MiB
       卷组远超 6..8 MiB 的 SYS_MAP_IO 小窗口，所以这里不调用
       SYS_MAP_IO，直接使用大页窗口的虚拟地址。 */
    if (bi.ramdisk_phys != RAMDISK_PHYS_BASE
        || bi.ramdisk_size < VOLUME_COUNT * VOLUME_SIZE_BYTES) {
        for (;;) sys_call0(SYS_YIELD);   /* 卷组不完整，不对外提供服务 */
    }
    for (i = 0; i < VOLUME_COUNT; ++i) {
        vol_base[i] = (u8*)(RAMDISK_IO_BASE + (u64)i * VOLUME_SIZE_BYTES);
        cwd_of[i][0] = (char)(VOLUME_FIRST_LETTER + i);
        cwd_of[i][1] = ':';
        cwd_of[i][2] = '\\';
        cwd_of[i][3] = 0;
    }
    cur_drive = 0;
    select_drive(0);                     /* 绑定 C: 卷 */
    for (i = 0; i < 16; ++i) fd_table[i].used = 0;


    for (;;) {
        sys_call2(SYS_IPC_RECV, EP_VFS, (u64)&m);
        {
            u32 sender = m.from;
            switch (m.code) {

            /* ---- 写：fd 1/2 转发 console，其余只读文件系统返回 -1 ---- */
            case SYS_WRITE: {
                u64 fd = m.a0;
                if (fd == 1 || fd == 2) {
                    struct ipc_msg c;
                    /* 内核已把用户缓冲区内容拷进 m.data，m.len 才是有效长度；
                       m.a1 是用户态 buffer 地址，不能当长度用。 */
                    u64 wlen = (u64)m.len;
                    u32 n;
                    if (wlen > IPC_DATA_MAX) wlen = IPC_DATA_MAX;
                    n = (u32)wlen;
                    zero_msg(&c);
                    c.code = SYS_WRITE;
                    c.len = n;
                    memcpy(c.data, m.data, n);
                    sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&c);
                    reply_ok(&m, sender, c.ret);
                } else if (fd >= 3 && fd < 16 && fd_table[fd].used) {
                    /* fd>=3：写回 FAT 文件。写入点就是 fd 的当前偏移，
                       追加超过簇尾时自动分配新簇。 */
                    u32 n = (u32)m.len;
                    u32 first = fd_table[fd].first_cluster;
                    i64 w;
                    if (n > IPC_DATA_MAX) n = IPC_DATA_MAX;
                    if (fat_bind(fd_table[fd].drive) != 0) {
                        reply_ok(&m, sender, -1);
                        break;
                    }
                    w = wr_write_data(&first, fd_table[fd].pos, m.data, n);
                    if (w > 0) {
                        fd_table[fd].first_cluster = first;
                        fd_table[fd].pos += (u64)w;
                        if (fd_table[fd].pos > fd_table[fd].size)
                            fd_table[fd].size = (u32)fd_table[fd].pos;
                        if (g_fd_off[fd]) {
                            wr_dir_set_cluster(g_fd_off[fd], first);
                            wr_dir_set_size(g_fd_off[fd], fd_table[fd].size);
                        }
                    }
                    reply_ok(&m, sender, w);
                } else {
                    reply_ok(&m, sender, -1);
                }
                break;
            }

            /* ---- 读：fd 0 轮询 console，fd>=3 从 FAT 文件读 ---- */
            case SYS_READ: {
                u64 fd = m.a0;
                u64 want = (u64)m.len;   /* 内核填写的请求长度 */
                if (want > IPC_DATA_MAX) want = IPC_DATA_MAX;
                if (fd == 0) {
                    struct ipc_msg c;
                    i64 ret = 0;
                    int tries;
                    /* console 在 keyboard_byte() 之后才发 SYS_NOTIFY_INPUT，
                       所以被唤醒时字符必然已在输入队列里，一次转发就够。
                       原来轮询 8 次是给「shell 忙等」时代留的余量。 */
                    for (tries = 0; tries < 1; ++tries) {
                        zero_msg(&c);
                        c.code = SYS_READ;
                        sys_call2(SYS_IPC_CALL, EP_CONSOLE, (u64)&c);
                        if (c.ret == 1) {
                            m.data[0] = c.data[0];
                            m.len = 1;
                            ret = 1;
                            break;
                        }
                        sys_call0(SYS_YIELD);
                    }
                    if (ret == 0) m.len = 0;
                    reply_ok(&m, sender, ret);
                } else if (fd >= 3 && fd < 16 && fd_table[fd].used) {
                    i64 n;
                    /* 该文件可能位于另一个卷：按打开时记录的盘符重新绑定 */
                    if (fat_bind(fd_table[fd].drive) != 0) {
                        m.len = 0;
                        reply_ok(&m, sender, -1);
                        break;
                    }
                    n = fat_pread(&fd_table[fd], fd_table[fd].pos, m.data, want);
                    if (n < 0) n = 0;
                    m.len = (u32)n;
                    fd_table[fd].pos += (u64)n;
                    reply_ok(&m, sender, n);   /* 0 表示 EOF */
                } else {
                    m.len = 0;
                    reply_ok(&m, sender, -1);
                }
                break;
            }

            /* ---- 打开文件（支持 O_CREAT / O_TRUNC / 写） ---- */
            case SYS_OPEN: {
                char path[64];
                PATHINFO pi;
                NODE node;
                u32 flags = (u32)m.a1;
                i64 ret = -1;
                msg_string(&m, path, sizeof(path));
                path_parse(path, &pi);
                /* 写权限：普通用户只能写自己 HOME 子树里的文件 */
                if ((flags & (O_WRONLY | O_RDWR | O_TRUNC | O_CREAT)) &&
                    !acc_can_write(sender, pi.abs)) {
                    reply_ok(&m, sender, -2);
                    break;
                }
                /* 符号链接本身不可写：写会覆盖链接目录项的首簇/大小，
                   把链接变成普通文件。要写目标请用目标路径。 */
                if (flags & (O_WRONLY | O_RDWR | O_TRUNC | O_CREAT)) {
                    NODE raw;
                    if (fat_bind(pi.drive) == 0 &&
                        resolve_follow(&pi, &raw, 0, 0) && raw.valid &&
                        (raw.attr & SYMLINK_ATTR)) {
                        reply_ok(&m, sender, -5);
                        break;
                    }
                }
                if (resolve(&pi, &node) && node.valid
                    && !node.is_dir && !node.is_root) {
                    int j;
                    u32 off = 0, first = node.first_cluster;
                    /* 文件锁按最终文件身份判断：符号链接展开后也能挡住 */
                    if (fs_lock_conflict(pi.abs, sender,
                            (flags & (O_WRONLY | O_RDWR | O_TRUNC | O_CREAT)) ? 1 : 0,
                            pi.drive, node.first_cluster)) {
                        reply_ok(&m, sender, -3);
                        break;
                    }
                    /* 记录目录项位置：写入时要靠它更新首簇与文件大小 */
                    if (flags & (O_WRONLY | O_RDWR | O_TRUNC | O_CREAT))
                        (void)wr_locate(pi.abs, 0, &off, &first);
                    if ((flags & O_TRUNC) && off) {
                        /* 还有别的硬链接指向这条簇链时不能截断，
                           否则另一个名字看到的内容会一起消失 */
                        if (fs_refcount(pi.drive, first) > 1) {
                            reply_ok(&m, sender, -4);
                            break;
                        }
                        if (fat_bind(pi.drive) == 0) {
                            wr_free_chain(first);
                            first = 0;
                            wr_dir_set_cluster(off, 0);
                            wr_dir_set_size(off, 0);
                        }
                    }
                    for (j = 3; j < 16; ++j) {
                        if (!fd_table[j].used) {
                            fd_table[j].used = 1;
                            fd_table[j].drive = pi.drive;
                            fd_table[j].first_cluster = first;
                            fd_table[j].size = (flags & O_TRUNC) ? 0 : node.size;
                            fd_table[j].pos = 0;
                            strncpy(fd_table[j].name, node.name, 12);
                            fd_table[j].name[12] = 0;
                            strncpy(fd_table[j].path, pi.abs, sizeof(fd_table[j].path) - 1);
                            fd_table[j].path[sizeof(fd_table[j].path) - 1] = 0;
                            g_fd_off[j] = off;
                            ret = j;
                            break;
                        }
                    }
                } else if (flags & O_CREAT) {
                    u32 off = 0, first = 0;
                    /* 文件还不存在，只能按路径查锁 */
                    if (fs_lock_conflict(pi.abs, sender, 1, pi.drive, 0)) {
                        reply_ok(&m, sender, -3);
                        break;
                    }
                    if (wr_locate(pi.abs, 1, &off, &first) == 1) {
                        int j;
                        for (j = 3; j < 16; ++j) {
                            if (!fd_table[j].used) {
                                fd_table[j].used = 1;
                                fd_table[j].drive = pi.drive;
                                fd_table[j].first_cluster = first;
                                fd_table[j].size = 0;
                                fd_table[j].pos = 0;
                                fd_table[j].name[0] = 0;
                                strncpy(fd_table[j].path, pi.abs, sizeof(fd_table[j].path) - 1);
                                fd_table[j].path[sizeof(fd_table[j].path) - 1] = 0;
                                g_fd_off[j] = off;
                                ret = j;
                                break;
                            }
                        }
                    }
                }
                reply_ok(&m, sender, ret);
                break;
            }

            /* ---- 关闭文件 ---- */
            case SYS_CLOSE: {
                u64 fd = m.a0;
                i64 ret = -1;
                if (fd >= 3 && fd < 16 && fd_table[fd].used) {
                    /* 关闭时自动释放本进程在这个路径上的锁 */
                    if (g_lock_n) fs_lock_release(sender, fd_table[fd].path,
                                                  fd_table[fd].drive,
                                                  fd_table[fd].first_cluster);
                    fd_table[fd].used = 0;
                    ret = 0;
                }
                reply_ok(&m, sender, ret);
                break;
            }

            /* ---- lseek（简单实现，非必须） ---- */
            case SYS_LSEEK: {
                u64 fd = m.a0;
                i64 offv = (i64)m.a1;
                u64 whence = m.a2;
                i64 ret = -1;
                if (fd >= 3 && fd < 16 && fd_table[fd].used) {
                    u64 np;
                    if (whence == 0)      np = (u64)offv;
                    else if (whence == 1) np = (u64)((i64)fd_table[fd].pos + offv);
                    else                  np = (u64)((i64)fd_table[fd].size + offv);
                    fd_table[fd].pos = np;
                    ret = (i64)np;
                }
                reply_ok(&m, sender, ret);
                break;
            }

            /* ---- 枚举目录：Windows dir 风格文本，游标分页输出 ---- */
            case SYS_READDIR: {
                char path[64], line[96];
                PATHINFO pi;
                NODE node;
                DIR_PACKER pk;
                LOC loc;
                DIR_ITER it;
                u8 e[32];
                char nm[16];

                pk.m      = &m;
                pk.cursor = (u32)m.a3;   /* 起始行号，首包为 0 */
                pk.idx    = 0;
                pk.pos    = 0;
                pk.more   = 0;

                msg_string(&m, path, sizeof(path));
                if (path[0] == 0) strcpy(path, cwd_of[cur_drive]);
                path_parse(path, &pi);
                if (!resolve(&pi, &node) || !node.is_dir) {
                    reply_ok(&m, sender, -1);
                    break;
                }

                loc.is_root = node.is_root;
                loc.first_cluster = node.first_cluster;
                dir_iter_init(&it, loc);

                snprintf(line, sizeof(line), " Directory of %s\r\n", pi.abs);
                if (!emit_line(&pk, line)) goto dir_packed;
                if (!emit_line(&pk, "\r\n")) goto dir_packed;
                if (!emit_line(&pk, "2026-11-14  10:00    <DIR>       .\r\n"))
                    goto dir_packed;
                if (!emit_line(&pk, "2026-11-14  10:00    <DIR>       ..\r\n"))
                    goto dir_packed;
                while (dir_next(&it, e)) {
                    make_83_name(e, nm);
                    if (e[11] & 0x10)
                        snprintf(line, sizeof(line),
                                 "2026-11-14  10:00    <DIR>       %s\r\n", nm);
                    else
                        snprintf(line, sizeof(line),
                                 "2026-11-14  10:00    %10u %s\r\n",
                                 (unsigned)rd32(e + 28), nm);
                    if (!emit_line(&pk, line)) break;
                }

dir_packed:
                m.data[pk.pos] = 0;
                m.len = pk.pos;
                m.a2  = pk.more ? 1 : 0;   /* 还有后续包 */
                m.a3  = pk.idx;            /* 下一包的起始行号 */
                reply_ok(&m, sender, (i64)pk.pos);
                break;
            }

            /* ---- 切换目录 / 切换驱动器 ----
             *  空路径     查询当前盘的 cwd
             *  "D:"       切换当前驱动器（CMD 的 D: 命令）
             *  "D:\DATA"  只改 D: 的当前目录，当前驱动器不变（CMD 行为）
             */
            case SYS_CHDIR: {
                char path[64];
                PATHINFO pi;
                NODE node;
                i64 ret = -1;
                msg_string(&m, path, sizeof(path));
                if (path[0] == 0) {
                    put_reply_string(&m, cwd_of[cur_drive], IPC_DATA_MAX - 1);
                    ret = 0;
                } else if (path[1] == ':' && path[2] == 0) {
                    int d = drive_index(path[0]);
                    if (volume_ready(d) && select_drive(d) == 0) {
                        put_reply_string(&m, cwd_of[cur_drive], IPC_DATA_MAX - 1);
                        ret = 0;
                    }
                } else {
                    path_parse(path, &pi);
                    if (resolve(&pi, &node) && node.valid && node.is_dir) {
                        strncpy(cwd_of[pi.drive], pi.abs, 63);
                        cwd_of[pi.drive][63] = 0;
                        put_reply_string(&m, cwd_of[cur_drive], IPC_DATA_MAX - 1);
                        ret = 0;
                    }
                }
                reply_ok(&m, sender, ret);
                break;
            }

            /* ---- 查询文件信息 ---- */
            case SYS_STAT: {
                char path[64];
                char tmp[64];
                PATHINFO pi;
                NODE node;
                i64 ret = -1;
                msg_string(&m, path, sizeof(path));
                path_parse(path, &pi);
                if (resolve(&pi, &node) && node.valid) {
                    snprintf(tmp, sizeof(tmp), "size=%u attr=%x",
                             (unsigned)node.size, (unsigned)node.attr);
                    put_reply_string(&m, tmp, IPC_DATA_MAX - 1);
                    ret = 0;
                }
                reply_ok(&m, sender, ret);
                break;
            }

            /* ---- 卷标与序列号（VOL / DIR 共用）；data 可带盘符或路径 ---- */
            case MSG_VOLUME: {
                char path[64], label[16], serial[16], drv[2], tmp[80];
                int d = cur_drive;
                msg_string(&m, path, sizeof(path));
                if (path[0]) {
                    PATHINFO pi;
                    path_parse(path, &pi);
                    if (!pi.bad && volume_ready(pi.drive)) d = pi.drive;
                }
                volume_label(d, label);
                volume_serial(d, serial);
                drv[0] = (char)(VOLUME_FIRST_LETTER + d);
                drv[1] = 0;
                snprintf(tmp, sizeof(tmp),
                         " Volume in drive %s is %s\r\n"
                         " Volume Serial Number is %s\r\n",
                         drv, label, serial);
                put_reply_string(&m, tmp, IPC_DATA_MAX - 1);
                reply_ok(&m, sender, 0);
                break;
            }

            /* ---- 运行程序：从 FAT 读出 PE32+ 映像，交给内核装载 ---- */
            case SYS_EXECVE: {
                char path[64];
                char name[16];
                char cmdline[USER_ARGS_MAX];
                u64 cmd_uva;
                PATHINFO pi;
                NODE node;
                const char* base;
                char* q;
                u64 uva;
                i64 tid = -1;
                msg_string(&m, path, sizeof(path));
                /* data 布局 = "路径" 0 "命令行" 0；第二段缺省表示无参数。
                   命令行留在 VFS 自己的栈上，内核按用户指针从本进程拷走。 */
                cmdline[0] = 0;
                cmd_uva = 0;
                {
                    u32 pn = (u32)strnlen((const char*)m.data, IPC_DATA_MAX);
                    if (pn + 1 < m.len && pn + 1 < IPC_DATA_MAX) {
                        u32 i2 = 0;
                        const char* s2 = (const char*)m.data + pn + 1;
                        while (s2[i2] && i2 + 1 < sizeof(cmdline)
                               && pn + 1 + i2 < m.len) {
                            cmdline[i2] = s2[i2];
                            ++i2;
                        }
                        cmdline[i2] = 0;
                        if (i2) cmd_uva = (u64)(u64*)(void*)cmdline;
                    }
                }
                path_parse(path, &pi);
                if (!(resolve(&pi, &node) && node.valid && !node.is_dir)) {
                    tid = -2;                     /* 找不到 / 是目录 */
                } else if (node.size < 0x400 || node.size > MAX_EXEC_IMAGE) {
                    tid = -3;                     /* 大小不像可执行文件 */
                } else {
                    u64 uva_img = exec_image_addr(&node);
                    if (!uva_img) {
                        tid = -4;                 /* 簇链坏了 / 文件超大 */
                    } else {
                        /* basename 只作为进程名，内核完全不解析路径 */
                        base = path;
                        for (q = path; *q; ++q)
                            if (*q == '\\' || *q == '/') base = q + 1;
                        to_83_upper(base, name);
                        /* 第 5 个参数带上「真正的发起者 tid」，
                           内核据此继承登录身份（调用者其实是 VFS） */
                        tid = sys_call6(SYS_SPAWN_IMAGE, (i64)uva_img,
                                        (i64)node.size, (i64)(u64)name,
                                        (i64)cmd_uva, (i64)sender, 0);
                        if (tid < 0) {
                            tid = (tid == -2) ? -6 : -5;
                        }
                        else if (is_pe_image((const u8*)(u64)uva_img, node.size)
                                 && !is_pe32_image((const u8*)(u64)uva_img,
                                                   node.size)) {
                            /* 64 位 Windows 映像：装上依赖的 DLL 之后再放行。
                               注意要看的是「文件头」而不是卷首——文件在卷里
                               并不位于卷的第一个簇。 */
                            win32_load_dlls((u32)tid, (const u8*)(u64)uva_img,
                                            node.size);
                        }
                        else if (is_pe32_image((const u8*)(u64)uva_img,
                                               node.size)) {
                            /* 32 位 Windows 映像：装 32 位 DLL、填 4 字节 IAT */
                            win32_load_dlls32((u32)tid,
                                              (const u8*)(u64)uva_img,
                                              node.size);
                        }
                    }
                }
                reply_ok(&m, sender, tid);
                break;
            }

            case SYS_USER_AUTH: {
                /* data = "name\0passwd\0" */
                char nm[32], pw[32], hm[64];
                u32 id = 0;
                u32 k = 0, n = (u32)m.len;
                while (k < n && m.data[k]) ++k;
                {
                    u32 i = 0;
                    while (i < k && i + 1 < sizeof(nm)) { nm[i] = m.data[i]; ++i; }
                    nm[i] = 0;
                    i = 0;
                    while (k + 1 + i < n && m.data[k + 1 + i] &&
                           i + 1 < sizeof(pw)) {
                        pw[i] = m.data[k + 1 + i];
                        ++i;
                    }
                    pw[i] = 0;
                }
                if (acc_lookup(nm, pw, sizeof(pw), &id, hm, sizeof(hm), 1) <= 0) {
                    reply_ok(&m, sender, -1);
                    break;
                }
                reply_ok(&m, sender, (i64)id);
                break;
            }
            case SYS_USER_ADD: {
                /* data = "name\0passwd\0home\0" */
                char nm[32], pw[32], hm[64];
                u32 k = 0, n = (u32)m.len, seg = 0;
                u32 id = 0;
                nm[0] = pw[0] = hm[0] = 0;
                while (k < n && seg < 3) {
                    char* dst = (seg == 0) ? nm : (seg == 1) ? pw : hm;
                    u32 cap = (seg == 0) ? sizeof(nm) : (seg == 1) ? sizeof(pw) : sizeof(hm);
                    u32 i = 0;
                    while (k < n && m.data[k] && i + 1 < cap) dst[i++] = m.data[k++];
                    dst[i] = 0;
                    if (k < n && !m.data[k]) ++k;    /* 跳过段尾 NUL，别多跳 */
                    ++seg;
                }
                if (!nm[0] || !pw[0]) { reply_ok(&m, sender, -1); break; }
                if (acc_lookup(nm, (char*)0, 0, &id, (char*)0, 0, 0) > 0) {
                    reply_ok(&m, sender, -2);   /* 已存在 */
                    break;
                }
                id = 1000;
                if (!hm[0]) snprintf(hm, sizeof(hm), "C:\\USERS\\%s", nm);
                if (acc_add(nm, pw, id, hm) != 0) {
                    reply_ok(&m, sender, -1);
                    break;
                }
                /* 给新用户建 HOME 目录（已存在就忽略） */
                {
                    PATHINFO pi2;
                    char habs[128];
                    path_parse(hm, &pi2);
                    strncpy(habs, pi2.abs, sizeof(habs) - 1);
                    habs[sizeof(habs) - 1] = 0;
                    (void)vfs_mkdir(habs);
                }
                reply_ok(&m, sender, (i64)id);
                break;
            }
            case SYS_USER_DEL: {
                char nm[32];
                u32 i = 0;
                while (i < m.len && m.data[i] && i + 1 < sizeof(nm)) {
                    nm[i] = (char)m.data[i];
                    ++i;
                }
                nm[i] = 0;
                reply_ok(&m, sender, (i64)acc_del(nm));
                break;
            }
            case SYS_USER_LIST: {
                char buf[ACC_CACHE];
                int n = acc_list(buf, sizeof(buf));
                if (n > 0 && m.a1) {
                    u32 copy = (u32)n;
                    if (copy > IPC_DATA_MAX - 1) copy = IPC_DATA_MAX - 1;
                    memcpy(m.data, buf, copy);
                    m.data[copy] = 0;
                    m.len = copy;
                }
                reply_ok(&m, sender, n);
                break;
            }

            /* ---- 应用注册表 ---- */
            case SYS_REG_GET: {
                char seg[2][256], val[256];
                i64 n;
                reg_split(&m, seg, 2);
                n = reg_get(seg[0], seg[1], val, sizeof(val));
                if (n > 0) {
                    u32 c = (u32)n;
                    if (c > IPC_DATA_MAX - 1) c = IPC_DATA_MAX - 1;
                    memcpy(m.data, val, c);
                    m.data[c] = 0;
                    m.len = c;
                }
                reply_ok(&m, sender, n);
                break;
            }
            case SYS_REG_SET: {
                char seg[3][256];
                reg_split(&m, seg, 3);
                reply_ok(&m, sender,
                         (!seg[0][0] || !seg[1][0]) ? -1
                             : reg_rebuild(seg[0], seg[1], seg[2]));
                break;
            }
            case SYS_REG_DEL: {
                char seg[2][256];
                reg_split(&m, seg, 2);
                reply_ok(&m, sender,
                         reg_rebuild(seg[0], seg[1], (const char*)0));
                break;
            }
            case SYS_REG_LIST: {
                u32 n;
                reg_load();
                n = (u32)strlen(g_reg_cache);
                if (n > IPC_DATA_MAX - 1) n = IPC_DATA_MAX - 1;
                memcpy(m.data, g_reg_cache, n);
                m.data[n] = 0;
                m.len = n;
                reply_ok(&m, sender, (i64)n);
                break;
            }

            /* ---- FS 进阶：链接 / 文件锁 / fsck ---- */
            case SYS_SYMLINK:
            case SYS_LINK: {
                char a[96], b[128];
                int r;
                msg_pair(&m, a, sizeof(a), b, sizeof(b));
                if (!a[0] || !b[0]) { reply_ok(&m, sender, -1); break; }
                /* shell 统一传 (target, link)：
                   符号链接是 fs_symlink(链接名, 目标)，硬链接是 fs_hardlink(原名, 新名) */
                r = (m.code == SYS_SYMLINK) ? fs_symlink(b, a)
                                            : fs_hardlink(a, b);
                reply_ok(&m, sender, (i64)r);
                break;
            }
            case SYS_READLINK: {
                char path[96], text[160];
                int n;
                msg_string(&m, path, sizeof(path));
                n = fs_readlink(path, text, sizeof(text));
                if (n < 0) put_reply_string(&m, "", IPC_DATA_MAX - 1);
                else put_reply_string(&m, text, IPC_DATA_MAX - 1);
                reply_ok(&m, sender, (i64)n);
                break;
            }
            case SYS_UNLINK: {
                char path[96];
                msg_string(&m, path, sizeof(path));
                reply_ok(&m, sender, (i64)fs_unlink(path, sender));
                break;
            }
            case SYS_LOCKFILE: {
                char path[96];
                msg_string(&m, path, sizeof(path));
                if (!path[0]) { reply_ok(&m, sender, -1); break; }
                {
                    PATHINFO pi;
                    NODE node;
                    path_parse(path, &pi);
                    if (pi.bad) { reply_ok(&m, sender, -1); break; }
                    (void)resolve(&pi, &node);
                    reply_ok(&m, sender,
                             (i64)fs_lock_set(pi.abs, sender, (u32)m.a1,
                                              pi.drive,
                                              node.valid ? node.first_cluster : 0));
                }
                break;
            }
            case SYS_LOCKLIST: {
                char text[IPC_DATA_MAX];
                u32 n = fs_lock_list(text, sizeof(text));
                put_reply_string(&m, text, IPC_DATA_MAX - 1);
                reply_ok(&m, sender, (i64)n);
                break;
            }
            case SYS_FSCK: {
                char text[IPC_DATA_MAX];
                u32 n = fs_fsck(text, sizeof(text));
                put_reply_string(&m, text, IPC_DATA_MAX - 1);
                reply_ok(&m, sender, (i64)n);
                break;
            }

            /* ---- 直接回复 ---- */
            case SYS_GETPID:
                reply_ok(&m, sender, (i64)sender);
                break;

            case SYS_EXIT:
                reply_ok(&m, sender, 0);      /* VFS 服务本身不退出 */
                break;

            default:
                reply_ok(&m, sender, -1);
                break;
            }
        }
    }
    return 0;   /* 永不返回 */
}
