#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
qemu_smoke.py - 用本机 QEMU 实机引导 os.iso（BIOS / UEFI 两条链）。

抓取三样东西：
  * 内核 kprintf 的 COM1 串口日志（util.c 写 0x3F8）
  * QEMU / OVMF 的 stderr 与 debugcon 日志
  * VGA 文本界面的 screendump PNG（console.c 写 0xB8000）

用法：
  python3 tools/qemu_smoke.py --mode bios
  python3 tools/qemu_smoke.py --mode uefi --keys "ver" --enter
  python3 tools/qemu_smoke.py --mode both --seconds 10
  python3 tools/qemu_smoke.py --mode uefi --keyseq "text:DIR;ret;wait:1;mousecaret:8"
"""
import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
ISO = ROOT / "os.iso"

# QEMU 是原生 Windows 程序，无法 fopen() 含非 ASCII 字符的路径
# （项目目录里有中文）。所有交给 QEMU 的路径都放到纯 ASCII 的临时目录，
# 运行完再把日志/截图拷回 build/ 便于查看。
WORK = Path(tempfile.gettempdir()) / "strangeos-qemu"
if not str(WORK).isascii():
    WORK = Path("C:/Temp/strangeos-qemu")
WORK = WORK.resolve()

QEMU_HOME = Path(os.environ.get("QEMU_HOME", r"C:\Program Files\qemu"))
QEMU = QEMU_HOME / "qemu-system-x86_64.exe"
OVMF_CODE = QEMU_HOME / "share" / "edk2-x86_64-code.fd"
# Windows 版 QEMU 把 i386 / x86_64 共用的变量区命名为 edk2-i386-vars.fd
OVMF_VARS_CANDIDATES = [
    QEMU_HOME / "share" / "edk2-x86_64-vars.fd",
    QEMU_HOME / "share" / "edk2-i386-vars.fd",
]


# ---------------------------------------------------------------- QMP
class QMP:
    def __init__(self, port, timeout=20.0):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", port), timeout=1.0)
                break
            except OSError as e:
                last = e
                time.sleep(0.2)
        else:
            raise RuntimeError("cannot connect to QMP: %s" % last)
        s.settimeout(15.0)
        self.sock = s
        self.f = s.makefile("r", encoding="utf-8", errors="replace")
        self.next_id = 1
        self._greeting()  # 读掉欢迎语
        self.cmd("qmp_capabilities")

    def _greeting(self):
        line = self.f.readline()
        if not line:
            raise RuntimeError("QMP greeting missing")
        if "QMP" not in json.loads(line):
            pass

    def cmd(self, name, **args):
        cid = self.next_id
        self.next_id += 1
        req = {"execute": name, "id": cid}
        if args:
            req["arguments"] = args
        self.sock.sendall((json.dumps(req) + "\r\n").encode())
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError("QMP connection closed")
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            if obj.get("id") == cid:
                if "error" in obj:
                    raise RuntimeError("QMP %s failed: %s" % (name, obj["error"]))
                return obj.get("return")

    def hmp(self, command_line):
        return self.cmd("human-monitor-command", **{"command-line": command_line})

    def close(self):
        try:
            self.f.close()
        finally:
            self.sock.close()


# ------------------------------------------------------------- 按键注入
KEYMAP = {
    " ": "spc", "\n": "ret", "\t": "tab", ".": "dot", ",": "comma",
    "/": "slash", "\\": "backslash", "-": "minus", "=": "equal",
    ":": "shift-semicolon", ";": "semicolon", "_": "shift-minus",
    "?": "shift-slash", '"': "shift-apostrophe", "'": "apostrophe",
    "<": "shift-comma", ">": "shift-dot", "|": "shift-backslash",
    "&": "shift-7", "^": "shift-6", "(": "shift-9", ")": "shift-0",
    "+": "shift-equal", "{": "shift-bracket", "}": "shift-bracket",
}


def send_text(qmp, text, press_enter=False, delay=0.06):
    """用 HMP sendkey 逐字符注入按键（QEMU 的 PS/2 键盘 -> IRQ1 -> console.c）。"""
    for ch in text:
        if ch.isupper():
            key = "shift-" + ch.lower()
        else:
            key = KEYMAP.get(ch, ch)
        qmp.hmp("sendkey %s" % key)
        time.sleep(delay)
    if press_enter:
        qmp.hmp("sendkey ret")
        time.sleep(delay * 3)


# ------------------------------------------------------- 鼠标事件注入
BTN_ALIAS = {"l": "left", "r": "right", "m": "middle",
             "left": "left", "right": "right", "middle": "middle"}


def qmp_input(qmp, events):
    """QEMU 的默认输入设备就是 PS/2 鼠标（info mice: QEMU PS/2 Mouse）。"""
    qmp.cmd("input-send-event", events=events)


def mouse_rel(qmp, dx, dy, step=100):
    """相对位移，拆成 PS/2 单包能承载的 <=100 像素小块。

    每个轴必须单独发一条 QMP 命令：同一 input-send-event 里同时放
    x/y 两个 rel 事件时，QEMU 的输入层会合并/覆盖，横向位移会丢失。
    """
    while dx or dy:
        sx = max(-step, min(step, int(dx)))
        sy = max(-step, min(step, int(dy)))
        if sx:
            qmp_input(qmp, [{"type": "rel", "data": {"axis": "x", "value": sx}}])
            time.sleep(0.07)
        if sy:
            qmp_input(qmp, [{"type": "rel", "data": {"axis": "y", "value": sy}}])
            time.sleep(0.07)
        dx -= sx
        dy -= sy


def mouse_btn(qmp, name, down):
    qmp_input(qmp, [{"type": "btn", "data": {
        "button": BTN_ALIAS.get(name, name), "down": bool(down)}}])
    time.sleep(0.12)


def read_serial(path):
    if not path:
        return ""
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def last_mouse_xy(text):
    m = re.findall(r"\[M\]\s*(-?\d+),(-?\d+)", text)
    return (int(m[-1][0]), int(m[-1][1])) if m else None


def last_edit_base(text):
    m = re.findall(r"\[edit\] base\s*(\d+),(\d+)", text)
    return (int(m[-1][0]), int(m[-1][1])) if m else (10, 5)


def mouse_goto(qmp, serial_path, col, row):
    """把指针移动到字符单元 (col,row) 中心；靠 console 的 [M] 日志自校正。"""
    tx, ty = col * 8 + 4, row * 16 + 8
    for _ in range(12):
        text = read_serial(serial_path)
        xy = last_mouse_xy(text)
        if xy is None:
            # 还没有任何鼠标包：发一个 1 像素位移逼 console 报出当前位置
            mouse_rel(qmp, 1, 0)
            time.sleep(0.25)
            continue
        dx, dy = tx - xy[0], ty - xy[1]
        if abs(dx) <= 6 and abs(dy) <= 6:
            return True
        mouse_rel(qmp, dx, dy)
        time.sleep(0.28)
    return False


def send_keyseq(qmp, seq, delay=0.07, serial_path=None):
    """编排复杂交互：';' 分隔。

    键盘：QEMU 键名、text:文字、wait:秒、ctrl-c/ctrl-v/shift-up 等组合键。
    鼠标：
      mouse:dx,dy              相对移动
      mousegoto:col,row        移动到字符单元（读 [M] 日志自校正）
      mousecaret:col           左键点当前输入行的 col 列 -> 定位 CMD 插入点
      mousedrag:c0,r0,c1,r1    从 (c0,r0) 拖到 (c1,r1) -> 框选并复制
      mousedown:left|right|middle  按下 / mouseup:... 释放
      mousewheel:up|down       滚轮上/下（翻历史视图）
      middleclick              中键单击（整屏翻页）
      menuclick:0..5          右键菜单项 0=Copy 1=Paste 2=Cut 3=SelectAll 4=ZoomIn 5=ZoomOut
                               （先右键开菜单，再点对应项）

    例: "text:DIR;ret;wait:1;mousecaret:8;text:X;ret"
    """
    for item in seq.split(";"):
        item = item.strip()
        if not item:
            continue
        if item.startswith("wait:"):
            time.sleep(float(item[5:]))
        elif item.startswith("text:"):
            send_text(qmp, item[5:], press_enter=False, delay=delay)
        elif item.startswith("mouse:"):
            p = item[6:].split(",")
            mouse_rel(qmp, int(p[0]), int(p[1]))
        elif item.startswith("mousegoto:"):
            p = item[10:].split(",")
            mouse_goto(qmp, serial_path, int(p[0]), int(p[1]))
        elif item.startswith("mousecaret:"):
            col = int(item[11:])
            row, _ = last_edit_base(read_serial(serial_path))
            mouse_goto(qmp, serial_path, col, row)
            mouse_btn(qmp, "left", True)
            mouse_btn(qmp, "left", False)
            time.sleep(0.2)
        elif item.startswith("mousedrag:"):
            p = [int(x) for x in item[10:].split(",")]
            mouse_goto(qmp, serial_path, p[0], p[1])
            mouse_btn(qmp, "left", True)
            mouse_goto(qmp, serial_path, p[2], p[3])
            mouse_btn(qmp, "left", False)
            time.sleep(0.2)
        elif item.startswith("keydown:"):
            # 按住修饰键（如 keydown:ctrl），配合 mousewheel 测 Ctrl+滚轮
            key = {"ctrl": "ctrl", "shift": "shift",
                   "alt": "alt"}.get(item[8:], item[8:])
            qmp.cmd("input-send-event", events=[{
                "type": "key",
                "data": {"key": {"type": "qcode", "data": key},
                         "down": True}}])
            time.sleep(0.1)
        elif item.startswith("keyup:"):
            key = {"ctrl": "ctrl", "shift": "shift",
                   "alt": "alt"}.get(item[6:], item[6:])
            qmp.cmd("input-send-event", events=[{
                "type": "key",
                "data": {"key": {"type": "qcode", "data": key},
                         "down": False}}])
            time.sleep(0.1)
        elif item.startswith("mousedown:"):
            mouse_btn(qmp, item[10:], True)
        elif item.startswith("mouseup:"):
            mouse_btn(qmp, item[8:], False)
        elif item.startswith("mousewheel:"):
            # QEMU 用 btn 事件输入滚轮：wheel-up / wheel-down
            b = "wheel-up" if item[11:] == "up" else "wheel-down"
            qmp_input(qmp, [{"type": "btn", "data": {"button": b, "down": True}}])
            qmp_input(qmp, [{"type": "btn", "data": {"button": b, "down": False}}])
            time.sleep(0.25)
        elif item == "middleclick":
            mouse_btn(qmp, "middle", True)
            mouse_btn(qmp, "middle", False)
            time.sleep(0.2)
        elif item.startswith("menuclick:"):
            # Win10 菜单：项高 18 逻辑像素、分隔线 1，随 g_txt_scale 缩放。
            # 菜单左上角 = 打开菜单时指针 + (1, 1) 逻辑像素（此后鼠标可再移动，
            # 所以不能用最新 [M]，要用最近一次 menu open 事件前的 [M]）。
            # 从串口 [gop] 行算缩放。
            txt = read_serial(serial_path)
            i_open = txt.rfind("menu open")
            seg = txt[:i_open] if i_open >= 0 else txt
            xy = last_mouse_xy(seg)
            mx, my = xy if xy else (320, 200)
            idx = int(item[10:])
            import re as _re
            s = 1
            mw = _re.search(r"\[gop\].*wh=(\d+)x(\d+)", txt)
            if mw:
                w, h = int(mw.group(1)), int(mw.group(2))
                s = max(1, min(w // 640, h // 400))
            # 各菜单项逻辑高度：文字项 18、分隔线 1（与 console.c 一致）
            H = [18, 18, 18, 1, 18, 18, 18]
            before = sum(H[:idx]) if idx < len(H) else 0
            target_x = mx + (1 + 2 + 4 * 8) * s        # 菜单文字第 4 列
            target_y = my + (1 + before + H[idx] // 2) * s if idx < len(H) else my + 4
            mouse_rel(qmp, target_x - mx, target_y - my)
            mouse_btn(qmp, "left", True)
            mouse_btn(qmp, "left", False)
            time.sleep(0.2)
        else:
            qmp.hmp("sendkey %s" % item)
            time.sleep(delay)


# ---------------------------------------------------------------- 主流程
def run(mode, seconds, keys, enter, prefix, memory, extra_qemu_args, keyseq=""):
    if not QEMU.exists():
        raise SystemExit("qemu-system-x86_64.exe not found at %s" % QEMU)
    if not ISO.exists():
        raise SystemExit("os.iso not found at %s" % ISO)

    BUILD.mkdir(exist_ok=True)
    WORK.mkdir(parents=True, exist_ok=True)

    # ISO 只在内容变化时复制一次（约 102 MiB）
    iso_work = WORK / "os.iso"
    if not iso_work.exists() or iso_work.stat().st_size != ISO.stat().st_size \
            or iso_work.stat().st_mtime != ISO.stat().st_mtime:
        shutil.copyfile(ISO, iso_work)
        shutil.copystat(ISO, iso_work)

    serial_log = WORK / ("%s_serial.log" % prefix)
    qemu_log = WORK / ("%s_qemu.log" % prefix)
    debug_log = WORK / ("%s_debugcon.log" % prefix)
    shot1 = WORK / ("%s_screen.png" % prefix)
    shot2 = WORK / ("%s_screen_after.png" % prefix)
    for p in (serial_log, qemu_log, debug_log, shot1, shot2):
        if p.exists():
            p.unlink()

    port = 44550 if mode == "bios" else 44551
    argv = [
        str(QEMU),
        "-m", str(memory),
        "-cpu", "qemu64",
        "-cdrom", str(iso_work).replace("\\", "/"),
        "-boot", "d",
        "-serial", "file:" + str(serial_log).replace("\\", "/"),
        "-debugcon", "file:" + str(debug_log).replace("\\", "/"),
        "-global", "isa-debugcon.iobase=0x402",
        "-vga", "std",
        "-display", "none",
        # e1000 网卡：netd 驱动按 PCI 找 8086:100e，没有它外网 ping 必然失败
        "-nic", "user,model=e1000",
        "-no-reboot",
        "-qmp", "tcp:127.0.0.1:%d,server=on,wait=off" % port,
    ]

    if mode == "uefi":
        vars_src = next((p for p in OVMF_VARS_CANDIDATES if p.exists()), None)
        if not vars_src or not OVMF_CODE.exists():
            raise SystemExit("OVMF firmware missing under %s/share" % QEMU_HOME)
        vars_copy = WORK / (prefix + "_OVMF_VARS.fd")
        shutil.copyfile(vars_src, vars_copy)
        # pflash 必须放在 -cdrom 之前或之后均可，unit 0 = CODE(只读)，unit 1 = VARS
        argv += [
            "-drive", "if=pflash,format=raw,unit=0,readonly=on,file="
                      + str(OVMF_CODE).replace("\\", "/"),
            "-drive", "if=pflash,format=raw,unit=1,file="
                      + str(vars_copy).replace("\\", "/"),
        ]
    argv += extra_qemu_args

    print("[%s] launching: %s" % (mode, " ".join(argv[:14]) + " ..."))
    with qemu_log.open("wb") as logf:
        proc = subprocess.Popen(argv, stdout=logf, stderr=subprocess.STDOUT)
        qmp = None
        try:
            qmp = QMP(port)
            time.sleep(seconds)
            qmp.cmd("screendump", filename=str(shot1).replace("\\", "/"), format="png")
            if keys or enter or keyseq:
                if keys or enter:
                    send_text(qmp, keys or "", press_enter=enter)
                if keyseq:
                    send_keyseq(qmp, keyseq, serial_path=str(serial_log))
                time.sleep(2.0)
                qmp.cmd("screendump", filename=str(shot2).replace("\\", "/"), format="png")
            # 顺便取一次寄存器状态，判断是否卡在 hlt / 三重故障重启
            try:
                regs = qmp.hmp("info registers")
                (WORK / (prefix + "_regs.txt")).write_text(regs or "", encoding="utf-8")
            except Exception:
                pass
        finally:
            if qmp:
                qmp.close()
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)

    # 把 QEMU 产物从 ASCII 临时目录拷回项目 build/
    for p in (serial_log, debug_log, qemu_log, shot1, shot2,
              WORK / (prefix + "_regs.txt")):
        if p.exists():
            shutil.copyfile(p, BUILD / p.name)

    def read(p):
        out = BUILD / p.name
        if not out.exists():
            return ""
        return out.read_text(encoding="utf-8", errors="replace")

    serial = read(serial_log)
    dbg = read(debug_log)
    qlog = read(qemu_log)
    print("\n===== [%s] COM1 / kernel log =====" % mode)
    print(serial.rstrip() if serial.strip() else "(empty)")
    if dbg.strip():
        print("\n===== [%s] debugcon (OVMF) =====" % mode)
        print("\n".join(dbg.rstrip().splitlines()[:40]))
    if qlog.strip():
        print("\n===== [%s] QEMU stderr =====" % mode)
        print("\n".join(qlog.rstrip().splitlines()[:30]))
    print("\n===== [%s] artifacts =====" % mode)
    for p in (serial_log, shot1, shot2, qemu_log):
        if p.exists():
            print("  %s  %d bytes" % (p.name, p.stat().st_size))
    return serial


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["bios", "uefi", "both"], default="both")
    ap.add_argument("--seconds", type=int, default=8, help="引导后等待秒数")
    ap.add_argument("--keys", default="", help="注入的按键文本")
    ap.add_argument("--keyseq", default="",
                    help="编排序列：';' 分隔，支持 QEMU 键名、text:、wait:、"
                         "mouse:dx,dy、mousegoto:c,r、mousecaret:c、mousedrag:c0,r0,c1,r1、"
                         "mousedown:/mouseup:")
    ap.add_argument("--enter", action="store_true", help="注入文本后追加回车")
    ap.add_argument("--memory", type=int, default=0, help="内存 MiB（0=按模式默认）")
    ap.add_argument("--qemu-arg", action="append", default=[], dest="qemu_args")
    args = ap.parse_args()

    modes = ["bios", "uefi"] if args.mode == "both" else [args.mode]
    ok = True
    for mode in modes:
        mem = args.memory or (256 if mode == "bios" else 512)
        serial = run(mode, args.seconds, args.keys, args.enter,
                     "qemu_" + mode, mem, args.qemu_args, args.keyseq)
        # 成功标准：进入 ring3、命令行标题为 Strange OS、CMD 提示符出现、
        # 没有任何异常/panic。（启动方式改由内核串口的 boot mode 行判定，
        # 不再占用屏幕横幅。）
        checks = {
            "ring3": "entering ring3" in serial,
            "boot": ("boot mode: BIOS" in serial or "boot mode: UEFI" in serial),
            "title": "Strange OS" in serial,
            "cmd": "C:\\>" in serial,
            "netd": "netd=" in serial,          # 网络服务作为 boot module 装载
            "no_exception": "exception vec=" not in serial and "PANIC" not in serial,
        }
        for name, passed in checks.items():
            if not passed:
                ok = False
                print("[%s] WARN: check '%s' failed" % (mode, name))
        print("[%s] checks: %s" % (mode, ", ".join(
            "%s=%s" % (k, "OK" if v else "FAIL") for k, v in checks.items())))
    print("\nRESULT: %s" % ("PASS (BIOS + UEFI both reached the CMD shell, no exceptions)"
                            if ok else "CHECK LOGS / SCREENSHOTS"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
