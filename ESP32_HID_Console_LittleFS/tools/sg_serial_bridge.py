#!/usr/bin/env python3
"""
SG-DUCK 无网卡双机串口/蓝牙桥接工具 (控制机 Windows/Linux <-> 目标机 Linux/macOS)

特性：
  1. 零新增网卡：纯用户态串口 / BLE 5.0 通信 + 127.0.0.1 本地回环端口转发（ip addr / ipconfig 零新网卡）。
  2. 双通道支持：
     - 有线双串口（--port COMx）：CH343 <-> 原生 USB OTG CDC（921600 bps，~60-90 KB/s）
     - 纯蓝牙无线（--ble）：控制机仅用 BLE 5.0 无线直连 SG-DUCK，单线插目标机即可双向交互（SSH/文件/隧道）
  3. 抗丢包可靠链路：COBS 帧定界 + CRC32 校验 + 滑动窗口 ACK/重传，彻底解决无流控丢包问题。
  4. 自动防呆 DTR/RTS：
     - CH343 侧 (控制机 / COMx)：自动置 dtr=False, rts=False（防 ESP32-S3 自动下载电路触发复位）。
     - USB OTG CDC 侧 (目标机 / /dev/ttyACM0)：自动置 dtr=True（确保 TinyUSB tud_cdc_n_connected 就绪）。
  5. 一键自动进出 SG-DUCK 透传模式（串口 --auto-bridge；BLE 默认自动鉴权启停）。
  6. 五大开箱功能：
     - ctl     : 控制台模式查询 / 启停串口或蓝牙透传
     - ping    : 链路连通性 + RTT 延迟测试
     - send/recv: 免 SSH 直接双向文件传输（进度 + 速率 + SHA-256 校验）
     - tunnel  : 双向多连接并发 TCP <-> 串口/BLE <-> TCP 隧道（直接跑 SSH / SCP / SFTP / 任意本地端口）
     - selftest: 免硬件内存模拟（含随机丢包/字节损坏注入与 BLE 延迟非对称分片测试）全链路自检

依赖：
  - 串口模式：Python 3.8+ 与 pyserial（pip install pyserial 或 Linux sudo apt install python3-serial）
  - 蓝牙模式（仅控制机）：Python 3.8+ 与 bleak（pip install bleak，Windows 原生 WinRT 免驱动）
"""

import _thread
import argparse
import asyncio
import ctypes
import getpass
import hashlib
import hmac
import ipaddress
import secrets
import json
import os
import queue
import random
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from typing import Dict, List, Optional, Tuple

try:
    import serial
except ImportError:
    serial = None

try:
    import fcntl
    import termios
except ImportError:
    fcntl = None
    termios = None

try:
    from bleak import BleakClient, BleakScanner
    try:
        from bleak.exc import BleakError
    except ImportError:
        BleakError = Exception
    try:
        from bleak.exc import BleakGATTProtocolError
    except ImportError:
        BleakGATTProtocolError = None
except ImportError:
    BleakClient = None
    BleakScanner = None
    BleakError = None
    BleakGATTProtocolError = None


# ===================== 常量定义 =====================
CONSOLE_BAUD = 115200
DEFAULT_BRIDGE_BAUD = 921600
EXIT_MAGIC = b"SG_EXIT_BRIDGE_NOW!\n"

# SG-DUCK BLE 5.0 NUS & 专用无线透传特征值 UUID
BLE_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
BLE_CHAR_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
BLE_CHAR_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
BLE_BRIDGE_RX_UUID = "6e400004-b5a3-f393-e0a9-e50e24dcca9e"
BLE_BRIDGE_TX_UUID = "6e400005-b5a3-f393-e0a9-e50e24dcca9e"
DEFAULT_BLE_DEVICE_NAME = "SG_Duck"

# Link Frame Types
FT_DATA = 1
FT_ACK = 2
FT_RESET = 3
FT_RESET_ACK = 4
FT_PING = 5
FT_PONG = 6

# Mux / App Message Types
MSG_OPEN = 1
MSG_OPEN_OK = 2
MSG_OPEN_ERR = 3
MSG_DATA = 4
MSG_CLOSE = 5
MSG_EOF = 6

MSG_FILE_META = 10
MSG_FILE_CHUNK = 11
MSG_FILE_DONE = 12
MSG_FILE_ACK = 13

MSG_SHELL_OPEN = 20
MSG_SHELL_DATA = 21
MSG_SHELL_RESIZE = 22
MSG_SHELL_EXIT = 23
MSG_EXEC_REQ = 24
MSG_EXEC_RESP = 25

# 链路调优参数：窗口在途 <= 4 * 768 = 3 KB，远小于 ESP32-S3 8KB UART RX / 4KB USB RX 缓冲，避免无流控溢出
MAX_FRAME_PAYLOAD = 768
WINDOW_SIZE = 4
RETRANSMIT_TIMEOUT_SEC = 0.25

# BLE 5.0 无线链路调优参数（兼容有线对端 768 B；6*460=2.76KB < 3KB，远小于 ESP32 32KB BLE 环形缓冲）
BLE_MAX_FRAME_PAYLOAD = 460
BLE_WINDOW_SIZE = 6
BLE_RETRANSMIT_TIMEOUT_SEC = 0.65

LINK_HEADER_FMT = ">BBHHH"
LINK_HEADER_SIZE = struct.calcsize(LINK_HEADER_FMT)
CRC_FMT = ">I"
CRC_SIZE = struct.calcsize(CRC_FMT)


def fmt_bytes(n: float) -> str:
    if n < 1024:
        return f"{int(n)} B"
    if n < 1024 * 1024:
        return f"{n / 1024:.1f} KB"
    return f"{n / (1024 * 1024):.2f} MB"


# ===================== COBS 编解码 =====================
def cobs_encode(data: bytes) -> bytes:
    out = bytearray()
    code_idx = 0
    out.append(0)
    code = 1
    for b in data:
        if b == 0:
            out[code_idx] = code
            code_idx = len(out)
            out.append(0)
            code = 1
        else:
            out.append(b)
            code += 1
            if code == 0xFF:
                out[code_idx] = code
                code_idx = len(out)
                out.append(0)
                code = 1
    out[code_idx] = code
    return bytes(out)


def cobs_decode(data: bytes) -> Optional[bytes]:
    if not data:
        return None
    out = bytearray()
    idx = 0
    n = len(data)
    while idx < n:
        code = data[idx]
        if code == 0:
            return None
        idx += 1
        end = idx + code - 1
        if end > n:
            return None
        out.extend(data[idx:end])
        idx = end
        if code < 0xFF and idx < n:
            out.append(0)
    return bytes(out)


# ===================== 底层字节流抽象（真实串口 / BLE 5.0 / 内存测试） =====================
class ByteStream:
    role: str = "generic"

    def read(self, size: int) -> bytes:
        raise NotImplementedError

    def write(self, data: bytes) -> int:
        raise NotImplementedError

    def flush(self) -> None:
        pass

    def close(self) -> None:
        pass


_BLE_ADDR_RE = re.compile(
    r"^([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}$|^[0-9a-fA-F]{8}-([0-9a-fA-F]{4}-){3}[0-9a-fA-F]{12}$"
)


class BleByteStream(ByteStream):
    """通过 BLE 5.0 GATT (6e400004/05) 与 SG-DUCK 建立纯无线双向透传字节流（依赖 bleak）。"""

    def __init__(
        self,
        device: str = DEFAULT_BLE_DEVICE_NAME,
        token: str = "",
        scan_timeout: float = 8.0,
        auto_bridge: bool = True,
        verbose: bool = False,
    ):
        if BleakClient is None or BleakScanner is None:
            raise RuntimeError("缺少 bleak 依赖，请先安装：pip install bleak")
        self.role = "ble"
        self.device_hint = (device or DEFAULT_BLE_DEVICE_NAME).strip()
        self.token = token
        self.scan_timeout = scan_timeout
        self.auto_bridge = auto_bridge
        self.verbose = verbose

        self.port = f"BLE:{self.device_hint}"
        self.peer_name = self.device_hint
        self.peer_address = ""
        self.mtu = 23
        self._char_max_write = 0
        self.max_write_chunk = 20
        self._write_count = 0
        self._data_write_count = 0
        self._last_write_ts = 0.0
        self._ble_write_lock: Optional[asyncio.Lock] = None
        self._bridge_started = False
        self._closed = False
        self._disconnected = threading.Event()

        self._rx_q: queue.Queue = queue.Queue()
        self._rx_buf = bytearray()
        self._ctl_q: queue.Queue = queue.Queue()
        self._ctl_buf = ""

        self._loop = asyncio.new_event_loop()
        self._loop_ready = threading.Event()
        self._loop_thread = threading.Thread(target=self._run_loop, daemon=True)
        self._loop_thread.start()
        self._loop_ready.wait(timeout=3.0)

        self._client = None
        try:
            self._run_coro(self._connect_async(), timeout=self.scan_timeout + 15.0)
        except Exception:
            self._shutdown_loop()
            raise

    def _run_loop(self) -> None:
        asyncio.set_event_loop(self._loop)
        self._loop_ready.set()
        self._loop.run_forever()
        try:
            pending = asyncio.all_tasks(self._loop)
            for task in pending:
                task.cancel()
            if pending:
                self._loop.run_until_complete(asyncio.gather(*pending, return_exceptions=True))
        except Exception:
            pass
        self._loop.close()

    def _run_coro(self, coro, timeout: float = 10.0):
        fut = asyncio.run_coroutine_threadsafe(coro, self._loop)
        return fut.result(timeout=timeout)

    def _shutdown_loop(self) -> None:
        if self._loop.is_running():
            self._loop.call_soon_threadsafe(self._loop.stop)
        self._loop_thread.join(timeout=2.0)

    def _on_disconnected(self, _client) -> None:
        self._disconnected.set()
        if not self._closed:
            print("\n[ble] BLE 蓝牙连接已断开！", file=sys.stderr)

    def _on_ctl_notify(self, _sender, data: bytearray) -> None:
        text = bytes(data).decode("utf-8", errors="ignore")
        self._ctl_buf += text
        while "\n" in self._ctl_buf:
            line, self._ctl_buf = self._ctl_buf.split("\n", 1)
            s = line.strip()
            if not s.startswith("{"):
                continue
            try:
                obj = json.loads(s)
            except Exception:
                continue
            self._ctl_q.put(obj)

    def _on_bridge_notify(self, _sender, data: bytearray) -> None:
        if data:
            self._rx_q.put(bytes(data))

    async def _find_target_async(self):
        if _BLE_ADDR_RE.match(self.device_hint):
            return self.device_hint, self.device_hint, None

        print(f"[ble] 正在扫描 BLE 5.0 设备（目标：{self.device_hint}，超时 {self.scan_timeout:.0f}s）...", file=sys.stderr)
        target_low = self.device_hint.lower()
        found_items = []
        try:
            discovered = await BleakScanner.discover(timeout=self.scan_timeout, return_adv=True)
            for _addr, (dev, adv) in discovered.items():
                uuids = [u.lower() for u in (getattr(adv, "service_uuids", None) or [])]
                rssi = getattr(adv, "rssi", None)
                found_items.append((dev, uuids, rssi))
        except TypeError:
            devices = await BleakScanner.discover(timeout=self.scan_timeout)
            for dev in devices:
                uuids = [u.lower() for u in (getattr(dev, "metadata", {}).get("uuids") or [])]
                rssi = getattr(dev, "rssi", None)
                found_items.append((dev, uuids, rssi))

        # 优先按精确名称 -> 忽略大小写名称 -> NUS Service UUID 匹配
        exact = []
        partial = []
        by_uuid = []
        for dev, uuids, rssi in found_items:
            name = (dev.name or "").strip()
            name_low = name.lower()
            has_nus = BLE_SERVICE_UUID in uuids
            if target_low and name_low == target_low:
                exact.append((dev, rssi))
            elif target_low and target_low != "auto" and target_low in name_low:
                partial.append((dev, rssi))
            elif has_nus:
                by_uuid.append((dev, rssi))

        candidates = exact or partial or by_uuid
        if not candidates:
            raise RuntimeError(
                f"未扫描到 BLE 设备 '{self.device_hint}'（请确认 SG-DUCK 已上电、蓝牙广播已开启，且未被浏览器/手机占用连接）"
            )
        candidates.sort(key=lambda item: item[1] if item[1] is not None else -999, reverse=True)
        best_dev, best_rssi = candidates[0]
        return best_dev, (best_dev.name or best_dev.address), best_rssi

    async def _connect_async(self) -> None:
        target, display_name, rssi = await self._find_target_async()
        rssi_txt = f", RSSI={rssi} dBm" if rssi is not None else ""
        addr_txt = target.address if hasattr(target, "address") else str(target)
        print(f"[ble] 已发现 {display_name} ({addr_txt}{rssi_txt})，正在连接...", file=sys.stderr)

        client = BleakClient(target, disconnected_callback=self._on_disconnected)
        await client.connect()
        try:
            self._client = client
            self.peer_name = display_name
            self.peer_address = getattr(client, "address", addr_txt)
            self.port = f"BLE:{self.peer_name}({self.peer_address})"

            # 尝试获取协商后的 MTU（Windows WinRT 通常为 247~517）
            mtu = getattr(client, "mtu_size", 23) or 23
            self.mtu = int(mtu)

            services = client.services
            bridge_rx = services.get_characteristic(BLE_BRIDGE_RX_UUID) if services else None
            bridge_tx = services.get_characteristic(BLE_BRIDGE_TX_UUID) if services else None
            if bridge_rx is None or bridge_tx is None:
                raise RuntimeError(
                    "已连上 SG-DUCK，但未发现 BLE 无线透传特征值 (6e400004/05)。"
                    "请先将开发板固件升级至 v11.1+（含 BLE-CDC 透传支持）。"
                )
            char_max = getattr(bridge_rx, "max_write_without_response_size", None)
            self._char_max_write = int(char_max) if isinstance(char_max, int) and char_max >= 20 else 0
            self._update_max_write_chunk()

            await client.start_notify(BLE_CHAR_TX_UUID, self._on_ctl_notify)
            await client.start_notify(BLE_BRIDGE_TX_UUID, self._on_bridge_notify)
            print(f"[ble] 已连接 {self.peer_name} (MTU={self.mtu}, chunk={self.max_write_chunk} B)", file=sys.stderr)

            if self.auto_bridge:
                res = await self._console_request_async({"type": "bridge_start", "mode": "ble"}, timeout=5.0)
                if not res.get("ok"):
                    err_msg = res.get("msg", "unknown_error")
                    if err_msg == "unauthorized":
                        raise RuntimeError("BLE 鉴权失败（unauthorized）：请检查 --token 或 SG_DUCK_TOKEN 是否与固件 WEB_PASSWORD 一致")
                    raise RuntimeError(f"开启 BLE 无线透传失败：{res}")
                self._bridge_started = True
                fw_mtu = res.get("bleMtu")
                if isinstance(fw_mtu, int) and fw_mtu >= 23:
                    self.mtu = min(self.mtu, fw_mtu) if self.mtu > 23 else fw_mtu
                    self._update_max_write_chunk()
                print(
                    f"[ble] BLE <-> OTG CDC 无线透传已启动 "
                    f"(usbCdcConnected={res.get('usbCdcConnected')}, MTU={self.mtu}, chunk={self.max_write_chunk} B)",
                    file=sys.stderr,
                )
        except Exception:
            try:
                if client.is_connected:
                    await client.disconnect()
            except Exception:
                pass
            self._client = None
            raise

    async def _write_ctl_async(self, data: bytes) -> None:
        chunk_sz = max(20, min(self.max_write_chunk, 200))
        for off in range(0, len(data), chunk_sz):
            part = data[off : off + chunk_sz]
            await self._client.write_gatt_char(BLE_CHAR_RX_UUID, part, response=False)
            if len(data) > chunk_sz:
                await asyncio.sleep(0.006)

    async def _console_request_async(self, payload: dict, timeout: float = 5.0) -> dict:
        if not self._client or not self._client.is_connected:
            raise RuntimeError("BLE 未连接")
        while not self._ctl_q.empty():
            try:
                self._ctl_q.get_nowait()
            except queue.Empty:
                break

        req = dict(payload)
        if self.token and "token" not in req:
            req["token"] = self.token
        raw = json.dumps(req, separators=(",", ":")).encode("utf-8")
        packet = f"\nESPMSG:{len(raw)}\n".encode("ascii") + raw
        await self._write_ctl_async(packet)

        expected_type = req.get("type")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self._disconnected.is_set():
                raise RuntimeError("等待控制响应期间 BLE 已断开")
            try:
                obj = self._ctl_q.get_nowait()
            except queue.Empty:
                await asyncio.sleep(0.02)
                continue
            if obj.get("msg") == "ready":
                continue
            resp_type = obj.get("type")
            if (
                obj.get("ok") is False
                or not expected_type
                or resp_type == expected_type
                or (expected_type in ("bridge_start", "bridge_stop") and resp_type == "bridge_status")
            ):
                return obj
        raise TimeoutError(f"BLE 控制指令 '{expected_type}' 响应超时")

    def console_request(self, payload: dict, timeout: float = 5.0) -> dict:
        return self._run_coro(self._console_request_async(payload, timeout=timeout), timeout=timeout + 2.0)

    def _update_max_write_chunk(self) -> None:
        # ESP32 NimBLE 固件默认特征最大属性长度为 BLE_ATT_ATTR_MAX_LEN = 512 B，
        # BLE_MAX_FRAME_PAYLOAD=460 编码后最大线帧约 475 B；上限 490 B 可令单帧 1 次 GATT Write 完成，
        # 减少 50% WinRT GATT 写队列压力与 Error 17 概率（兼容 BlueZ < 5.62 char_max==20 quirk）
        limit = self.mtu - 3
        if self._char_max_write > 20:
            limit = min(limit, self._char_max_write)
        self.max_write_chunk = max(20, min(limit, 490))

    def _is_retryable_write_error(self, err: Exception) -> bool:
        if self._disconnected.is_set() or not self._client or not self._client.is_connected:
            return False
        msg = str(err).lower()
        if any(k in msg for k in ("not connected", "disconnected", "device is closed", "unreachable")):
            return False
        if BleakGATTProtocolError is not None and isinstance(err, BleakGATTProtocolError):
            return True
        if BleakError is not None and isinstance(err, BleakError):
            return True
        if "insufficient resource" in msg or "gatt protocol error" in msg:
            return True
        return False

    async def _write_bridge_async(self, data: bytes) -> int:
        if not self._client or not self._client.is_connected or self._disconnected.is_set():
            raise EOFError("BLE 连接已断开")
        if self._ble_write_lock is None:
            self._ble_write_lock = asyncio.Lock()
        async with self._ble_write_lock:
            chunk_sz = self.max_write_chunk
            total = len(data)
            off = 0
            retry_delays = (0.025, 0.060, 0.120, 0.240)
            while off < total:
                if not self._client or not self._client.is_connected or self._disconnected.is_set():
                    raise EOFError("BLE 连接已断开")
                part = data[off : off + chunk_sz]
                off += len(part)
                self._write_count += 1
                # 仅对批量数据分片周期性带确认写（WinRT 信用同步），不阻塞小 ACK/控制帧
                if len(part) > 32:
                    self._data_write_count += 1
                    use_resp = (self._data_write_count % 12 == 0)
                else:
                    use_resp = False

                # 连续 WriteWithoutResponse 保留 2ms 节拍，防止灌满 WinRT 本地 GATT 队列触发 Error 17
                if not use_resp and self._last_write_ts > 0.0:
                    gap = time.monotonic() - self._last_write_ts
                    if gap < 0.002:
                        await asyncio.sleep(0.002 - gap)

                attempt = 0
                while True:
                    if not self._client or not self._client.is_connected or self._disconnected.is_set():
                        raise EOFError("BLE 连接已断开")
                    try:
                        await self._client.write_gatt_char(BLE_BRIDGE_RX_UUID, part, response=use_resp)
                        self._last_write_ts = time.monotonic()
                        break
                    except Exception as e:
                        if not self._is_retryable_write_error(e) or attempt >= len(retry_delays):
                            if self._disconnected.is_set() or not self._client or not self._client.is_connected:
                                raise EOFError(f"BLE 连接已断开: {e}") from e
                            raise
                        delay = retry_delays[attempt]
                        attempt += 1
                        if self.verbose:
                            print(
                                f"[ble] GATT 写入瞬态拥塞 ({e})，{int(delay * 1000)}ms 后第 {attempt}/{len(retry_delays)} 次重试...",
                                file=sys.stderr,
                            )
                        await asyncio.sleep(delay)
            return total

    def read(self, size: int) -> bytes:
        if not self._rx_buf:
            try:
                if self._disconnected.is_set():
                    chunk = self._rx_q.get_nowait()
                else:
                    chunk = self._rx_q.get(timeout=0.05)
                self._rx_buf.extend(chunk)
                # 合并队列里已到达的数据块，减少上层循环次数
                while len(self._rx_buf) < size:
                    try:
                        self._rx_buf.extend(self._rx_q.get_nowait())
                    except queue.Empty:
                        break
            except queue.Empty:
                if self._disconnected.is_set():
                    raise EOFError("BLE 连接已断开")
                return b""
        out = bytes(self._rx_buf[:size])
        del self._rx_buf[:size]
        return out

    def write(self, data: bytes) -> int:
        if not data:
            return 0
        return self._run_coro(self._write_bridge_async(data), timeout=8.0)

    async def _close_async(self) -> None:
        if self._client and self._client.is_connected:
            if self._bridge_started and self.auto_bridge:
                try:
                    await self._console_request_async({"type": "bridge_stop"}, timeout=2.5)
                except Exception:
                    pass
            try:
                await self._client.stop_notify(BLE_BRIDGE_TX_UUID)
            except Exception:
                pass
            try:
                await self._client.stop_notify(BLE_CHAR_TX_UUID)
            except Exception:
                pass
            try:
                await self._client.disconnect()
            except Exception:
                pass

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            if self._loop.is_running():
                self._run_coro(self._close_async(), timeout=5.0)
        except Exception:
            pass
        finally:
            self._shutdown_loop()


