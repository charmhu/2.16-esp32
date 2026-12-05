#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
2.16 寸屏 RS485 双向功能测试 —— 电脑端（Modbus RTU 主站）

对应文档：RS485双向功能测试方案.md
对应固件：main/modbus_slave.c（UART2，TX=IO17 / RX=IO18 / DE=IO21，9600 8N1）

接线：USB-RS485 转换器 A/B 接板子 U14（SH1.0-3P）的 RS485_A / RS485_B，
      非隔离接口，建议同时接信号地；板子处于总线末端时把 SW4(Key6) 拨 ON 接入 120Ω 终端。

依赖：pip install pyserial

用法（站地址以屏幕显示的 SLAVE ADDRESS 为准，全 OFF 时为 1）：
    python tools/rs485_pc_test.py --port COM5 --addr 1 read     # 读一次开关状态
    python tools/rs485_pc_test.py --port COM5 --addr 1 on       # 电脑置开（屏幕开关变 ON）
    python tools/rs485_pc_test.py --port COM5 --addr 1 off      # 电脑置关
    python tools/rs485_pc_test.py --port COM5 --addr 1 monitor  # 持续轮询，触摸屏幕时这里实时显示状态
    python tools/rs485_pc_test.py --port COM5 --addr 1 auto     # 自动执行 RS485-02/03/04/05/06/07 并给出 PASS/FAIL
