#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""RS485 原始监听器：把串口收到的每一个字节都打印出来，不做地址/CRC 校验。

用途：确认电脑端到底能不能收到 ESP32 发来的数据。

用法：
    python tools/rs485_listen.py --port COM29 --addr 31            # 发请求触发应答 + 监听
    python tools/rs485_listen.py --port COM29 --passive            # 只监听，不发任何数据
    python tools/rs485_listen.py --port COM29 --scan-baud          # 逐个波特率试听
"""

import argparse
import sys
import time

import serial


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def with_crc(payload: bytes) -> bytes:
    crc = crc16(payload)
    return payload + bytes((crc & 0xFF, crc >> 8))


def listen(port: str, baud: int, duration: float, addr=None, period: float = 0.2) -> int:
    """监听 duration 秒；给了 addr 就周期性发 FC01 请求，触发从站应答。"""
    s = serial.Serial(port=port, baudrate=baud, bytesize=8,
                      parity=serial.PARITY_NONE, stopbits=1, timeout=0.05)
    s.reset_input_buffer()

    frame = with_crc(bytes((addr, 0x01, 0x00, 0x00, 0x00, 0x01))) if addr else None
    mode = f"主动请求 + 监听（每 {period*1000:.0f} ms 发一次）" if frame else "纯监听（不发送任何数据）"
    print(f"=== {port} @ {baud} 8N1，{mode}，{duration:.0f} s ===", flush=True)

    total = 0
    sent = 0
    next_tx = time.time()
    end = time.time() + duration

    while time.time() < end:
        if frame and time.time() >= next_tx:
            s.write(frame)
            s.flush()
            sent += 1
            next_tx = time.time() + period

        waiting = s.in_waiting
        if waiting:
            data = s.read(waiting)
            total += len(data)
            print(f"  [{time.strftime('%H:%M:%S')}] +{len(data):2d} B   {data.hex(' ').upper()}", flush=True)
        else:
            time.sleep(0.005)

    s.close()
    print(f"--- 共发出 {sent} 帧，收到 {total} 字节 ---\n", flush=True)
    return total


def main() -> int:
    ap = argparse.ArgumentParser(description="RS485 原始监听器")
    ap.add_argument("--port", required=True)
    ap.add_argument("--addr", type=int, default=1)
    ap.add_argument("--baud", type=int, default=9600)
    ap.add_argument("--duration", type=float, default=20.0)
    ap.add_argument("--period", type=float, default=0.2, help="主动请求间隔秒")
    ap.add_argument("--passive", action="store_true", help="只监听，不发数据")
    ap.add_argument("--scan-baud", action="store_true", help="逐个波特率试听")
    args = ap.parse_args()

    try:
        if args.scan_baud:
            for baud in (9600, 4800, 19200, 38400, 57600, 115200, 2400, 1200):
                listen(args.port, baud, 3.0, addr=args.addr)
        else:
            listen(args.port, args.baud, args.duration,
                   addr=None if args.passive else args.addr, period=args.period)
    except serial.SerialException as e:
        print(f"串口打不开（被其他软件占用？）：{e}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