_TERMIOS_NOTICE_SHOWN = False


class _PosixTermiosSerial:
    """Linux / POSIX 零外部依赖纯标准库串口封装（无需 python3-serial）。"""

    _TIOCMGET = 0x5415
    _TIOCMSET = 0x5418
    _TIOCM_DTR = 0x002
    _TIOCM_RTS = 0x004
    _FIONREAD = 0x541B

    def __init__(self, port: str, baud: int, timeout: float = 0.02, dtr: bool = False, rts: bool = False):
        if os.name != "posix" or termios is None or fcntl is None:
            raise RuntimeError("当前平台不支持 POSIX termios 后端，请安装 pyserial：pip install pyserial")
        self.port = port
        self.baudrate = baud
        self.timeout = timeout
        self._fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            self._configure(baud)
            self._set_modem_lines(dtr=dtr, rts=rts)
        except Exception:
            os.close(self._fd)
            self._fd = -1
            raise

    def _configure(self, baud: int) -> None:
        baud_const = getattr(termios, f"B{baud}", None)
        if baud_const is None:
            raise RuntimeError(f"当前系统 termios 不支持波特率 {baud}，请改用 921600/460800/115200 或安装 python3-serial")
        attrs = termios.tcgetattr(self._fd)
        # Raw 8N1, no flow control, no echo/canonical/signals
        attrs[0] &= ~(
            termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP
            | termios.INLCR | termios.IGNCR | termios.ICRNL | termios.IXON | termios.IXOFF
        )
        attrs[1] &= ~termios.OPOST
        attrs[2] &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB | getattr(termios, "CRTSCTS", 0))
        attrs[2] |= (termios.CS8 | termios.CREAD | termios.CLOCAL)
        attrs[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON | termios.ISIG | termios.IEXTEN)
        attrs[4] = baud_const
        attrs[5] = baud_const
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(self._fd, termios.TCSANOW, attrs)

    def _set_modem_lines(self, dtr: bool, rts: bool) -> None:
        try:
            buf = struct.pack("I", 0)
            res = fcntl.ioctl(self._fd, self._TIOCMGET, buf)
            flags = struct.unpack("I", res)[0]
            if dtr:
                flags |= self._TIOCM_DTR
            else:
                flags &= ~self._TIOCM_DTR
            if rts:
                flags |= self._TIOCM_RTS
            else:
                flags &= ~self._TIOCM_RTS
            fcntl.ioctl(self._fd, self._TIOCMSET, struct.pack("I", flags))
        except OSError:
            pass

    @property
    def in_waiting(self) -> int:
        if self._fd < 0:
            return 0
        try:
            res = fcntl.ioctl(self._fd, self._FIONREAD, struct.pack("I", 0))
            return struct.unpack("I", res)[0]
        except OSError:
            return 0

    def read(self, size: int = 1) -> bytes:
        if self._fd < 0 or size <= 0:
            return b""
        wait = self.timeout if (self.timeout is not None and self.timeout >= 0) else None
        r, _, _ = select.select([self._fd], [], [], wait)
        if not r:
            return b""
        try:
            data = os.read(self._fd, size)
        except BlockingIOError:
            return b""
        if data == b"":
            raise OSError("serial device disconnected (EOF)")
        return data

    def write(self, data: bytes) -> int:
        if self._fd < 0 or not data:
            return 0
        view = memoryview(data)
        total = 0
        deadline = time.monotonic() + 1.5
        while total < len(view):
            try:
                n = os.write(self._fd, view[total:])
                if n > 0:
                    total += n
                    continue
            except BlockingIOError:
                pass
            remain = deadline - time.monotonic()
            if remain <= 0:
                break
            select.select([], [self._fd], [], min(0.02, remain))
        return total

    def flush(self) -> None:
        if self._fd >= 0:
            try:
                termios.tcdrain(self._fd)
            except OSError:
                pass

    def reset_input_buffer(self) -> None:
        if self._fd >= 0:
            try:
                termios.tcflush(self._fd, termios.TCIFLUSH)
            except OSError:
                pass

    def reset_output_buffer(self) -> None:
        if self._fd >= 0:
            try:
                termios.tcflush(self._fd, termios.TCOFLUSH)
            except OSError:
                pass

    def close(self) -> None:
        if self._fd >= 0:
            try:
                os.close(self._fd)
            except OSError:
                pass
            self._fd = -1


def _open_raw_serial(port: str, baud: int, timeout: float, dtr: bool, rts: bool):
    global _TERMIOS_NOTICE_SHOWN
    if serial is not None:
        ser = serial.Serial()
        ser.port = port
        ser.baudrate = baud
        ser.timeout = timeout
        ser.write_timeout = 1.0
        ser.dtr = dtr
        ser.rts = rts
        ser.open()
        return ser
    if os.name == "posix" and termios is not None and fcntl is not None:
        if not _TERMIOS_NOTICE_SHOWN:
            _TERMIOS_NOTICE_SHOWN = True
            print("[serial] 未检测到 pyserial，已自动启用 Linux 纯标准库 termios 零依赖后端", file=sys.stderr)
        return _PosixTermiosSerial(port=port, baud=baud, timeout=timeout, dtr=dtr, rts=rts)
    raise RuntimeError("缺少 pyserial 依赖，请先安装：pip install pyserial（Linux 下无需依赖即可自动使用内置 termios 后端）")


class SerialByteStream(ByteStream):
    def __init__(self, port: str, baud: int, role: str = "auto", timeout: float = 0.02):
        resolved_role = self.resolve_role(port, role)
        self.role = resolved_role
        self.port = port
        self.baud = baud
        # 关键防呆：CH343 侧必须 DTR=False/RTS=False 防复位；原生 USB CDC 侧必须 DTR=True 触发 TinyUSB 连接态
        dtr_val = True if resolved_role == "cdc" else False
        self._ser = _open_raw_serial(port=port, baud=baud, timeout=timeout, dtr=dtr_val, rts=False)
        time.sleep(0.05)
        self._ser.reset_input_buffer()
        self._ser.reset_output_buffer()

    @staticmethod
    def resolve_role(port: str, role: str) -> str:
        if role in ("ch343", "cdc"):
            return role
        low = port.lower()
        if "ttyacm" in low or "usbmodem" in low:
            return "cdc"
        return "ch343"

    def read(self, size: int) -> bytes:
        n = self._ser.in_waiting
        if n > 0:
            return self._ser.read(min(n, size))
        return self._ser.read(1)

    def write(self, data: bytes) -> int:
        return self._ser.write(data)

    def flush(self) -> None:
        self._ser.flush()

    def close(self) -> None:
        try:
            self._ser.close()
        except Exception:
            pass


# ===================== SG-DUCK 控制台协议辅助（CH343 侧进出透传） =====================
def sg_console_request(port: str, payload: dict, timeout: float = 3.0) -> dict:
    ser = _open_raw_serial(port=port, baud=CONSOLE_BAUD, timeout=0.05, dtr=False, rts=False)
    try:
        time.sleep(0.18)
        ser.reset_input_buffer()
        ser.write(b"\n")
        ser.flush()
        time.sleep(0.04)
        ser.reset_input_buffer()

        raw = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        header = f"\nESPMSG:{len(raw)}\n".encode("ascii")
        ser.write(header)
        ser.flush()

        deadline = time.monotonic() + timeout
        ready_seen = False
        buf = b""
        while time.monotonic() < deadline:
            chunk = ser.read(ser.in_waiting or 1)
            if chunk:
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    text = line.decode("utf-8", errors="ignore").strip()
                    if not text.startswith("{"):
                        continue
                    try:
                        obj = json.loads(text)
                    except Exception:
                        continue
                    if not ready_seen and obj.get("msg") == "ready":
                        ready_seen = True
                        ser.write(raw)
                        ser.flush()
                    else:
                        return obj
        raise TimeoutError(f"等待 SG-DUCK 控制台响应超时（请确认 {port} 未处于透传模式或被浏览器占用）")
    finally:
        ser.close()


def sg_send_exit_magic(port: str, baud: int) -> None:
    ser = _open_raw_serial(port=port, baud=baud, timeout=0.05, dtr=False, rts=False)
    try:
        # 严格满足固件前静默 >= 600ms 护栏
        time.sleep(0.70)
        ser.write(EXIT_MAGIC)
        ser.flush()
        time.sleep(0.12)
    finally:
        ser.close()