"""

import argparse
import sys
import time

import serial


class BusError(Exception):
    """总线/协议错误，信息直接面向排障。"""


def crc16(data: bytes) -> int:
    """CRC-16/Modbus，多项式 0xA001，初值 0xFFFF，发送时低字节在前。"""
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc


def with_crc(payload: bytes) -> bytes:
    crc = crc16(payload)
    return payload + bytes((crc & 0xFF, crc >> 8))


class Bus:
    def __init__(self, port: str, addr: int, baud: int = 9600, timeout: float = 0.35):
        self.addr = addr
        try:
            self.ser = serial.Serial(port=port, baudrate=baud, bytesize=8,
                                     parity=serial.PARITY_NONE, stopbits=1, timeout=timeout)
        except serial.SerialException as e:
            raise BusError(f"打不开 {port}：{e}\n检查 COM 号是否被其他串口工具占用。") from e

    def close(self):
        self.ser.close()

    def _read_exact(self, n: int) -> bytes:
        buf = b""
        while len(buf) < n:
            chunk = self.ser.read(n - len(buf))
            if not chunk:
                raise BusError(
                    f"只收到 {len(buf)}/{n} 字节，疑似超时。\n"
                    "排查顺序：A/B 是否接反 → 站地址是否与屏幕显示一致 → 波特率 9600 8N1 → 共地。")
            buf += chunk
        return buf

    def _request(self, function: int, payload: bytes) -> bytes:
        """发一帧请求并回收应答，校验地址/功能码/CRC。"""
        frame = with_crc(bytes((self.addr, function)) + payload)
        self.ser.reset_input_buffer()      # 丢掉上一笔可能残留的字节
        time.sleep(0.02)                   # 保证帧间间隔 > 3.5 字符时间（9600 下约 4 ms）
        self.ser.write(frame)
        self.ser.flush()

        head = self._read_exact(2)
        addr, func = head[0], head[1]
        if func & 0x80:                    # Modbus 异常应答固定 5 字节
            rest = self._read_exact(3)
            raise BusError(f"从站返回异常：功能码 0x{func:02X}，异常码 0x{rest[0]:02X}")
        if func == 0x01:
            resp = head + self._read_exact(4)    # 字节数 + 数据 + CRC
        elif func == 0x05:
            resp = head + self._read_exact(6)    # 回显地址/值 + CRC
        else:
            raise BusError(f"未知功能码 0x{func:02X}")

        if addr != self.addr:
            raise BusError(f"应答地址 {addr} 与请求 {self.addr} 不符")
        if crc16(resp[:-2]) != (resp[-2] | resp[-1] << 8):
            raise BusError(f"应答 CRC 错误：{resp.hex(' ').upper()}")
        return resp

    def read_coil(self) -> bool:
        """FC01 读 Coil 00001（协议地址 0），对应 RS485-05。"""
        resp = self._request(0x01, bytes((0x00, 0x00, 0x00, 0x01)))
        if resp[2] != 1:
            raise BusError(f"应答字节数异常：{resp[2]}")
        return bool(resp[3] & 0x01)

    def write_coil(self, on: bool) -> None:
        """FC05 写 Coil 00001，0xFF00=开 / 0x0000=关，对应 RS485-02/03。"""
        value = b"\xFF\x00" if on else b"\x00\x00"
        resp = self._request(0x05, b"\x00\x00" + value)
        if resp[:-2] != with_crc(bytes((self.addr, 0x05)) + b"\x00\x00" + value)[:-2]:
            raise BusError("FC05 应答未正确回显请求内容")


def text(on: bool) -> str:
    return "ON (开)" if on else "OFF(关)"


def wait_touch(bus: Bus, expect: bool, timeout: float) -> None:
    """等待触摸把线圈翻成 expect，对应 RS485-06/07。"""
    print(f">>> 请触摸屏幕上的开关，把它切到 {text(expect)}（{timeout:.0f} s 内）")
    deadline = time.time() + timeout
    errors = 0
    while time.time() < deadline:
        try:
            if bus.read_coil() == expect:
                print(f"    电脑已读到 {text(expect)}")
                return
        except BusError:
            # 485 链路偶发超时属正常，继续轮询而不是直接判失败
            errors += 1
        time.sleep(0.2)
    detail = f"（期间 {errors} 次轮询超时）" if errors else ""
    raise BusError(f"等待触摸超时{detail}：电脑一直没读到状态变化，检查触摸是否生效、轮询是否正常。")


def cmd_auto(bus: Bus, args) -> int:
    steps = []

    def step(name):
        def deco(fn):
            steps.append((name, fn))
            return fn
        return deco

    @step("RS485-05 读取当前状态")
    def _():
        print("    初始状态 =", text(bus.read_coil()))

    @step("RS485-02 电脑置开，读回应为开")
    def _():
        bus.write_coil(True)
        assert bus.read_coil(), "读回不是开"
        print("    屏幕应显示 ON，电脑读回 ON")

    @step("RS485-04 连续 3 次重复写开，状态不得翻转")
    def _():
        for _ in range(3):
            bus.write_coil(True)
        assert bus.read_coil(), "重复写开后状态被改变"

    @step("RS485-03 电脑置关，读回应为关")
    def _():
        bus.write_coil(False)
        assert not bus.read_coil(), "读回不是关"
        print("    屏幕应显示 OFF，电脑读回 OFF")

    @step("RS485-06 触摸置开，电脑轮询到开")
    def _():
        wait_touch(bus, True, args.touch_timeout)

    @step("RS485-07 触摸置关，电脑轮询到关")
    def _():
        wait_touch(bus, False, args.touch_timeout)

    failed = 0
    for name, fn in steps:
        print(f"\n[{name}]")
        try:
            fn()
            print("    结果：PASS")
        except (BusError, AssertionError) as e:
            failed += 1
            print(f"    结果：FAIL —— {e}")
            break
    print("\n====== 自动测试结束：", "全部通过" if not failed else "存在失败项", "======")
    return 1 if failed else 0


def cmd_monitor(bus: Bus, args) -> int:
    logf = open(args.log, "a", encoding="utf-8") if args.log else None
    print(f"开始轮询 Coil 00001（每 {args.interval:.2f} s），触摸屏幕或另开终端发 on/off 都会在这里显示，Ctrl+C 退出。")
    if logf:
        print(f"状态变化会追加写入 {args.log}")
    last = None
    errors = 0
    try:
        while True:
            try:
                state = bus.read_coil()
                if state != last:
                    print(f"[{time.strftime('%H:%M:%S')}] 开关状态 = {text(state)}")
                    if logf:
                        logf.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')} Coil 00001 = {text(state)}\n")
                        logf.flush()
                    last = state
                errors = 0
            except BusError as e:
                errors += 1
                if errors == 1 or errors % 10 == 0:
                    print(f"[{time.strftime('%H:%M:%S')}] 读取失败（连续 {errors} 次）：{e}", file=sys.stderr)
            time.sleep(args.interval)
    except KeyboardInterrupt:
        return 0
    finally:
        if logf:
            logf.close()


def main() -> int:
    ap = argparse.ArgumentParser(description="2.16 寸屏 RS485 / Modbus RTU 电脑端测试工具")
    ap.add_argument("--port", required=True, help="USB-RS485 转换器的串口，如 COM5 或 /dev/ttyUSB0")
    ap.add_argument("--addr", type=int, default=1, help="从站地址，与屏幕显示一致，默认 1")
    ap.add_argument("--baud", type=int, default=9600, help="波特率，须与固件一致，默认 9600")
    ap.add_argument("--interval", type=float, default=0.2, help="monitor 轮询间隔秒，默认 0.2")
    ap.add_argument("--log", help="monitor 模式下把状态变化追加写入该文件")
    ap.add_argument("--touch-timeout", type=float, default=30, help="auto 中等待触摸的秒数，默认 30")
    ap.add_argument("command", choices=["read", "on", "off", "monitor", "auto"])
    args = ap.parse_args()

    if not 1 <= args.addr <= 247:
        ap.error("站地址范围 1~247（0 是广播，不能用于读取）")

    try:
        bus = Bus(args.port, args.addr, args.baud)
    except BusError as e:
        print(e, file=sys.stderr)
        return 2

    try:
        if args.command == "read":
            print("Coil 00001 =", text(bus.read_coil()))
        elif args.command == "on":
            bus.write_coil(True)
            print("已置开，读回 =", text(bus.read_coil()))
        elif args.command == "off":
            bus.write_coil(False)
            print("已置关，读回 =", text(bus.read_coil()))
        elif args.command == "monitor":
            return cmd_monitor(bus, args)
        elif args.command == "auto":
            return cmd_auto(bus, args)
        return 0
    except BusError as e:
        print(f"失败：{e}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 0
    finally:
        bus.close()


if __name__ == "__main__":
    sys.exit(main())
