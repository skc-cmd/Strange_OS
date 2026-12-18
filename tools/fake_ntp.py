#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
fake_ntp.py - 开发机侧的简易 NTP 服务器（只用于回归测试）

Strange OS 开机时会自动向 time.baidu.com 问一次时间（NTP/UDP 123）。
但很多开发环境/网络策略会封掉 UDP 123，测试机里就永远校不上时。
这个脚本在宿主机上开一个 NTP 服务，配合

    C:\\ETC\\NTPSRV.TXT   里写  10.0.2.2

就能在 QEMU 里把 guest 指向宿主（QEMU 用户态网络把 10.0.2.2 映射到宿主）。

用法：
    python tools/fake_ntp.py            # 监听 0.0.0.0:123
    python tools/fake_ntp.py --port 4123
"""
import argparse
import socket
import struct
import sys
import time

NTP_EPOCH = 2208988800          # 1900-01-01 -> 1970-01-01


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=123)
    ap.add_argument("--offset", type=float, default=0.0,
                    help="pretend the clock is this many seconds off")
    ap.add_argument("--once", action="store_true",
                    help="answer a single request and exit")
    args = ap.parse_args()

    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", args.port))
    print("[fake_ntp] listening on 0.0.0.0:%d" % args.port, flush=True)

    while True:
        data, addr = s.recvfrom(512)
        if len(data) < 48:
            continue
        # 解析客户端发来的时间戳，回包时带上服务器时间
        tx = struct.unpack("!II", data[40:48])
        now = time.time() + args.offset
        srv = struct.unpack("!II", data[40:48])      # 客户端发送时间
        recv_ts = struct.pack("!II", int(now + NTP_EPOCH), 0)
        send_ts = struct.pack("!II", int(now + NTP_EPOCH), 0)
        # 标准 48 字节 NTP 响应
        reply = struct.pack("!BBBB", 0x24, 0x00, 6, 0xEC)    # LI/VN/Mode, Stratum, Poll, Precision
        reply += b"\x00" * 12                               # Root Delay / Dispersion / Reference ID
        reply += struct.pack("!II", 0, 0)                   # Reference Timestamp
        reply += struct.pack("!II", srv[0], srv[1])          # Origination Timestamp（回显客户端）
        reply += recv_ts                                    # Receive Timestamp
        reply += send_ts                                    # Transmit Timestamp
        s.sendto(reply, addr)
        print("[fake_ntp] answered %s -> %s" %
              (addr, time.strftime("%Y-%m-%d %H:%M:%S",
                                    time.localtime(now))), flush=True)
        if args.once:
            return


if __name__ == "__main__":
    main()
