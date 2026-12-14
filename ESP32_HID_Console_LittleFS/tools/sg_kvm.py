#!/usr/bin/env python3
"""
SG-DUCK 硬件级“软件 KVM” + 一键跨机剪贴板直贴工具 (Windows 控制机 -> SG-DUCK -> 任意目标机)

特性：
  1. 目标机零装软件：即便目标机在 BIOS、锁屏、Linux 终端或全隔离内网，也能被真实物理 USB/BLE 键鼠丝滑操控。
  2. 零额外 pip 依赖（WS/HTTP 模式）：内置纯 Python RFC 6455 WebSocket 客户端 + Windows ctypes 全局键鼠钩子。
  3. 三模控板通道：
     - --ws ws://sgduck.local:81/ws --token <密码>  （推荐，低延迟局域网/热点）
     - --port COM3                                  （CH343 有线直连，完全不依赖网络）
     - --http http://sgduck.local --token <密码>    （HTTP 兼容模式）
  4. 热键控制：
     - 默认按 ScrollLock 切换「本地控制 / 接管目标机」（可自定义 --toggle-key）
     - 默认按 Ctrl+Alt+V 一键把本机剪贴板文本经 SG-DUCK 物理键盘高速敲进目标机（融合 ClipTyper 体验）
"""

import argparse
import base64
import ctypes
import ctypes.wintypes as wt
import json
import os
import queue
import socket
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request

try:
    import serial
except ImportError:
    serial = None


# ===================== 轻量零依赖客户端传输层（WS / Serial / HTTP） =====================
class SgKvmTransport:
    def send_nowait(self, payload: dict) -> None:
        raise NotImplementedError

    def set_disconnect_callback(self, cb) -> None:
        pass

    def close(self) -> None:
        pass


class WsKvmTransport(SgKvmTransport):
    """纯 Python 零依赖 RFC 6455 WebSocket 客户端，专供低延迟 KVM 键鼠流。"""

    def __init__(self, ws_url: str, token: str):
        parsed = urllib.parse.urlparse(ws_url)
        host = parsed.hostname or "sgduck.local"
        port = parsed.port or 81
        path = parsed.path or "/ws"
        if parsed.query:
            path = f"{path}?{parsed.query}"
        self.sock = socket.create_connection((host, port), timeout=5.0)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        ws_key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {ws_key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        resp = b""
        while b"\r\n\r\n" not in resp:
            chunk = self.sock.recv(1024)
            if not chunk:
                raise RuntimeError("WebSocket 握手失败（连接关闭）")
            resp += chunk
        if b" 101 " not in resp.split(b"\r\n", 1)[0]:
            raise RuntimeError(f"WebSocket 握手被拒绝: {resp[:120]!r}")
        _, leftover = resp.split(b"\r\n\r\n", 1)
        self.token = token
        self._lock = threading.Lock()
        self._closed = threading.Event()
        self._on_disconnect = None
        self.sock.settimeout(0.5)
        self._rx_buf = bytearray(leftover)
        self._rx_thread = threading.Thread(target=self._rx_loop, daemon=True)
        self._rx_thread.start()
        # 避免把 token 暴露在 URL query string 中，改为首条 JSON 帧鉴权
        if self.token:
            self.send_nowait({"type": "status", "silent": True})

    def set_disconnect_callback(self, cb) -> None:
        self._on_disconnect = cb

    def _send_frame(self, opcode: int, raw: bytes) -> None:
        mask = os.urandom(4)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(raw))
        n = len(raw)
        first = 0x80 | (opcode & 0x0F)
        if n < 126:
            hdr = struct.pack("!BB", first, 0x80 | n)
        elif n <= 65535:
            hdr = struct.pack("!BBH", first, 0x80 | 126, n)
        else:
            hdr = struct.pack("!BBQ", first, 0x80 | 127, n)
        with self._lock:
            self.sock.sendall(hdr + mask + masked)

    def _recv_exact(self, n: int) -> bytes:
        while len(self._rx_buf) < n:
            if self._closed.is_set():
                raise EOFError("ws_closed")
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                raise EOFError("ws_eof")
            self._rx_buf.extend(chunk)
        out = bytes(self._rx_buf[:n])
        del self._rx_buf[:n]
        return out

    def _rx_loop(self) -> None:
        try:
            while not self._closed.is_set():
                h2 = self._recv_exact(2)
                opcode = h2[0] & 0x0F
                masked = (h2[1] & 0x80) != 0
                plen = h2[1] & 0x7F
                if plen == 126:
                    (plen,) = struct.unpack("!H", self._recv_exact(2))
                elif plen == 127:
                    (plen,) = struct.unpack("!Q", self._recv_exact(8))
                mask_key = self._recv_exact(4) if masked else b""
                payload = self._recv_exact(plen) if plen > 0 else b""
                if masked and payload:
                    payload = bytes(b ^ mask_key[i & 3] for i, b in enumerate(payload))
                if opcode == 0x08:  # Close
                    break
                if opcode == 0x09:  # Ping -> Pong
                    try:
                        self._send_frame(0x0A, payload[:125])
                    except Exception:
                        break
        except Exception:
            pass
        finally:
            if not self._closed.is_set() and self._on_disconnect:
                try:
                    self._on_disconnect()
                except Exception:
                    pass

    def send_nowait(self, payload: dict) -> None:
        msg = dict(payload)
        msg.setdefault("silent", True)
        if self.token:
            msg.setdefault("token", self.token)
        raw = json.dumps(msg, separators=(",", ":")).encode("utf-8")
        self._send_frame(0x01, raw)

    def close(self) -> None:
        self._closed.set()
        try:
            self.sock.close()
        except Exception:
            pass