# ===================== 可靠帧链路层（COBS + CRC32 + 滑动窗口） =====================
class ReliableSerialLink:
    def __init__(
        self,
        stream: ByteStream,
        on_message,
        verbose: bool = False,
        max_frame_payload: Optional[int] = None,
        window_size: Optional[int] = None,
        retransmit_timeout: Optional[float] = None,
        on_reset=None,
        on_disconnect=None,
    ):
        self.stream = stream
        self.on_message = on_message
        self.on_reset = on_reset
        self.on_disconnect = on_disconnect
        self.verbose = verbose

        is_ble = getattr(stream, "role", "") == "ble"
        self.max_frame_payload = max_frame_payload or (BLE_MAX_FRAME_PAYLOAD if is_ble else MAX_FRAME_PAYLOAD)
        self.window_size = window_size or (BLE_WINDOW_SIZE if is_ble else WINDOW_SIZE)
        self.retransmit_timeout = retransmit_timeout or (BLE_RETRANSMIT_TIMEOUT_SEC if is_ble else RETRANSMIT_TIMEOUT_SEC)

        self.session_id = random.randint(1, 0xFFFE)
        self.peer_session_id = 0
        self.tx_next_seq = 0
        self.tx_unacked_seq = 0
        self.rx_expected_seq = 0

        self._tx_window: Dict[int, Tuple[bytes, float]] = {}
        self._lock = threading.Lock()
        self._write_lock = threading.Lock()
        self._send_msg_lock = threading.Lock()
        self._window_cond = threading.Condition(self._lock)
        self._reset_event = threading.Event()
        self._pong_events: Dict[int, Tuple[threading.Event, float]] = {}

        self._rx_buf = bytearray()
        self._stop = threading.Event()
        self.disconnected = threading.Event()
        self.disconnect_error: Optional[Exception] = None

        self.stats = {
            "tx_frames": 0,
            "rx_frames": 0,
            "retransmits": 0,
            "crc_errors": 0,
            "tx_bytes": 0,
            "rx_bytes": 0,
            "acks_sent": 0,
            "tx_write_errors": 0,
        }

        self._rx_thread = threading.Thread(target=self._rx_loop, daemon=True)
        self._retx_thread = threading.Thread(target=self._retx_loop, daemon=True)

    def start(self) -> None:
        self._rx_thread.start()
        self._retx_thread.start()

    def flush(self, timeout: float = 3.0) -> bool:
        """等待在途窗口全部被对端 ACK，避免关闭链路前丢掉最后的回执帧。"""
        deadline = time.monotonic() + timeout
        with self._window_cond:
            while self._tx_window and not self._stop.is_set():
                rem = deadline - time.monotonic()
                if rem <= 0:
                    return False
                self._window_cond.wait(timeout=min(0.1, rem))
            return not self._tx_window

    def stop(self) -> None:
        self._stop.set()
        with self._window_cond:
            self._window_cond.notify_all()
        if self._rx_thread.is_alive():
            self._rx_thread.join(timeout=1.0)
        if self._retx_thread.is_alive():
            self._retx_thread.join(timeout=1.0)

    def _pack_frame(self, ftype: int, flags: int, seq: int, ack: int, sid: int, body: bytes) -> bytes:
        hdr = struct.pack(LINK_HEADER_FMT, ftype, flags, seq & 0xFFFF, ack & 0xFFFF, sid & 0xFFFF)
        raw = hdr + body
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        encoded = cobs_encode(raw + struct.pack(CRC_FMT, crc))
        return encoded + b"\x00"

    @staticmethod
    def _fatal_io_excs():
        return (EOFError, OSError) + ((serial.SerialException,) if serial is not None else ())

    def _raw_write(self, wire: bytes) -> None:
        with self._write_lock:
            self.stream.write(wire)
            self.stats["tx_bytes"] += len(wire)

    def _safe_rx_write(self, wire: bytes) -> bool:
        try:
            self._raw_write(wire)
            return True
        except self._fatal_io_excs() as e:
            if not self._stop.is_set():
                print(f"[link] 底层链路写入断开: {e}", file=sys.stderr)
                self._mark_disconnected(e)
            return False
        except Exception as e:
            # 瞬态写异常（如 WinRT BLE Error 17 Insufficient Resource）绝不能杀死 _rx_loop，
            # 保持接收线程存活以靠后续合并 ACK / 对端超时重传自动恢复
            self.stats["tx_write_errors"] += 1
            if not self._stop.is_set() and self.verbose:
                print(f"[link] 瞬态写回执异常（已忽略，保持链路存活）: {e}", file=sys.stderr)
            return False

    def _send_ack(self, seq_next: int, sid: int) -> None:
        wire = self._pack_frame(FT_ACK, 0, 0, seq_next, sid, b"")
        if self._safe_rx_write(wire):
            self.stats["acks_sent"] += 1

    def handshake(self, timeout: float = 5.0) -> bool:
        self._reset_event.clear()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and not self._stop.is_set():
            with self._lock:
                self.tx_next_seq = 0
                self.tx_unacked_seq = 0
                self.rx_expected_seq = 0
                self._tx_window.clear()
                sid = self.session_id
            wire = self._pack_frame(FT_RESET, 0, 0, 0, sid, b"")
            self._raw_write(wire)
            if self._reset_event.wait(timeout=0.35):
                return True
        return False

    def ping(self, timeout: float = 2.0) -> Optional[float]:
        token = random.randint(1, 0xFFFF)
        ev = threading.Event()
        t0 = time.monotonic()
        with self._lock:
            self._pong_events[token] = (ev, t0)
            sid = self.session_id
        wire = self._pack_frame(FT_PING, 0, token, 0, sid, b"ping")
        self._raw_write(wire)
        if ev.wait(timeout=timeout):
            with self._lock:
                _, t_done = self._pong_events.pop(token, (ev, time.monotonic()))
            return (t_done - t0) * 1000.0
        with self._lock:
            self._pong_events.pop(token, None)
        return None

    def send_reliable(self, payload: bytes, timeout: float = 15.0) -> None:
        # 消息级互斥锁：确保多片大消息的各个分片按序连续入窗，不与并发流交错
        # flags bit0=more(1), bit1=start(2) 防止中途超时后残留分片污染下一条消息
        with self._send_msg_lock:
            offset = 0
            total = len(payload)
            first = True
            while True:
                chunk = payload[offset : offset + self.max_frame_payload]
                offset += len(chunk)
                more = 1 if offset < total else 0
                flags = more | (2 if first else 0)
                first = False
                self._send_one_data_frame(chunk, flags, timeout)
                if not more:
                    break

    def _send_one_data_frame(self, chunk: bytes, flags: int, timeout: float) -> None:
        deadline = time.monotonic() + timeout
        with self._window_cond:
            while len(self._tx_window) >= self.window_size and not self._stop.is_set():
                rem = deadline - time.monotonic()
                if rem <= 0:
                    raise TimeoutError("可靠串口发送窗口已满超时（请检查对端桥接脚本是否运行）")
                self._window_cond.wait(timeout=min(0.1, rem))
            if self._stop.is_set():
                raise RuntimeError("链路已关闭")
            seq = self.tx_next_seq
            self.tx_next_seq = (self.tx_next_seq + 1) & 0xFFFF
            sid = self.session_id
            ack = self.rx_expected_seq
            wire = self._pack_frame(FT_DATA, flags, seq, ack, sid, chunk)
            self._tx_window[seq] = (wire, time.monotonic())
            self.stats["tx_frames"] += 1
        try:
            self._raw_write(wire)
        except self._fatal_io_excs() as e:
            if not self._stop.is_set():
                self._mark_disconnected(e)
            raise
        except Exception as e:
            # 帧已登记在 _tx_window，瞬态写失败交给 _retx_loop 自动重传，不中断上层流
            self.stats["tx_write_errors"] += 1
            if not self._stop.is_set() and self.verbose:
                print(f"[link] 瞬态发帧写入异常（将由重传队列自愈）: {e}", file=sys.stderr)

    def _retx_loop(self) -> None:
        while not self._stop.is_set():
            time.sleep(0.05)
            now = time.monotonic()
            to_resend: List[bytes] = []
            with self._lock:
                for seq, (wire, sent_at) in list(self._tx_window.items()):
                    if now - sent_at >= self.retransmit_timeout:
                        to_resend.append(wire)
                        self._tx_window[seq] = (wire, now)
                        self.stats["retransmits"] += 1
            for wire in to_resend:
                try:
                    self._raw_write(wire)
                except Exception:
                    pass

    def _mark_disconnected(self, err: Exception) -> None:
        if self._stop.is_set():
            return
        if self.disconnect_error is None:
            self.disconnect_error = err
        self.disconnected.set()
        self._stop.set()
        with self._window_cond:
            self._window_cond.notify_all()
        self._reset_event.set()
        with self._lock:
            for ev, _ in self._pong_events.values():
                ev.set()
        if self.on_disconnect is not None:
            try:
                self.on_disconnect(err)
            except Exception:
                pass

    def _flush_delivers(self, pending_delivers: List[bytes]) -> None:
        if not pending_delivers:
            return
        batch = list(pending_delivers)
        pending_delivers.clear()
        for msg in batch:
            try:
                self.on_message(msg)
            except Exception as e:
                if self.verbose:
                    print(f"[link] 上层消息回调异常: {e}", file=sys.stderr)

    def _rx_loop(self) -> None:
        reasm = bytearray()
        fatal_excs = self._fatal_io_excs()
        while not self._stop.is_set():
            try:
                data = self.stream.read(4096)
            except fatal_excs as e:
                if not self._stop.is_set():
                    print(f"[link] 底层链路已断开: {e}", file=sys.stderr)
                    self._mark_disconnected(e)
                break
            except Exception as e:
                if not self._stop.is_set() and self.verbose:
                    print(f"[link] 串口读取异常: {e}", file=sys.stderr)
                time.sleep(0.05)
                continue
            if not data:
                continue
            self.stats["rx_bytes"] += len(data)
            self._rx_buf.extend(data)
            # 批量排空当前缓冲内所有完整帧后，仅发送 1 次累计 FT_ACK（减少 ~75% BLE GATT 写竞争）
            pending_ack: Optional[Tuple[int, int]] = None
            pending_delivers: List[bytes] = []
            while True:
                sep = self._rx_buf.find(b"\x00")
                if sep < 0:
                    if len(self._rx_buf) > 16384:
                        self._rx_buf.clear()
                    break
                raw_frame = bytes(self._rx_buf[:sep])
                del self._rx_buf[: sep + 1]
                if not raw_frame:
                    continue
                try:
                    action, deliver = self._handle_wire_frame(
                        raw_frame,
                        reasm,
                        defer_ack=True,
                        pre_reset_cb=lambda: self._flush_delivers(pending_delivers),
                    )
                except Exception as e:
                    if not self._stop.is_set() and self.verbose:
                        print(f"[link] 帧处理异常（已忽略）: {e}", file=sys.stderr)
                    continue
                if action == "reset":
                    pending_ack = None
                elif isinstance(action, tuple):
                    pending_ack = action
                if deliver is not None:
                    pending_delivers.append(deliver)
            if pending_ack is not None and not self._stop.is_set():
                self._send_ack(pending_ack[0], pending_ack[1])
            self._flush_delivers(pending_delivers)

    def _process_ack(self, ack: int) -> None:
        with self._window_cond:
            if not self._tx_window:
                return
            in_flight = (self.tx_next_seq - self.tx_unacked_seq) & 0xFFFF
            advance = (ack - self.tx_unacked_seq) & 0xFFFF
            if 0 < advance <= in_flight:
                for s in list(self._tx_window.keys()):
                    if ((s - self.tx_unacked_seq) & 0xFFFF) < advance:
                        self._tx_window.pop(s, None)
                self.tx_unacked_seq = ack
                self._window_cond.notify_all()

    def _handle_wire_frame(
        self,
        encoded: bytes,
        reasm: bytearray,
        defer_ack: bool = False,
        pre_reset_cb=None,
    ):
        decoded = cobs_decode(encoded)
        if not decoded or len(decoded) < LINK_HEADER_SIZE + CRC_SIZE:
            self.stats["crc_errors"] += 1
            return None, None
        body_and_hdr = decoded[:-CRC_SIZE]
        (recv_crc,) = struct.unpack(CRC_FMT, decoded[-CRC_SIZE:])
        calc_crc = zlib.crc32(body_and_hdr) & 0xFFFFFFFF
        if recv_crc != calc_crc:
            self.stats["crc_errors"] += 1
            return None, None

        ftype, flags, seq, ack, sid = struct.unpack(LINK_HEADER_FMT, body_and_hdr[:LINK_HEADER_SIZE])
        payload = body_and_hdr[LINK_HEADER_SIZE:]
        self.stats["rx_frames"] += 1

        if ftype == FT_RESET:
            if pre_reset_cb is not None:
                pre_reset_cb()
            with self._window_cond:
                self.peer_session_id = sid
                self.rx_expected_seq = 0
                self.tx_next_seq = 0
                self.tx_unacked_seq = 0
                self._tx_window.clear()
                self._window_cond.notify_all()
                my_sid = self.session_id
            reasm.clear()
            if self.on_reset is not None:
                try:
                    self.on_reset()
                except Exception as e:
                    if self.verbose:
                        print(f"[link] on_reset 回调异常: {e}", file=sys.stderr)
            self._safe_rx_write(self._pack_frame(FT_RESET_ACK, 0, 0, 0, my_sid, b""))
            return "reset", None

        if ftype == FT_RESET_ACK:
            with self._lock:
                self.peer_session_id = sid
            self._reset_event.set()
            return None, None

        if ftype == FT_PING:
            with self._lock:
                my_sid = self.session_id
            self._safe_rx_write(self._pack_frame(FT_PONG, 0, seq, 0, my_sid, payload))
            return None, None

        if ftype == FT_PONG:
            with self._lock:
                item = self._pong_events.get(seq)
                if item:
                    ev, _ = item
                    self._pong_events[seq] = (ev, time.monotonic())
                    ev.set()
            return None, None

        if ftype == FT_ACK:
            self._process_ack(ack)
            return None, None

        if ftype == FT_DATA:
            self._process_ack(ack)
            deliver = None
            peer_reset = False
            with self._lock:
                if self.peer_session_id == 0:
                    self.peer_session_id = sid
                elif sid != self.peer_session_id:
                    # 对端重启后换了 session_id，自动重同步
                    self.peer_session_id = sid
                    self.rx_expected_seq = 0
                    reasm.clear()
                    peer_reset = True

                expected = self.rx_expected_seq
                if seq == expected:
                    self.rx_expected_seq = (expected + 1) & 0xFFFF
                    if flags & 2:
                        reasm.clear()
                    reasm.extend(payload)
                    if (flags & 1) == 0:
                        deliver = bytes(reasm)
                        reasm.clear()
                ack_to_send = self.rx_expected_seq
                my_sid = self.session_id

            if peer_reset:
                if pre_reset_cb is not None:
                    pre_reset_cb()
                if self.on_reset is not None:
                    try:
                        self.on_reset()
                    except Exception as e:
                        if self.verbose:
                            print(f"[link] on_reset 回调异常: {e}", file=sys.stderr)
            if defer_ack:
                return (ack_to_send, my_sid), deliver
            self._send_ack(ack_to_send, my_sid)
            if deliver is not None:
                try:
                    self.on_message(deliver)
                except Exception as e:
                    if self.verbose:
                        print(f"[link] 上层消息回调异常: {e}", file=sys.stderr)
            return None, None

        return None, None


# ===================== 多路复用 TCP 隧道（支持并发 SSH / SCP / 双向多端口 / SOCKS5） =====================
def _is_private_or_local_ip(ip_str: str) -> bool:
    ip = ipaddress.ip_address(ip_str)
    if isinstance(ip, ipaddress.IPv6Address) and ip.ipv4_mapped:
        ip = ip.ipv4_mapped
    return (
        ip.is_private
        or ip.is_loopback
        or ip.is_link_local
        or ip.is_multicast
        or ip.is_reserved
        or ip.is_unspecified
    )


