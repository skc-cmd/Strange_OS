#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_power.py - 验证电源管理命令（shutdown / reboot）

普通冒烟脚本在 QEMU 异常退出时会把连接重置当成失败，而且串口文件
也可能来不及落盘。这个脚本单独跑：启动 QEMU（串口写文件），等系统
起来后用 QMP 敲命令，然后检查
  * 串口里有没有 "Shutting down..." / "Rebooting..."
  * QEMU 进程还在不在（reboot 时应该重启，进程 pid 会变）

用法：
    python tools/verify_power.py shutdown
    python tools/verify_power.py reboot
"""
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from qemu_smoke import QMP, WORK, QEMU, OVMF_CODE, OVMF_VARS_CANDIDATES  # noqa: E402


def find_vars():
    for p in OVMF_VARS_CANDIDATES:
        if p.exists():
            return p
    return None


def run(cmd_name, mode="bios"):
    WORK.mkdir(parents=True, exist_ok=True)
    serial = WORK / ("power_%s.log" % cmd_name)
    if serial.exists():
        serial.unlink()
    qmp_sock = WORK / ("power_%s.qmp" % cmd_name)

    args = [str(QEMU), "-cdrom", "os.iso", "-m", "256M",
            "-serial", "file:" + str(serial).replace("\\", "/"),
            "-qmp", "tcp:127.0.0.1:%d,server=on,wait=off" % (4599 if cmd_name == "shutdown" else 4600),
            "-display", "none"]
    if mode == "uefi":
        vars_src = find_vars()
        if not vars_src:
            raise SystemExit("OVMF vars not found")
        args = [str(QEMU),
                "-drive", "if=pflash,format=raw,unit=0,readonly=on,file=" +
                str(OVMF_CODE).replace("\\", "/"),
                "-drive", "if=pflash,format=raw,unit=1,file=" +
                str(vars_src).replace("\\", "/")] + args[2:]

    proc = subprocess.Popen(args, cwd=str(Path.cwd()))
    time.sleep(12)                       # 等系统起来

    qmp = QMP(4599 if cmd_name == "shutdown" else 4600)
    for ch in cmd_name:
        qmp.hmp("sendkey %s" % ch)
        time.sleep(0.08)
    qmp.hmp("sendkey ret")
    time.sleep(4)

    alive = proc.poll() is None
    try:
        qmp.sock.close()
    except Exception:
        pass
    if alive:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()

    text = serial.read_text(encoding="utf-8", errors="replace") if serial.exists() else ""
    tag = "Shutting down" if cmd_name == "shutdown" else "Rebooting"
    hit = tag in text
    print("[%s] serial says %-16s : %s" %
          (cmd_name, tag, "YES" if hit else "no"))
    if cmd_name == "reboot":
        print("[reboot] qemu still running after reboot: %s" % alive)
    tail = [l for l in text.splitlines() if l.strip()][-4:]
    print("[%s] serial tail:" % cmd_name)
    for l in tail:
        print("    " + l)
    return 0 if hit else 1


if __name__ == "__main__":
    which = sys.argv[1] if len(sys.argv) > 1 else "shutdown"
    mode = sys.argv[2] if len(sys.argv) > 2 else "bios"
    sys.exit(run(which, mode))