class SerialKvmTransport(SgKvmTransport):
    def __init__(self, port: str, baud: int = 115200):
        if serial is None:
            raise RuntimeError("串口模式缺少 pyserial，请先运行：pip install pyserial")
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baud
        self.ser.timeout = 0.05
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        time.sleep(0.15)
        self.ser.reset_input_buffer()
        self._lock = threading.Lock()

    def send_nowait(self, payload: dict) -> None:
        msg = dict(payload)
        msg.setdefault("silent", True)
        raw = json.dumps(msg, separators=(",", ":")).encode("utf-8")
        pkt = f"\nESPMSG:{len(raw)}\n".encode("ascii") + raw
        with self._lock:
            self.ser.write(pkt)
            self.ser.flush()

    def close(self) -> None:
        try:
            self.ser.close()
        except Exception:
            pass


class HttpKvmTransport(SgKvmTransport):
    def __init__(self, base_url: str, token: str):
        self.url = base_url.rstrip("/") + "/api/message"
        self.token = token

    def send_nowait(self, payload: dict) -> None:
        msg = dict(payload)
        if self.token:
            msg["token"] = self.token
        data = json.dumps(msg, separators=(",", ":")).encode("utf-8")
        req = urllib.request.Request(
            self.url,
            data=data,
            headers={"Content-Type": "application/json", "X-Auth-Token": self.token},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=3.0):
            pass


