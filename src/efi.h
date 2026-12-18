/*
 * efi.h - 最小但正确的 UEFI 2.x 类型与协议定义 (x86-64 / PE32+)
 *
 * 本文件只声明内核真正用到的结构，且严格按照 UEFI 规范中的
 * 成员顺序与大小排列，保证通过函数指针调用固件服务时偏移正确。
 *
 * 调用约定：x86-64 上使用 UEFI 要求的 Microsoft x64 ABI，
 * 而 MinGW-w64 在 win64 目标下默认就使用该约定，因此普通 C
 * 函数指针调用即可，无需额外声明。
 */
#ifndef EFI_H
#define EFI_H

#include <stdint.h>

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int8_t    INT8;
typedef int16_t   INT16;
typedef int32_t   INT32;
typedef int64_t   INT64;
typedef uint64_t  UINTN;
typedef int64_t   INTN;
typedef uint8_t   BOOLEAN;
typedef void      VOID;
typedef VOID*     EFI_HANDLE;
#ifndef NULL
#define NULL ((VOID*)0)
#endif
typedef VOID*     EFI_EVENT;
typedef UINTN     EFI_TPL;
typedef UINT64    EFI_STATUS;
typedef UINT16    CHAR16;
typedef UINT64    EFI_PHYSICAL_ADDRESS;

#define EFI_SUCCESS             0
#define EFI_ERROR_BIT           (1ULL << 63)
#define EFI_LOAD_ERROR          (EFI_ERROR_BIT | 1)
#define EFI_INVALID_PARAMETER   (EFI_ERROR_BIT | 2)
#define EFI_UNSUPPORTED         (EFI_ERROR_BIT | 3)
#define EFI_BUFFER_TOO_SMALL    (EFI_ERROR_BIT | 5)
#define EFI_NOT_READY           (EFI_ERROR_BIT | 6)
#define EFI_NOT_FOUND           (EFI_ERROR_BIT | 14)
#define EFI_ABORTED             (EFI_ERROR_BIT | 21)

#define EFI_ERROR(s)            (((INTN)(s)) < 0)

#define IN
#define OUT
#define OPTIONAL

#define TRUE  1
#define FALSE 0

#define EFIAPI

typedef struct {
    UINT32  d1;
    UINT16  d2;
    UINT16  d3;
    UINT8   d4[8];
} EFI_GUID;

/* ---- 常用 GUID（展开为带大括号的初始化器，直接用于赋值/初始化） ---- */
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID \
    {0x964e5b22,0x6459,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}}
#define EFI_LOADED_IMAGE_PROTOCOL_GUID \
    {0x5b1b31a1,0x9562,0x11d2,{0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b}}
#define EFI_DEVICE_PATH_PROTOCOL_GUID \
    {0x09576e91,0x6d3f,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}}
#define EFI_FILE_INFO_ID \
    {0x09576e92,0x6d3f,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}}
#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
    {0x9042a9de,0x23dc,0x4a38,{0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a}}

typedef struct {
    UINT64  Signature;
    UINT32  Revision;
    UINT32  HeaderSize;
    UINT32  CRC32;
    UINT32  Reserved;
} EFI_TABLE_HEADER;

/* ---- 文本输出协议 (ConOut) ---- */
typedef EFI_STATUS (*EFI_TEXT_RESET)(VOID* This, BOOLEAN ExtendedVerification);
typedef EFI_STATUS (*EFI_TEXT_OUTPUT)(VOID* This, CHAR16* String);
typedef EFI_STATUS (*EFI_TEXT_TEST_STRING)(VOID* This, CHAR16* String);
typedef EFI_STATUS (*EFI_TEXT_QUERY_MODE)(VOID* This, UINTN ModeNumber,
                                          UINTN* Columns, UINTN* Rows);
typedef EFI_STATUS (*EFI_TEXT_SET_MODE)(VOID* This, UINTN ModeNumber);
typedef EFI_STATUS (*EFI_TEXT_SET_ATTRIBUTE)(VOID* This, UINTN Attribute);
typedef EFI_STATUS (*EFI_TEXT_CLEAR_SCREEN)(VOID* This);
typedef EFI_STATUS (*EFI_TEXT_SET_CURSOR_POSITION)(VOID* This,
                                                   UINTN Column, UINTN Row);