class MuxTunnel:
    def __init__(
        self,
        stream: ByteStream,
        listens: List[Tuple[str, int, str]],
        allows: Dict[str, Tuple[str, int]],
        verbose: bool = False,
        socks5_listen: Optional[Tuple[str, int]] = None,
        allow_socks5: bool = False,
        allow_private: bool = False,
    ):
        self.listens = listens  # [(bind_host, bind_port, target_name)]
        self.allows = allows    # {target_name: (dst_host, dst_port)}
        self.verbose = verbose
        self.socks5_listen = socks5_listen
        self.allow_socks5 = allow_socks5
        self.allow_private = allow_private

        self.link = ReliableSerialLink(
            stream,
            self._on_mux_msg,
            verbose=verbose,
            on_reset=self._on_link_reset,
            on_disconnect=self._on_link_disconnect,
        )
        self._streams: Dict[int, socket.socket] = {}
        self._stream_txq: Dict[int, queue.Queue] = {}  # None=CLOSE, b""=EOF, bytes=DATA
        self._stream_eof: Dict[int, List[bool]] = {}   # [local_eof, remote_eof]
        self._open_waiters: Dict[int, Tuple[threading.Event, List[str]]] = {}
        self._lock = threading.Lock()
        self._next_sid = random.randint(1, 30000)
        self._stop = threading.Event()
        self._server_socks: List[socket.socket] = []

    def _bind_listener(self, bind_host: str, bind_port: int) -> socket.socket:
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        if os.name == "nt" and hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        else:
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            srv.bind((bind_host, bind_port))
            srv.settimeout(0.5)
        except Exception:
            srv.close()
            raise
        return srv

    def _on_link_reset(self) -> None:
        self._close_all_streams(notify_peer=False)

    def _on_link_disconnect(self, _err: Exception) -> None:
        self._close_all_streams(notify_peer=False)

    def _close_all_streams(self, notify_peer: bool = False) -> None:
        with self._lock:
            sids = list(self._streams.keys())
            socks = list(self._streams.values())
            qs = list(self._stream_txq.values())
            waiters = list(self._open_waiters.values())
            self._streams.clear()
            self._stream_txq.clear()
            self._stream_eof.clear()
            self._open_waiters.clear()
        for ev, box in waiters:
            if not box:
                box.append("link_reset")
            ev.set()
        sent_close = False
        if notify_peer and sids and not self.link.disconnected.is_set():
            for sid in sids:
                try:
                    self._send_mux(MSG_CLOSE, sid, timeout=0.3)
                    sent_close = True
                except Exception:
                    break
            if sent_close:
                try:
                    self.link.flush(timeout=0.3)
                except Exception:
                    pass
        for q in qs:
            q.put(None)
        for sock in socks:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass
            try:
                sock.close()
            except Exception:
                pass

    def start(self, do_handshake: bool = False) -> None:
        bound_listens: List[Tuple[socket.socket, str, int, str]] = []
        bound_s5: Optional[Tuple[socket.socket, str, int]] = None
        try:
            for bind_host, bind_port, target_name in self.listens:
                srv = self._bind_listener(bind_host, bind_port)
                self._server_socks.append(srv)
                bound_listens.append((srv, bind_host, bind_port, target_name))
            if self.socks5_listen is not None:
                s5_host, s5_port = self.socks5_listen
                srv = self._bind_listener(s5_host, s5_port)
                self._server_socks.append(srv)
                bound_s5 = (srv, s5_host, s5_port)
        except Exception:
            for s in self._server_socks:
                try:
                    s.close()
                except Exception:
                    pass
            self._server_socks.clear()
            raise

        self.link.start()
        if do_handshake:
            ok = self.link.handshake(timeout=6.0)
            print(f"[tunnel] 链路握手{'成功' if ok else '超时（将继续等待对端上线）'}")
        for srv, bind_host, bind_port, target_name in bound_listens:
            srv.listen(16)
            t = threading.Thread(
                target=self._accept_loop,
                args=(srv, bind_host, bind_port, target_name),
                daemon=True,
            )
            t.start()
        if bound_s5 is not None:
            srv, s5_host, s5_port = bound_s5
            srv.listen(32)
            t = threading.Thread(
                target=self._socks5_accept_loop,
                args=(srv, s5_host, s5_port),
                daemon=True,
            )
            t.start()

    def stop(self) -> None:
        already_stopped = self._stop.is_set()
        self._close_all_streams(
            notify_peer=(not already_stopped and not self.link.disconnected.is_set())
        )
        self._stop.set()
        for s in self._server_socks:
            try:
                s.close()
            except Exception:
                pass
        self._server_socks.clear()
        self.link.stop()

    def _send_mux(self, mtype: int, stream_id: int, data: bytes = b"", timeout: float = 15.0) -> None:
        self.link.send_reliable(struct.pack(">BH", mtype, stream_id & 0xFFFF) + data, timeout=timeout)

    def _alloc_stream_id(self) -> int:
        # 双向隧道按 session_id 大小拆奇偶流号，避免两端同时分配到同一个 sid
        peer_sid = self.link.peer_session_id
        my_sid = self.link.session_id
        use_parity = (peer_sid != 0 and peer_sid != my_sid)
        want_odd = (my_sid > peer_sid)
        with self._lock:
            while True:
                sid = self._next_sid
                self._next_sid = (self._next_sid % 60000) + 1
                if use_parity and ((sid & 1) == 1) != want_odd:
                    continue
                if sid not in self._streams and sid not in self._open_waiters and sid not in self._stream_txq:
                    return sid

    def _accept_loop(self, srv: socket.socket, bind_host: str, bind_port: int, target_name: str) -> None:
        print(f"[tunnel] 本地监听 {bind_host}:{bind_port}  ==>  对端目标 '{target_name}'")
        while not self._stop.is_set():
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            t = threading.Thread(
                target=self._handle_local_client,
                args=(conn, addr, target_name),
                daemon=True,
            )
            t.start()

    def _open_remote_stream(self, target_name: str, timeout: float) -> Tuple[Optional[int], Optional[queue.Queue], str]:
        """预注册接收队列后再发 MSG_OPEN，避免对端首包（如 SSH banner）抢跑丢失。"""
        sid = self._alloc_stream_id()
        ev = threading.Event()
        result_box: List[str] = []
        q: queue.Queue = queue.Queue()
        with self._lock:
            self._open_waiters[sid] = (ev, result_box)
            self._stream_txq[sid] = q
            self._stream_eof[sid] = [False, False]
        try:
            self._send_mux(MSG_OPEN, sid, target_name.encode("utf-8"))
        except Exception as e:
            with self._lock:
                self._open_waiters.pop(sid, None)
                self._stream_txq.pop(sid, None)
                self._stream_eof.pop(sid, None)
            return None, None, str(e)

        if not ev.wait(timeout=timeout) or not result_box or result_box[0] != "OK":
            timed_out = not result_box
            reason = result_box[0] if result_box else "timeout"
            with self._lock:
                self._open_waiters.pop(sid, None)
                self._stream_txq.pop(sid, None)
                self._stream_eof.pop(sid, None)
            if timed_out and not self._stop.is_set():
                try:
                    self._send_mux(MSG_CLOSE, sid)
                except Exception:
                    pass
            return None, None, reason

        with self._lock:
            self._open_waiters.pop(sid, None)
        return sid, q, "OK"

    def _attach_stream(self, sid: int, conn: socket.socket, q: queue.Queue) -> None:
        with self._lock:
            if self._stream_txq.get(sid) is q:
                self._streams[sid] = conn
        threading.Thread(target=self._pump_serial_to_socket, args=(sid, conn, q), daemon=True).start()

    def _handle_local_client(self, conn: socket.socket, addr, target_name: str) -> None:
        sid, q, reason = self._open_remote_stream(target_name, timeout=8.0)
        if sid is None or q is None:
            print(f"[tunnel] 连接对端 '{target_name}' 失败: {reason}")
            conn.close()
            return

        self._attach_stream(sid, conn, q)
        print(f"[tunnel] 建立隧道 #{sid}: {addr[0]}:{addr[1]} -> '{target_name}'")
        self._pump_socket_to_serial(sid, conn)

    def _register_stream(self, sid: int, conn: socket.socket) -> bool:
        q: queue.Queue = queue.Queue()
        with self._lock:
            if sid in self._streams or sid in self._open_waiters or sid in self._stream_txq:
                return False
            self._streams[sid] = conn
            self._stream_txq[sid] = q
            self._stream_eof[sid] = [False, False]
        threading.Thread(target=self._pump_serial_to_socket, args=(sid, conn, q), daemon=True).start()
        return True

    def _pump_serial_to_socket(self, sid: int, conn: socket.socket, q: queue.Queue) -> None:
        try:
            while not self._stop.is_set():
                item = q.get()
                if item is None:
                    break
                if item == b"":
                    both_done = False
                    try:
                        conn.shutdown(socket.SHUT_WR)
                    except OSError:
                        pass
                    with self._lock:
                        flags = self._stream_eof.get(sid)
                        if flags is not None:
                            flags[1] = True
                            both_done = flags[0] and flags[1]
                    if both_done:
                        self._close_stream(sid, notify_peer=False)
                        break
                    continue
                try:
                    conn.sendall(item)
                except OSError:
                    self._close_stream(sid, notify_peer=True)
                    break
        finally:
            with self._lock:
                still_registered = self._streams.get(sid) is conn
            if not still_registered:
                try:
                    conn.close()
                except Exception:
                    pass

    def _pump_socket_to_serial(self, sid: int, conn: socket.socket) -> None:
        conn.settimeout(None)
        errored = False
        try:
            while not self._stop.is_set():
                try:
                    r, _, _ = select.select([conn], [], [], 0.5)
                except (OSError, ValueError):
                    errored = True
                    break
                if not r:
                    continue
                try:
                    data = conn.recv(2048)
                except OSError:
                    errored = True
                    break
                if not data:
                    break
                self._send_mux(MSG_DATA, sid, data)
        except Exception as e:
            errored = True
            if self.verbose:
                print(f"[tunnel] 流 #{sid} 发送中断: {e}")
        finally:
            if errored or self._stop.is_set():
                self._close_stream(sid, notify_peer=True)
            else:
                # 半关闭写方向：通知对端 EOF，等待对端也写完后再彻底关闭 socket
                both_done = False
                with self._lock:
                    flags = self._stream_eof.get(sid)
                    if flags is not None:
                        flags[0] = True
                        both_done = flags[0] and flags[1]
                try:
                    self._send_mux(MSG_EOF, sid)
                except Exception:
                    both_done = True
                if both_done:
                    self._close_stream(sid, notify_peer=False)

    def _close_stream(self, sid: int, notify_peer: bool) -> None:
        with self._lock:
            sock = self._streams.pop(sid, None)
            q = self._stream_txq.pop(sid, None)
            self._stream_eof.pop(sid, None)
        if q is not None:
            q.put(None)
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except Exception:
                pass
            try:
                sock.close()
            except Exception:
                pass
            if notify_peer and not self._stop.is_set():
                try:
                    self._send_mux(MSG_CLOSE, sid)
                except Exception:
                    pass
            if self.verbose:
                print(f"[tunnel] 关闭隧道 #{sid}")

    def _on_mux_msg(self, raw: bytes) -> None:
        if len(raw) < 3:
            return
        mtype, sid = struct.unpack(">BH", raw[:3])
        body = raw[3:]

        if mtype == MSG_OPEN:
            target_name = body.decode("utf-8", errors="ignore")
            threading.Thread(
                target=self._handle_remote_open,
                args=(sid, target_name),
                daemon=True,
            ).start()
        elif mtype == MSG_OPEN_OK:
            with self._lock:
                waiter = self._open_waiters.get(sid)
                if waiter:
                    waiter[1].append("OK")
                    waiter[0].set()
        elif mtype == MSG_OPEN_ERR:
            err = body.decode("utf-8", errors="ignore")
            with self._lock:
                waiter = self._open_waiters.get(sid)
                if waiter:
                    waiter[1].append(err)
                    waiter[0].set()
        elif mtype == MSG_DATA:
            with self._lock:
                q = self._stream_txq.get(sid)
            if q is not None:
                q.put(body)
        elif mtype == MSG_EOF:
            with self._lock:
                q = self._stream_txq.get(sid)
            if q is not None:
                q.put(b"")
        elif mtype == MSG_CLOSE:
            self._close_stream(sid, notify_peer=False)

    def _socks5_recv_exact(self, conn: socket.socket, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = conn.recv(n - len(buf))
            if not chunk:
                raise EOFError("socks5_eof")
            buf.extend(chunk)
        return bytes(buf)

    def _socks5_accept_loop(self, srv: socket.socket, bind_host: str, bind_port: int) -> None:
        print(f"[socks5] 本地 SOCKS5 代理监听 {bind_host}:{bind_port}  ==>  经串口/BLE 动态出网")
        while not self._stop.is_set():
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_socks5_client, args=(conn, addr), daemon=True).start()

    def _handle_socks5_client(self, conn: socket.socket, addr) -> None:
        conn.settimeout(10.0)
        try:
            ver, nmethods = self._socks5_recv_exact(conn, 2)
            if ver != 5:
                conn.close()
                return
            self._socks5_recv_exact(conn, nmethods)
            conn.sendall(b"\x05\x00")  # NO AUTH

            hdr = self._socks5_recv_exact(conn, 4)
            ver, cmd, _rsv, atyp = hdr
            if ver != 5 or cmd != 1:  # Only CONNECT
                conn.sendall(b"\x05\x07\x00\x01\x00\x00\x00\x00\x00\x00")
                conn.close()
                return
            if atyp == 1:
                dst_host = socket.inet_ntoa(self._socks5_recv_exact(conn, 4))
            elif atyp == 3:
                dlen = self._socks5_recv_exact(conn, 1)[0]
                dst_host = self._socks5_recv_exact(conn, dlen).decode("utf-8", errors="ignore")
            elif atyp == 4:
                dst_host = socket.inet_ntop(socket.AF_INET6, self._socks5_recv_exact(conn, 16))
            else:
                conn.sendall(b"\x05\x08\x00\x01\x00\x00\x00\x00\x00\x00")
                conn.close()
                return
            (dst_port,) = struct.unpack(">H", self._socks5_recv_exact(conn, 2))
        except Exception:
            try:
                conn.close()
            except Exception:
                pass
            return

        target_name = f"__socks5__:{dst_host}:{dst_port}"
        sid, q, _reason = self._open_remote_stream(target_name, timeout=12.0)
        if sid is None or q is None:
            try:
                conn.sendall(b"\x05\x05\x00\x01\x00\x00\x00\x00\x00\x00")
            except Exception:
                pass
            conn.close()
            return

        # 先发出 10 字节 SOCKS5 成功应答，再启动 _pump_serial_to_socket，确保远端首包不会抢在握手应答之前
        try:
            conn.sendall(b"\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00")
        except OSError:
            with self._lock:
                self._stream_txq.pop(sid, None)
                self._stream_eof.pop(sid, None)
            try:
                conn.close()
            except Exception:
                pass
            try:
                self._send_mux(MSG_CLOSE, sid)
            except Exception:
                pass
            return

        conn.settimeout(None)
        self._attach_stream(sid, conn, q)
        if self.verbose:
            print(f"[socks5] 代理流 #{sid}: {addr[0]}:{addr[1]} -> {dst_host}:{dst_port}")
        self._pump_socket_to_serial(sid, conn)

    def _connect_socks5_target(self, dst_host: str, dst_port: int) -> socket.socket:
        if not (1 <= dst_port <= 65535):
            raise ValueError("invalid_port")
        infos = socket.getaddrinfo(dst_host, dst_port, 0, socket.SOCK_STREAM)
        if not infos:
            raise OSError("dns_no_results")
        if not self.allow_private:
            for _af, _st, _proto, _canon, sa in infos:
                if _is_private_or_local_ip(sa[0]):
                    raise PermissionError("socks5_private_ip_blocked")
        last_err: Optional[Exception] = None
        for af, st, proto, _canon, sa in infos:
            sock = None
            try:
                sock = socket.socket(af, st, proto)
                sock.settimeout(10.0)
                sock.connect(sa)
                sock.settimeout(None)
                return sock
            except Exception as e:
                last_err = e
                if sock is not None:
                    try:
                        sock.close()
                    except Exception:
                        pass
        raise last_err or OSError("connect_failed")

    def _handle_remote_open(self, sid: int, target_name: str) -> None:
        if target_name.startswith("__socks5__:"):
            if not self.allow_socks5:
                self._send_mux(MSG_OPEN_ERR, sid, b"socks5_not_allowed")
                return
            rest = target_name[len("__socks5__:") :]
            if ":" not in rest:
                self._send_mux(MSG_OPEN_ERR, sid, b"bad_socks5_target")
                return
            dst_host, dst_port_s = rest.rsplit(":", 1)
            try:
                dst_port = int(dst_port_s)
                sock = self._connect_socks5_target(dst_host, dst_port)
            except Exception as e:
                self._send_mux(MSG_OPEN_ERR, sid, str(e).encode("utf-8"))
                return
            if not self._register_stream(sid, sock):
                sock.close()
                self._send_mux(MSG_OPEN_ERR, sid, b"sid_collision")
                return
            if self.verbose:
                print(f"[socks5-exit] 远端出网 #{sid} -> {dst_host}:{dst_port}")
            self._send_mux(MSG_OPEN_OK, sid)
            self._pump_socket_to_serial(sid, sock)
            return

        dst = self.allows.get(target_name)
        if dst is None and "default" in self.allows:
            dst = self.allows["default"]
        if dst is None:
            self._send_mux(MSG_OPEN_ERR, sid, f"unknown_target:{target_name}".encode("utf-8"))
            return
        try:
            sock = socket.create_connection(dst, timeout=5.0)
        except Exception as e:
            self._send_mux(MSG_OPEN_ERR, sid, str(e).encode("utf-8"))
            return

        if not self._register_stream(sid, sock):
            sock.close()
            self._send_mux(MSG_OPEN_ERR, sid, b"sid_collision")
            return
        print(f"[tunnel] 接入远端流 #{sid} -> {dst[0]}:{dst[1]} ('{target_name}')")
        self._send_mux(MSG_OPEN_OK, sid)
        self._pump_socket_to_serial(sid, sock)


# ===================== 免 sshd 远程交互 PTY Shell & 单条命令 Exec =====================
def _set_pty_winsize(fd: int, rows: int, cols: int) -> None:
    try:
        import fcntl
        import termios
        winsz = struct.pack("HHHH", max(10, rows), max(20, cols), 0, 0)
        fcntl.ioctl(fd, termios.TIOCSWINSZ, winsz)
    except Exception:
        pass


SHELL_AUTH_WINDOW_S = 120.0


def make_shell_auth_fields(secret: str, op: str, payload_str: str) -> Dict[str, object]:
    if not secret:
        return {}
    ts = int(time.time())
    nonce = secrets.token_hex(12)
    msg = f"{op}|{ts}|{nonce}|{payload_str}".encode("utf-8")
    mac = hmac.new(secret.encode("utf-8"), msg, hashlib.sha256).hexdigest()
    return {"auth_ts": ts, "auth_nonce": nonce, "auth_mac": mac}


def verify_shell_auth_fields(
    secret: str,
    op: str,
    payload_str: str,
    info: dict,
    seen_nonces: Dict[str, float],
) -> Tuple[bool, str]:
    if not secret:
        return True, "unauthenticated_explicit"
    try:
        ts = int(info.get("auth_ts", 0))
    except (TypeError, ValueError):
        return False, "invalid_auth_ts"
    nonce = str(info.get("auth_nonce", "") or "")
    mac = str(info.get("auth_mac", "") or "")
    if not nonce or len(nonce) < 12 or not mac:
        return False, "missing_auth"
    now = time.time()
    if abs(now - ts) > SHELL_AUTH_WINDOW_S:
        return False, "auth_timestamp_expired"
    # 清理过期 nonce 并防重放
    for k, exp in list(seen_nonces.items()):
        if now - exp > SHELL_AUTH_WINDOW_S * 2:
            seen_nonces.pop(k, None)
    if nonce in seen_nonces:
        return False, "auth_nonce_replayed"
    expected = hmac.new(
        secret.encode("utf-8"),
        f"{op}|{ts}|{nonce}|{payload_str}".encode("utf-8"),
        hashlib.sha256,
    ).hexdigest()
    if not hmac.compare_digest(mac.lower(), expected.lower()):
        return False, "auth_mac_invalid"
    seen_nonces[nonce] = now
    return True, "ok"