# ===================== Windows 剪贴板读取 + VK 键码映射 =====================
VK_TO_SG_KEY = {
    0x08: "BACKSPACE",
    0x09: "TAB",
    0x0D: "ENTER",
    0x13: "PAUSE",
    0x14: "CAPSLOCK",
    0x1B: "ESC",
    0x20: "SPACE",
    0x21: "PAGEUP",
    0x22: "PAGEDOWN",
    0x23: "END",
    0x24: "HOME",
    0x25: "LEFT",
    0x26: "UP",
    0x27: "RIGHT",
    0x28: "DOWN",
    0x2C: "PRINTSCREEN",
    0x2D: "INSERT",
    0x2E: "DELETE",
    0x5B: "LGUI",
    0x5C: "RGUI",
    0x5D: "MENU",
    0x90: "NUMLOCK",
    0x91: "SCROLLLOCK",
    0xA0: "LSHIFT",
    0xA1: "RSHIFT",
    0xA2: "LCTRL",
    0xA3: "RCTRL",
    0xA4: "LALT",
    0xA5: "RALT",
    0xBA: ";",
    0xBB: "=",
    0xBC: ",",
    0xBD: "-",
    0xBE: ".",
    0xBF: "/",
    0xC0: "`",
    0xDB: "[",
    0xDC: "\\",
    0xDD: "]",
    0xDE: "'",
}
for _i in range(1, 13):
    VK_TO_SG_KEY[0x6F + _i] = f"F{_i}"
for _c in range(ord("0"), ord("9") + 1):
    VK_TO_SG_KEY[_c] = chr(_c)
for _c in range(ord("A"), ord("Z") + 1):
    VK_TO_SG_KEY[_c] = chr(_c).lower()


TOGGLE_KEY_MAP = {
    "SCROLLLOCK": 0x91,
    "SCROLL": 0x91,
    "PAUSE": 0x13,
    "BREAK": 0x13,
    "F12": 0x7B,
    "F11": 0x7A,
    "F10": 0x79,
    "F9": 0x78,
    "RCTRL": 0xA3,
    "RALT": 0xA5,
    "INSERT": 0x2D,
    "CAPSLOCK": 0x14,
}


def resolve_toggle_vk(spec: str) -> int:
    key = (spec or "SCROLLLOCK").strip().upper()
    if key in TOGGLE_KEY_MAP:
        return TOGGLE_KEY_MAP[key]
    if key.startswith("0X"):
        vk = int(key, 16)
        if 1 <= vk <= 0xFE:
            return vk
    raise ValueError(f"不支持的 --toggle-key: {spec!r}（支持 {', '.join(TOGGLE_KEY_MAP)} 或 0x01~0xFE）")


def sanitize_ascii_type_text(text: str):
    """过滤非 ASCII 字符，防止 UTF-8 高字节 (>=0x80) 在固件 HID 键盘中被误触发为 Ctrl/Esc/F键。"""
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    kept = []
    dropped = 0
    for ch in normalized:
        code = ord(ch)
        if ch in ("\n", "\t") or (0x20 <= code <= 0x7E):
            kept.append(ch)
        else:
            dropped += 1
    return "".join(kept), dropped


def read_windows_clipboard_text() -> str:
    if os.name != "nt":
        return ""
    user32 = ctypes.windll.user32
    kernel32 = ctypes.windll.kernel32
    user32.OpenClipboard.argtypes = [wt.HWND]
    user32.OpenClipboard.restype = wt.BOOL
    user32.GetClipboardData.argtypes = [wt.UINT]
    user32.GetClipboardData.restype = wt.HANDLE
    user32.CloseClipboard.argtypes = []
    user32.CloseClipboard.restype = wt.BOOL
    kernel32.GlobalLock.argtypes = [wt.HGLOBAL]
    kernel32.GlobalLock.restype = ctypes.c_void_p
    kernel32.GlobalUnlock.argtypes = [wt.HGLOBAL]
    kernel32.GlobalUnlock.restype = wt.BOOL

    CF_UNICODETEXT = 13
    if not user32.OpenClipboard(None):
        return ""
    try:
        h = user32.GetClipboardData(CF_UNICODETEXT)
        if not h:
            return ""
        ptr = kernel32.GlobalLock(h)
        if not ptr:
            return ""
        try:
            return ctypes.wstring_at(ptr)
        finally:
            kernel32.GlobalUnlock(h)
    finally:
        user32.CloseClipboard()


