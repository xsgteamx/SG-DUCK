#!/usr/bin/env python3
"""
SG-DUCK 无网卡双机串口桥接工具 (控制机 Windows/Linux <-> 目标机 Linux/macOS)

特性：
  1. 零新增网卡：纯用户态串口通信 + 127.0.0.1 本地回环端口转发（ip addr / ipconfig 零新网卡）。
  2. 抗丢包可靠链路：COBS 帧定界 + CRC32 校验 + 滑动窗口 ACK/重传，彻底解决板载 CH343 无 RTS/CTS 流控问题。
  3. 自动防呆 DTR/RTS：
     - CH343 侧 (控制机 / COMx)：自动置 dtr=False, rts=False（防 ESP32-S3 自动下载电路触发复位）。
     - USB OTG CDC 侧 (目标机 / /dev/ttyACM0)：自动置 dtr=True（确保 TinyUSB tud_cdc_n_connected 就绪）。
  4. 一键自动进出 SG-DUCK 透传模式（--auto-bridge），退出时发退出魔数自动恢复 115200 HID 控制台。
  5. 四大开箱功能：
     - ctl     : 控制台模式查询 / 启停双串口透传
     - ping    : 链路连通性 + RTT 延迟测试
     - send/recv: 免 SSH 直接双向文件传输（进度 + 速率 + SHA-256 校验）
     - tunnel  : 双向多连接并发 TCP <-> 串口 <-> TCP 隧道（直接跑 SSH / SCP / SFTP / VS Code Remote / 任意本地端口）
     - selftest: 免硬件内存模拟（含随机丢包/字节损坏注入）全链路自检

依赖：
  Python 3.8+ 与 pyserial（安装：pip install pyserial 或 Linux sudo apt install python3-serial）
"""

import argparse
import hashlib
import json
import os
import queue
import random
import select
import socket
import struct
import sys
import threading
import time
import zlib
from typing import Dict, List, Optional, Tuple

try:
    import serial
except ImportError:
    serial = None


# ===================== 常量定义 =====================
CONSOLE_BAUD = 115200
DEFAULT_BRIDGE_BAUD = 921600
EXIT_MAGIC = b"SG_EXIT_BRIDGE_NOW!\n"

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

# 链路调优参数：窗口在途 <= 4 * 768 = 3 KB，远小于 ESP32-S3 8KB UART RX / 4KB USB RX 缓冲，避免无流控溢出
MAX_FRAME_PAYLOAD = 768
WINDOW_SIZE = 4
RETRANSMIT_TIMEOUT_SEC = 0.25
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


# ===================== 底层字节流抽象（真实串口 / 内存测试） =====================
class ByteStream:
    def read(self, size: int) -> bytes:
        raise NotImplementedError

    def write(self, data: bytes) -> int:
        raise NotImplementedError

    def flush(self) -> None:
        pass

    def close(self) -> None:
        pass