typedef EFI_STATUS (*EFI_TEXT_ENABLE_CURSOR)(VOID* This, BOOLEAN Visible);

typedef struct {
    EFI_TEXT_RESET            Reset;
    EFI_TEXT_OUTPUT           OutputString;
    EFI_TEXT_TEST_STRING      TestString;
    EFI_TEXT_QUERY_MODE       QueryMode;
    EFI_TEXT_SET_MODE         SetMode;
    EFI_TEXT_SET_ATTRIBUTE    SetAttribute;
    EFI_TEXT_CLEAR_SCREEN     ClearScreen;
    EFI_TEXT_SET_CURSOR_POSITION SetCursorPosition;
    EFI_TEXT_ENABLE_CURSOR    EnableCursor;
    VOID*                     Mode;
} EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;

/* ---- 文本输入协议 (ConIn) ---- */
typedef struct {
    UINT16  ScanCode;
    CHAR16  UnicodeChar;
} EFI_INPUT_KEY;

typedef EFI_STATUS (*EFI_INPUT_RESET)(VOID* This, BOOLEAN ExtendedVerification);
typedef EFI_STATUS (*EFI_INPUT_READ_KEY)(VOID* This, EFI_INPUT_KEY* Key);

typedef struct {
    EFI_INPUT_RESET          Reset;
    EFI_INPUT_READ_KEY       ReadKeyStroke;
    EFI_EVENT                WaitForKey;
} EFI_SIMPLE_TEXT_INPUT_PROTOCOL;

/* ---- 简单文件系统协议 ---- */
typedef struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;

typedef EFI_STATUS (*EFI_VOLUME_OPEN)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* This,
                                      EFI_FILE_PROTOCOL** Root);

/* 注意：UEFI 规范里这两个协议的第一个成员是 UINT64 Revision（8 字节），
   不是 24 字节的 EFI_TABLE_HEADER。写错会让所有函数指针偏移 16 字节，
   实机引导时表现为跳到随机地址并触发 #UD。 */
struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    UINT64           Revision;
    EFI_VOLUME_OPEN  OpenVolume;
};

/* 文件打开模式 / 属性 */
#define EFI_FILE_MODE_READ   0x0000000000000001ULL
#define EFI_FILE_MODE_WRITE  0x0000000000000002ULL
#define EFI_FILE_MODE_CREATE 0x8000000000000000ULL
#define EFI_FILE_READ_ONLY   0x0000000000000001ULL
#define EFI_FILE_DIRECTORY   0x8000000000000000ULL

typedef EFI_STATUS (*EFI_FILE_OPEN)(EFI_FILE_PROTOCOL* This,
                                    EFI_FILE_PROTOCOL** NewHandle,
                                    CHAR16* FileName,
                                    UINT64 OpenMode, UINT64 Attributes);
typedef EFI_STATUS (*EFI_FILE_CLOSE)(EFI_FILE_PROTOCOL* This);
typedef EFI_STATUS (*EFI_FILE_DELETE)(EFI_FILE_PROTOCOL* This);
typedef EFI_STATUS (*EFI_FILE_READ)(EFI_FILE_PROTOCOL* This,
                                     UINTN* BufferSize, VOID* Buffer);
typedef EFI_STATUS (*EFI_FILE_WRITE)(EFI_FILE_PROTOCOL* This,
                                     UINTN* BufferSize, VOID* Buffer);
typedef EFI_STATUS (*EFI_FILE_GET_POSITION)(EFI_FILE_PROTOCOL* This,
                                            UINT64* Position);
typedef EFI_STATUS (*EFI_FILE_SET_POSITION)(EFI_FILE_PROTOCOL* This,
                                            UINT64 Position);
typedef EFI_STATUS (*EFI_FILE_GET_INFO)(EFI_FILE_PROTOCOL* This,
                                        EFI_GUID* InformationType,
                                        UINTN* BufferSize, VOID* Buffer);
