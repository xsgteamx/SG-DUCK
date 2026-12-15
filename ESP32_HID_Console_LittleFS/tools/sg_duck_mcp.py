#!/usr/bin/env python3
"""
SG-DUCK AI Agent MCP Server (Model Context Protocol over stdio, 零第三方强制依赖)

将 SG-DUCK 物理 HID 键鼠、PSRAM 瞬时虚拟 U 盘、HID LED 反向信道、WoL/Webhook
以及免 sshd 串口/BLE 远程命令执行能力封装为标准 MCP Tools，让 AI 助手（Antigravity / Claude / Cursor）
直接安全操控另一台物理隔离机或测试机。

环境变量配置：
  SG_DUCK_URL        HTTP 控制地址，如 http://sgduck.local 或 http://192.168.1.50
  SG_DUCK_TOKEN      鉴权密码（同固件 WEB_PASSWORD）
  SG_DUCK_PORT       可选，CH343 有线串口，如 COM3（无 Wi-Fi 时自动走串口）
  SG_DUCK_BLE_DEVICE 可选，BLE 设备名或 MAC（默认 SG_Duck）
"""

import argparse
import base64
import json
import os
import subprocess
import sys
import urllib.request
from typing import Any, Dict, List, Optional

try:
    import serial
except ImportError:
    serial = None


SERVER_INFO = {"name": "sg-duck-mcp", "version": "12.0.0"}
PROTOCOL_VERSION = "2024-11-05"
MAX_MSC_UPLOAD_BYTES = 2 * 1024 * 1024


def _validate_ascii_text(text: str) -> str:
    """校验并规范化待敲入的 ASCII 文本，避免非 ASCII 高字节 (>=0x80) 在硬件键盘触发控制键。"""
    normalized = text.replace("\r\n", "\n").replace("\r", "\n")
    bad = [ch for ch in normalized if ch not in ("\n", "\t") and not (0x20 <= ord(ch) <= 0x7E)]
    if bad:
        raise ValueError(
            f"sg_type_text 仅支持可打印 ASCII 字符及换行/制表符，检测到 {len(bad)} 个非 ASCII 或控制字符（如 {bad[0]!r}）"
        )
    return normalized


def _read_allowed_upload_file(local_path: str) -> bytes:
    upload_root = os.environ.get("SG_DUCK_UPLOAD_DIR", "").strip()
    if not upload_root:
        raise PermissionError(
            "未配置环境变量 SG_DUCK_UPLOAD_DIR，出于安全考虑已禁止通过 localPath 读取本地文件（请改用 content 或显式设置允许目录）"
        )
    real_root = os.path.realpath(upload_root)
    real_target = os.path.realpath(local_path)
    try:
        in_root = os.path.commonpath([real_root, real_target]) == real_root
    except ValueError:
        in_root = False
    if not in_root:
        raise PermissionError(f"localPath 超出允许上传目录 SG_DUCK_UPLOAD_DIR ({real_root})")
    if not os.path.isfile(real_target):
        raise FileNotFoundError(f"文件不存在: {local_path}")
    size = os.path.getsize(real_target)
    if size > MAX_MSC_UPLOAD_BYTES:
        raise ValueError(f"文件大小 {size} B 超过限制 ({MAX_MSC_UPLOAD_BYTES} B)")
    with open(real_target, "rb") as f:
        return f.read()