# ===================== Windows 低级全局键鼠钩子 KVM 主循环 =====================
def _enable_windows_dpi_awareness() -> None:
    try:
        ctypes.windll.shcore.SetProcessDpiAwareness(2)  # PROCESS_PER_MONITOR_DPI_AWARE
        return
    except Exception:
        pass
    try:
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass


def run_windows_kvm(
    transport: SgKvmTransport,
    toggle_vk: int = 0x91,
    toggle_label: str = "SCROLLLOCK",
    mouse_scale: float = 1.0,
) -> None:
    if os.name != "nt":
        raise SystemExit("当前全局钩子 KVM 引擎仅支持 Windows 控制机（目标机可为任意系统 Linux/macOS/Windows/BIOS）。")

    _enable_windows_dpi_awareness()

    user32 = ctypes.windll.user32
    kernel32 = ctypes.windll.kernel32

    WH_KEYBOARD_LL = 13
    WH_MOUSE_LL = 14
    WM_KEYDOWN = 0x0100
    WM_KEYUP = 0x0101
    WM_SYSKEYDOWN = 0x0104
    WM_SYSKEYUP = 0x0105
    WM_MOUSEMOVE = 0x0200
    WM_LBUTTONDOWN = 0x0201
    WM_LBUTTONUP = 0x0202
    WM_RBUTTONDOWN = 0x0204
    WM_RBUTTONUP = 0x0205
    WM_MBUTTONDOWN = 0x0207
    WM_MBUTTONUP = 0x0208
    WM_MOUSEWHEEL = 0x020A

    class KBDLLHOOKSTRUCT(ctypes.Structure):
        _fields_ = [
            ("vkCode", wt.DWORD),
            ("scanCode", wt.DWORD),
            ("flags", wt.DWORD),
            ("time", wt.DWORD),
            ("dwExtraInfo", ctypes.c_void_p),
        ]

    class MSLLHOOKSTRUCT(ctypes.Structure):
        _fields_ = [
            ("pt", wt.POINT),
            ("mouseData", wt.DWORD),
            ("flags", wt.DWORD),
            ("time", wt.DWORD),
            ("dwExtraInfo", ctypes.c_void_p),
        ]

    HOOKPROC = ctypes.WINFUNCTYPE(ctypes.c_ssize_t, ctypes.c_int, wt.WPARAM, wt.LPARAM)

    user32.SetWindowsHookExW.argtypes = [ctypes.c_int, HOOKPROC, wt.HINSTANCE, wt.DWORD]
    user32.SetWindowsHookExW.restype = wt.HHOOK
    user32.CallNextHookEx.argtypes = [wt.HHOOK, ctypes.c_int, wt.WPARAM, wt.LPARAM]
    user32.CallNextHookEx.restype = ctypes.c_ssize_t
    user32.UnhookWindowsHookEx.argtypes = [wt.HHOOK]
    user32.UnhookWindowsHookEx.restype = wt.BOOL
    user32.GetCursorPos.argtypes = [ctypes.POINTER(wt.POINT)]
    user32.GetCursorPos.restype = wt.BOOL
    user32.SetCursorPos.argtypes = [ctypes.c_int, ctypes.c_int]
    user32.SetCursorPos.restype = wt.BOOL
    kernel32.GetModuleHandleW.argtypes = [wt.LPCWSTR]
    kernel32.GetModuleHandleW.restype = wt.HMODULE

    screen_w = user32.GetSystemMetrics(0)
    screen_h = user32.GetSystemMetrics(1)
    anchor = [screen_w // 2, screen_h // 2]

    def recenter_anchor() -> None:
        user32.SetCursorPos(screen_w // 2, screen_h // 2)
        pt = wt.POINT()
        if user32.GetCursorPos(ctypes.byref(pt)):
            anchor[0] = pt.x
            anchor[1] = pt.y
        else:
            anchor[0] = screen_w // 2
            anchor[1] = screen_h // 2

    captured = [False]
    pressed_mods = set()
    tx_queue: queue.Queue = queue.Queue()
    mouse_lock = threading.Lock()
    pending_mouse = [0.0, 0.0, 0]  # dx, dy, wheel
    stop_ev = threading.Event()

    def on_transport_disconnect() -> None:
        if captured[0]:
            captured[0] = False
            pressed_mods.clear()
            print("\n[kvm] 传输连接已断开，已自动释放键鼠控制权回到本机。", file=sys.stderr)

    transport.set_disconnect_callback(on_transport_disconnect)

    def sender_worker():
        last_mouse_flush = time.monotonic()
        while not stop_ev.is_set():
            try:
                item = tx_queue.get(timeout=0.012)
                try:
                    transport.send_nowait(item)
                except Exception as e:
                    print(f"[kvm] 发送失败: {e}", file=sys.stderr)
            except queue.Empty:
                pass

            now = time.monotonic()
            if now - last_mouse_flush >= 0.014:
                with mouse_lock:
                    dx = int(round(pending_mouse[0]))
                    dy = int(round(pending_mouse[1]))
                    wh = int(pending_mouse[2])
                    pending_mouse[0] -= dx
                    pending_mouse[1] -= dy
                    pending_mouse[2] = 0
                if dx or dy or wh:
                    try:
                        transport.send_nowait({"type": "hid_mouse", "action": "move", "dx": dx, "dy": dy, "wheel": wh})
                    except Exception as e:
                        print(f"[kvm] 鼠标发送失败: {e}", file=sys.stderr)
                last_mouse_flush = now

    threading.Thread(target=sender_worker, daemon=True).start()

    def trigger_clipboard_paste():
        txt = read_windows_clipboard_text()
        if not txt:
            print("[kvm] 剪贴板为空，跳过跨机粘贴。")
            return
        clean_txt, dropped = sanitize_ascii_type_text(txt)
        if dropped > 0:
            print(f"[kvm] 警告：已过滤 {dropped} 个非 ASCII 字符（硬件键盘仅支持 ASCII 文本）。", file=sys.stderr)
        if not clean_txt:
            print("[kvm] 过滤后无有效 ASCII 字符，跳过跨机粘贴。")
            return
        tx_queue.put({"type": "hid_key_event", "action": "release_all"})
        print(f"[kvm] 跨机粘贴剪贴板（{len(clean_txt)} 字符）-> 目标机...")
        tx_queue.put({"type": "type", "text": clean_txt, "config": {"startDelay": 1000, "charDelay": 2}, "silent": False})

    def kb_proc(nCode, wParam, lParam):
        if nCode >= 0:
            kb = ctypes.cast(lParam, ctypes.POINTER(KBDLLHOOKSTRUCT)).contents
            vk = kb.vkCode
            is_down = wParam in (WM_KEYDOWN, WM_SYSKEYDOWN)
            is_up = wParam in (WM_KEYUP, WM_SYSKEYUP)

            if vk in (0xA2, 0xA3, 0xA4, 0xA5):
                if is_down:
                    pressed_mods.add(vk)
                elif is_up:
                    pressed_mods.discard(vk)

            # Ctrl + Alt + V：一键跨机剪贴板粘贴（任意状态下可用）
            if is_down and vk == ord("V"):
                has_ctrl = (0xA2 in pressed_mods) or (0xA3 in pressed_mods)
                has_alt = (0xA4 in pressed_mods) or (0xA5 in pressed_mods)
                if has_ctrl and has_alt:
                    tx_queue.put({"type": "hid_key_event", "action": "release_all"})
                    threading.Thread(target=trigger_clipboard_paste, daemon=True).start()
                    return 1

            # 切换接管热键（默认 ScrollLock，支持 --toggle-key 自定义）
            if vk == toggle_vk:
                if is_down:
                    captured[0] = not captured[0]
                    if captured[0]:
                        recenter_anchor()
                        print(f"\n[kvm] >>> 已接管目标机键鼠（再按一次 {toggle_label} 回到本机，Ctrl+Alt+V 跨机粘贴）<<<")
                    else:
                        pressed_mods.clear()
                        tx_queue.put({"type": "hid_key_event", "action": "release_all"})
                        print("\n[kvm] <<< 已释放控制权，回到本机 >>>")
                return 1

            if captured[0]:
                key_name = VK_TO_SG_KEY.get(vk)
                if key_name:
                    tx_queue.put(
                        {
                            "type": "hid_key_event",
                            "action": "press" if is_down else "release",
                            "key": key_name,
                        }
                    )
                return 1
        return user32.CallNextHookEx(None, nCode, wParam, lParam)

    def ms_proc(nCode, wParam, lParam):
        if nCode >= 0 and captured[0]:
            ms = ctypes.cast(lParam, ctypes.POINTER(MSLLHOOKSTRUCT)).contents
            if wParam == WM_MOUSEMOVE:
                dx = (ms.pt.x - anchor[0]) * mouse_scale
                dy = (ms.pt.y - anchor[1]) * mouse_scale
                if dx or dy:
                    with mouse_lock:
                        pending_mouse[0] += dx
                        pending_mouse[1] += dy
                    user32.SetCursorPos(anchor[0], anchor[1])
                return 1
            if wParam == WM_LBUTTONDOWN:
                tx_queue.put({"type": "hid_mouse", "action": "press", "button": "left"})
                return 1
            if wParam == WM_LBUTTONUP:
                tx_queue.put({"type": "hid_mouse", "action": "release", "button": "left"})
                return 1
            if wParam == WM_RBUTTONDOWN:
                tx_queue.put({"type": "hid_mouse", "action": "press", "button": "right"})
                return 1
            if wParam == WM_RBUTTONUP:
                tx_queue.put({"type": "hid_mouse", "action": "release", "button": "right"})
                return 1
            if wParam == WM_MBUTTONDOWN:
                tx_queue.put({"type": "hid_mouse", "action": "press", "button": "middle"})
                return 1
            if wParam == WM_MBUTTONUP:
                tx_queue.put({"type": "hid_mouse", "action": "release", "button": "middle"})
                return 1
            if wParam == WM_MOUSEWHEEL:
                delta = ctypes.c_short((ms.mouseData >> 16) & 0xFFFF).value
                step = 1 if delta > 0 else (-1 if delta < 0 else 0)
                if step:
                    with mouse_lock:
                        pending_mouse[2] += step * 2
                return 1
        return user32.CallNextHookEx(None, nCode, wParam, lParam)

    kb_cb = HOOKPROC(kb_proc)
    ms_cb = HOOKPROC(ms_proc)
    h_kb = user32.SetWindowsHookExW(WH_KEYBOARD_LL, kb_cb, None, 0)
    h_ms = user32.SetWindowsHookExW(WH_MOUSE_LL, ms_cb, None, 0) if h_kb else None
    if not h_kb or not h_ms:
        if h_kb:
            user32.UnhookWindowsHookEx(h_kb)
        if h_ms:
            user32.UnhookWindowsHookEx(h_ms)
        raise RuntimeError("安装 Windows 全局键鼠钩子失败")

    print("[kvm] SG-DUCK 硬件级软件 KVM 已启动！")
    print(f"  - 按 {toggle_label:<10} ：切换控制目标机 / 回到本机")
    print("  - 按 Ctrl+Alt+V ：把本机剪贴板文本硬件直贴到目标机")
    print("  - 按 Ctrl+C     ：在终端退出 KVM\n")

    msg = wt.MSG()
    try:
        while user32.GetMessageW(ctypes.byref(msg), 0, 0, 0) > 0:
            user32.TranslateMessage(ctypes.byref(msg))
            user32.DispatchMessageW(ctypes.byref(msg))
    except KeyboardInterrupt:
        pass
    finally:
        stop_ev.set()
        try:
            transport.send_nowait({"type": "hid_key_event", "action": "release_all"})
        except Exception:
            pass
        user32.UnhookWindowsHookEx(h_kb)
        user32.UnhookWindowsHookEx(h_ms)


def run_selftest() -> None:
    clean, dropped = sanitize_ascii_type_text("echo 'hi'\r\n你好—world\t123")
    assert clean == "echo 'hi'\nworld\t123" and dropped == 3, (clean, dropped)
    assert sanitize_ascii_type_text("plain ASCII!\n") == ("plain ASCII!\n", 0)
    assert resolve_toggle_vk("SCROLLLOCK") == 0x91
    assert resolve_toggle_vk("pause") == 0x13
    assert resolve_toggle_vk("F12") == 0x7B
    assert resolve_toggle_vk("RCTRL") == 0xA3
    assert resolve_toggle_vk("0x7A") == 0x7A
    try:
        resolve_toggle_vk("NOT_A_KEY")
        raise AssertionError("invalid toggle key should fail")
    except ValueError:
        pass
    print("[PASS] SG-DUCK KVM 自检通过（ASCII 过滤与 --toggle-key 键码映射 100% 正常）")


def main() -> None:
    p = argparse.ArgumentParser(description="SG-DUCK 硬件级软件 KVM + 一键跨机剪贴板直贴")
    p.add_argument("--ws", default="", help="WebSocket 地址，如 ws://sgduck.local:81/ws（推荐，低延迟）")
    p.add_argument("--port", default="", help="CH343 有线串口，如 COM3（免网络）")
    p.add_argument("--http", default="", help="HTTP 地址，如 http://sgduck.local")
    p.add_argument("--token", default=os.environ.get("SG_DUCK_TOKEN", ""), help="鉴权密码 (WEB_PASSWORD)")
    p.add_argument("--scale", type=float, default=1.0, help="鼠标灵敏度倍率（默认 1.0）")
    p.add_argument(
        "--toggle-key",
        default="SCROLLLOCK",
        help="切换本地/目标机控制热键（默认 SCROLLLOCK，可选 PAUSE/F12/F11/RCTRL/RALT/INSERT/0x91）",
    )
    p.add_argument("--paste-now", action="store_true", help="立即将当前剪贴板文本直贴到目标机并退出")
    p.add_argument("--selftest", action="store_true", help="运行 KVM 纯逻辑自检（免硬件/免钩子）")
    args = p.parse_args()

    if args.selftest:
        run_selftest()
        return

    toggle_vk = resolve_toggle_vk(args.toggle_key)

    if args.ws:
        tx: SgKvmTransport = WsKvmTransport(args.ws, args.token)
    elif args.port:
        tx = SerialKvmTransport(args.port)
    elif args.http:
        tx = HttpKvmTransport(args.http, args.token)
    else:
        raise SystemExit("请指定 --ws ws://sgduck.local:81/ws、--port COM3 或 --http http://sgduck.local 之一")

    try:
        if args.paste_now:
            txt = read_windows_clipboard_text()
            if not txt:
                raise SystemExit("剪贴板为空")
            clean_txt, dropped = sanitize_ascii_type_text(txt)
            if dropped > 0:
                print(f"[kvm] 警告：已过滤 {dropped} 个非 ASCII 字符（硬件键盘仅支持 ASCII 文本）。", file=sys.stderr)
            if not clean_txt:
                raise SystemExit("剪贴板过滤后无有效 ASCII 字符")
            tx.send_nowait({"type": "type", "text": clean_txt, "config": {"startDelay": 1000, "charDelay": 2}, "silent": False})
            print(f"[kvm] 已投递 {len(clean_txt)} 字符至目标机。")
            return
        run_windows_kvm(tx, toggle_vk=toggle_vk, toggle_label=args.toggle_key.strip().upper(), mouse_scale=args.scale)
    finally:
        tx.close()


if __name__ == "__main__":
    main()