class SerialByteStream(ByteStream):
    def __init__(self, port: str, baud: int, role: str = "auto", timeout: float = 0.02):
        if serial is None:
            raise RuntimeError("缺少 pyserial 依赖，请先安装：pip install pyserial（Linux 可用 sudo apt install python3-serial）")
        resolved_role = self.resolve_role(port, role)
        self.role = resolved_role
        self.port = port
        self.baud = baud
        self._ser = serial.Serial()
        self._ser.port = port
        self._ser.baudrate = baud
        self._ser.timeout = timeout
        self._ser.write_timeout = 1.0
        # 关键防呆：CH343 侧必须 DTR=False/RTS=False 防复位；原生 USB CDC 侧必须 DTR=True 触发 TinyUSB 连接态
        if resolved_role == "cdc":
            self._ser.dtr = True
            self._ser.rts = False
        else:
            self._ser.dtr = False
            self._ser.rts = False
        self._ser.open()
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
    if serial is None:
        raise RuntimeError("缺少 pyserial 依赖，请先安装：pip install pyserial")
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = CONSOLE_BAUD
    ser.timeout = 0.05
    ser.write_timeout = 1.0
    ser.dtr = False
    ser.rts = False
    ser.open()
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
    if serial is None:
        raise RuntimeError("缺少 pyserial 依赖")
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.05
    ser.dtr = False
    ser.rts = False
    ser.open()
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
    def __init__(self, stream: ByteStream, on_message, verbose: bool = False):
        self.stream = stream
        self.on_message = on_message
        self.verbose = verbose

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

        self.stats = {
            "tx_frames": 0,
            "rx_frames": 0,
            "retransmits": 0,
            "crc_errors": 0,
            "tx_bytes": 0,
            "rx_bytes": 0,
        }

        self._rx_thread = threading.Thread(target=self._rx_loop, daemon=True)
        self._retx_thread = threading.Thread(target=self._retx_loop, daemon=True)

    def start(self) -> None:
        self._rx_thread.start()
        self._retx_thread.start()

    def stop(self) -> None:
        self._stop.set()
        with self._window_cond:
            self._window_cond.notify_all()
        self._rx_thread.join(timeout=1.0)
        self._retx_thread.join(timeout=1.0)

    def _pack_frame(self, ftype: int, flags: int, seq: int, ack: int, sid: int, body: bytes) -> bytes:
        hdr = struct.pack(LINK_HEADER_FMT, ftype, flags, seq & 0xFFFF, ack & 0xFFFF, sid & 0xFFFF)
        raw = hdr + body
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        encoded = cobs_encode(raw + struct.pack(CRC_FMT, crc))
        return encoded + b"\x00"

    def _raw_write(self, wire: bytes) -> None:
        with self._write_lock:
            self.stream.write(wire)
            self.stats["tx_bytes"] += len(wire)

    def _send_ack(self, seq_next: int, sid: int) -> None:
        wire = self._pack_frame(FT_ACK, 0, 0, seq_next, sid, b"")
        self._raw_write(wire)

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
        with self._send_msg_lock:
            offset = 0
            total = len(payload)
            while True:
                chunk = payload[offset : offset + MAX_FRAME_PAYLOAD]
                offset += len(chunk)
                more = 1 if offset < total else 0
                self._send_one_data_frame(chunk, more, timeout)
                if not more:
                    break

    def _send_one_data_frame(self, chunk: bytes, flags: int, timeout: float) -> None:
        deadline = time.monotonic() + timeout
        with self._window_cond:
            while len(self._tx_window) >= WINDOW_SIZE and not self._stop.is_set():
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
        self._raw_write(wire)

    def _retx_loop(self) -> None:
        while not self._stop.is_set():
            time.sleep(0.05)
            now = time.monotonic()
            to_resend: List[bytes] = []
            with self._lock:
                for seq, (wire, sent_at) in list(self._tx_window.items()):
                    if now - sent_at >= RETRANSMIT_TIMEOUT_SEC:
                        to_resend.append(wire)
                        self._tx_window[seq] = (wire, now)
                        self.stats["retransmits"] += 1
            for wire in to_resend:
                try:
                    self._raw_write(wire)
                except Exception:
                    pass

    def _rx_loop(self) -> None:
        reasm = bytearray()
        while not self._stop.is_set():
            try:
                data = self.stream.read(1024)
            except Exception as e:
                if not self._stop.is_set() and self.verbose:
                    print(f"[link] 串口读取异常: {e}", file=sys.stderr)
                time.sleep(0.05)
                continue
            if not data:
                continue
            self.stats["rx_bytes"] += len(data)
            self._rx_buf.extend(data)
            while True:
                sep = self._rx_buf.find(b"\x00")
                if sep < 0:
                    if len(self._rx_buf) > 8192:
                        self._rx_buf.clear()
                    break
                raw_frame = bytes(self._rx_buf[:sep])
                del self._rx_buf[: sep + 1]
                if not raw_frame:
                    continue
                self._handle_wire_frame(raw_frame, reasm)

    @staticmethod
    def _seq_in_ack_range(seq: int, base: int, ack: int) -> bool:
        dist_ack = (ack - base) & 0xFFFF
        dist_seq = (seq - base) & 0xFFFF
        return dist_seq < dist_ack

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

    def _handle_wire_frame(self, encoded: bytes, reasm: bytearray) -> None:
        decoded = cobs_decode(encoded)
        if not decoded or len(decoded) < LINK_HEADER_SIZE + CRC_SIZE:
            self.stats["crc_errors"] += 1
            return
        body_and_hdr = decoded[:-CRC_SIZE]
        (recv_crc,) = struct.unpack(CRC_FMT, decoded[-CRC_SIZE:])
        calc_crc = zlib.crc32(body_and_hdr) & 0xFFFFFFFF
        if recv_crc != calc_crc:
            self.stats["crc_errors"] += 1
            return

        ftype, flags, seq, ack, sid = struct.unpack(LINK_HEADER_FMT, body_and_hdr[:LINK_HEADER_SIZE])
        payload = body_and_hdr[LINK_HEADER_SIZE:]
        self.stats["rx_frames"] += 1

        if ftype == FT_RESET:
            with self._window_cond:
                self.peer_session_id = sid
                self.rx_expected_seq = 0
                self.tx_next_seq = 0
                self.tx_unacked_seq = 0
                self._tx_window.clear()
                self._window_cond.notify_all()
                my_sid = self.session_id
            reasm.clear()
            self._raw_write(self._pack_frame(FT_RESET_ACK, 0, 0, 0, my_sid, b""))
            return

        if ftype == FT_RESET_ACK:
            with self._lock:
                self.peer_session_id = sid
            self._reset_event.set()
            return

        if ftype == FT_PING:
            with self._lock:
                my_sid = self.session_id
            self._raw_write(self._pack_frame(FT_PONG, 0, seq, 0, my_sid, payload))
            return

        if ftype == FT_PONG:
            with self._lock:
                item = self._pong_events.get(seq)
                if item:
                    ev, _ = item
                    self._pong_events[seq] = (ev, time.monotonic())
                    ev.set()
            return

        if ftype == FT_ACK:
            self._process_ack(ack)
            return

        if ftype == FT_DATA:
            self._process_ack(ack)
            deliver = None
            with self._lock:
                if self.peer_session_id == 0:
                    self.peer_session_id = sid
                elif sid != self.peer_session_id:
                    # 对端重启后换了 session_id，自动重同步
                    self.peer_session_id = sid
                    self.rx_expected_seq = 0
                    reasm.clear()

                expected = self.rx_expected_seq
                if seq == expected:
                    self.rx_expected_seq = (expected + 1) & 0xFFFF
                    reasm.extend(payload)
                    if (flags & 1) == 0:
                        deliver = bytes(reasm)
                        reasm.clear()
                ack_to_send = self.rx_expected_seq
                my_sid = self.session_id

            self._send_ack(ack_to_send, my_sid)
            if deliver is not None:
                try:
                    self.on_message(deliver)
                except Exception as e:
                    if self.verbose:
                        print(f"[link] 上层消息回调异常: {e}", file=sys.stderr)