def _send_via_http(url: str, token: str, payload: dict) -> dict:
    body = dict(payload)
    if token:
        body["token"] = token
    raw = json.dumps(body, separators=(",", ":")).encode("utf-8")
    req = urllib.request.Request(
        url.rstrip("/") + "/api/message",
        data=raw,
        headers={"Content-Type": "application/json", "X-Auth-Token": token},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=10.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _send_via_serial(port: str, payload: dict) -> dict:
    if serial is None:
        raise RuntimeError("串口模式需要 pyserial：pip install pyserial")
    script_dir = os.path.dirname(os.path.abspath(__file__))
    if script_dir not in sys.path:
        sys.path.insert(0, script_dir)
    import sg_serial_bridge as bridge
    return bridge.sg_console_request(port, payload, timeout=5.0)


def send_sg_command(payload: dict) -> dict:
    url = os.environ.get("SG_DUCK_URL", "").strip()
    token = os.environ.get("SG_DUCK_TOKEN", "").strip()
    port = os.environ.get("SG_DUCK_PORT", "").strip()
    if url:
        return _send_via_http(url, token, payload)
    if port:
        return _send_via_serial(port, payload)
    raise RuntimeError("请先配置环境变量 SG_DUCK_URL（如 http://sgduck.local）或 SG_DUCK_PORT（如 COM3）")


TOOLS: List[Dict[str, Any]] = [
    {
        "name": "sg_status",
        "description": "查询 SG-DUCK 硬件状态（Wi-Fi/IP/mDNS、BLE 模式、USB 伪装配置、键盘 Caps/Num/Scroll LED 状态、PSRAM 瞬时 U 盘状态与透传流量）",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "sg_type_text",
        "description": "通过 SG-DUCK 物理 USB/BLE 硬件键盘向目标机敲入文本（打字前可自动校正 CapsLock）",
        "inputSchema": {
            "type": "object",
            "properties": {
                "text": {"type": "string", "description": "要输入的 ASCII/命令文本"},
                "startDelay": {"type": "integer", "description": "开始前等待毫秒数（默认 1000）", "default": 1000},
                "charDelay": {"type": "integer", "description": "字符间隔毫秒（默认 4）", "default": 4},
            },
            "required": ["text"],
        },
    },
    {
        "name": "sg_key_combo",
        "description": "发送物理按键或组合键（如 ENTER、WIN+R、CTRL+ALT+T、CTRL+C、F12）",
        "inputSchema": {
            "type": "object",
            "properties": {
                "combo": {"type": "string", "description": "按键或组合键名称"},
                "holdMs": {"type": "integer", "default": 45},
            },
            "required": ["combo"],
        },
    },
    {
        "name": "sg_mouse",
        "description": "控制物理 USB/BLE 鼠标（move/click/dblclick/press/release/scroll）",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["move", "click", "dblclick", "press", "release", "scroll"]},
                "dx": {"type": "integer", "default": 0},
                "dy": {"type": "integer", "default": 0},
                "wheel": {"type": "integer", "default": 0},
                "button": {"type": "string", "enum": ["left", "right", "middle"], "default": "left"},
            },
            "required": ["action"],
        },
    },
    {
        "name": "sg_media",
        "description": "发送多媒体遥控键（VOL_UP / VOL_DOWN / MUTE / PLAY_PAUSE / NEXT / PREV / BRIGHT_UP / BRIGHT_DOWN）",
        "inputSchema": {
            "type": "object",
            "properties": {"key": {"type": "string"}},
            "required": ["key"],
        },
    },
    {
        "name": "sg_run_macro",
        "description": "在目标机执行 DuckyScript 宏（支持 STRING/STRINGLN/DELAY/KEY/MOUSE/WAIT_LED/MEDIA/WOL/WEBHOOK）",
        "inputSchema": {
            "type": "object",
            "properties": {
                "script": {"type": "string", "description": "DuckyScript 脚本文本"},
                "startDelay": {"type": "integer", "default": 1000},
            },
            "required": ["script"],
        },
    },
    {
        "name": "sg_led_channel",
        "description": "读取或清空目标机键盘 LED 状态（CapsLock/NumLock/ScrollLock）与 LED 反向信道回传数据",
        "inputSchema": {
            "type": "object",
            "properties": {"clear": {"type": "boolean", "default": False}},
        },
    },
    {
        "name": "sg_msc_upload_mount",
        "description": "将文件或文本写入 SG-DUCK 4MB PSRAM 瞬时虚拟 U 盘并热挂载给目标机（断电即焚，极速投递工具）",
        "inputSchema": {
            "type": "object",
            "properties": {
                "name": {"type": "string", "description": "8.3 文件名，如 BRIDGE.PY 或 TOOL.SH"},
                "localPath": {"type": "string", "description": "本地文件路径（与 content 二选一）"},
                "content": {"type": "string", "description": "直接写入的 UTF-8 文本内容（与 localPath 二选一）"},
                "mount": {"type": "boolean", "default": True},
                "writable": {"type": "boolean", "default": False},
            },
            "required": ["name"],
        },
    },
    {
        "name": "sg_msc_eject_wipe",
        "description": "弹出 PSRAM 瞬时虚拟 U 盘，或一键覆写清零释放内存（不留痕）",
        "inputSchema": {
            "type": "object",
            "properties": {"wipe": {"type": "boolean", "default": True}},
        },
    },
    {
        "name": "sg_wol_or_webhook",
        "description": "发送局域网 Wake-on-LAN 魔术包唤醒设备，或触发预设 Webhook",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["wol", "webhook"]},
                "mac": {"type": "string", "description": "WOL 目标 MAC"},
                "url": {"type": "string", "description": "Webhook URL"},
                "method": {"type": "string", "default": "POST"},
                "body": {"type": "string", "default": "{}"},
            },
            "required": ["action"],
        },
    },
    {
        "name": "sg_bridge_exec",
        "description": "经双串口或 BLE 5.0 无线透传在目标机执行单条 Shell 命令并返回 stdout/stderr（需目标机人工显式启用 shell --mode server --allow-exec 并配置相同 SG_BRIDGE_SHELL_SECRET）",
        "inputSchema": {
            "type": "object",
            "properties": {
                "cmd": {"type": "string", "description": "要在目标机执行的命令"},
                "useBle": {"type": "boolean", "default": False, "description": "是否通过纯 BLE 5.0 无线执行"},
                "port": {"type": "string", "default": "", "description": "有线串口，默认读取 SG_DUCK_PORT"},
                "timeout": {"type": "integer", "default": 30},
            },
            "required": ["cmd"],
        },
    },
]


