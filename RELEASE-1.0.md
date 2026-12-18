# Strange OS 1.0 正式发布

> **版本号**：1.0（首个正式版本）
> **定版日期**：2026 年 12 月 5 日
> **发布日期**：2026 年 12 月 16 日
> **出品**：飞机工作室（Aircraft Studio）
> **性质**：开源微内核操作系统

---

## 关于本版本

Strange OS 1.0 是项目首个正式版本，2026 年 12 月 5 日定版，经最终完善与回归验证后于 2026 年 12 月 16 日正式发布。

Strange OS 是一款从零实现的开源微内核操作系统：引导链、微内核、驱动与全部用户态程序均为自主实现。系统提供纯黑底命令行界面（CMD），内置网络栈、用户系统、注册表、脚本引擎、设备框架、Windows 兼容层雏形与中文输入法，以 BIOS / UEFI 双引导链交付，可在 QEMU 上直接运行。

---

## 1. 架构总览

- **微内核**：内存管理、进程 / 线程调度、IPC 消息传递、中断与设备路由
- **用户态系统服务**：VFS（双卷 FAT32 文件服务）、console（帧缓冲终端）、shell、netd（网络守护）、idle 等
- **可执行格式**：ring3 程序统一 ELF64（ET_EXEC，ImageBase 0x400000），系统调用采用 Linux x86-64 ABI；引导链 `.EFI` 为 PE/COFF
- **双引导链**：BIOS（光盘引导 + VBE）与 UEFI（OVMF + GOP），自动枚举最大宽屏 32bpp 线性帧缓冲
- **性能**：全部源码 -O2 编译；屏幕滚动采用帧缓冲 blit；消息队列带同类合并，杜绝 IPC 洪泛

## 2. 文件系统与存储

- 双卷 FAT32：`C:`（系统卷）/ `D:`（数据卷），各自独立目录树
- 符号链接（`ln -s` / `readlink`）与硬链接（共享首簇、删除 / 截断前引用计数）
- 文件锁（`lock` / `locks`）、双卷完整性检查 `fsck`
- 应用注册表 `C:\SYSTEM\REGISTRY.DAT`（`reg get / set / del`）

## 3. 网络能力

- e1000（PCI）网卡驱动，DHCP 自动获取地址
- IPv4：`ping` / `arp` / `route` / `netstat` / `ipconfig`；IPv6 基础（`ping6`）
- 传输层：TCP / UDP（`socket` / `connect` / `send` / `recv` / `close`）
- 应用层：`nslookup`（DNS）、`httpget`（HTTP）、`ntp`（时间同步）
- NTP 开机自动同步，时间按本地时区 UTC+8 显示
- 服务通知走内核通知缓冲（`notice` 命令查看），不干扰屏幕输出

## 4. 用户系统与安全

- 账户库 `C:\USERS\ACCOUNTS.TXT`：`login` / `logout` / `whoami` / `userlist` / `useradd` / `userdel`
- 权限：uid 0 全盘可写；普通用户仅可写自己的 HOME 子树
- 登录身份随子进程继承

## 5. 脚本与开发工具

- 批处理脚本：`sh 脚本.sh` 或直接输入脚本文件名；支持变量（`set` / `%var%` / `%1..%9`）、`if` / `goto` / `for`、标签、`echo` / `rem`、重定向与管道
- 文本编辑器 `texte`；**st++ 编译器**（默认产出标准 ELF64，Linux 上可直接运行；`--efi` 产出 PE32+）
- 诊断工具：`mem` / `ps` / `cpu` / `dump` / `clip`

## 6. 兼容层（Windows 兼容雏形）

- **Win64**：自建 `kernel32.dll` + `msvcrt.dll`（PE32+，位于 `C:\WINDOWS\SYSTEM32`）
- **32 位闭环**：PE32 程序与 32 位 DLL 已跑通（WOW64 雏形，`C:\WINDOWS\SYSWOW64`），含 32 位 CRT 测试程序 `CRTTEST.EXE`

## 7. 界面与交互

- 纯黑底命令行，CMD 文字固定左上角；80×25 终端按屏幕分辨率整数倍放大、铺满全屏
- 白色 Aero 风格鼠标指针，尺寸随字符倍率；`Ctrl+滚轮` / `Ctrl+ +-` 动态缩放字符
- **Windows 10 风格右键菜单**：复制 / 粘贴 / 剪切 ┃ 全选 / 放大 / 缩小，标签随界面语言中英切换
- **中文输入法**：单按 Shift 切换中英文；拼音输入、候选条跟手显示、数字 1-9 选字（单字起步）
- 界面语言切换 `lang zh/en`，偏好按登录用户保存
- `fps` 命令显示刷新率（100 fps，目标 80）；`notice` 系统通知；`log` 内核日志；`crash /save` 崩溃转储
- 鼠标滚轮翻历史输出；Ctrl+C / V / X 剪贴板

## 8. 系统要求与启动

运行环境：QEMU（x86-64），建议内存 256M。

**BIOS 启动**：

```
qemu-system-x86_64 -cdrom D:\strangeos\SR-OS-1.0.ISO -m 256M -nic user,model=e1000 -serial stdio
```

**UEFI 启动**（需 `OVMF_CODE.fd` / `OVMF_VARS.fd` 与 ISO 同目录）：

```
qemu-system-x86_64 -drive if=pflash,format=raw,unit=0,readonly=on,file=D:\strangeos\OVMF_CODE.fd -drive if=pflash,format=raw,unit=1,file=D:\strangeos\OVMF_VARS.fd -cdrom D:\strangeos\SR-OS-1.0.ISO -m 256M -nic user,model=e1000 -serial stdio
```

注意：必须带 `-nic user,model=e1000`，否则网络功能不可用。

## 9. 主要命令一览

输入 `help` 查看全部。常用命令：

```
dir cd type cls echo ver vol run texte stpp mem cpu ps clip font chcp
ipconfig ping ping6 arp route netstat nslookup socket connect send recv close
httpget date time ntp login logout whoami userlist useradd userdel
reg ln readlink rm lock locks fsck devlist devinfo devreg devev devirq pci
log crash notice fps lang sh setres help
```

## 10. 已知限制与后续计划

- 中文输入法当前支持单字拼音候选，词组 / 句子输入将在后续版本加入
- Windows 兼容层为雏形，API 覆盖持续扩充
- 系统形态为纯命令行（图形桌面已按设计移除）

## 11. 版本归档

- 发行镜像：`SR-OS-1.0.ISO`（MD5 `e604a9a5027b35c190bd5412ba934abf`）
- 源码快照：`SR-OS-20261216_2245.zip`（ISO + 全部源码 + 构建工具 + 更新记录）
