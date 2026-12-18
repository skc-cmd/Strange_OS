/*
 * efiload.c - StrangeOS UEFI 引导加载器（PE32+ / EFI_APPLICATION）
 *
 * 注意：这不是操作系统本体，只是两条引导链中的一条。
 * 它把与 BIOS 引导扇区完全相同的 PAYLOAD.BIN 放到物理 0x100000，
 * 填写 boot_info，ExitBootServices 后跳进同一个微内核。
 *
 * 内核本体在 kernel/ 目录，是纯裸机代码，不依赖 UEFI 固件服务。
 */
#include "../efi.h"
#include "../include/osdefs.h"

/* UEFI 枚举值（efi.h 里的 EFI_LOADER_DATA 定义不准确，这里显式给出） */
#define EFI_ALLOCATE_ANY_PAGES   0
#define EFI_ALLOCATE_ADDRESS     2
#define EFI_MEM_LOADER_DATA      2
#define EFI_CONVENTIONAL_MEMORY  7

typedef struct {
    UINT32 Type;
    EFI_PHYSICAL_ADDRESS PhysicalStart;
    EFI_PHYSICAL_ADDRESS VirtualStart;
    UINT64 NumberOfPages;
    UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

static EFI_SYSTEM_TABLE* gST;
static EFI_BOOT_SERVICES* gBS;

/* ---------------------------------------------------------------
 * 极简控制台输出：固件退出前可用
 * --------------------------------------------------------------- */
static void efi_print(const char* s)
{
    CHAR16 buf[2];
    buf[1] = 0;
    if (!gST || !gST->ConOut)
        return;
    for (; s && *s; ++s) {
        buf[0] = (CHAR16)(unsigned char)*s;
        gST->ConOut->OutputString(gST->ConOut, buf);
    }
}

static void efi_print_hex(UINT64 v)
{
    static const char hex[] = "0123456789ABCDEF";
    CHAR16 buf[19];              /* '0','x' + 16 hex + NUL */
    int i;
    buf[0] = L'0';
    buf[1] = L'x';
    for (i = 0; i < 16; ++i)
        buf[2 + i] = (CHAR16)hex[(v >> ((15 - i) * 4)) & 0xF];
    buf[18] = 0;
    if (gST && gST->ConOut)
        gST->ConOut->OutputString(gST->ConOut, buf);
}

/* ---------------------------------------------------------------
 * 从本加载器所在的 FAT 卷读取 PAYLOAD.BIN 到固定物理地址
 * --------------------------------------------------------------- */
static EFI_STATUS load_payload(EFI_HANDLE image, UINT64* out_size,
                               UINT64* out_staging)
{
    static const EFI_GUID guidLoadedImage = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    static const EFI_GUID guidSfs = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    static const EFI_GUID guidFileInfo = EFI_FILE_INFO_ID;

    EFI_LOADED_IMAGE_PROTOCOL* li = NULL;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* sfs = NULL;
    EFI_FILE_PROTOCOL* root = NULL;
    EFI_FILE_PROTOCOL* file = NULL;
    EFI_FILE_INFO* info;
    UINT8 info_buf[512];
    UINTN info_size, read_size;
    UINT64 file_size, phys;
    UINTN pages;
    EFI_STATUS st;

    st = gBS->HandleProtocol(image, (EFI_GUID*)&guidLoadedImage, (VOID**)&li);
    if (EFI_ERROR(st) || !li)
        return EFI_LOAD_ERROR;

    st = gBS->HandleProtocol(li->DeviceHandle, (EFI_GUID*)&guidSfs, (VOID**)&sfs);
    if (EFI_ERROR(st) || !sfs)
        return EFI_LOAD_ERROR;

    st = sfs->OpenVolume(sfs, &root);
    if (EFI_ERROR(st))
        return st;

    st = root->Open(root, &file, (CHAR16*)L"PAYLOAD.BIN",
                    EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(st) || !file) {
        efi_print("EFI: PAYLOAD.BIN not found on boot volume.\r\n");
        return EFI_NOT_FOUND;
    }

    info_size = sizeof(info_buf);
    st = file->GetInfo(file, (EFI_GUID*)&guidFileInfo, &info_size, info_buf);
    if (EFI_ERROR(st)) {
        efi_print("EFI: GetInfo failed.\r\n");
        return st;
    }
    info = (EFI_FILE_INFO*)info_buf;
    file_size = info->FileSize;

    /* 0x100000 在真实固件/OVMF 上通常已被 boot services 占用，
       AllocateAddress 会失败。先读到任意空闲页作暂存，等
       ExitBootServices 之后再把整份 PAYLOAD 搬到 0x100000。 */
    phys = 0;
    pages = (UINTN)((file_size + EFI_PAGE_SIZE - 1) / EFI_PAGE_SIZE);
    st = gBS->AllocatePages(EFI_ALLOCATE_ANY_PAGES, EFI_MEM_LOADER_DATA,
                            pages, &phys);
    if (EFI_ERROR(st) || !phys) {
        efi_print("EFI: cannot allocate staging memory for PAYLOAD.\r\n");
        return EFI_LOAD_ERROR;
    }

    read_size = (UINTN)file_size;
    st = file->Read(file, &read_size, (VOID*)(UINTN)phys);
    if (EFI_ERROR(st) || read_size != (UINTN)file_size) {
        efi_print("EFI: short read of PAYLOAD.BIN.\r\n");
        return EFI_LOAD_ERROR;
    }

    file->Close(file);
    root->Close(root);
    *out_size = file_size;
    *out_staging = phys;
    return EFI_SUCCESS;
}

/* ---------------------------------------------------------------
 * GOP 图形输出：选一个 >= 640x400 的线性帧缓冲模式，把帧缓冲信息
 * 写进 boot_info。OVMF 的 ConOut 是图形模拟，硬件 VGA 文本缓冲
 * 0xB8000 不可见；ring3 console 拿到这里的信息后直接画点阵字体，
 * 于是 UEFI 屏幕上同样能看到完整的 CMD 界面。
 * --------------------------------------------------------------- */
static EFI_STATUS gop_init(struct gop_info* out)
{
    static const EFI_GUID guidGop = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = NULL;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE* md;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* mi;
    EFI_STATUS st;
    UINT32 m, chosen = 0, best_area = 0;
    int found = 0;
    u8* p = (u8*)out;
    UINTN k;

    for (k = 0; k < sizeof(struct gop_info); ++k) p[k] = 0;

    st = gBS->LocateProtocol((EFI_GUID*)&guidGop, NULL, (VOID**)&gop);
    if (EFI_ERROR(st) || !gop || !gop->Mode)
        return EFI_NOT_FOUND;

    /* 自动扫描屏幕：遍历 GOP 全部模式，选面积最大的 32bpp 线性帧缓冲。
       不硬编码任何分辨率——显卡/EDID 提供多大就用多大。 */
    for (m = 0; m < gop->Mode->MaxMode; ++m) {
        UINTN sz = 0;
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* info = NULL;
        UINT32 area;
        if (EFI_ERROR(gop->QueryMode(gop, m, &sz, &info)) || !info) continue;
        if (info->PixelFormat == PixelBltOnly) continue;
        if (info->HorizontalResolution < 640 || info->VerticalResolution < 400)
            continue;
        /* 排除正方形/竖屏模式：BIOS VBE 扫描拿到的是最大宽屏模式，
           两边都按「最大宽屏」取舍，结果才会一致（EDID 提供多大用多大）。 */
        if (info->HorizontalResolution * 4 < info->VerticalResolution * 5)
            continue;
        area = info->HorizontalResolution * info->VerticalResolution;
        if (area > best_area) { best_area = area; chosen = m; found = 1; }
    }
    if (!found)
        return EFI_UNSUPPORTED;

    if (gop->Mode->Mode != chosen) {
        st = gop->SetMode(gop, chosen);
        if (EFI_ERROR(st)) return st;
    }

    md = gop->Mode;
    mi = md ? md->Info : NULL;
    if (!mi || !md->FrameBufferBase || !md->FrameBufferSize
        || mi->PixelFormat == PixelBltOnly)
        return EFI_UNSUPPORTED;

    out->fb_phys   = (u64)md->FrameBufferBase;
    out->fb_size   = (u64)md->FrameBufferSize;
    out->width     = (u32)mi->HorizontalResolution;
    out->height    = (u32)mi->VerticalResolution;
    out->stride    = (u32)mi->PixelsPerScanLine;
    out->format    = (u32)mi->PixelFormat;
    out->red_mask  = (u32)mi->PixelInformation.RedMask;
    out->green_mask = (u32)mi->PixelInformation.GreenMask;
    out->blue_mask  = (u32)mi->PixelInformation.BlueMask;
    out->reserved_mask = (u32)mi->PixelInformation.ReservedMask;
    out->map_offset = out->fb_phys & 0x1FFFFFull;

    efi_print("EFI: GOP framebuffer ");
    efi_print_hex(out->fb_phys);
    efi_print(" mode=");
    efi_print_hex(out->width);
    efi_print("x");
    efi_print_hex(out->height);
    efi_print("\r\n");
    return EFI_SUCCESS;
}

/* ---------------------------------------------------------------
 * 标准 ExitBootServices 流程：取内存映射 -> 计算可用内存 -> 退出
 * --------------------------------------------------------------- */
static EFI_STATUS exit_boot(EFI_HANDLE image, UINT64* upper_kb)
{
    UINTN map_size = 0, map_key = 0, desc_size = 0, i;
    UINT32 desc_ver = 0;
    UINT8 map_buf[16 * 1024];
    VOID* map = map_buf;
    EFI_STATUS st;

    *upper_kb = 0;

    map_size = sizeof(map_buf);
    st = gBS->GetMemoryMap(&map_size, map, &map_key, &desc_size, &desc_ver);
    if (EFI_ERROR(st)) {
        efi_print("EFI: GetMemoryMap failed.\r\n");
        return st;
    }

    for (i = 0; i + desc_size <= map_size; i += desc_size) {
        EFI_MEMORY_DESCRIPTOR* d = (EFI_MEMORY_DESCRIPTOR*)(map_buf + i);
        if (d->Type == EFI_CONVENTIONAL_MEMORY)
            *upper_kb += (d->NumberOfPages * EFI_PAGE_SIZE) / 1024;
    }

    st = gBS->ExitBootServices(image, map_key);
    if (EFI_ERROR(st)) {
        /* 某些固件要求再取一次映射后立即重试 */
        map_size = sizeof(map_buf);
        st = gBS->GetMemoryMap(&map_size, map, &map_key, &desc_size, &desc_ver);
        if (!EFI_ERROR(st))
            st = gBS->ExitBootServices(image, map_key);
    }
    return st;
}

/* ---------------------------------------------------------------
 * 入口
 * --------------------------------------------------------------- */
EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable)
{
    struct boot_info* bi;
    UINT64 payload_size = 0, upper_kb = 0, staging = 0;
    EFI_STATUS st;
    UINT64 entry;

    gST = SystemTable;
    gBS = SystemTable ? SystemTable->BootServices : NULL;
    if (!gBS)
        return EFI_LOAD_ERROR;

    efi_print("StrangeOS: UEFI boot (EFI loader -> bare-metal microkernel)\r\n");

    st = load_payload(ImageHandle, &payload_size, &staging);
    if (EFI_ERROR(st)) {
        efi_print("EFI: payload load failed, status=");
        efi_print_hex(st);
        efi_print("\r\n");
        return st;
    }

    bi = (struct boot_info*)(UINTN)staging;
    if (bi->magic != PAYLOAD_MAGIC || bi->version != PAYLOAD_VERSION) {
        efi_print("EFI: bad PAYLOAD header.\r\n");
        return EFI_LOAD_ERROR;
    }
    if (!bi->kernel_entry) {
        efi_print("EFI: kernel entry is null.\r\n");
        return EFI_LOAD_ERROR;
    }

    efi_print("EFI: payload staged size=");
    efi_print_hex(payload_size);
    efi_print(" bytes, modules=");
    efi_print_hex(bi->module_count);
    efi_print("\r\n");

    /* 必须在 ExitBootServices 之前：LocateProtocol / SetMode 都是 boot
       service。写进 staging 里的 PAYLOAD 头，稍后随整份镜像搬到
       0x100000，BIOS 链对应字段保持全 0（走 VGA 文本路径）。 */
    {
        struct gop_info gi;
        if (!EFI_ERROR(gop_init(&gi))) {
            bi->gop.fb_phys       = gi.fb_phys;
            bi->gop.fb_size       = gi.fb_size;
            bi->gop.width         = gi.width;
            bi->gop.height        = gi.height;
            bi->gop.stride        = gi.stride;
            bi->gop.format        = gi.format;
            bi->gop.red_mask      = gi.red_mask;
            bi->gop.green_mask    = gi.green_mask;
            bi->gop.blue_mask     = gi.blue_mask;
            bi->gop.reserved_mask = gi.reserved_mask;
            bi->gop.map_offset    = gi.map_offset;
        }
    }

    st = exit_boot(ImageHandle, &upper_kb);
    if (EFI_ERROR(st)) {
        /* 退出失败后 ConOut 可能已不可用，直接返回固件 */
        return st;
    }

    /* 此后不得再调用任何固件服务：0x100000 原先被 boot services 占用，
       现在已释放，可以安全地把 PAYLOAD 搬到与 BIOS 链相同的固定地址。 */
    {
        UINT8* dst = (UINT8*)(UINTN)PAYLOAD_PHYS_BASE;
        const UINT8* src = (const UINT8*)(UINTN)staging;
        UINTN i;
        for (i = 0; i < (UINTN)payload_size; ++i)
            dst[i] = src[i];
    }
    bi = (struct boot_info*)(UINTN)PAYLOAD_PHYS_BASE;
    bi->boot_mode = BOOT_MODE_UEFI;
    bi->mem_upper_kb = upper_kb;

    /*
     * 固件此时仍处于 x86-64 long mode，CR3 为 identity 映射，
     * 关闭中断后直接跳入内核入口；内核 _start 会立刻重建自己的
     * GDT / IDT / CR3 / PIC，不再依赖任何固件服务。
     */
    entry = bi->kernel_entry;
    __asm__ volatile(
        "cli\n\t"
        "mov %0, %%rcx\n\t"          /* 内核首参用 Microsoft x64 ABI 的 RCX */
        "jmp *%1\n\t"
        :
        : "r"((UINT64)PAYLOAD_PHYS_BASE), "r"(entry)
        : "memory");

    return EFI_SUCCESS; /* 不可达 */
}