def handle_tool_call(name: str, args: dict) -> dict:
    if name == "sg_status":
        return send_sg_command({"type": "status"})
    if name == "sg_type_text":
        clean_text = _validate_ascii_text(str(args["text"]))
        return send_sg_command(
            {
                "type": "type",
                "text": clean_text,
                "config": {
                    "startDelay": int(args.get("startDelay", 1000)),
                    "charDelay": int(args.get("charDelay", 4)),
                },
            }
        )
    if name == "sg_key_combo":
        return send_sg_command({"type": "hid_key", "combo": args["combo"], "holdMs": int(args.get("holdMs", 45))})
    if name == "sg_mouse":
        return send_sg_command(
            {
                "type": "hid_mouse",
                "action": args["action"],
                "dx": int(args.get("dx", 0)),
                "dy": int(args.get("dy", 0)),
                "wheel": int(args.get("wheel", 0)),
                "button": args.get("button", "left"),
            }
        )
    if name == "sg_media":
        return send_sg_command({"type": "hid_media", "key": args["key"]})
    if name == "sg_run_macro":
        return send_sg_command(
            {"type": "macro_run", "script": args["script"], "startDelay": int(args.get("startDelay", 1000))}
        )
    if name == "sg_led_channel":
        return send_sg_command({"type": "hid_led_clear" if args.get("clear") else "hid_led_status"})
    if name == "sg_msc_upload_mount":
        if args.get("localPath"):
            raw = _read_allowed_upload_file(str(args["localPath"]))
        else:
            raw = str(args.get("content", "")).encode("utf-8")
            if len(raw) > MAX_MSC_UPLOAD_BYTES:
                raise ValueError(f"content 大小 {len(raw)} B 超过限制 ({MAX_MSC_UPLOAD_BYTES} B)")
        return send_sg_command(
            {
                "type": "msc_put",
                "name": args["name"],
                "b64": base64.b64encode(raw).decode("ascii"),
                "mount": bool(args.get("mount", True)),
                "writable": bool(args.get("writable", False)),
            }
        )
    if name == "sg_msc_eject_wipe":
        return send_sg_command({"type": "msc_wipe" if args.get("wipe", True) else "msc_eject"})
    if name == "sg_wol_or_webhook":
        if args["action"] == "wol":
            return send_sg_command({"type": "wol_send", "mac": args.get("mac", "")})
        return send_sg_command(
            {
                "type": "webhook_trigger",
                "url": args.get("url", ""),
                "method": args.get("method", "POST"),
                "body": args.get("body", "{}"),
            }
        )
    if name == "sg_bridge_exec":
        bridge_py = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sg_serial_bridge.py")
        cmd_argv = [sys.executable, bridge_py, "exec", "--json", "--cmd", args["cmd"], "--timeout", str(args.get("timeout", 30))]
        if args.get("useBle"):
            cmd_argv.append("--ble")
            dev = os.environ.get("SG_DUCK_BLE_DEVICE", "SG_Duck")
            cmd_argv += ["--ble-device", dev]
            # SG_DUCK_TOKEN / SG_BRIDGE_SHELL_SECRET 自动由子进程环境变量继承，不放到命令行参数中避免泄露
        else:
            port = args.get("port") or os.environ.get("SG_DUCK_PORT", "")
            if not port:
                raise RuntimeError("请传 port 或设置 SG_DUCK_PORT，或设 useBle=true")
            cmd_argv += ["--port", port, "--auto-bridge"]
        cp = subprocess.run(
            cmd_argv,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=int(args.get("timeout", 30)) + 20,
        )
        if cp.returncode != 0 and not cp.stdout.strip():
            raise RuntimeError(cp.stderr.strip() or f"exec exit={cp.returncode}")
        return json.loads(cp.stdout)
    raise ValueError(f"Unknown tool: {name}")