def _write_shell_audit(audit_log: str, event: str, **fields) -> None:
    rec = {
        "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "event": event,
        **fields,
    }
    line = json.dumps(rec, ensure_ascii=False)
    print(f"[shell-audit] {line}", file=sys.stderr, flush=True)
    if audit_log:
        try:
            parent = os.path.dirname(os.path.abspath(audit_log))
            if parent:
                os.makedirs(parent, exist_ok=True)
            fd = os.open(audit_log, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
            try:
                os.write(fd, (line + "\n").encode("utf-8"))
            finally:
                os.close(fd)
            if os.name != "nt":
                try:
                    os.chmod(audit_log, 0o600)
                except OSError:
                    pass
        except OSError:
            pass


def run_shell_server(
    stream: ByteStream,
    shell_cmd: str = "",
    verbose: bool = False,
    auth_secret: str = "",
    allow_exec: bool = False,
    allow_unauthenticated: bool = False,
    audit_log: str = "",
) -> None:
    """运行在目标机：免 sshd 提供交互式 PTY Shell + 可选单条 exec 服务（强制 HMAC 鉴权与审计）。"""
    if not auth_secret and not allow_unauthenticated:
        raise ValueError(
            "安全策略拒绝无鉴权启动 shell-server：CRC32 仅校验完整性而非身份认证。"
            "请传入 --auth-secret / 设置 SG_BRIDGE_SHELL_SECRET，或在受控离线环境显式加 --allow-unauthenticated。"
        )
    state: Dict[str, object] = {"master_fd": None, "proc": None, "shell_authed": False}
    lock = threading.Lock()
    seen_nonces: Dict[str, float] = {}
    link_holder: List[ReliableSerialLink] = []

    def send_ctrl(mtype: int, sid: int, data: bytes = b"") -> None:
        link_holder[0].send_reliable(struct.pack(">BH", mtype, sid & 0xFFFF) + data)

    def cleanup_shell(target_proc=None) -> None:
        with lock:
            proc = state.get("proc")
            if target_proc is not None and proc is not target_proc:
                return
            mfd = state.get("master_fd")
            state["proc"] = None
            state["master_fd"] = None
        if mfd is not None:
            try:
                os.close(mfd)
            except Exception:
                pass
        if proc is not None:
            try:
                if os.name != "nt":
                    try:
                        os.killpg(proc.pid, signal.SIGHUP)
                    except ProcessLookupError:
                        pass
                    except Exception:
                        proc.terminate()
                    try:
                        proc.wait(timeout=0.4)
                    except subprocess.TimeoutExpired:
                        try:
                            os.killpg(proc.pid, signal.SIGKILL)
                        except Exception:
                            proc.kill()
                        try:
                            proc.wait(timeout=1.0)
                        except Exception:
                            pass
                else:
                    proc.terminate()
                    try:
                        proc.wait(timeout=0.4)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        try:
                            proc.wait(timeout=1.0)
                        except Exception:
                            pass
            except Exception:
                pass

    def start_pty_session(rows: int, cols: int, req_shell: str) -> None:
        cleanup_shell()
        chosen = req_shell or shell_cmd or os.environ.get("SHELL") or ("cmd.exe" if os.name == "nt" else "/bin/bash")
        if os.name != "nt":
            if not os.path.exists(chosen):
                chosen = "/bin/sh"
            import fcntl
            import pty
            import termios
            master_fd, slave_fd = pty.openpty()
            _set_pty_winsize(master_fd, rows, cols)
            env = dict(os.environ)
            env.setdefault("TERM", "xterm-256color")

            def _child_setup():
                os.setsid()
                try:
                    fcntl.ioctl(slave_fd, termios.TIOCSCTTY, 0)
                except Exception:
                    pass

            proc = subprocess.Popen(
                [chosen, "-i"],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                close_fds=True,
                preexec_fn=_child_setup,
                env=env,
            )
            os.close(slave_fd)
            with lock:
                state["master_fd"] = master_fd
                state["proc"] = proc

            def pump_pty():
                try:
                    while True:
                        try:
                            data = os.read(master_fd, 2048)
                        except OSError:
                            break
                        if not data:
                            break
                        send_ctrl(MSG_SHELL_DATA, 0, data)
                finally:
                    rc = proc.poll()
                    if rc is None:
                        try:
                            rc = proc.wait(timeout=1.0)
                        except Exception:
                            rc = 0
                    with lock:
                        is_current = state.get("proc") is proc
                    if is_current:
                        try:
                            send_ctrl(MSG_SHELL_EXIT, 0, json.dumps({"rc": rc}).encode("utf-8"))
                        except Exception:
                            pass
                        cleanup_shell(target_proc=proc)

            threading.Thread(target=pump_pty, daemon=True).start()
            print(f"[shell-server] 已启动 PTY 会话: {chosen} ({cols}x{rows})")
        else:
            proc = subprocess.Popen(
                chosen,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                shell=False,
            )
            with lock:
                state["proc"] = proc

            def pump_pipe():
                try:
                    while proc.stdout:
                        data = proc.stdout.read(1)
                        if not data:
                            break
                        send_ctrl(MSG_SHELL_DATA, 0, data)
                finally:
                    try:
                        rc = proc.wait(timeout=1.0)
                    except Exception:
                        rc = 0
                    with lock:
                        is_current = state.get("proc") is proc
                    if is_current:
                        try:
                            send_ctrl(MSG_SHELL_EXIT, 0, json.dumps({"rc": rc}).encode("utf-8"))
                        except Exception:
                            pass
                        cleanup_shell(target_proc=proc)

            threading.Thread(target=pump_pipe, daemon=True).start()
            print(f"[shell-server] 已启动管道会话: {chosen}")

    def handle_exec(req_id: int, raw_body: bytes) -> None:
        try:
            info = json.loads(raw_body.decode("utf-8"))
            cmd = str(info.get("cmd", ""))
            timeout_s = float(info.get("timeout", 30.0))
            if not allow_exec:
                _write_shell_audit(audit_log, "exec_denied", reason="exec_disabled_by_policy", cmd_len=len(cmd))
                resp = {
                    "ok": False,
                    "rc": -1,
                    "stdout": "",
                    "stderr": "exec_disabled_by_policy: start shell --mode server with --allow-exec to enable remote exec",
                }
                send_ctrl(MSG_EXEC_RESP, req_id, json.dumps(resp, ensure_ascii=False).encode("utf-8"))
                return
            with lock:
                ok_auth, auth_reason = verify_shell_auth_fields(auth_secret, "exec", cmd, info, seen_nonces)
            if not ok_auth:
                _write_shell_audit(audit_log, "auth_denied", op="exec", reason=auth_reason, cmd_len=len(cmd))
                resp = {"ok": False, "rc": -1, "stdout": "", "stderr": f"unauthorized:{auth_reason}"}
                send_ctrl(MSG_EXEC_RESP, req_id, json.dumps(resp, ensure_ascii=False).encode("utf-8"))
                return
            _write_shell_audit(audit_log, "exec_start", req_id=req_id, cmd=cmd[:240], timeout=timeout_s)
            cp = subprocess.run(cmd, shell=True, capture_output=True, timeout=timeout_s)
            _write_shell_audit(audit_log, "exec_done", req_id=req_id, rc=cp.returncode)
            resp = {
                "ok": True,
                "rc": cp.returncode,
                "stdout": cp.stdout.decode("utf-8", errors="replace"),
                "stderr": cp.stderr.decode("utf-8", errors="replace"),
            }
        except Exception as e:
            _write_shell_audit(audit_log, "exec_error", req_id=req_id, error=str(e)[:200])
            resp = {"ok": False, "rc": -1, "stdout": "", "stderr": str(e)}
        send_ctrl(MSG_EXEC_RESP, req_id, json.dumps(resp, ensure_ascii=False).encode("utf-8"))

    def on_msg(raw: bytes) -> None:
        if len(raw) < 3:
            return
        mtype, sid = struct.unpack(">BH", raw[:3])
        body = raw[3:]
        if mtype == MSG_SHELL_OPEN:
            info = {}
            try:
                info = json.loads(body.decode("utf-8")) if body else {}
            except Exception:
                pass
            req_shell = str(info.get("shell", ""))
            with lock:
                ok_auth, auth_reason = verify_shell_auth_fields(auth_secret, "shell_open", req_shell, info, seen_nonces)
                if not ok_auth:
                    state["shell_authed"] = False
            if not ok_auth:
                _write_shell_audit(audit_log, "auth_denied", op="shell_open", reason=auth_reason)
                send_ctrl(MSG_SHELL_DATA, 0, f"[shell-server] unauthorized: {auth_reason}\r\n".encode("utf-8"))
                send_ctrl(MSG_SHELL_EXIT, 0, json.dumps({"rc": 1, "error": auth_reason}).encode("utf-8"))
                return
            with lock:
                state["shell_authed"] = True
            _write_shell_audit(audit_log, "shell_open", shell=req_shell or shell_cmd or "default")
            start_pty_session(int(info.get("rows", 24)), int(info.get("cols", 80)), req_shell)
        elif mtype == MSG_SHELL_DATA:
            with lock:
                if not state.get("shell_authed"):
                    return
                mfd = state.get("master_fd")
                proc = state.get("proc")
            if mfd is not None:
                try:
                    os.write(mfd, body)
                except OSError:
                    pass
            elif proc is not None and proc.stdin:
                try:
                    proc.stdin.write(body)
                    proc.stdin.flush()
                except OSError:
                    pass
        elif mtype == MSG_SHELL_RESIZE:
            try:
                info = json.loads(body.decode("utf-8"))
                with lock:
                    if not state.get("shell_authed"):
                        return
                    mfd = state.get("master_fd")
                if mfd is not None:
                    _set_pty_winsize(mfd, int(info.get("rows", 24)), int(info.get("cols", 80)))
            except Exception:
                pass
        elif mtype == MSG_SHELL_EXIT:
            with lock:
                state["shell_authed"] = False
            cleanup_shell()
        elif mtype == MSG_EXEC_REQ:
            threading.Thread(target=handle_exec, args=(sid, body), daemon=True).start()

    link = ReliableSerialLink(stream, on_msg, verbose=verbose)
    link_holder.append(link)
    link.start()
    auth_mode = "HMAC-SHA256" if auth_secret else "UNAUTHENTICATED (explicit opt-in)"
    print(f"[shell-server] 免 sshd 远程终端已就绪 | auth={auth_mode} | exec={'ENABLED' if allow_exec else 'DISABLED'}（Ctrl+C 退出）...")
    try:
        while True:
            time.sleep(0.5)
    finally:
        cleanup_shell()
        link.stop()


def run_shell_client(
    stream: ByteStream,
    req_shell: str = "",
    verbose: bool = False,
    auth_secret: str = "",
) -> None:
    """运行在控制机：免 sshd 交互式终端客户端（按 Ctrl+] 安全退出）。"""
    exited = threading.Event()
    stdout_buf = sys.stdout.buffer

    def on_msg(raw: bytes) -> None:
        if len(raw) < 3:
            return
        mtype, _sid = struct.unpack(">BH", raw[:3])
        body = raw[3:]
        if mtype == MSG_SHELL_DATA:
            stdout_buf.write(body)
            stdout_buf.flush()
        elif mtype == MSG_SHELL_EXIT:
            exited.set()

    link = ReliableSerialLink(stream, on_msg, verbose=verbose)
    link.start()
    try:
        print("[shell] 正在握手建立免 sshd 远程终端...")
        if not link.handshake(timeout=10.0):
            raise TimeoutError("握手超时：请确认目标机已运行 shell --mode server")
        try:
            ts = os.get_terminal_size()
            cols, rows = ts.columns, ts.lines
        except OSError:
            cols, rows = 100, 30
        open_payload = {"cols": cols, "rows": rows, "shell": req_shell}
        open_payload.update(make_shell_auth_fields(auth_secret, "shell_open", req_shell))
        open_meta = json.dumps(open_payload).encode("utf-8")
        link.send_reliable(struct.pack(">BH", MSG_SHELL_OPEN, 0) + open_meta)
        print("[shell] 已进入远端交互 Shell（按 Ctrl+] 断开退出）\r\n")

        if os.name == "nt":
            # 启用 Windows 10/11 控制台 VT100 渲染
            try:
                import ctypes
                k32 = ctypes.windll.kernel32
                h_out = k32.GetStdHandle(-11)
                mode = ctypes.c_uint32()
                if k32.GetConsoleMode(h_out, ctypes.byref(mode)):
                    k32.SetConsoleMode(h_out, mode.value | 0x0004)
            except Exception:
                pass
            import msvcrt
            ext_map = {
                "H": b"\x1b[A",   # Up
                "P": b"\x1b[B",   # Down
                "M": b"\x1b[C",   # Right
                "K": b"\x1b[D",   # Left
                "G": b"\x1b[H",   # Home
                "O": b"\x1b[F",   # End
                "S": b"\x1b[3~",  # Delete
                "R": b"\x1b[2~",  # Insert
                "I": b"\x1b[5~",  # PgUp
                "Q": b"\x1b[6~",  # PgDn
            }
            while not exited.is_set():
                if msvcrt.kbhit():
                    ch = msvcrt.getwch()
                    if ch == "\x1d":  # Ctrl+]
                        break
                    if ch in ("\x00", "\xe0"):
                        if msvcrt.kbhit():
                            ext = msvcrt.getwch()
                            data = ext_map.get(ext, b"")
                            if data:
                                link.send_reliable(struct.pack(">BH", MSG_SHELL_DATA, 0) + data)
                    else:
                        data = ch.encode("utf-8", errors="ignore")
                        if data:
                            link.send_reliable(struct.pack(">BH", MSG_SHELL_DATA, 0) + data)
                else:
                    time.sleep(0.01)
        else:
            import signal
            import termios
            import tty
            fd = sys.stdin.fileno()
            old_settings = termios.tcgetattr(fd)

            def on_winch(_sig, _frame):
                try:
                    t2 = os.get_terminal_size()
                    meta = json.dumps({"cols": t2.columns, "rows": t2.lines}).encode("utf-8")
                    link.send_reliable(struct.pack(">BH", MSG_SHELL_RESIZE, 0) + meta)
                except Exception:
                    pass

            prev_winch = signal.signal(signal.SIGWINCH, on_winch)
            try:
                tty.setraw(fd)
                while not exited.is_set():
                    rlist, _, _ = select.select([fd], [], [], 0.05)
                    if fd in rlist:
                        data = os.read(fd, 512)
                        if not data or b"\x1d" in data:
                            break
                        link.send_reliable(struct.pack(">BH", MSG_SHELL_DATA, 0) + data)
            finally:
                termios.tcsetattr(fd, termios.TCSADRAIN, old_settings)
                signal.signal(signal.SIGWINCH, prev_winch)
        try:
            link.send_reliable(struct.pack(">BH", MSG_SHELL_EXIT, 0))
            link.flush(timeout=3.0)
        except Exception:
            pass
    finally:
        link.stop()
        print("\n[shell] 会话已关闭。")


def run_remote_exec(
    stream: ByteStream,
    cmd: str,
    timeout_s: float = 30.0,
    verbose: bool = False,
    auth_secret: str = "",
) -> dict:
    """经串口/BLE 向目标机 shell-server 发送单条命令并同步取回 stdout/stderr（供脚本与 MCP Server 调用）。"""
    done_ev = threading.Event()
    box: List[dict] = []
    req_id = random.randint(1, 60000)

    def on_msg(raw: bytes) -> None:
        if len(raw) < 3:
            return
        mtype, sid = struct.unpack(">BH", raw[:3])
        if mtype == MSG_EXEC_RESP and sid == req_id:
            try:
                box.append(json.loads(raw[3:].decode("utf-8")))
            except Exception as e:
                box.append({"ok": False, "rc": -1, "stdout": "", "stderr": str(e)})
            done_ev.set()

    link = ReliableSerialLink(stream, on_msg, verbose=verbose)
    link.start()
    try:
        if not link.handshake(timeout=10.0):
            raise TimeoutError("握手超时：请确认目标机已运行 shell --mode server")
        req_obj = {"cmd": cmd, "timeout": timeout_s}
        req_obj.update(make_shell_auth_fields(auth_secret, "exec", cmd))
        req_body = json.dumps(req_obj).encode("utf-8")
        link.send_reliable(struct.pack(">BH", MSG_EXEC_REQ, req_id) + req_body)
        if not done_ev.wait(timeout=timeout_s + 8.0):
            raise TimeoutError("等待远端命令执行结果超时")
        return box[0]
    finally:
        link.stop()


# ===================== 免 SSH 直接文件传输 =====================
def run_file_send(stream: ByteStream, file_path: str, verbose: bool = False) -> None:
    if not os.path.isfile(file_path):
        raise FileNotFoundError(f"文件不存在: {file_path}")
    file_size = os.path.getsize(file_path)
    file_name = os.path.basename(file_path)

    done_ev = threading.Event()
    ack_result: List[dict] = []

    def on_msg(raw: bytes) -> None:
        if len(raw) < 3:
            return
        mtype, _ = struct.unpack(">BH", raw[:3])
        if mtype == MSG_FILE_ACK:
            try:
                ack_result.append(json.loads(raw[3:].decode("utf-8")))
            except Exception:
                ack_result.append({"ok": False, "msg": "bad_ack"})
            done_ev.set()

    link = ReliableSerialLink(stream, on_msg, verbose=verbose)
    link.start()
    try:
        print(f"[send] 正在与接收端握手...")
        if not link.handshake(timeout=15.0):
            raise TimeoutError("握手超时：请确认接收端已启动 recv 命令")

        meta = json.dumps({"name": file_name, "size": file_size}).encode("utf-8")
        link.send_reliable(struct.pack(">BH", MSG_FILE_META, 0) + meta)

        sha = hashlib.sha256()
        sent = 0
        t0 = time.monotonic()
        last_print = 0.0
        with open(file_path, "rb") as f:
            while True:
                chunk = f.read(2048)
                if not chunk:
                    break
                sha.update(chunk)
                link.send_reliable(struct.pack(">BH", MSG_FILE_CHUNK, 0) + chunk)
                sent += len(chunk)
                now = time.monotonic()
                if now - last_print >= 0.4 or sent == file_size:
                    elapsed = max(0.001, now - t0)
                    pct = (sent / file_size * 100.0) if file_size else 100.0
                    speed = sent / elapsed
                    print(
                        f"\r[send] {file_name}: {pct:5.1f}% ({fmt_bytes(sent)} / {fmt_bytes(file_size)}) "
                        f"@ {fmt_bytes(speed)}/s  重传={link.stats['retransmits']}   ",
                        end="",
                        flush=True,
                    )
                    last_print = now

        digest = sha.hexdigest()
        done_meta = json.dumps({"sha256": digest, "size": file_size}).encode("utf-8")
        link.send_reliable(struct.pack(">BH", MSG_FILE_DONE, 0) + done_meta)
        print("\n[send] 数据已发完，等待接收端 SHA-256 校验回执...")
        if not done_ev.wait(timeout=15.0):
            raise TimeoutError("等待接收端校验回执超时")
        res = ack_result[0]
        if res.get("ok"):
            elapsed = max(0.001, time.monotonic() - t0)
            print(f"[send] 传输成功！SHA-256 校验一致 ({digest[:16]}...)，均速 {fmt_bytes(file_size / elapsed)}/s")
        else:
            raise RuntimeError(f"接收端校验失败: {res}")
    finally:
        link.stop()


def run_file_recv(stream: ByteStream, out_dir: str, verbose: bool = False) -> None:
    os.makedirs(out_dir, exist_ok=True)
    state = {"file": None, "path": "", "name": "", "size": 0, "got": 0, "sha": None, "t0": 0.0, "last_print": 0.0}
    finished = threading.Event()
    link_holder: List[ReliableSerialLink] = []

    def on_msg(raw: bytes) -> None:
        if len(raw) < 3:
            return
        mtype, _ = struct.unpack(">BH", raw[:3])
        body = raw[3:]
        if mtype == MSG_FILE_META:
            info = json.loads(body.decode("utf-8"))
            name = os.path.basename(info["name"])
            out_path = os.path.join(out_dir, name)
            state["file"] = open(out_path, "wb")
            state["path"] = out_path
            state["name"] = name
            state["size"] = int(info["size"])
            state["got"] = 0
            state["sha"] = hashlib.sha256()
            state["t0"] = time.monotonic()
            state["last_print"] = 0.0
            print(f"[recv] 开始接收: {name} ({fmt_bytes(state['size'])}) -> {out_path}")
        elif mtype == MSG_FILE_CHUNK:
            if state["file"] is None:
                return
            state["file"].write(body)
            state["sha"].update(body)
            state["got"] += len(body)
            now = time.monotonic()
            if now - state["last_print"] >= 0.4 or state["got"] >= state["size"]:
                elapsed = max(0.001, now - state["t0"])
                pct = (state["got"] / state["size"] * 100.0) if state["size"] else 100.0
                print(
                    f"\r[recv] {state['name']}: {pct:5.1f}% ({fmt_bytes(state['got'])} / {fmt_bytes(state['size'])}) "
                    f"@ {fmt_bytes(state['got'] / elapsed)}/s   ",
                    end="",
                    flush=True,
                )
                state["last_print"] = now
        elif mtype == MSG_FILE_DONE:
            info = json.loads(body.decode("utf-8"))
            if state["file"] is not None:
                state["file"].close()
                state["file"] = None
            local_sha = state["sha"].hexdigest() if state["sha"] else ""
            ok = (local_sha == info.get("sha256")) and (state["got"] == int(info.get("size", -1)))
            ack = json.dumps({"ok": ok, "sha256": local_sha, "size": state["got"]}).encode("utf-8")
            link_holder[0].send_reliable(struct.pack(">BH", MSG_FILE_ACK, 0) + ack)
            print()
            if ok:
                elapsed = max(0.001, time.monotonic() - state["t0"])
                print(f"[recv] 接收完成并校验通过: {state['path']} (SHA-256 {local_sha[:16]}..., 均速 {fmt_bytes(state['got'] / elapsed)}/s)")
            else:
                print(f"[recv] 校验失败！期望 {info.get('sha256')} 实际 {local_sha}")
            finished.set()

    link = ReliableSerialLink(stream, on_msg, verbose=verbose)
    link_holder.append(link)
    link.start()
    print(f"[recv] 已就绪，等待发送端传入文件（保存目录：{os.path.abspath(out_dir)}，Ctrl+C 退出）...")
    try:
        while not finished.is_set():
            time.sleep(0.1)
        link.flush(timeout=3.0)  # 等待 MSG_FILE_ACK 确实被对端 ACK（兼容 BLE 0.65s 重传）
    finally:
        if state["file"] is not None:
            state["file"].close()
        link.stop()


# ===================== 免硬件内存模拟自检（含丢包/字节损坏注入） =====================
class _LossyPipeStream(ByteStream):
    def __init__(self, rx_q: queue.Queue, tx_q: queue.Queue, drop_rate: float = 0.03):
        self.rx_q = rx_q
        self.tx_q = tx_q
        self.drop_rate = drop_rate
        self._buf = bytearray()

    def read(self, size: int) -> bytes:
        if not self._buf:
            try:
                self._buf.extend(self.rx_q.get(timeout=0.02))
            except queue.Empty:
                return b""
        out = bytes(self._buf[:size])
        del self._buf[:size]
        return out

    def write(self, data: bytes) -> int:
        # 模拟无流控偶发整帧丢弃或单字节位翻转
        if self.drop_rate > 0 and random.random() < self.drop_rate:
            return len(data)
        if self.drop_rate > 0 and len(data) > 4 and random.random() < self.drop_rate:
            corrupted = bytearray(data)
            pos = random.randint(0, len(corrupted) - 2)
            corrupted[pos] ^= 0x55
            self.tx_q.put(bytes(corrupted))
            return len(data)
        self.tx_q.put(bytes(data))
        return len(data)


def run_selftest() -> None:
    print("=== 运行免硬件全链路自检（注入 6% 随机丢包/字节损坏） ===")
    q_a2b: queue.Queue = queue.Queue()
    q_b2a: queue.Queue = queue.Queue()
    s_a = _LossyPipeStream(q_b2a, q_a2b, drop_rate=0.03)
    s_b = _LossyPipeStream(q_a2b, q_b2a, drop_rate=0.03)

    # 1) 启动一个本地回声 TCP 服务，测试并发隧道穿透
    echo_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    echo_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    echo_srv.bind(("127.0.0.1", 0))
    echo_port = echo_srv.getsockname()[1]
    echo_srv.listen(8)
    stop_echo = threading.Event()

    def echo_loop():
        echo_srv.settimeout(0.2)
        while not stop_echo.is_set():
            try:
                c, _ = echo_srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break

            def handle(conn):
                with conn:
                    while True:
                        d = conn.recv(4096)
                        if not d:
                            break
                        conn.sendall(d)

            threading.Thread(target=handle, args=(c,), daemon=True).start()

    threading.Thread(target=echo_loop, daemon=True).start()

    # 找一个临时空闲端口给隧道客户端监听
    tmp_s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tmp_s.bind(("127.0.0.1", 0))
    listen_port = tmp_s.getsockname()[1]
    tmp_s.close()

    server_tunnel = MuxTunnel(s_b, listens=[], allows={"echo": ("127.0.0.1", echo_port)}, verbose=False)
    client_tunnel = MuxTunnel(s_a, listens=[("127.0.0.1", listen_port, "echo")], allows={}, verbose=False)
    server_tunnel.start(do_handshake=False)
    client_tunnel.start(do_handshake=True)
    time.sleep(0.2)

    try:
        # 测试 2 个并发连接各收发 32 KB 随机二进制数据
        payloads = [os.urandom(32768), os.urandom(32768)]
        errors: List[str] = []

        def worker(idx: int):
            try:
                with socket.create_connection(("127.0.0.1", listen_port), timeout=5.0) as c:
                    c.sendall(payloads[idx])
                    c.shutdown(socket.SHUT_WR)
                    got = bytearray()
                    while True:
                        chunk = c.recv(4096)
                        if not chunk:
                            break
                        got.extend(chunk)
                    if bytes(got) != payloads[idx]:
                        errors.append(f"worker {idx} mismatch: {len(got)} vs {len(payloads[idx])}")
            except Exception as e:
                errors.append(f"worker {idx} error: {e}")

        ts = [threading.Thread(target=worker, args=(i,)) for i in range(2)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()

        if errors:
            raise AssertionError("; ".join(errors))
        print(
            f"[PASS] 并发双向 TCP 隧道测试通过（64 KB 随机二进制 100% 比特级一致，"
            f"自动重传={client_tunnel.link.stats['retransmits'] + server_tunnel.link.stats['retransmits']} 次，"
            f"拦截损坏帧={client_tunnel.link.stats['crc_errors'] + server_tunnel.link.stats['crc_errors']} 次）"
        )
    finally:
        client_tunnel.stop()
        server_tunnel.stop()
        stop_echo.set()
        echo_srv.close()

    # 2) 测试直接文件发送 + SHA-256 校验
    q_a2b2: queue.Queue = queue.Queue()
    q_b2a2: queue.Queue = queue.Queue()
    s_a2 = _LossyPipeStream(q_b2a2, q_a2b2, drop_rate=0.02)
    s_b2 = _LossyPipeStream(q_a2b2, q_b2a2, drop_rate=0.02)
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        src_file = os.path.join(td, "sample_48k.bin")
        out_dir = os.path.join(td, "out")
        raw_blob = os.urandom(49152)
        with open(src_file, "wb") as f:
            f.write(raw_blob)
        recv_err: List[Exception] = []

        def recv_worker():
            try:
                run_file_recv(s_b2, out_dir, verbose=False)
            except Exception as e:
                recv_err.append(e)

        rt = threading.Thread(target=recv_worker, daemon=True)
        rt.start()
        time.sleep(0.1)
        run_file_send(s_a2, src_file, verbose=False)
        rt.join(timeout=5.0)
        if recv_err:
            raise recv_err[0]
        dst_blob = open(os.path.join(out_dir, "sample_48k.bin"), "rb").read()
        assert dst_blob == raw_blob, "文件 SHA-256 校验不一致"
        print("[PASS] 免 SSH 文件传输测试通过（48 KB 二进制 SHA-256 100% 一致）")

    # 3) 测试 BLE 非对称分片参数（控制机 BLE 460B <-> 目标机 CDC 768B + 丢包）
    q_ble2cdc: queue.Queue = queue.Queue()
    q_cdc2ble: queue.Queue = queue.Queue()
    s_ble = _LossyPipeStream(q_cdc2ble, q_ble2cdc, drop_rate=0.02)
    s_ble.role = "ble"
    s_cdc = _LossyPipeStream(q_ble2cdc, q_cdc2ble, drop_rate=0.02)
    s_cdc.role = "cdc"
    with tempfile.TemporaryDirectory() as td:
        src_file = os.path.join(td, "ble_asym_32k.bin")
        out_dir = os.path.join(td, "out")
        raw_blob = os.urandom(32768)
        with open(src_file, "wb") as f:
            f.write(raw_blob)
        recv_err2: List[Exception] = []

        def recv_worker2():
            try:
                run_file_recv(s_cdc, out_dir, verbose=False)
            except Exception as e:
                recv_err2.append(e)

        rt2 = threading.Thread(target=recv_worker2, daemon=True)
        rt2.start()
        time.sleep(0.1)
        run_file_send(s_ble, src_file, verbose=False)
        rt2.join(timeout=8.0)
        if recv_err2:
            raise recv_err2[0]
        dst_blob = open(os.path.join(out_dir, "ble_asym_32k.bin"), "rb").read()
        assert dst_blob == raw_blob, "BLE 非对称分片文件校验不一致"
        print("[PASS] BLE(460B) <-> CDC(768B) 非对称分片互操作测试通过（32 KB SHA-256 100% 一致）")

    # 4) 测试一键 SOCKS5 动态代理（经丢包串口链路）
    echo_srv2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    echo_srv2.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    echo_srv2.bind(("127.0.0.1", 0))
    echo_port2 = echo_srv2.getsockname()[1]
    echo_srv2.listen(4)
    stop_echo2 = threading.Event()

    def echo_loop2():
        echo_srv2.settimeout(0.2)
        while not stop_echo2.is_set():
            try:
                c, _ = echo_srv2.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with c:
                d = c.recv(4096)
                if d:
                    c.sendall(b"ECHO:" + d)

    threading.Thread(target=echo_loop2, daemon=True).start()

    tmp_s2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tmp_s2.bind(("127.0.0.1", 0))
    s5_port = tmp_s2.getsockname()[1]
    tmp_s2.close()

    q_s5_a: queue.Queue = queue.Queue()
    q_s5_b: queue.Queue = queue.Queue()
    # 先验证默认 allow_private=False 会拦截 127.0.0.1 / localhost
    s5_exit_strict = MuxTunnel(_LossyPipeStream(q_s5_a, q_s5_b, drop_rate=0.01), [], {}, allow_socks5=True, allow_private=False)
    s5_client_strict = MuxTunnel(_LossyPipeStream(q_s5_b, q_s5_a, drop_rate=0.01), [], {}, socks5_listen=("127.0.0.1", s5_port))
    s5_exit_strict.start(do_handshake=False)
    s5_client_strict.start(do_handshake=True)
    time.sleep(0.2)
    try:
        with socket.create_connection(("127.0.0.1", s5_port), timeout=5.0) as sc:
            sc.sendall(b"\x05\x01\x00")
            assert sc.recv(2) == b"\x05\x00"
            host_b = b"localhost"
            sc.sendall(b"\x05\x01\x00\x03" + bytes([len(host_b)]) + host_b + struct.pack(">H", echo_port2))
            rep = sc.recv(10)
            assert rep[:2] != b"\x05\x00", f"SOCKS5 private IP should be blocked by default: {rep!r}"
        print("[PASS] SOCKS5 默认安全拦截本机/内网地址测试通过（allow_private=False 生效）")
    finally:
        s5_client_strict.stop()
        s5_exit_strict.stop()

    tmp_s3 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tmp_s3.bind(("127.0.0.1", 0))
    s5_port2 = tmp_s3.getsockname()[1]
    tmp_s3.close()

    q_s5_a2: queue.Queue = queue.Queue()
    q_s5_b2: queue.Queue = queue.Queue()
    s5_exit = MuxTunnel(_LossyPipeStream(q_s5_a2, q_s5_b2, drop_rate=0.02), [], {}, allow_socks5=True, allow_private=True)
    s5_client = MuxTunnel(_LossyPipeStream(q_s5_b2, q_s5_a2, drop_rate=0.02), [], {}, socks5_listen=("127.0.0.1", s5_port2))
    s5_exit.start(do_handshake=False)
    s5_client.start(do_handshake=True)
    time.sleep(0.2)
    try:
        with socket.create_connection(("127.0.0.1", s5_port2), timeout=5.0) as sc:
            sc.sendall(b"\x05\x01\x00")
            assert sc.recv(2) == b"\x05\x00"
            # CONNECT domain "localhost":echo_port2
            host_b = b"localhost"
            sc.sendall(b"\x05\x01\x00\x03" + bytes([len(host_b)]) + host_b + struct.pack(">H", echo_port2))
            rep = sc.recv(10)
            assert rep[:2] == b"\x05\x00", f"SOCKS5 connect failed: {rep!r}"
            sc.sendall(b"hello_socks5")
            assert sc.recv(64) == b"ECHO:hello_socks5"
        print("[PASS] 一键 SOCKS5 动态代理测试通过（allow_private=True 域名远端解析 + 经丢包链路转发 100% 正常）")
    finally:
        s5_client.stop()
        s5_exit.stop()
        stop_echo2.set()
        echo_srv2.close()

    # 5) 测试免 sshd 远程 Exec 端到端 HMAC 鉴权、默认拒绝策略与审计日志
    import tempfile as _tf
    test_secret = "SgDuck_TestSecret_9999!"
    # 5a) 未配密钥且未显式允许无鉴权 -> 必须拒绝启动
    try:
        run_shell_server(_LossyPipeStream(queue.Queue(), queue.Queue(), 0.0))
        raise AssertionError("shell server should refuse unauthenticated start by default")
    except ValueError:
        pass
    # 5b) 开启 HMAC 鉴权 + allow_exec=True + audit_log
    with _tf.TemporaryDirectory() as _td:
        audit_path = os.path.join(_td, "shell_audit.log")
        q_ex_a: queue.Queue = queue.Queue()
        q_ex_b: queue.Queue = queue.Queue()
        s_ex_srv = _LossyPipeStream(q_ex_a, q_ex_b, drop_rate=0.01)
        s_ex_cli = _LossyPipeStream(q_ex_b, q_ex_a, drop_rate=0.01)
        srv_t = threading.Thread(
            target=run_shell_server,
            kwargs={
                "stream": s_ex_srv,
                "shell_cmd": "",
                "verbose": False,
                "auth_secret": test_secret,
                "allow_exec": True,
                "audit_log": audit_path,
            },
            daemon=True,
        )
        srv_t.start()
        time.sleep(0.15)
        # 错误密钥必须被拒
        bad_res = run_remote_exec(s_ex_cli, "echo SHOULD_FAIL", timeout_s=5.0, auth_secret="WrongSecret_0000")
        assert not bad_res.get("ok") and "unauthorized" in bad_res.get("stderr", ""), f"wrong secret accepted: {bad_res}"
        # 缺少密钥必须被拒
        no_res = run_remote_exec(s_ex_cli, "echo SHOULD_FAIL", timeout_s=5.0, auth_secret="")
        assert not no_res.get("ok") and "unauthorized" in no_res.get("stderr", ""), f"missing secret accepted: {no_res}"
        # 正确密钥成功执行
        ex_res = run_remote_exec(s_ex_cli, "echo SG_DUCK_EXEC_OK", timeout_s=5.0, auth_secret=test_secret)
        assert ex_res.get("ok") and "SG_DUCK_EXEC_OK" in ex_res.get("stdout", ""), f"exec failed: {ex_res}"
        # 防重放校验单元测试
        seen_n: Dict[str, float] = {}
        af = make_shell_auth_fields(test_secret, "exec", "id")
        assert verify_shell_auth_fields(test_secret, "exec", "id", af, seen_n)[0] is True
        assert verify_shell_auth_fields(test_secret, "exec", "id", af, seen_n) == (False, "auth_nonce_replayed")
        # 审计日志落盘校验
        audit_text = open(audit_path, "r", encoding="utf-8").read()
        assert "auth_denied" in audit_text and "exec_start" in audit_text and "exec_done" in audit_text
    # 5c) allow_exec=False 时即便密钥正确也必须拒绝 exec
    q_ex2_a: queue.Queue = queue.Queue()
    q_ex2_b: queue.Queue = queue.Queue()
    s_ex2_srv = _LossyPipeStream(q_ex2_a, q_ex2_b, drop_rate=0.0)
    s_ex2_cli = _LossyPipeStream(q_ex2_b, q_ex2_a, drop_rate=0.0)
    threading.Thread(
        target=run_shell_server,
        kwargs={"stream": s_ex2_srv, "auth_secret": test_secret, "allow_exec": False},
        daemon=True,
    ).start()
    time.sleep(0.15)
    dis_res = run_remote_exec(s_ex2_cli, "echo NO_EXEC", timeout_s=5.0, auth_secret=test_secret)
    assert not dis_res.get("ok") and "exec_disabled_by_policy" in dis_res.get("stderr", ""), f"disabled exec ran: {dis_res}"
    print("[PASS] 免 sshd 远程 Exec HMAC 鉴权、防重放、默认禁 exec 与审计日志测试通过")

    # 6) 测试 CLI exec --cmd --json 参数解析（回归测试：不与 subparser dest 冲突）
    parsed_exec = build_arg_parser().parse_args(["exec", "--port", "COM3", "--json", "--cmd", "uname -a"])
    assert parsed_exec.cmd == "exec" and parsed_exec.exec_cmd == "uname -a" and parsed_exec.json is True
    print("[PASS] CLI exec --cmd --json 参数解析回归测试通过")

    # 7) 测试服务端先发首包协议（模拟 SSH Banner，确保 MSG_OPEN_OK 后首包不丢失）
    banner_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    banner_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    banner_srv.bind(("127.0.0.1", 0))
    banner_port = banner_srv.getsockname()[1]
    banner_srv.listen(4)
    stop_banner = threading.Event()
    expected_banner = b"SSH-2.0-OpenSSH_SG_DUCK_TEST\r\n"

    def banner_loop():
        banner_srv.settimeout(0.2)
        while not stop_banner.is_set():
            try:
                c, _ = banner_srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            with c:
                c.sendall(expected_banner)
                c.shutdown(socket.SHUT_WR)

    threading.Thread(target=banner_loop, daemon=True).start()
    tmp_sb = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tmp_sb.bind(("127.0.0.1", 0))
    banner_listen_port = tmp_sb.getsockname()[1]
    tmp_sb.close()

    q_bn_a: queue.Queue = queue.Queue()
    q_bn_b: queue.Queue = queue.Queue()
    bn_srv = MuxTunnel(_LossyPipeStream(q_bn_a, q_bn_b, drop_rate=0.01), [], {"ssh": ("127.0.0.1", banner_port)})
    bn_cli = MuxTunnel(_LossyPipeStream(q_bn_b, q_bn_a, drop_rate=0.01), [("127.0.0.1", banner_listen_port, "ssh")], {})
    bn_srv.start(do_handshake=False)
    bn_cli.start(do_handshake=True)
    time.sleep(0.2)
    try:
        for _ in range(3):
            with socket.create_connection(("127.0.0.1", banner_listen_port), timeout=5.0) as bc:
                got = bytearray()
                while len(got) < len(expected_banner):
                    chunk = bc.recv(128)
                    if not chunk:
                        break
                    got.extend(chunk)
                assert bytes(got) == expected_banner, f"SSH banner mismatch: {bytes(got)!r}"
        print("[PASS] 服务端先发首包协议（SSH Banner）隧道无丢包测试通过")
    finally:
        bn_cli.stop()
        bn_srv.stop()
        stop_banner.set()
        banner_srv.close()

    # 8) 测试 FT_RESET 清理陈旧流（防止重连后 sid_collision）
    hold_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    hold_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    hold_srv.bind(("127.0.0.1", 0))
    hold_port = hold_srv.getsockname()[1]
    hold_srv.listen(4)
    stop_hold = threading.Event()
    held_conns: List[socket.socket] = []

    def hold_loop():
        hold_srv.settimeout(0.2)
        while not stop_hold.is_set():
            try:
                c, _ = hold_srv.accept()
                held_conns.append(c)
            except socket.timeout:
                continue
            except OSError:
                break

    threading.Thread(target=hold_loop, daemon=True).start()
    q_rs_a: queue.Queue = queue.Queue()
    q_rs_b: queue.Queue = queue.Queue()
    rs_srv = MuxTunnel(_LossyPipeStream(q_rs_a, q_rs_b, drop_rate=0.0), [], {"hold": ("127.0.0.1", hold_port)})
    rs_cli = MuxTunnel(_LossyPipeStream(q_rs_b, q_rs_a, drop_rate=0.0), [], {})
    rs_srv.start(do_handshake=False)
    rs_cli.start(do_handshake=True)
    try:
        rs_cli._next_sid = 100
        sid1, _q1, reason1 = rs_cli._open_remote_stream("hold", timeout=3.0)
        assert sid1 is not None and reason1 == "OK", f"initial open failed: {reason1}"
        assert sid1 in rs_srv._streams, "server should hold open stream"
        # Simulate abrupt client restart (FT_RESET without MSG_CLOSE) reusing same sid
        rs_cli._close_all_streams(notify_peer=False)
        assert rs_cli.link.handshake(timeout=3.0), "reset handshake failed"
        time.sleep(0.1)
        assert not rs_srv._streams, f"stale streams leaked after FT_RESET: {list(rs_srv._streams.keys())}"
        rs_cli._next_sid = sid1
        sid2, _q2, reason2 = rs_cli._open_remote_stream("hold", timeout=3.0)
        assert sid2 == sid1 and reason2 == "OK", f"reopen after reset failed (sid_collision?): sid={sid2}, reason={reason2}"
        print("[PASS] 链路 FT_RESET 自动清理陈旧流与防 sid_collision 测试通过")
    finally:
        rs_cli.stop()
        rs_srv.stop()
        stop_hold.set()
        hold_srv.close()
        for c in held_conns:
            try:
                c.close()
            except Exception:
                pass

    # 9) 测试底层断链异常（EOFError/OSError）快速传播至 ReliableSerialLink.disconnected
    class _DisconnectStream(ByteStream):
        def read(self, size: int) -> bytes:
            raise EOFError("simulated unplug")

        def write(self, data: bytes) -> int:
            return len(data)

    dlink = ReliableSerialLink(_DisconnectStream(), lambda _: None)
    dlink.start()
    try:
        assert dlink.disconnected.wait(timeout=2.0), "disconnect event was not set"
        assert isinstance(dlink.disconnect_error, EOFError)
        print("[PASS] 底层断链异常 (EOFError/OSError) 快速退出传播测试通过")
    finally:
        dlink.stop()

    # 10) 测试端口冲突在 MuxTunnel.start() 同步失败（不静默吞错）
    busy_s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    if os.name == "nt" and hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
        busy_s.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
    busy_s.bind(("127.0.0.1", 0))
    busy_port = busy_s.getsockname()[1]
    busy_s.listen(1)
    try:
        q_pc_a: queue.Queue = queue.Queue()
        q_pc_b: queue.Queue = queue.Queue()
        conflict_tun = MuxTunnel(_LossyPipeStream(q_pc_a, q_pc_b, drop_rate=0.0), [("127.0.0.1", busy_port, "echo")], {})
        raised = False
        try:
            conflict_tun.start(do_handshake=False)
        except OSError:
            raised = True
        finally:
            conflict_tun.stop()
        assert raised, "MuxTunnel.start() should fail synchronously on port conflict"
        print("[PASS] MuxTunnel.start() 监听端口冲突同步报错测试通过")
    finally:
        busy_s.close()

    # 11) 测试 _rx_loop 内 _send_ack 遇到瞬态写异常（如 WinRT Error 17）时不崩死且能自愈
    class _TransientWriteFailStream(_LossyPipeStream):
        def __init__(self, rx_q: queue.Queue, tx_q: queue.Queue, fail_writes: int = 2):
            super().__init__(rx_q, tx_q, drop_rate=0.0)
            self.fail_writes = fail_writes
            self.write_calls = 0

        def write(self, data: bytes) -> int:
            self.write_calls += 1
            if self.write_calls <= self.fail_writes:
                raise RuntimeError("GATT Protocol Error: Insufficient Resource (17)")
            return super().write(data)

    q_tr_a: queue.Queue = queue.Queue()
    q_tr_b: queue.Queue = queue.Queue()
    s_tr_tx = _LossyPipeStream(q_tr_b, q_tr_a, drop_rate=0.0)
    s_tr_rx = _TransientWriteFailStream(q_tr_a, q_tr_b, fail_writes=2)
    rx_msgs: List[bytes] = []
    rx_done = threading.Event()

    def _on_tr_msg(m: bytes) -> None:
        rx_msgs.append(m)
        if len(rx_msgs) >= 4:
            rx_done.set()

    tr_rx_link = ReliableSerialLink(s_tr_rx, _on_tr_msg, retransmit_timeout=0.12)
    tr_tx_link = ReliableSerialLink(s_tr_tx, lambda _: None, retransmit_timeout=0.12)
    tr_rx_link.start()
    tr_tx_link.start()
    try:
        for i in range(4):
            tr_tx_link.send_reliable(f"msg-{i}".encode("ascii"), timeout=3.0)
        assert rx_done.wait(timeout=3.0), f"transient ack recovery failed: got {rx_msgs}"
        assert tr_tx_link.flush(timeout=3.0), "sender window did not drain after transient ACK errors"
        assert tr_rx_link._rx_thread.is_alive(), "_rx_loop thread died on transient write error!"
        assert not tr_rx_link.disconnected.is_set(), "link falsely marked disconnected on transient write error"
        assert tr_rx_link.stats["tx_write_errors"] >= 2, f"expected >=2 transient write errors, got {tr_rx_link.stats}"
        assert rx_msgs == [b"msg-0", b"msg-1", b"msg-2", b"msg-3"], f"unexpected msgs: {rx_msgs}"
        print(
            f"[PASS] _rx_loop 瞬态写异常不崩溃 + 重传自愈测试通过 "
            f"(容忍写失败={tr_rx_link.stats['tx_write_errors']} 次, 重传={tr_tx_link.stats['retransmits']} 次)"
        )
    finally:
        tr_tx_link.stop()
        tr_rx_link.stop()

    # 12) 测试批量帧合并累计 ACK（4 帧同批到达仅回发 1 个累计 FT_ACK）
    class _BatchStream(ByteStream):
        def __init__(self, batches: List[bytes]):
            self._batches = list(batches)
            self.written: List[bytes] = []
            self.write_ev = threading.Event()

        def read(self, size: int) -> bytes:
            if self._batches:
                return self._batches.pop(0)
            time.sleep(0.02)
            return b""

        def write(self, data: bytes) -> int:
            self.written.append(data)
            self.write_ev.set()
            return len(data)

    helper_link = ReliableSerialLink(_BatchStream([]), lambda _: None)
    four_frames = b"".join(
        helper_link._pack_frame(FT_DATA, 2, seq, 0, 1234, f"batch-{seq}".encode("ascii"))
        for seq in range(4)
    )
    b_stream = _BatchStream([four_frames])
    batch_msgs: List[bytes] = []
    batch_done = threading.Event()

    def _on_batch_msg(m: bytes) -> None:
        batch_msgs.append(m)
        if len(batch_msgs) == 4:
            batch_done.set()

    b_link = ReliableSerialLink(b_stream, _on_batch_msg)
    b_link.start()
    try:
        assert batch_done.wait(timeout=2.0), f"coalesced batch not delivered: {batch_msgs}"
        assert b_stream.write_ev.wait(timeout=1.0), "coalesced ACK not sent"
        time.sleep(0.05)
        assert batch_msgs == [b"batch-0", b"batch-1", b"batch-2", b"batch-3"]
        assert b_link.rx_expected_seq == 4
        assert b_link.stats["acks_sent"] == 1 and len(b_stream.written) == 1, (
            f"expected 1 coalesced ACK for 4 frames, got acks_sent={b_link.stats['acks_sent']}, writes={len(b_stream.written)}"
        )
        ack_dec = cobs_decode(b_stream.written[0].rstrip(b"\x00"))
        assert ack_dec is not None
        ftype, _fl, _sq, ack_val, _sid = struct.unpack(LINK_HEADER_FMT, ack_dec[:LINK_HEADER_SIZE])
        assert ftype == FT_ACK and ack_val == 4, f"unexpected coalesced ACK header: ftype={ftype}, ack={ack_val}"
        print("[PASS] 批量帧合并累计 ACK 测试通过（4 帧同批仅发 1 次 FT_ACK(ack=4)，减少 75% GATT 写）")
    finally:
        b_link.stop()

    # 13) 测试 BleByteStream._write_bridge_async 退避重试 (Error 17) 与 MTU 分片计算
    class _FakeBleClient:
        def __init__(self, fail_times: int = 2, disconnect_on_fail: bool = False):
            self.is_connected = True
            self.fail_times = fail_times
            self.disconnect_on_fail = disconnect_on_fail
            self.calls: List[Tuple[str, bytes, bool]] = []

        async def write_gatt_char(self, uuid: str, data: bytes, response: bool = False) -> None:
            self.calls.append((uuid, bytes(data), response))
            if len(self.calls) <= self.fail_times:
                if self.disconnect_on_fail:
                    self.is_connected = False
                if BleakGATTProtocolError is not None:
                    raise BleakGATTProtocolError(17)
                raise RuntimeError("GATT Protocol Error: Insufficient Resource")

    ble_mock = object.__new__(BleByteStream)
    ble_mock._disconnected = threading.Event()
    ble_mock._ble_write_lock = None
    ble_mock._write_count = 0
    ble_mock._data_write_count = 0
    ble_mock._last_write_ts = 0.0
    ble_mock.verbose = False
    ble_mock.mtu = 517
    ble_mock._char_max_write = 514
    ble_mock._update_max_write_chunk()
    assert ble_mock.max_write_chunk == 490, f"MTU=517 should yield chunk=490, got {ble_mock.max_write_chunk}"
    ble_mock.mtu = 247
    ble_mock._char_max_write = 244
    ble_mock._update_max_write_chunk()
    assert ble_mock.max_write_chunk == 244, f"MTU=247 should yield chunk=244, got {ble_mock.max_write_chunk}"
    ble_mock.mtu = 517
    ble_mock._char_max_write = 20  # BlueZ < 5.62 quirk should not clamp negotiated MTU=517
    ble_mock._update_max_write_chunk()
    assert ble_mock.max_write_chunk == 490, f"BlueZ quirk should not clamp MTU=517, got {ble_mock.max_write_chunk}"

    fake_cli = _FakeBleClient(fail_times=2)
    ble_mock._client = fake_cli
    n_written = asyncio.run(ble_mock._write_bridge_async(b"A" * 475))
    assert n_written == 475 and len(fake_cli.calls) == 3, f"expected 2 retries + 1 success, got calls={len(fake_cli.calls)}"
    assert len(fake_cli.calls[0][1]) == 475, "475 B BLE frame should fit in a single 490 B GATT write"

    fake_cli_disc = _FakeBleClient(fail_times=5, disconnect_on_fail=True)
    ble_mock._client = fake_cli_disc
    ble_mock._ble_write_lock = None
    got_eof = False
    try:
        asyncio.run(ble_mock._write_bridge_async(b"B" * 16))
    except EOFError:
        got_eof = True
    assert got_eof and len(fake_cli_disc.calls) == 1, (
        f"disconnect during BLE write should abort immediately with EOFError: eof={got_eof}, calls={len(fake_cli_disc.calls)}"
    )
    print("[PASS] BleByteStream Error 17 退避重试、单帧 490B 分片与断链即停测试通过")


# ===================== 参数解析与入口 =====================
def parse_listen_spec(spec: str) -> Tuple[str, int, str]:
    # 格式：127.0.0.1:2222=ssh 或 127.0.0.1:2222 (默认 target='default') 或 2222=ssh
    if "=" in spec:
        ep, name = spec.split("=", 1)
    else:
        ep, name = spec, "default"
    if ":" in ep:
        host, port_s = ep.rsplit(":", 1)
    else:
        host, port_s = "127.0.0.1", ep
    return host, int(port_s), name


def parse_allow_spec(spec: str) -> Tuple[str, Tuple[str, int]]:
    # 格式：ssh=127.0.0.1:22 或 127.0.0.1:22 (注册为 'default')
    if "=" in spec:
        name, ep = spec.split("=", 1)
    else:
        name, ep = "default", spec
    host, port_s = ep.rsplit(":", 1)
    return name, (host, int(port_s))


def open_stream_with_auto_bridge(port: str, baud: int, role: str, auto_bridge: bool) -> SerialByteStream:
    resolved_role = SerialByteStream.resolve_role(port, role)
    if auto_bridge:
        if resolved_role != "ch343":
            print("[warn] --auto-bridge 仅需在 CH343 控制机侧使用，当前为 CDC 侧已自动跳过。", file=sys.stderr)
        else:
            print(f"[auto-bridge] 正在向 {port} (115200) 发送 bridge_start ({baud} bps)...", file=sys.stderr)
            try:
                res = sg_console_request(port, {"type": "bridge_start", "baud": baud})
                print(
                    f"[auto-bridge] 开发板响应: {res.get('msg', 'ok')} (usbCdcConnected={res.get('usbCdcConnected')})",
                    file=sys.stderr,
                )
                time.sleep(0.15)
            except TimeoutError:
                print(
                    f"[auto-bridge] 115200 未收到控制台回复，假设开发板已处于 {baud} 透传模式，继续直连...",
                    file=sys.stderr,
                )
    return SerialByteStream(port, baud, role=resolved_role)


def maybe_exit_auto_bridge(port: str, baud: int, role: str, auto_bridge: bool) -> None:
    if auto_bridge and SerialByteStream.resolve_role(port, role) == "ch343":
        try:
            print(f"\n[auto-bridge] 正在发送退出魔数，恢复 {port} 至 115200 控制台模式...", file=sys.stderr)
            sg_send_exit_magic(port, baud)
            print("[auto-bridge] 已恢复控制台模式。", file=sys.stderr)
        except Exception as e:
            print(f"[auto-bridge] 自动退出失败（可短按板载 BOOT 键退出）：{e}", file=sys.stderr)


def resolve_ble_token(cli_token: Optional[str]) -> str:
    tok = cli_token or os.environ.get("SG_DUCK_TOKEN", "")
    if tok:
        return tok
    if sys.stdin.isatty():
        return getpass.getpass("请输入 SG-DUCK BLE 密码 (WEB_PASSWORD，或用 --token / SG_DUCK_TOKEN 指定): ")
    return ""


def add_transport_args(p: argparse.ArgumentParser, include_auto_bridge: bool = True) -> None:
    p.add_argument("--port", help="有线串口，如 COM3 或 /dev/ttyACM0（与 --ble 二选一）")
    p.add_argument("--baud", type=int, default=DEFAULT_BRIDGE_BAUD, help="有线透传波特率（默认 921600）")
    p.add_argument("--role", choices=["auto", "ch343", "cdc"], default="auto")
    p.add_argument("--ble", action="store_true", help="使用纯 BLE 5.0 无线直连 SG-DUCK（仅需 pip install bleak）")
    p.add_argument(
        "--ble-device",
        default=DEFAULT_BLE_DEVICE_NAME,
        help=f"BLE 设备名或 MAC 地址（默认 {DEFAULT_BLE_DEVICE_NAME}）",
    )
    p.add_argument("--token", default="", help="BLE 鉴权密码（同固件 WEB_PASSWORD，也可设环境变量 SG_DUCK_TOKEN）")
    p.add_argument("--scan-timeout", type=float, default=8.0, help="BLE 扫描超时秒数（默认 8s）")
    if include_auto_bridge:
        p.add_argument("--auto-bridge", action="store_true", help="CH343 串口侧自动进出透传（BLE 模式下默认自动启停）")
        p.add_argument("--no-auto-bridge", action="store_true", help="BLE 模式下禁止自动发 bridge_start/bridge_stop")


def open_transport_stream(args) -> ByteStream:
    if args.ble:
        if args.port:
            raise SystemExit("不能同时指定 --port 与 --ble，请二选一。")
        token = resolve_ble_token(args.token)
        auto_br = not getattr(args, "no_auto_bridge", False)
        return BleByteStream(
            device=args.ble_device,
            token=token,
            scan_timeout=args.scan_timeout,
            auto_bridge=auto_br,
            verbose=getattr(args, "verbose", False),
        )
    if not args.port:
        raise SystemExit("请指定 --port <串口> 或 --ble（纯蓝牙无线直连）")
    return open_stream_with_auto_bridge(args.port, args.baud, args.role, getattr(args, "auto_bridge", False))


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="SG-DUCK 无网卡双机串口/蓝牙桥接工具（支持免网卡 SSH/SCP/SFTP 隧道与文件直传）"
    )
    sub = parser.add_subparsers(dest="cmd", required=True)

    # 1) ctl
    p_ctl = sub.add_parser("ctl", help="通过 CH343 串口或 BLE 蓝牙控制 SG-DUCK 进出透传模式")
    add_transport_args(p_ctl, include_auto_bridge=False)
    p_ctl.add_argument("action", choices=["status", "start", "stop"], help="动作")
    p_ctl.add_argument("--mode", choices=["uart", "ble"], default="", help="start 时指定透传模式（默认按通道自动选择）")
    p_ctl.add_argument("--save", action="store_true", help="将波特率保存为板载默认配置（仅 uart 模式）")

    # 2) ping
    p_ping = sub.add_parser("ping", help="测试双机串口/蓝牙链路连通性与 RTT 延迟")
    add_transport_args(p_ping)
    p_ping.add_argument("--mode", choices=["server", "client"], required=True)
    p_ping.add_argument("--count", type=int, default=5)

    # 3) send
    p_send = sub.add_parser("send", help="免 SSH 直接向对端发送文件（带 SHA-256 校验）")
    add_transport_args(p_send)
    p_send.add_argument("--file", required=True, help="本地文件路径")
    p_send.add_argument("-v", "--verbose", action="store_true")

    # 4) recv
    p_recv = sub.add_parser("recv", help="免 SSH 接收对端传来的文件（带 SHA-256 校验）")
    add_transport_args(p_recv)
    p_recv.add_argument("--out-dir", default=".", help="保存目录（默认当前目录）")
    p_recv.add_argument("-v", "--verbose", action="store_true")

    # 5) tunnel
    p_tun = sub.add_parser("tunnel", help="免网卡双向 TCP <-> 串口/BLE <-> TCP 端口隧道（跑 SSH/SCP/SFTP/SOCKS5）")
    add_transport_args(p_tun)
    p_tun.add_argument(
        "--listen",
        action="append",
        default=[],
        help="本地监听并转发到对端，格式 [127.0.0.1:]2222[=target_name]，可重复指定多个",
    )
    p_tun.add_argument(
        "--allow",
        action="append",
        default=[],
        help="允许对端连接本机目标，格式 [target_name=]127.0.0.1:22，可重复指定多个",
    )
    p_tun.add_argument("--socks5-listen", default="", help="同时开启本地 SOCKS5 代理监听，如 127.0.0.1:1080")
    p_tun.add_argument("--allow-socks5", action="store_true", help="允许对端通过本机作为 SOCKS5 出口出网")
    p_tun.add_argument("--allow-private", action="store_true", help="允许 SOCKS5 出口访问回环/内网私有 IP（默认拦截）")
    p_tun.add_argument("--handshake", action="store_true", help="启动时主动发握手复位（通常在后启动一侧加上）")
    p_tun.add_argument("-v", "--verbose", action="store_true")

    # 6) socks5（快捷动态代理命令）
    p_s5 = sub.add_parser("socks5", help="一键 SOCKS5 动态代理（无网目标机借道控制机零网卡出网）")
    add_transport_args(p_s5)
    p_s5.add_argument("--mode", choices=["client", "exit"], required=True, help="client=监听本地1080给无网机用；exit=在有网机做出口")
    p_s5.add_argument("--listen", default="127.0.0.1:1080", help="client 模式本地 SOCKS5 监听地址（默认 127.0.0.1:1080）")
    p_s5.add_argument("--allow-private", action="store_true", help="exit 模式允许访问回环/内网私有 IP（默认拦截）")
    p_s5.add_argument("-v", "--verbose", action="store_true")

    # 7) shell（免 sshd 远程交互 PTY 终端）
    p_sh = sub.add_parser("shell", help="免 sshd 远程交互式 PTY Shell（需端到端 HMAC 鉴权，默认关闭 exec）")
    add_transport_args(p_sh)
    p_sh.add_argument("--mode", choices=["server", "client"], required=True, help="server=运行在目标机；client=运行在控制机")
    p_sh.add_argument("--shell", default="", help="指定 Shell 程序，如 /bin/bash 或 /bin/sh")
    p_sh.add_argument("--auth-secret", default="", help="端到端 HMAC-SHA256 共享密钥（建议用环境变量 SG_BRIDGE_SHELL_SECRET）")
    p_sh.add_argument("--allow-exec", action="store_true", help="server 模式：显式启用远程单条 exec 命令执行（默认关闭）")
    p_sh.add_argument("--allow-unauthenticated", action="store_true", help="server 模式：仅限受控离线调试，跳过端到端鉴权（不推荐）")
    p_sh.add_argument("--audit-log", default="", help="server 模式：结构化安全审计日志路径（0600 权限）")
    p_sh.add_argument("-v", "--verbose", action="store_true")

    # 8) exec（免 sshd 单条命令执行，JSON 输出便于脚本与 AI Agent 调用）
    p_ex = sub.add_parser("exec", help="经串口/BLE 向目标机 shell-server 执行单条命令并取回结果")
    add_transport_args(p_ex)
    p_ex.add_argument("--cmd", dest="exec_cmd", required=True, help="要在目标机执行的 Shell 命令")
    p_ex.add_argument("--timeout", type=float, default=30.0, help="超时秒数（默认 30s）")
    p_ex.add_argument("--auth-secret", default="", help="端到端 HMAC-SHA256 共享密钥（默认读取 SG_BRIDGE_SHELL_SECRET）")
    p_ex.add_argument("--json", action="store_true", help="以 JSON 格式输出 rc/stdout/stderr")
    p_ex.add_argument("-v", "--verbose", action="store_true")

    # 9) selftest
    sub.add_parser("selftest", help="免硬件全链路自检（含丢包注入、BLE 非对称分片、SOCKS5、免 sshd Exec）")
    return parser


def _install_win_close_handler():
    """Windows 下注册 SIGBREAK 与 SetConsoleCtrlHandler，点击窗口 X 关闭时尽量走完清理流程。"""
    cleanup_done = threading.Event()
    if os.name != "nt":
        return cleanup_done, lambda: None

    prev_sigbreak = None
    sigbreak = getattr(signal, "SIGBREAK", None)
    if sigbreak is not None:
        try:
            def _on_sigbreak(_signum, _frame):
                raise KeyboardInterrupt("SIGBREAK")

            prev_sigbreak = signal.signal(sigbreak, _on_sigbreak)
        except Exception:
            prev_sigbreak = None

    ctrl_cb_ref = None
    try:
        kernel32 = ctypes.windll.kernel32
        HANDLER_TYPE = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_uint)

        def _ctrl_handler(ctrl_type: int) -> bool:
            # 仅拦截窗口关闭/注销/关机事件（2/5/6）；Ctrl+C(0) 与 Ctrl+Break(1) 交由 Python 信号机制处理
            if ctrl_type in (2, 5, 6):
                try:
                    _thread.interrupt_main()
                except Exception:
                    pass
                cleanup_done.wait(timeout=3.0)
            return False

        ctrl_cb_ref = HANDLER_TYPE(_ctrl_handler)
        if not kernel32.SetConsoleCtrlHandler(ctrl_cb_ref, True):
            ctrl_cb_ref = None
    except Exception:
        ctrl_cb_ref = None

    def _uninstall() -> None:
        cleanup_done.set()
        if ctrl_cb_ref is not None:
            try:
                ctypes.windll.kernel32.SetConsoleCtrlHandler(ctrl_cb_ref, False)
            except Exception:
                pass
        if sigbreak is not None and prev_sigbreak is not None:
            try:
                signal.signal(sigbreak, prev_sigbreak)
            except Exception:
                pass

    return cleanup_done, _uninstall