typedef EFI_STATUS (*EFI_FILE_SET_INFO)(EFI_FILE_PROTOCOL* This,
                                        EFI_GUID* InformationType,
                                        UINTN BufferSize, VOID* Buffer);
typedef EFI_STATUS (*EFI_FILE_FLUSH)(EFI_FILE_PROTOCOL* This);
typedef EFI_STATUS (*EFI_FILE_OPEN_EX)(EFI_FILE_PROTOCOL* This,
                                       EFI_FILE_PROTOCOL** NewHandle,
                                       CHAR16* FileName, UINT64 OpenMode,
                                       UINT64 Attributes, VOID* Token);
typedef EFI_STATUS (*EFI_FILE_READ_EX)(EFI_FILE_PROTOCOL* This, VOID* Token);
typedef EFI_STATUS (*EFI_FILE_WRITE_EX)(EFI_FILE_PROTOCOL* This, VOID* Token);
typedef EFI_STATUS (*EFI_FILE_FLUSH_EX)(EFI_FILE_PROTOCOL* This, VOID* Token);

struct _EFI_FILE_PROTOCOL {
    UINT64             Revision;
    EFI_FILE_OPEN      Open;
    EFI_FILE_CLOSE     Close;
    EFI_FILE_DELETE    Delete;
    EFI_FILE_READ      Read;
    EFI_FILE_WRITE     Write;
    EFI_FILE_GET_POSITION GetPosition;
    EFI_FILE_SET_POSITION SetPosition;
    EFI_FILE_GET_INFO  GetInfo;
    EFI_FILE_SET_INFO  SetInfo;
    EFI_FILE_FLUSH     Flush;
    EFI_FILE_OPEN_EX   OpenEx;
    EFI_FILE_READ_EX   ReadEx;
    EFI_FILE_WRITE_EX  WriteEx;
    EFI_FILE_FLUSH_EX  FlushEx;
};

typedef struct {
    UINT16  Year;
    UINT8   Month, Day, Hour, Minute, Second, Pad1;
    UINT32  Nanosecond;
    INT16   TimeZone;
    UINT8   Daylight, Pad2;
} EFI_TIME;                 /* 16 字节，UEFI 规范 */


typedef struct {
    UINT64  Size;
    UINT64  FileSize;       /* +8，固件把实际文件长度写在这里 */
    UINT64  PhysicalSize;
    EFI_TIME CreateTime;
    EFI_TIME LastAccessTime;
    EFI_TIME ModificationTime;
    UINT64  Attribute;
    CHAR16  FileName[1];
} EFI_FILE_INFO;

/* ---- 设备路径协议 (用于加载用户态 EFI 可执行文件) ---- */
typedef struct {
    UINT8  Type;
    UINT8  SubType;
    UINT8  Length[2];
} EFI_DEVICE_PATH_PROTOCOL;

#define EFI_DEVICE_PATH_PROTOCOL_GUID_VAL EFI_DEVICE_PATH_PROTOCOL_GUID

/* ---- 已加载映像协议 ---- */
typedef struct {
    UINT32       Revision;
    EFI_HANDLE   ParentHandle;
    VOID*        SystemTable;
    EFI_HANDLE   DeviceHandle;
    VOID*        FilePath;
    VOID*        Reserved;
    UINT32       LoadOptionsSize;
    VOID*        LoadOptions;
    VOID*        ImageBase;
    UINT64       ImageSize;
    UINT32       ImageCodeType;
    UINT32       ImageDataType;
    EFI_STATUS (*Unload)(EFI_HANDLE ImageHandle);
} EFI_LOADED_IMAGE_PROTOCOL;

/* ---- 图形输出协议 (GOP)，用于在 UEFI 图形控制台上绘制 CMD 界面 ---- */
typedef enum {
    PixelRedGreenBlueReserved8BitPerColor = 0,
    PixelBlueGreenRedReserved8BitPerColor = 1,
    PixelBitMask                          = 2,
    PixelBltOnly                          = 3,
    PixelFormatMax
} EFI_GRAPHICS_PIXEL_FORMAT;