def handle_jsonrpc(req: Any) -> Optional[dict]:
    if not isinstance(req, dict):
        return {"jsonrpc": "2.0", "id": None, "error": {"code": -32600, "message": "Invalid Request"}}
    req_id = req.get("id")
    method = req.get("method", "")
    params = req.get("params") or {}

    if method == "notifications/initialized":
        return None
    if method == "ping":
        return {"jsonrpc": "2.0", "id": req_id, "result": {}}
    if method == "initialize":
        return {
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": SERVER_INFO,
            },
        }
    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}}
    if method == "tools/call":
        tname = params.get("name", "")
        targs = params.get("arguments") or {}
        try:
            res = handle_tool_call(tname, targs)
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(res, ensure_ascii=False, indent=2)}],
                    "isError": False,
                },
            }
        except Exception as e:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": f"Error: {e}"}],
                    "isError": True,
                },
            }
    if req_id is None:
        return None
    return {"jsonrpc": "2.0", "id": req_id, "error": {"code": -32601, "message": f"Method not found: {method}"}}


def run_selftest() -> None:
    import tempfile

    r1 = handle_jsonrpc({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
    assert r1 and r1["result"]["serverInfo"]["name"] == "sg-duck-mcp"
    r2 = handle_jsonrpc({"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
    assert r2 and len(r2["result"]["tools"]) == len(TOOLS)
    r_ping = handle_jsonrpc({"jsonrpc": "2.0", "id": 3, "method": "ping", "params": {}})
    assert r_ping == {"jsonrpc": "2.0", "id": 3, "result": {}}
    r_bad = handle_jsonrpc(["not", "an", "object"])
    assert r_bad and r_bad["error"]["code"] == -32600

    # 测试 sg_type_text 拒绝非 ASCII
    r_non_ascii = handle_jsonrpc(
        {
            "jsonrpc": "2.0",
            "id": 4,
            "method": "tools/call",
            "params": {"name": "sg_type_text", "arguments": {"text": "echo 你好"}},
        }
    )
    assert r_non_ascii and r_non_ascii["result"]["isError"] is True

    # 测试 sg_msc_upload_mount localPath 安全隔离与大小限制
    global send_sg_command
    orig_send = send_sg_command
    orig_upload_dir = os.environ.get("SG_DUCK_UPLOAD_DIR")
    captured_payloads: List[dict] = []
    try:
        send_sg_command = lambda payload: (captured_payloads.append(payload) or {"ok": True})
        os.environ.pop("SG_DUCK_UPLOAD_DIR", None)
        r_no_dir = handle_jsonrpc(
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "tools/call",
                "params": {"name": "sg_msc_upload_mount", "arguments": {"name": "A.TXT", "localPath": __file__}},
            }
        )
        assert r_no_dir and r_no_dir["result"]["isError"] is True

        with tempfile.TemporaryDirectory() as td:
            allowed_dir = os.path.join(td, "allowed")
            os.makedirs(allowed_dir, exist_ok=True)
            ok_file = os.path.join(allowed_dir, "hello.txt")
            outside_file = os.path.join(td, "secret.txt")
            with open(ok_file, "wb") as f:
                f.write(b"sg_duck_ok")
            with open(outside_file, "wb") as f:
                f.write(b"secret")
            os.environ["SG_DUCK_UPLOAD_DIR"] = allowed_dir

            # 越权路径必须被拒
            r_escape = handle_jsonrpc(
                {
                    "jsonrpc": "2.0",
                    "id": 6,
                    "method": "tools/call",
                    "params": {
                        "name": "sg_msc_upload_mount",
                        "arguments": {"name": "SEC.TXT", "localPath": os.path.join(allowed_dir, "..", "secret.txt")},
                    },
                }
            )
            assert r_escape and r_escape["result"]["isError"] is True

            # 允许目录内正常文件放行
            r_ok = handle_jsonrpc(
                {
                    "jsonrpc": "2.0",
                    "id": 7,
                    "method": "tools/call",
                    "params": {"name": "sg_msc_upload_mount", "arguments": {"name": "HELLO.TXT", "localPath": ok_file}},
                }
            )
            assert r_ok and r_ok["result"]["isError"] is False
            assert captured_payloads and base64.b64decode(captured_payloads[-1]["b64"]) == b"sg_duck_ok"

            # 超过 2 MB 限制必须被拒
            big_file = os.path.join(allowed_dir, "big.bin")
            with open(big_file, "wb") as f:
                f.truncate(MAX_MSC_UPLOAD_BYTES + 1)
            r_big = handle_jsonrpc(
                {
                    "jsonrpc": "2.0",
                    "id": 8,
                    "method": "tools/call",
                    "params": {"name": "sg_msc_upload_mount", "arguments": {"name": "BIG.BIN", "localPath": big_file}},
                }
            )
            assert r_big and r_big["result"]["isError"] is True
    finally:
        send_sg_command = orig_send
        if orig_upload_dir is None:
            os.environ.pop("SG_DUCK_UPLOAD_DIR", None)
        else:
            os.environ["SG_DUCK_UPLOAD_DIR"] = orig_upload_dir

    print(f"[PASS] SG-DUCK MCP Server 自检通过（已注册 {len(TOOLS)} 个标准 MCP Tools，含 ping/non-dict/ASCII/localPath 安全测试）")


def main() -> None:
    parser = argparse.ArgumentParser(description="SG-DUCK AI Agent MCP Server (stdio)")
    parser.add_argument("--selftest", action="store_true", help="运行 MCP 协议自检")
    args = parser.parse_args()
    if args.selftest:
        run_selftest()
        return

    utf8_stdout = False
    try:
        sys.stdin.reconfigure(encoding="utf-8")
        sys.stdout.reconfigure(encoding="utf-8")
        utf8_stdout = True
    except Exception:
        utf8_stdout = False

    for line in sys.stdin:
        s = line.strip()
        if not s:
            continue
        try:
            req = json.loads(s)
        except Exception:
            err = {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": "Parse error"}}
            sys.stdout.write(json.dumps(err, ensure_ascii=not utf8_stdout) + "\n")
            sys.stdout.flush()
            continue
        resp = handle_jsonrpc(req)
        if resp is not None:
            sys.stdout.write(json.dumps(resp, ensure_ascii=not utf8_stdout) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