def main() -> None:
    args = build_arg_parser().parse_args()

    if args.cmd == "selftest":
        run_selftest()
        return

    _cleanup_done, _uninstall_ctrl = _install_win_close_handler()
    if args.cmd == "ctl":
        if args.ble:
            token = resolve_ble_token(args.token)
            ble_ctl = BleByteStream(
                device=args.ble_device,
                token=token,
                scan_timeout=args.scan_timeout,
                auto_bridge=False,
            )
            try:
                if args.action == "status":
                    res = ble_ctl.console_request({"type": "bridge_status"})
                elif args.action == "start":
                    req_mode = args.mode or "ble"
                    req = {"type": "bridge_start", "mode": req_mode}
                    if req_mode == "uart":
                        req["baud"] = args.baud
                        req["save"] = args.save
                    res = ble_ctl.console_request(req)
                else:
                    res = ble_ctl.console_request({"type": "bridge_stop"})
                print(json.dumps(res, ensure_ascii=False, indent=2))
            finally:
                ble_ctl.close()
                _uninstall_ctrl()
            return

        try:
            if not args.port:
                raise SystemExit("ctl 请指定 --port <串口> 或 --ble")
            if args.action == "status":
                res = sg_console_request(args.port, {"type": "status"})
                print(json.dumps(res, ensure_ascii=False, indent=2))
            elif args.action == "start":
                req_mode = args.mode or "uart"
                res = sg_console_request(args.port, {"type": "bridge_start", "mode": req_mode, "baud": args.baud, "save": args.save})
                print(json.dumps(res, ensure_ascii=False, indent=2))
            elif args.action == "stop":
                sg_send_exit_magic(args.port, args.baud)
                time.sleep(0.15)
                res = sg_console_request(args.port, {"type": "bridge_status"})
                print(json.dumps(res, ensure_ascii=False, indent=2))
        finally:
            _uninstall_ctrl()
        return

    try:
        stream = open_transport_stream(args)
    except BaseException:
        _uninstall_ctrl()
        raise
    ep_desc = f"{stream.port} (BLE MTU={stream.mtu})" if args.ble else f"{args.port} @ {args.baud} bps (role={stream.role})"
    try:
        if args.cmd == "ping":
            link = ReliableSerialLink(stream, lambda _: None)
            link.start()
            try:
                if args.mode == "server":
                    print(f"[ping-server] 监听 {ep_desc}，等待对端 ping（Ctrl+C 退出）...")
                    while not link.disconnected.is_set():
                        link.disconnected.wait(timeout=0.5)
                    print(f"[ping-server] 底层链路已断开: {link.disconnect_error}", file=sys.stderr)
                    sys.exit(2)
                else:
                    print(f"[ping-client] 正在通过 {ep_desc} 探测对端...")
                    for i in range(args.count):
                        rtt = link.ping(timeout=3.0 if args.ble else 2.0)
                        if rtt is not None:
                            print(f"  seq={i + 1}: pong rtt={rtt:.2f} ms")
                        else:
                            print(f"  seq={i + 1}: timeout")
                        time.sleep(0.3)
            finally:
                link.stop()

        elif args.cmd == "send":
            run_file_send(stream, args.file, verbose=args.verbose)

        elif args.cmd == "recv":
            run_file_recv(stream, args.out_dir, verbose=args.verbose)

        elif args.cmd == "tunnel":
            listens = [parse_listen_spec(x) for x in args.listen]
            allows = dict(parse_allow_spec(x) for x in args.allow)
            s5_listen = None
            if args.socks5_listen:
                h, p, _ = parse_listen_spec(args.socks5_listen)
                s5_listen = (h, p)
            if not listens and not allows and not s5_listen and not args.allow_socks5:
                raise SystemExit("请至少指定 --listen / --allow / --socks5-listen / --allow-socks5 之一")
            tun = MuxTunnel(
                stream,
                listens=listens,
                allows=allows,
                verbose=args.verbose,
                socks5_listen=s5_listen,
                allow_socks5=args.allow_socks5,
                allow_private=args.allow_private,
            )
            tun.start(do_handshake=args.handshake or bool(listens) or bool(s5_listen))
            try:
                if allows:
                    for k, v in allows.items():
                        print(f"[tunnel] 放行目标 '{k}' -> {v[0]}:{v[1]}")
                if args.allow_socks5:
                    print(f"[socks5-exit] 已开启本机动态出网出口 (allow_private={args.allow_private})")
                print(f"[tunnel] 链路已就绪：{ep_desc}，按 Ctrl+C 退出。")
                while not tun.link.disconnected.is_set():
                    tun.link.disconnected.wait(timeout=0.5)
                print(f"[tunnel] 底层链路已断开: {tun.link.disconnect_error}", file=sys.stderr)
                sys.exit(2)
            finally:
                tun.stop()

        elif args.cmd == "socks5":
            if args.mode == "exit":
                tun = MuxTunnel(
                    stream,
                    listens=[],
                    allows={},
                    verbose=args.verbose,
                    allow_socks5=True,
                    allow_private=args.allow_private,
                )
                tun.start(do_handshake=False)
                print(f"[socks5-exit] 出网出口已就绪：{ep_desc} (allow_private={args.allow_private})，按 Ctrl+C 退出。")
            else:
                h, p, _ = parse_listen_spec(args.listen)
                tun = MuxTunnel(stream, listens=[], allows={}, verbose=args.verbose, socks5_listen=(h, p))
                tun.start(do_handshake=True)
                print(f"[socks5] 用法示例：ALL_PROXY=socks5h://{h}:{p} curl https://ipinfo.io （按 Ctrl+C 退出）")
            try:
                while not tun.link.disconnected.is_set():
                    tun.link.disconnected.wait(timeout=0.5)
                print(f"[socks5] 底层链路已断开: {tun.link.disconnect_error}", file=sys.stderr)
                sys.exit(2)
            finally:
                tun.stop()

        elif args.cmd == "shell":
            shell_secret = args.auth_secret or os.environ.get("SG_BRIDGE_SHELL_SECRET", "")
            if args.mode == "server":
                run_shell_server(
                    stream,
                    shell_cmd=args.shell,
                    verbose=args.verbose,
                    auth_secret=shell_secret,
                    allow_exec=args.allow_exec,
                    allow_unauthenticated=args.allow_unauthenticated,
                    audit_log=args.audit_log,
                )
            else:
                run_shell_client(stream, req_shell=args.shell, verbose=args.verbose, auth_secret=shell_secret)

        elif args.cmd == "exec":
            shell_secret = args.auth_secret or os.environ.get("SG_BRIDGE_SHELL_SECRET", "")
            res = run_remote_exec(
                stream,
                args.exec_cmd,
                timeout_s=args.timeout,
                verbose=args.verbose,
                auth_secret=shell_secret,
            )
            if args.json:
                print(json.dumps(res, ensure_ascii=False, indent=2))
            else:
                if res.get("stdout"):
                    sys.stdout.write(res["stdout"])
                if res.get("stderr"):
                    sys.stderr.write(res["stderr"])
                sys.exit(int(res.get("rc", 0)))
    except KeyboardInterrupt:
        print("\n[exit] 收到中断信号，正在清理...")
    finally:
        stream.close()
        if not args.ble:
            maybe_exit_auto_bridge(args.port, args.baud, args.role, getattr(args, "auto_bridge", False))
        _uninstall_ctrl()


if __name__ == "__main__":
    main()