typedef struct {
    UINT32 RedMask;
    UINT32 GreenMask;
    UINT32 BlueMask;
    UINT32 ReservedMask;
} EFI_PIXEL_BITMASK;

typedef struct {
    UINT32                     Version;
    UINT32                     HorizontalResolution;
    UINT32                     VerticalResolution;
    EFI_GRAPHICS_PIXEL_FORMAT  PixelFormat;
    EFI_PIXEL_BITMASK          PixelInformation;
    UINT32                     PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    UINT32                                MaxMode;
    UINT32                                Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* Info;
    UINTN                                 SizeOfInfo;
    EFI_PHYSICAL_ADDRESS                  FrameBufferBase;
    UINTN                                 FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
    UINT8 Blue;
    UINT8 Green;
    UINT8 Red;
    UINT8 Reserved;
} EFI_GRAPHICS_OUTPUT_BLT_PIXEL;

typedef struct _EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;

typedef EFI_STATUS (*EFI_GOP_QUERY_MODE)(EFI_GRAPHICS_OUTPUT_PROTOCOL* This,
                                         UINT32 ModeNumber, UINTN* SizeOfInfo,
                                         EFI_GRAPHICS_OUTPUT_MODE_INFORMATION** Info);
typedef EFI_STATUS (*EFI_GOP_SET_MODE)(EFI_GRAPHICS_OUTPUT_PROTOCOL* This,
                                       UINT32 ModeNumber);
typedef EFI_STATUS (*EFI_GOP_BLT)(EFI_GRAPHICS_OUTPUT_PROTOCOL* This,
                                  EFI_GRAPHICS_OUTPUT_BLT_PIXEL* BltBuffer,
                                  UINT32 BltOperation, UINTN SourceX,
                                  UINTN SourceY, UINTN DestinationX,
                                  UINTN DestinationY, UINTN Width,
                                  UINTN Height, UINTN Delta);

struct _EFI_GRAPHICS_OUTPUT_PROTOCOL {
    EFI_GOP_QUERY_MODE QueryMode;
    EFI_GOP_SET_MODE   SetMode;
    EFI_GOP_BLT        Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE* Mode;
};

/* ---- 启动服务 (Boot Services)：顺序必须严格匹配 UEFI 规范 ---- */
typedef EFI_STATUS (*EFI_HANDLE_PROTOCOL)(EFI_HANDLE Handle, EFI_GUID* Protocol,
                                          VOID** Interface);
typedef EFI_STATUS (*EFI_LOCATE_HANDLE_BUFFER)(UINT32 SearchType,
                                                EFI_GUID* Protocol,
                                                VOID* SearchKey,
                                                UINTN* NoHandles,
                                                EFI_HANDLE** Buffer);
typedef EFI_STATUS (*EFI_LOCATE_PROTOCOL)(EFI_GUID* Protocol, VOID* Registration,
                                          VOID** Interface);
typedef EFI_STATUS (*EFI_OPEN_PROTOCOL)(EFI_HANDLE Handle, EFI_GUID* Protocol,
                                        VOID** Interface, EFI_HANDLE AgentHandle,
                                        EFI_HANDLE ControllerHandle, UINT32 Attributes);
typedef EFI_STATUS (*EFI_CLOSE_PROTOCOL)(EFI_HANDLE Handle, EFI_GUID* Protocol,
                                         EFI_HANDLE AgentHandle,
                                         EFI_HANDLE ControllerHandle);
typedef EFI_STATUS (*EFI_ALLOCATE_POOL)(UINT32 PoolType, UINTN Size, VOID** Buffer);
typedef EFI_STATUS (*EFI_FREE_POOL)(VOID* Buffer);
typedef EFI_STATUS (*EFI_ALLOCATE_PAGES)(UINT32 Type, UINT32 MemoryType,
                                         UINTN Pages, EFI_PHYSICAL_ADDRESS* Memory);