# ===================== 多路复用 TCP 隧道（支持并发 SSH / SCP / 双向多端口） =====================
class MuxTunnel:
    def __init__(
        self,
        stream: ByteStream,
        listens: List[Tuple[str, int, str]],
        allows: Dict[str, Tuple[str, int]],
        verbose: bool = False,
    ):
        self.listens = listens  # [(bind_host, bind_port, target_name)]
        self.allows = allows    # {target_name: (dst_host, dst_port)}
        self.verbose = verbose

        self.link = ReliableSerialLink(stream, self._on_mux_msg, verbose=verbose)
        self._streams: Dict[int, socket.socket] = {}
        self._stream_txq: Dict[int, queue.Queue] = {}  # None=CLOSE, b""=EOF, bytes=DATA
        self._stream_eof: Dict[int, List[bool]] = {}   # [local_eof, remote_eof]
        self._open_waiters: Dict[int, Tuple[threading.Event, List[str]]] = {}
        self._lock = threading.Lock()
        self._next_sid = random.randint(1, 30000)
        self._stop = threading.Event()
        self._server_socks: List[socket.socket] = []

    def start(self, do_handshake: bool = False) -> None:
        self.link.start()
        if do_handshake:
            ok = self.link.handshake(timeout=6.0)
            print(f"[tunnel] 链路握手{'成功' if ok else '超时（将继续等待对端上线）'}")
        for bind_host, bind_port, target_name in self.listens:
            t = threading.Thread(
                target=self._accept_loop,
                args=(bind_host, bind_port, target_name),
                daemon=True,
            )
            t.start()

    def stop(self) -> None:
        self._stop.set()
        for s in self._server_socks:
            try:
                s.close()
            except Exception:
                pass
        with self._lock:
            for q in list(self._stream_txq.values()):
                q.put(None)
            self._stream_txq.clear()
            for sock in list(self._streams.values()):
                try:
                    sock.close()
                except Exception:
                    pass
            self._streams.clear()
        self.link.stop()

    def _send_mux(self, mtype: int, stream_id: int, data: bytes = b"") -> None:
        self.link.send_reliable(struct.pack(">BH", mtype, stream_id & 0xFFFF) + data)

    def _alloc_stream_id(self) -> int:
        with self._lock:
            while True:
                sid = self._next_sid
                self._next_sid = (self._next_sid % 60000) + 1
                if sid not in self._streams and sid not in self._open_waiters:
                    return sid

    def _accept_loop(self, bind_host: str, bind_port: int, target_name: str) -> None:
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((bind_host, bind_port))
        srv.listen(16)
        srv.settimeout(0.5)
        self._server_socks.append(srv)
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

    def _handle_local_client(self, conn: socket.socket, addr, target_name: str) -> None:
        sid = self._alloc_stream_id()
        ev = threading.Event()
        result_box: List[str] = []
        with self._lock:
            self._open_waiters[sid] = (ev, result_box)
        try:
            self._send_mux(MSG_OPEN, sid, target_name.encode("utf-8"))
        except Exception as e:
            print(f"[tunnel] 打开流 #{sid} 失败: {e}")
            with self._lock:
                self._open_waiters.pop(sid, None)
            conn.close()
            return

        if not ev.wait(timeout=8.0) or not result_box or result_box[0] != "OK":
            reason = result_box[0] if result_box else "timeout"
            print(f"[tunnel] 连接对端 '{target_name}' 失败 (#{sid}): {reason}")
            with self._lock:
                self._open_waiters.pop(sid, None)
            conn.close()
            return

        self._register_stream(sid, conn)
        with self._lock:
            self._open_waiters.pop(sid, None)

        print(f"[tunnel] 建立隧道 #{sid}: {addr[0]}:{addr[1]} -> '{target_name}'")
        self._pump_socket_to_serial(sid, conn)

    def _register_stream(self, sid: int, conn: socket.socket) -> None:
        q: queue.Queue = queue.Queue()
        with self._lock:
            self._streams[sid] = conn
            self._stream_txq[sid] = q
            self._stream_eof[sid] = [False, False]
        threading.Thread(target=self._pump_serial_to_socket, args=(sid, conn, q), daemon=True).start()

    def _pump_serial_to_socket(self, sid: int, conn: socket.socket, q: queue.Queue) -> None:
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

    def _pump_socket_to_serial(self, sid: int, conn: socket.socket) -> None:
        conn.settimeout(0.5)
        errored = False
        try:
            while not self._stop.is_set():
                try:
                    data = conn.recv(2048)
                except socket.timeout:
                    continue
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

    def _handle_remote_open(self, sid: int, target_name: str) -> None:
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

        self._register_stream(sid, sock)
        print(f"[tunnel] 接入远端流 #{sid} -> {dst[0]}:{dst[1]} ('{target_name}')")
        self._send_mux(MSG_OPEN_OK, sid)
        self._pump_socket_to_serial(sid, sock)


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
        time.sleep(0.3)  # 等待 ACK 发完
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
            print("[warn] --auto-bridge 仅需在 CH343 控制机侧使用，当前为 CDC 侧已自动跳过。")
        else:
            print(f"[auto-bridge] 正在向 {port} (115200) 发送 bridge_start ({baud} bps)...")
            try:
                res = sg_console_request(port, {"type": "bridge_start", "baud": baud})
                print(f"[auto-bridge] 开发板响应: {res.get('msg', 'ok')} (usbCdcConnected={res.get('usbCdcConnected')})")
                time.sleep(0.15)
            except TimeoutError:
                print(f"[auto-bridge] 115200 未收到控制台回复，假设开发板已处于 {baud} 透传模式，继续直连...")
    return SerialByteStream(port, baud, role=resolved_role)