typedef EFI_STATUS (*EFI_FREE_PAGES)(EFI_PHYSICAL_ADDRESS Memory, UINTN Pages);
typedef EFI_STATUS (*EFI_GET_MEMORY_MAP)(UINTN* MemoryMapSize, VOID* MemoryMap,
                                         UINTN* MapKey, UINTN* DescriptorSize,
                                         UINT32* DescriptorVersion);
typedef EFI_STATUS (*EFI_LOAD_IMAGE)(BOOLEAN BootPolicy, EFI_HANDLE ParentImageHandle,
                                     EFI_DEVICE_PATH_PROTOCOL* DevicePath,
                                     VOID* SourceBuffer, UINTN SourceSize,
                                     EFI_HANDLE* ImageHandle);
typedef EFI_STATUS (*EFI_START_IMAGE)(EFI_HANDLE ImageHandle, UINTN* ExitDataSize,
                                      CHAR16** ExitData);
typedef EFI_STATUS (*EFI_EXIT)(EFI_HANDLE ImageHandle, EFI_STATUS ExitStatus,
                                UINTN ExitDataSize, CHAR16* ExitData);
typedef EFI_STATUS (*EFI_UNLOAD_IMAGE)(EFI_HANDLE ImageHandle);
typedef EFI_STATUS (*EFI_WAIT_FOR_EVENT)(UINTN NumberOfEvents, EFI_EVENT* Event,
                                         UINTN* Index);
typedef EFI_STATUS (*EFI_EXIT_BOOT_SERVICES)(EFI_HANDLE ImageHandle, UINTN MapKey);