def maybe_exit_auto_bridge(port: str, baud: int, role: str, auto_bridge: bool) -> None:
    if auto_bridge and SerialByteStream.resolve_role(port, role) == "ch343":
        try:
            print(f"\n[auto-bridge] 正在发送退出魔数，恢复 {port} 至 115200 控制台模式...")
            sg_send_exit_magic(port, baud)
            print("[auto-bridge] 已恢复控制台模式。")
        except Exception as e:
            print(f"[auto-bridge] 自动退出失败（可短按板载 BOOT 键退出）：{e}")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="SG-DUCK 无网卡双机串口桥接工具（支持免网卡 SSH/SCP/SFTP 隧道与文件直传）"
    )
    sub = parser.add_subparsers(dest="cmd", required=True)

    # 1) ctl
    p_ctl = sub.add_parser("ctl", help="通过 CH343 串口控制 SG-DUCK 进出双串口透传模式")
    p_ctl.add_argument("--port", required=True, help="CH343 串口，如 COM3")
    p_ctl.add_argument("action", choices=["status", "start", "stop"], help="动作")
    p_ctl.add_argument("--baud", type=int, default=DEFAULT_BRIDGE_BAUD, help="透传波特率（默认 921600）")
    p_ctl.add_argument("--save", action="store_true", help="将波特率保存为板载默认配置")

    # 2) ping
    p_ping = sub.add_parser("ping", help="测试双机串口链路连通性与 RTT 延迟")
    p_ping.add_argument("--port", required=True, help="串口，如 COM3 或 /dev/ttyACM0")
    p_ping.add_argument("--baud", type=int, default=DEFAULT_BRIDGE_BAUD)
    p_ping.add_argument("--role", choices=["auto", "ch343", "cdc"], default="auto")
    p_ping.add_argument("--mode", choices=["server", "client"], required=True)
    p_ping.add_argument("--count", type=int, default=5)
    p_ping.add_argument("--auto-bridge", action="store_true", help="CH343 侧自动进出透传模式")

    # 3) send
    p_send = sub.add_parser("send", help="免 SSH 直接向对端发送文件（带 SHA-256 校验）")
    p_send.add_argument("--port", required=True)
    p_send.add_argument("--baud", type=int, default=DEFAULT_BRIDGE_BAUD)
    p_send.add_argument("--role", choices=["auto", "ch343", "cdc"], default="auto")
    p_send.add_argument("--file", required=True, help="本地文件路径")
    p_send.add_argument("--auto-bridge", action="store_true")
    p_send.add_argument("-v", "--verbose", action="store_true")

    # 4) recv
    p_recv = sub.add_parser("recv", help="免 SSH 接收对端传来的文件（带 SHA-256 校验）")
    p_recv.add_argument("--port", required=True)
    p_recv.add_argument("--baud", type=int, default=DEFAULT_BRIDGE_BAUD)
    p_recv.add_argument("--role", choices=["auto", "ch343", "cdc"], default="auto")
    p_recv.add_argument("--out-dir", default=".", help="保存目录（默认当前目录）")
    p_recv.add_argument("--auto-bridge", action="store_true")
    p_recv.add_argument("-v", "--verbose", action="store_true")

    # 5) tunnel
    p_tun = sub.add_parser("tunnel", help="免网卡双向 TCP <-> 串口 <-> TCP 端口隧道（跑 SSH/SCP/SFTP/任意本地服务）")
    p_tun.add_argument("--port", required=True, help="串口，如 COM3 或 /dev/ttyACM0")
    p_tun.add_argument("--baud", type=int, default=DEFAULT_BRIDGE_BAUD)
    p_tun.add_argument("--role", choices=["auto", "ch343", "cdc"], default="auto")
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
    p_tun.add_argument("--handshake", action="store_true", help="启动时主动发握手复位（通常在后启动一侧加上）")
    p_tun.add_argument("--auto-bridge", action="store_true", help="CH343 侧自动开启并在退出时关闭透传")
    p_tun.add_argument("-v", "--verbose", action="store_true")

    # 6) selftest
    sub.add_parser("selftest", help="免硬件全链路自检（含丢包注入测试）")

    args = parser.parse_args()

    if args.cmd == "selftest":
        run_selftest()
        return

    if args.cmd == "ctl":
        if args.action == "status":
            res = sg_console_request(args.port, {"type": "status"})
            print(json.dumps(res, ensure_ascii=False, indent=2))
        elif args.action == "start":
            res = sg_console_request(args.port, {"type": "bridge_start", "baud": args.baud, "save": args.save})
            print(json.dumps(res, ensure_ascii=False, indent=2))
        elif args.action == "stop":
            sg_send_exit_magic(args.port, args.baud)
            time.sleep(0.15)
            res = sg_console_request(args.port, {"type": "bridge_status"})
            print(json.dumps(res, ensure_ascii=False, indent=2))
        return

    stream = open_stream_with_auto_bridge(args.port, args.baud, args.role, getattr(args, "auto_bridge", False))
    try:
        if args.cmd == "ping":
            link = ReliableSerialLink(stream, lambda _: None)
            link.start()
            try:
                if args.mode == "server":
                    print(f"[ping-server] 监听 {args.port} ({args.baud} bps, role={stream.role})，等待对端 ping（Ctrl+C 退出）...")
                    while True:
                        time.sleep(0.5)
                else:
                    print(f"[ping-client] 正在通过 {args.port} ({args.baud} bps, role={stream.role}) 探测对端...")
                    for i in range(args.count):
                        rtt = link.ping(timeout=2.0)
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
            if not listens and not allows:
                raise SystemExit("请至少指定一个 --listen 或 --allow 参数（用 --help 查看示例）")
            tun = MuxTunnel(stream, listens=listens, allows=allows, verbose=args.verbose)
            tun.start(do_handshake=args.handshake or bool(listens))
            if allows:
                for k, v in allows.items():
                    print(f"[tunnel] 放行目标 '{k}' -> {v[0]}:{v[1]}")
            print(f"[tunnel] 串口已就绪：{args.port} @ {args.baud} bps (role={stream.role})，按 Ctrl+C 退出。")
            while True:
                time.sleep(1.0)
    except KeyboardInterrupt:
        print("\n[exit] 收到中断信号，正在清理...")
    finally:
        stream.close()
        maybe_exit_auto_bridge(args.port, args.baud, args.role, getattr(args, "auto_bridge", False))


if __name__ == "__main__":
    main()