typedef struct {
    EFI_TABLE_HEADER Hdr;

    /* Task Priority */
    EFI_TPL    (*RaiseTPL)(EFI_TPL NewTpl);
    VOID       (*RestoreTPL)(EFI_TPL OldTpl);

    /* Memory */
    EFI_ALLOCATE_PAGES  AllocatePages;
    EFI_FREE_PAGES      FreePages;
    EFI_GET_MEMORY_MAP  GetMemoryMap;
    EFI_ALLOCATE_POOL   AllocatePool;
    EFI_FREE_POOL       FreePool;

    /* Event & Timer */
    EFI_STATUS  (*CreateEvent)(UINT32 Type, EFI_TPL NotifyTpl, VOID* NotifyFunction,
                               VOID* NotifyContext, EFI_EVENT* Event);
    EFI_STATUS  (*SetTimer)(EFI_EVENT Event, UINT32 Type, UINT64 TriggerTime);
    EFI_WAIT_FOR_EVENT WaitForEvent;
    EFI_STATUS  (*SignalEvent)(EFI_EVENT Event);
    EFI_STATUS  (*CloseEvent)(EFI_EVENT Event);
    EFI_STATUS  (*CheckEvent)(EFI_EVENT Event);

    /* Protocols */
    EFI_STATUS  (*InstallProtocolInterface)(VOID** Handle, EFI_GUID* Protocol,
                                            UINT32 InterfaceType, VOID* Interface);
    EFI_STATUS  (*ReinstallProtocolInterface)(EFI_HANDLE Handle, EFI_GUID* Protocol,
                                               VOID* OldInterface, VOID* NewInterface);
    EFI_STATUS  (*UninstallProtocolInterface)(EFI_HANDLE Handle, EFI_GUID* Protocol,
                                              VOID* Interface);
    EFI_HANDLE_PROTOCOL HandleProtocol;
    VOID*       Reserved;
    EFI_STATUS  (*RegisterProtocolNotify)(EFI_GUID* Protocol, EFI_EVENT Event,
                                          VOID** Registration);
    EFI_STATUS  (*LocateHandle)(UINT32 SearchType, EFI_GUID* Protocol,
                                VOID* SearchKey, UINTN* BufferSize, EFI_HANDLE* Buffer);
    EFI_STATUS  (*LocateDevicePath)(EFI_GUID* Protocol, VOID** DevicePath,
                                    EFI_HANDLE* Device);
    EFI_STATUS  (*InstallConfigurationTable)(EFI_GUID* Guid, VOID* Table);

    /* Images */
    EFI_LOAD_IMAGE  LoadImage;
    EFI_START_IMAGE StartImage;
    EFI_EXIT        Exit;
    EFI_UNLOAD_IMAGE UnloadImage;
    EFI_EXIT_BOOT_SERVICES ExitBootServices;

    /* Misc */
    EFI_STATUS  (*GetNextMonotonicCount)(UINT64* Count);
    EFI_STATUS  (*Stall)(UINTN Microseconds);
    EFI_STATUS  (*SetWatchdogTimer)(UINTN Timeout, UINT64 WatchdogCode,
                                    UINTN DataSize, CHAR16* WatchdogData);

    /* Driver Support */
    EFI_STATUS  (*ConnectController)(EFI_HANDLE ControllerHandle,
                                     EFI_HANDLE* DriverImageHandle,
                                     VOID* RemainingDevicePath, BOOLEAN Recursive);
    EFI_STATUS  (*DisconnectController)(EFI_HANDLE ControllerHandle,
                                        EFI_HANDLE DriverImageHandle,
                                        EFI_HANDLE ChildHandle);

    /* Open/Close protocol */
    EFI_OPEN_PROTOCOL  OpenProtocol;
    EFI_CLOSE_PROTOCOL CloseProtocol;
    EFI_STATUS  (*OpenProtocolInformation)(EFI_HANDLE Handle, EFI_GUID* Protocol,
                                           VOID** EntryBuffer, UINTN* EntryCount);
    EFI_STATUS  (*ProtocolsPerHandle)(EFI_HANDLE Handle, EFI_GUID*** ProtocolBuffer,
                                      UINTN* ProtocolBufferCount);
    EFI_LOCATE_HANDLE_BUFFER LocateHandleBuffer;
    EFI_LOCATE_PROTOCOL     LocateProtocol;
    EFI_STATUS  (*InstallMultipleProtocolInterfaces)(VOID** Handle, ...);
    EFI_STATUS  (*UninstallMultipleProtocolInterfaces)(VOID* Handle, ...);

    /* Crc/Utilities */
    EFI_STATUS  (*CalculateCrc32)(VOID* Data, UINTN DataSize, UINT32* Crc32);
    VOID        (*CopyMem)(VOID* Destination, VOID* Source, UINTN Length);
    VOID        (*SetMem)(VOID* Buffer, UINTN Size, UINT8 Value);
    EFI_STATUS  (*CreateEventEx)(UINT32 Type, EFI_TPL NotifyTpl,
                                 VOID* NotifyFunction, VOID* NotifyContext,
                                 EFI_GUID* EventGroup, EFI_EVENT* Event);
} EFI_BOOT_SERVICES;

/* ---- 系统表 ---- */
typedef struct {
    EFI_TABLE_HEADER              Hdr;
    CHAR16*                       FirmwareVendor;
    UINT32                        FirmwareRevision;
    EFI_HANDLE                    ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL*  ConIn;
    EFI_HANDLE                    ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* ConOut;
    EFI_HANDLE                    StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL* StdErr;
    VOID*                         RuntimeServices;
    EFI_BOOT_SERVICES*            BootServices;
    UINTN                         NumberOfTableEntries;
    VOID*                         ConfigurationTable;
} EFI_SYSTEM_TABLE;

/* 打开协议属性 */
#define EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL 0x01
#define EFI_OPEN_PROTOCOL_GET_PROTOCOL       0x02
#define EFI_OPEN_PROTOCOL_TEST_PROTOCOL     0x04
#define EFI_OPEN_PROTOCOL_BY_CHILD_CONTROLLER 0x08
#define EFI_OPEN_PROTOCOL_BY_DRIVER          0x10
#define EFI_OPEN_PROTOCOL_EXCLUSIVE          0x20

/* 内存类型（仅用于 AllocatePool 等） */
#define EFI_LOADER_DATA      0x00000001
#define EFI_BOOT_SERVICES_DATA 0x00000004

#define EFI_PAGE_SIZE 4096ULL

#endif /* EFI_H */
