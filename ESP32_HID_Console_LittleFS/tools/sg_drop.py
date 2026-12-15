#!/usr/bin/env python3
"""
SG-Drop: 基于 SG-DUCK 免网卡串口/蓝牙桥的双端仿 LocalSend 网页互传服务（纯 Python 标准库，零依赖）

原理：
- 同一个服务进程监听两个本地回环端口：
  1) --local-port  (默认 8088): 供目标机本机浏览器直接打开 http://127.0.0.1:8088
  2) --remote-port (默认 8089): 经 SG-DUCK 隧道映射至控制机/手机的 http://127.0.0.1:8088
- 两边都打开 http://127.0.0.1:8088，服务端按接入端口自动识别身份，无需手动选择。
- 支持分片上传（128KB/片 + 重试 + SHA-256 校验）、Range 流式下载、双向文字/剪贴板互传、截图粘贴直传与在线心跳。
"""

from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import secrets
import mimetypes
import os
import re
import shutil
import signal
import socket
import sys
import tempfile
import threading
import time
import urllib.parse
import uuid
from http import HTTPStatus
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


VERSION = "1.0.0"
DEFAULT_CHUNK_SIZE = 128 * 1024  # 128 KB：兼顾 921600 串口(~1.5s/片) 与 BLE(~6s/片)
PEER_ONLINE_TTL = 8.0
MAX_ITEMS = 120
MAX_UPLOAD_SIZE = 2 * 1024 * 1024 * 1024  # 单文件上限 2 GiB
MAX_CONCURRENT_UPLOADS = 16
STALE_UPLOAD_TTL = 3600.0
_PRUNE_INTERVAL = 300.0


def _chmod_private(path: Path, is_dir: bool = False) -> None:
    if os.name == "nt":
        return
    try:
        os.chmod(path, 0o700 if is_dir else 0o600)
    except OSError:
        pass

_ALLOWED_HOST_RE = re.compile(r"^(127\.0\.0\.1|localhost|\[::1\])(:\d+)?$", re.IGNORECASE)
_ALLOWED_ORIGIN_RE = re.compile(r"^http://(127\.0\.0\.1|localhost|\[::1\])(:\d+)?$", re.IGNORECASE)


def sanitize_filename(name: str) -> str:
    name = (name or "").replace("\\", "/").split("/")[-1]
    name = re.sub(r"[\x00-\x1f\x7f<>:\"|?*]", "_", name).strip(" .")
    if not name or name in (".", ".."):
        name = f"file_{int(time.time())}"
    return name[:180]


def unique_path(directory: Path, filename: str) -> Path:
    base = sanitize_filename(filename)
    candidate = directory / base
    if not candidate.exists():
        return candidate
    stem = candidate.stem
    suffix = candidate.suffix
    for idx in range(1, 10000):
        c = directory / f"{stem} ({idx}){suffix}"
        if not c.exists():
            return c
    return directory / f"{stem}_{uuid.uuid4().hex[:6]}{suffix}"


def fmt_size(n: int) -> str:
    val = float(n)
    for unit in ("B", "KB", "MB", "GB"):
        if val < 1024.0 or unit == "GB":
            return f"{int(val)} B" if unit == "B" else f"{val:.1f} {unit}"
        val /= 1024.0
    return f"{n} B"


class DropStore:
    def __init__(
        self,
        inbox_dir: Path,
        local_name: str,
        remote_name: str,
    ) -> None:
        self.inbox_dir = inbox_dir.expanduser().resolve()
        self.outbox_dir = self.inbox_dir / ".sg_drop_outbox"
        self.tmp_dir = self.inbox_dir / ".sg_drop_tmp"
        self.state_file = self.inbox_dir / ".sg_drop_state.json"

        self.inbox_dir.mkdir(parents=True, exist_ok=True)
        self.outbox_dir.mkdir(parents=True, exist_ok=True)
        self.tmp_dir.mkdir(parents=True, exist_ok=True)
        _chmod_private(self.outbox_dir, is_dir=True)
        _chmod_private(self.tmp_dir, is_dir=True)

        self.local_name = local_name
        self.remote_name = remote_name

        self._lock = threading.RLock()
        self._rev = 1
        self._items: List[Dict[str, Any]] = []
        self._uploads: Dict[str, Dict[str, Any]] = {}
        self._last_seen: Dict[str, float] = {"local": 0.0, "remote": 0.0}
        self._last_prune: float = 0.0

        self._load_state()
        self.prune_stale_uploads()

    def prune_stale_uploads(self, max_age: float = STALE_UPLOAD_TTL) -> int:
        now = time.time()
        removed = 0
        with self._lock:
            self._last_prune = now
            active_paths = set()
            for uid, up in list(self._uploads.items()):
                last_ts = float(up.get("updated_at", up.get("created_at", 0.0)))
                if now - last_ts > max_age:
                    self._uploads.pop(uid, None)
                    try:
                        up["tmp_path"].unlink(missing_ok=True)
                    except OSError:
                        pass
                    removed += 1
                else:
                    active_paths.add(up["tmp_path"])
            for p in self.tmp_dir.glob("*.part"):
                if p in active_paths:
                    continue
                try:
                    if now - p.stat().st_mtime > max_age:
                        p.unlink(missing_ok=True)
                        removed += 1
                except OSError:
                    pass
        return removed

    def _maybe_prune(self) -> None:
        if time.time() - self._last_prune >= _PRUNE_INTERVAL:
            self.prune_stale_uploads()

    def _unlink_outbox_item(self, it: Dict[str, Any]) -> None:
        if it.get("kind") != "file":
            return
        p = Path(it.get("path", ""))
        if self.outbox_dir in p.parents:
            try:
                p.unlink(missing_ok=True)
            except OSError:
                pass

    def _trim_items_locked(self) -> None:
        if len(self._items) <= MAX_ITEMS:
            return
        evicted = self._items[MAX_ITEMS:]
        self._items = self._items[:MAX_ITEMS]
        for it in evicted:
            self._unlink_outbox_item(it)

    def _load_state(self) -> None:
        if not self.state_file.exists():
            return
        try:
            raw = json.loads(self.state_file.read_text(encoding="utf-8"))
            items = raw.get("items", [])
            valid: List[Dict[str, Any]] = []
            for it in items:
                if it.get("kind") == "file":
                    fpath = Path(it.get("path", ""))
                    if not fpath.is_file():
                        continue
                valid.append(it)
            self._items = valid
            self._trim_items_locked()
            self._rev = max(1, int(raw.get("rev", 1)))
        except Exception:
            self._items = []

    def _save_state_locked(self) -> None:
        tmp = self.state_file.with_suffix(".json.tmp")
        payload = {"rev": self._rev, "items": self._items[:MAX_ITEMS]}
        try:
            data = json.dumps(payload, ensure_ascii=False, indent=2).encode("utf-8")
            fd = os.open(str(tmp), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            try:
                os.write(fd, data)
            finally:
                os.close(fd)
            _chmod_private(tmp, is_dir=False)
            os.replace(tmp, self.state_file)
            _chmod_private(self.state_file, is_dir=False)
        except OSError:
            pass

    def _bump_locked(self) -> int:
        self._rev += 1
        return self._rev

    def role_name(self, role: str) -> str:
        return self.local_name if role == "local" else self.remote_name

    def peer_role(self, role: str) -> str:
        return "remote" if role == "local" else "local"

    def touch(self, role: str) -> None:
        with self._lock:
            self._last_seen[role] = time.time()

    def is_peer_online(self, role: str) -> Tuple[bool, float]:
        peer = self.peer_role(role)
        with self._lock:
            last = self._last_seen.get(peer, 0.0)
        ago = time.time() - last if last > 0 else 999999.0
        return (ago <= PEER_ONLINE_TTL, ago)

    def get_snapshot(self, role: str) -> Dict[str, Any]:
        self._maybe_prune()
        self.touch(role)
        peer_online, _ = self.is_peer_online(role)
        with self._lock:
            items_pub = [self._public_item(it, role) for it in self._items]
            return {
                "rev": self._rev,
                "me": {"role": role, "name": self.role_name(role)},
                "peer": {
                    "role": self.peer_role(role),
                    "name": self.role_name(self.peer_role(role)),
                    "online": peer_online,
                },
                "inboxDir": str(self.inbox_dir),
                "chunkSize": DEFAULT_CHUNK_SIZE,
                "items": items_pub,
            }

    def poll(self, role: str, client_rev: int) -> Dict[str, Any]:
        self._maybe_prune()
        self.touch(role)
        peer_online, _ = self.is_peer_online(role)
        with self._lock:
            if client_rev == self._rev:
                return {
                    "changed": False,
                    "rev": self._rev,
                    "peerOnline": peer_online,
                }
            return {
                "changed": True,
                "rev": self._rev,
                "peerOnline": peer_online,
                "items": [self._public_item(it, role) for it in self._items],
            }

    def _public_item(self, it: Dict[str, Any], viewer_role: str) -> Dict[str, Any]:
        out = {
            "id": it["id"],
            "kind": it["kind"],
            "fromRole": it["fromRole"],
            "fromName": it["fromName"],
            "toRole": it["toRole"],
            "toName": it["toName"],
            "direction": "out" if it["fromRole"] == viewer_role else "in",
            "createdAt": it["createdAt"],
            "acked": bool(it.get("acked", False)),
        }
        if it["kind"] == "text":
            out["text"] = it["text"]
        else:
            out["filename"] = it["filename"]
            out["size"] = it["size"]
            out["sizeText"] = fmt_size(it["size"])
            out["sha256"] = it.get("sha256", "")
            out["savedHint"] = it.get("savedHint", "")
            out["mime"] = it.get("mime", "application/octet-stream")
        return out

    def add_text(self, role: str, text: str) -> Dict[str, Any]:
        text = text.strip()
        if not text:
            raise ValueError("文本内容不能为空")
        if len(text) > 512 * 1024:
            raise ValueError("单次文本超过 512 KB，请改用文件发送")
        peer = self.peer_role(role)
        item = {
            "id": uuid.uuid4().hex[:12],
            "kind": "text",
            "fromRole": role,
            "fromName": self.role_name(role),
            "toRole": peer,
            "toName": self.role_name(peer),
            "text": text,
            "createdAt": time.time(),
            "acked": False,
        }
        with self._lock:
            self._items.insert(0, item)
            self._trim_items_locked()
            self._bump_locked()
            self._save_state_locked()
            return self._public_item(item, role)

    def init_upload(self, role: str, filename: str, size: int) -> Dict[str, Any]:
        if size < 0 or size > MAX_UPLOAD_SIZE:
            raise ValueError(f"无效或超限文件大小: {size}")
        self.prune_stale_uploads()
        clean_name = sanitize_filename(filename)
        upload_id = secrets.token_hex(16)
        tmp_path = self.tmp_dir / f"{upload_id}.part"
        now = time.time()
        with self._lock:
            if len(self._uploads) >= MAX_CONCURRENT_UPLOADS:
                raise ValueError("并发上传会话已达上限，请稍后再试")
            fd = os.open(str(tmp_path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            os.close(fd)
            _chmod_private(tmp_path, is_dir=False)
            self._uploads[upload_id] = {
                "id": upload_id,
                "role": role,
                "filename": clean_name,
                "size": int(size),
                "received": 0,
                "tmp_path": tmp_path,
                "sha": hashlib.sha256(),
                "created_at": now,
                "updated_at": now,
            }
        return {"uploadId": upload_id, "chunkSize": DEFAULT_CHUNK_SIZE, "filename": clean_name}

    def append_chunk(self, upload_id: str, offset: int, data: bytes, role: Optional[str] = None) -> Dict[str, Any]:
        with self._lock:
            up = self._uploads.get(upload_id)
            if not up:
                raise KeyError("上传会话不存在或已过期")
            if role is not None and up["role"] != role:
                raise PermissionError("跨角色上传会话访问被拒绝")
            if offset < 0 or offset + len(data) > up["size"]:
                raise ValueError(
                    f"分片越界: offset={offset}, len={len(data)}, size={up['size']}"
                )
            expected = up["received"]
            if offset == expected:
                with open(up["tmp_path"], "ab") as fp:
                    fp.write(data)
                up["sha"].update(data)
                up["received"] += len(data)
                up["updated_at"] = time.time()
            elif offset < expected and offset + len(data) <= expected:
                # 幂等重传：分片之前已写入，直接确认
                up["updated_at"] = time.time()
            else:
                raise ValueError(f"分片偏移不匹配: got={offset}, expected={expected}")
            return {"received": up["received"], "size": up["size"]}

    def finish_upload(self, upload_id: str, client_sha256: str = "", role: Optional[str] = None) -> Dict[str, Any]:
        with self._lock:
            up = self._uploads.get(upload_id)
            if not up:
                raise KeyError("上传会话不存在")
            if role is not None and up["role"] != role:
                raise PermissionError("跨角色上传会话访问被拒绝")
            self._uploads.pop(upload_id, None)
            tmp_path: Path = up["tmp_path"]
            if up["received"] != up["size"]:
                tmp_path.unlink(missing_ok=True)
                raise ValueError(f"文件大小不完整: {up['received']}/{up['size']}")
            digest = up["sha"].hexdigest()
            if client_sha256 and client_sha256.lower() != digest.lower():
                tmp_path.unlink(missing_ok=True)
                raise ValueError("SHA-256 校验不一致，请重试")

            role = up["role"]
            peer = self.peer_role(role)
            # 远端(控制机)发给本机(目标机) -> 直接落盘到目标机 inbox；本机发给远端 -> 存入 outbox 待对端保存
            if role == "remote":
                target_dir = self.inbox_dir
                saved_hint = f"已自动保存至 {self.local_name}: {self.inbox_dir}"
            else:
                target_dir = self.outbox_dir
                saved_hint = f"已就绪，等待 {self.remote_name} 接收下载"

            final_path = unique_path(target_dir, up["filename"])
            shutil.move(str(tmp_path), str(final_path))
            mime, _ = mimetypes.guess_type(final_path.name)

            item = {
                "id": uuid.uuid4().hex[:12],
                "kind": "file",
                "fromRole": role,
                "fromName": self.role_name(role),
                "toRole": peer,
                "toName": self.role_name(peer),
                "filename": final_path.name,
                "size": up["size"],
                "sha256": digest,
                "path": str(final_path),
                "savedHint": saved_hint,
                "mime": mime or "application/octet-stream",
                "createdAt": time.time(),
                "acked": role == "remote",
            }
            self._items.insert(0, item)
            self._trim_items_locked()
            self._bump_locked()
            self._save_state_locked()
            return self._public_item(item, role)

    def cancel_upload(self, upload_id: str, role: Optional[str] = None) -> None:
        with self._lock:
            up = self._uploads.get(upload_id)
            if not up:
                return
            if role is not None and up["role"] != role:
                raise PermissionError("跨角色取消上传被拒绝")
            self._uploads.pop(upload_id, None)
        if up:
            try:
                up["tmp_path"].unlink(missing_ok=True)
            except OSError:
                pass

    def get_file_item(self, item_id: str) -> Optional[Dict[str, Any]]:
        with self._lock:
            for it in self._items:
                if it["id"] == item_id and it["kind"] == "file":
                    return dict(it)
        return None

    def mark_acked(self, item_id: str) -> None:
        with self._lock:
            for it in self._items:
                if it["id"] == item_id:
                    if not it.get("acked"):
                        it["acked"] = True
                        self._bump_locked()
                        self._save_state_locked()
                    return

    def delete_item(self, item_id: str, delete_disk: bool = False, caller_role: Optional[str] = None, restrict_remote: bool = False) -> bool:
        with self._lock:
            for idx, it in enumerate(self._items):
                if it["id"] == item_id:
                    if restrict_remote and caller_role == "remote" and it.get("fromRole") != "remote":
                        raise PermissionError("远端无权删除本机创建的记录")
                    self._items.pop(idx)
                    if it["kind"] == "file":
                        p = Path(it.get("path", ""))
                        # outbox 临时文件总是清理；inbox 文件仅在明确要求或非存在时清理
                        if self.outbox_dir in p.parents or delete_disk:
                            try:
                                p.unlink(missing_ok=True)
                            except OSError:
                                pass
                    self._bump_locked()
                    self._save_state_locked()
                    return True
        return False

    def clear_items(self) -> None:
        with self._lock:
            for it in self._items:
                if it["kind"] == "file":
                    p = Path(it.get("path", ""))
                    if self.outbox_dir in p.parents:
                        try:
                            p.unlink(missing_ok=True)
                        except OSError:
                            pass
            self._items = []
            self._bump_locked()
            self._save_state_locked()


HTML_PAGE = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SG-Drop · 免网卡互传</title>
<style>
:root{
  --teal:#00897b;--teal-dark:#00695c;--teal-soft:#e0f2f1;--teal-border:#b2dfdb;
  --bg:#f4f7f7;--card:#ffffff;--text:#1e293b;--muted:#64748b;--border:#e2e8f0;
  --danger:#dc2626;--ok:#16a34a;--radius:16px;--shadow:0 6px 20px rgba(15,23,42,.06);
}
*{box-sizing:border-box}
body{margin:0;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","PingFang SC","Microsoft YaHei",sans-serif;background:var(--bg);color:var(--text);line-height:1.5}
.app{max-width:1040px;margin:0 auto;padding:18px 16px 36px}
.topbar{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:12px;margin-bottom:16px}
.brand{display:flex;align-items:center;gap:12px}
.logo{width:42px;height:42px;border-radius:14px;background:linear-gradient(135deg,#00a896,#00796b);color:#fff;display:flex;align-items:center;justify-content:center;font-weight:800;font-size:18px;box-shadow:0 4px 12px rgba(0,137,123,.28)}
.brand h1{margin:0;font-size:20px;letter-spacing:.2px}
.brand .sub{font-size:12px;color:var(--muted)}
.pills{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
.pill{background:var(--card);border:1px solid var(--border);border-radius:999px;padding:6px 12px;font-size:13px;display:inline-flex;align-items:center;gap:7px;box-shadow:0 1px 2px rgba(0,0,0,.03)}
.dot{width:9px;height:9px;border-radius:50%;background:#94a3b8;display:inline-block}
.dot.online{background:var(--ok);box-shadow:0 0 0 3px rgba(22,163,74,.18)}
.grid{display:grid;grid-template-columns:1fr 1.15fr;gap:16px;align-items:start}
@media(max-width:820px){.grid{grid-template-columns:1fr}}
.card{background:var(--card);border:1px solid var(--border);border-radius:var(--radius);padding:18px;box-shadow:var(--shadow)}
.card-head{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:14px}
.card-title{font-size:16px;font-weight:700;margin:0;display:flex;align-items:center;gap:8px}
.peer-box{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:12px 14px;border-radius:12px;background:var(--teal-soft);border:1px solid var(--teal-border);margin-bottom:14px}
.peer-info{display:flex;align-items:center;gap:10px}
.peer-avatar{width:38px;height:38px;border-radius:12px;background:var(--teal);color:#fff;display:flex;align-items:center;justify-content:center;font-weight:700;font-size:14px}
.peer-name{font-weight:700;font-size:15px}
.peer-meta{font-size:12px;color:var(--teal-dark)}
.dropzone{border:2px dashed #94a3b8;border-radius:14px;padding:24px 16px;text-align:center;cursor:pointer;transition:.18s ease;background:#fafcfc}
.dropzone:hover,.dropzone.drag{border-color:var(--teal);background:var(--teal-soft)}
.dropzone .icon{font-size:28px;margin-bottom:4px}
.dropzone .main{font-weight:600;font-size:15px}
.dropzone .hint{font-size:12px;color:var(--muted);margin-top:4px}
.btn{border:none;border-radius:10px;padding:8px 14px;font-size:13px;font-weight:600;cursor:pointer;transition:.15s;display:inline-flex;align-items:center;gap:6px;text-decoration:none}
.btn-primary{background:var(--teal);color:#fff}
.btn-primary:hover{background:var(--teal-dark)}
.btn-primary:disabled{opacity:.55;cursor:not-allowed}
.btn-ghost{background:#f1f5f9;color:var(--text)}
.btn-ghost:hover{background:#e2e8f0}
.btn-danger{background:#fee2e2;color:var(--danger)}
.btn-danger:hover{background:#fecaca}
.btn-sm{padding:5px 10px;font-size:12px;border-radius:8px}
.text-box{margin-top:14px}
textarea{width:100%;min-height:86px;border:1px solid var(--border);border-radius:12px;padding:10px 12px;font:inherit;font-size:14px;resize:vertical;outline:none}
textarea:focus{border-color:var(--teal);box-shadow:0 0 0 3px rgba(0,137,123,.12)}
.row{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-top:8px;flex-wrap:wrap}
.progress-wrap{margin-top:12px;display:none;background:#f8fafc;border:1px solid var(--border);border-radius:12px;padding:10px 12px}
.progress-bar-bg{height:8px;background:#e2e8f0;border-radius:999px;overflow:hidden;margin:8px 0}
.progress-bar{height:100%;width:0%;background:linear-gradient(90deg,#00a896,#00897b);transition:width .2s}
.progress-meta{display:flex;justify-content:space-between;font-size:12px;color:var(--muted)}
.switch{display:inline-flex;align-items:center;gap:6px;font-size:13px;color:var(--muted);cursor:pointer;user-select:none}
.switch input{accent-color:var(--teal);width:16px;height:16px}
.list{display:flex;flex-direction:column;gap:10px;max-height:66vh;overflow-y:auto;padding-right:2px}
.empty{text-align:center;padding:42px 16px;color:var(--muted);font-size:14px}
.item{border:1px solid var(--border);border-radius:13px;padding:12px 14px;background:#fff;transition:.15s}
.item.incoming{border-left:4px solid var(--teal);background:#fcfffe}
.item.outgoing{border-left:4px solid #94a3b8}
.item-top{display:flex;justify-content:space-between;align-items:flex-start;gap:10px}
.badge{font-size:11px;font-weight:700;padding:2px 8px;border-radius:999px;background:#f1f5f9;color:#475569}
.badge.in{background:var(--teal-soft);color:var(--teal-dark)}
.item-name{font-weight:700;font-size:14px;word-break:break-all;margin-top:4px}
.item-text{white-space:pre-wrap;word-break:break-word;background:#f8fafc;border:1px solid #e2e8f0;border-radius:10px;padding:9px 11px;margin:8px 0;font-size:13.5px;max-height:220px;overflow:auto}
.item-meta{font-size:12px;color:var(--muted);margin-top:4px;word-break:break-all}
.item-actions{display:flex;gap:8px;margin-top:10px;flex-wrap:wrap}
.toast{position:fixed;right:18px;bottom:18px;background:#0f172a;color:#fff;padding:10px 16px;border-radius:10px;font-size:13px;opacity:0;transform:translateY(10px);transition:.2s;pointer-events:none;z-index:99;max-width:340px}
.toast.show{opacity:1;transform:translateY(0)}
.foot-hint{margin-top:10px;font-size:12px;color:var(--muted)}
</style>
</head>
<body>
<div class="app">
  <div class="topbar">
    <div class="brand">
      <div class="logo">SG</div>
      <div>
        <h1>SG-Drop 免网卡互传</h1>
        <div class="sub">SG-DUCK 串口 / 蓝牙直连 · 零新增网卡 · 双向文件与文字</div>
      </div>
    </div>
    <div class="pills">
      <span class="pill">本机：<strong id="meName">连接中...</strong></span>
      <span class="pill"><span class="dot" id="peerDot"></span><span id="peerStatus">检测对端...</span></span>
    </div>
  </div>

  <div class="grid">
    <!-- 左侧：发送区 -->
    <div class="card">
      <div class="card-head">
        <h2 class="card-title">发送给对方</h2>
        <span class="badge" id="targetLabel">--</span>
      </div>

      <div class="peer-box">
        <div class="peer-info">
          <div class="peer-avatar" id="peerAvatar">--</div>
          <div>
            <div class="peer-name" id="peerName">--</div>
            <div class="peer-meta" id="peerMeta">等待连接状态...</div>
          </div>
        </div>
        <span class="badge in">直连通道</span>
      </div>

      <div class="dropzone" id="dropzone">
        <div class="icon">📁</div>
        <div class="main">点击选择文件，或拖拽到这里</div>
        <div class="hint">支持多文件发送、Ctrl+V 直接粘贴截图 · 128 KB 分片传输</div>
        <input type="file" id="fileInput" multiple style="display:none">
      </div>

      <div class="progress-wrap" id="progressWrap">
        <div class="row" style="margin-top:0">
          <strong id="progressName" style="font-size:13px;word-break:break-all">准备传输...</strong>
          <button class="btn btn-danger btn-sm" id="cancelBtn" type="button">取消</button>
        </div>
        <div class="progress-bar-bg"><div class="progress-bar" id="progressBar"></div></div>
        <div class="progress-meta">
          <span id="progressPct">0%</span>
          <span id="progressSpeed">-- KB/s</span>
        </div>
      </div>

      <div class="text-box">
        <textarea id="textInput" placeholder="输入或粘贴要发给对方的文字 / 命令 / 链接（Ctrl + Enter 快速发送）"></textarea>
        <div class="row">
          <span class="foot-hint" style="margin:0" id="inboxHint"></span>
          <button class="btn btn-primary" id="sendTextBtn" type="button">发送文字</button>
        </div>
      </div>
    </div>

    <!-- 右侧：接收与传输记录 -->
    <div class="card">
      <div class="card-head">
        <h2 class="card-title">接收与传输记录 <span class="badge" id="countBadge">0</span></h2>
        <div style="display:flex;align-items:center;gap:10px;flex-wrap:wrap">
          <label class="switch" title="收到对方发来的新文件时自动触发浏览器下载">
            <input type="checkbox" id="autoSaveChk"> 自动下载新文件
          </label>
          <button class="btn btn-ghost btn-sm" id="clearBtn" type="button">清空记录</button>
        </div>
      </div>
      <div class="list" id="itemList">
        <div class="empty">暂无记录。拖入文件或发送文字，两边网页会自动同步。</div>
      </div>
    </div>
  </div>
</div>
<div class="toast" id="toast"></div>

<script>
(() => {
  const $ = id => document.getElementById(id);
  let state = { rev: 0, me: null, peer: null, chunkSize: 131072, items: [] };
  let uploading = false;
  let cancelFlag = false;
  let activeUploadId = null;
  let activeUploadCtrl = null;
  let seenIncomingIds = new Set();
  let initialized = false;

  const autoSaveKey = "sg_drop_auto_save";
  try { $("autoSaveChk").checked = localStorage.getItem(autoSaveKey) === "1"; } catch (_) {}
  $("autoSaveChk").addEventListener("change", () => {
    try { localStorage.setItem(autoSaveKey, $("autoSaveChk").checked ? "1" : "0"); } catch (_) {}
    toast($("autoSaveChk").checked ? "已开启：收到对方文件将自动下载" : "已关闭自动下载，收到文件需手动点击保存");
  });

  function toast(msg) {
    const el = $("toast");
    el.textContent = msg;
    el.classList.add("show");
    clearTimeout(el._t);
    el._t = setTimeout(() => el.classList.remove("show"), 2600);
  }

  function fmtTime(ts) {
    const d = new Date(ts * 1000);
    const p = n => String(n).padStart(2, "0");
    return `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
  }

  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, c => ({ "&":"&amp;","<":"&lt;",">":"&gt;",'"':"&quot;","'":"&#39;" }[c]));
  }

  function updatePeerUI(online) {
    const peer = state.peer || { name: "--" };
    $("peerDot").className = "dot" + (online ? " online" : "");
    $("peerStatus").textContent = online ? `${peer.name} 在线` : `${peer.name} 未打开网页（可离线投递）`;
    $("peerMeta").textContent = online ? "对方网页已打开，发送后实时同步" : "对方未开网页也可先发，对方打开即可接收";
  }

  function renderItems(items) {
    state.items = items || [];
    $("countBadge").textContent = String(state.items.length);
    const list = $("itemList");
    if (!state.items.length) {
      initialized = true;
      list.innerHTML = '<div class="empty">暂无记录。拖入文件或发送文字，两边网页会自动同步。</div>';
      return;
    }

    // 检查新到达的对方消息/文件
    if (initialized) {
      for (const it of state.items) {
        if (it.direction === "in" && !seenIncomingIds.has(it.id)) {
          seenIncomingIds.add(it.id);
          if (it.kind === "file") {
            toast(`收到 ${it.fromName} 发来的文件：${it.filename}`);
            if ($("autoSaveChk").checked && state.me && state.me.role === "remote") {
              triggerDownload(it.id);
            }
          } else {
            toast(`收到 ${it.fromName} 发来的文字`);
          }
        }
      }
    } else {
      for (const it of state.items) {
        if (it.direction === "in") seenIncomingIds.add(it.id);
      }
      initialized = true;
    }

    list.innerHTML = state.items.map(it => {
      const isIn = it.direction === "in";
      const dirText = isIn ? `来自 ${escapeHtml(it.fromName)}` : `发给 ${escapeHtml(it.toName)}`;
      if (it.kind === "text") {
        return `
          <div class="item ${isIn ? "incoming" : "outgoing"}">
            <div class="item-top">
              <span class="badge ${isIn ? "in" : ""}">${dirText} · 文字</span>
              <span class="item-meta" style="margin:0">${fmtTime(it.createdAt)}</span>
            </div>
            <div class="item-text">${escapeHtml(it.text)}</div>
            <div class="item-actions">
              <button class="btn btn-primary btn-sm" data-copy="${it.id}">复制文字</button>
              <button class="btn btn-ghost btn-sm" data-del="${it.id}">删除</button>
            </div>
          </div>`;
      }
      const saveBtnLabel = isIn ? "接收 / 下载保存" : "下载副本";
      const hashShort = it.sha256 ? ` · SHA256:${it.sha256.slice(0, 8)}` : "";
      return `
        <div class="item ${isIn ? "incoming" : "outgoing"}">
          <div class="item-top">
            <span class="badge ${isIn ? "in" : ""}">${dirText} · 文件</span>
            <span class="item-meta" style="margin:0">${fmtTime(it.createdAt)}</span>
          </div>
          <div class="item-name">📄 ${escapeHtml(it.filename)}</div>
          <div class="item-meta">${escapeHtml(it.sizeText)}${hashShort}</div>
          ${it.savedHint ? `<div class="item-meta">${escapeHtml(it.savedHint)}</div>` : ""}
          <div class="item-actions">
            <a class="btn btn-primary btn-sm" href="/api/download/${encodeURIComponent(it.id)}" download="${escapeHtml(it.filename)}">${saveBtnLabel}</a>
            <button class="btn btn-ghost btn-sm" data-del="${escapeHtml(it.id)}">移除记录</button>
          </div>
        </div>`;
    }).join("");
  }

  function triggerDownload(itemId) {
    const a = document.createElement("a");
    a.href = `/api/download/${itemId}`;
    a.style.display = "none";
    document.body.appendChild(a);
    a.click();
    setTimeout(() => a.remove(), 1000);
  }

  $("itemList").addEventListener("click", async e => {
    const copyBtn = e.target.closest("[data-copy]");
    if (copyBtn) {
      const it = state.items.find(x => x.id === copyBtn.dataset.copy);
      if (!it) return;
      try {
        await navigator.clipboard.writeText(it.text);
        toast("已复制到剪贴板");
      } catch {
        const ta = document.createElement("textarea");
        ta.value = it.text;
        document.body.appendChild(ta);
        ta.select();
        document.execCommand("copy");
        ta.remove();
        toast("已复制到剪贴板");
      }
      return;
    }
    const delBtn = e.target.closest("[data-del]");
    if (delBtn) {
      await fetch(`/api/items/${delBtn.dataset.del}`, { method: "DELETE" });
      await pollOnce(true);
    }
  });

  async function initLoad() {
    const res = await fetch("/api/info", { cache: "no-store" });
    const data = await res.json();
    state.rev = data.rev;
    state.me = data.me;
    state.peer = data.peer;
    state.chunkSize = data.chunkSize || 131072;

    $("meName").textContent = data.me.name;
    $("peerName").textContent = data.peer.name;
    $("targetLabel").textContent = `发往 ${data.peer.name}`;
    $("peerAvatar").textContent = data.peer.name.slice(0, 3);
    if (data.me.role === "local") {
      $("inboxHint").textContent = `收件自动存至：${data.inboxDir}`;
      // 目标机本机收到的文件后端已经直接存到 inbox，不需要浏览器重复自动下载
      $("autoSaveChk").parentElement.style.display = "none";
    } else {
      $("inboxHint").textContent = `发出的文件将直接保存到 ${data.peer.name} 收件箱`;
    }
    updatePeerUI(data.peer.online);
    renderItems(data.items);
  }

  async function pollOnce(force = false) {
    try {
      const rev = force ? 0 : state.rev;
      const res = await fetch(`/api/poll?rev=${rev}`, { cache: "no-store" });
      if (!res.ok) return;
      const data = await res.json();
      updatePeerUI(data.peerOnline);
      if (data.changed) {
        state.rev = data.rev;
        renderItems(data.items);
      }
    } catch {
      $("peerDot").className = "dot";
      $("peerStatus").textContent = "通道连接中断，重连中...";
    }
  }

  async function pollLoop() {
    try {
      await initLoad();
    } catch {
      $("meName").textContent = "等待服务...";
    }
    while (true) {
      await new Promise(r => setTimeout(r, uploading ? 4000 : 2000));
      if (!state.me) {
        try { await initLoad(); } catch {}
      } else {
        await pollOnce(false);
      }
    }
  }

  async function sha256Hex(file) {
    if (!window.crypto || !window.crypto.subtle || file.size > 64 * 1024 * 1024) return "";
    try {
      const buf = await file.arrayBuffer();
      const digest = await crypto.subtle.digest("SHA-256", buf);
      return Array.from(new Uint8Array(digest)).map(b => b.toString(16).padStart(2, "0")).join("");
    } catch {
      return "";
    }
  }

  async function uploadSingleFile(file, idx, total) {
    const startTs = performance.now();
    $("progressWrap").style.display = "block";
    $("progressName").textContent = `[${idx}/${total}] 正在发送：${file.name}`;
    $("progressBar").style.width = "0%";
    $("progressPct").textContent = "0%";
    $("progressSpeed").textContent = "准备中...";

    const initRes = await fetch("/api/upload/init", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ filename: file.name, size: file.size })
    });
    if (!initRes.ok) throw new Error(await initRes.text());
    const initData = await initRes.json();
    activeUploadId = initData.uploadId;
    const chunkSize = initData.chunkSize || state.chunkSize;

    try {
      let offset = 0;
      while (offset < file.size) {
        if (cancelFlag) {
          throw new Error("已取消传输");
        }
        const slice = file.slice(offset, offset + chunkSize);
        const buf = await slice.arrayBuffer();

        let ok = false;
        let lastErr = null;
        for (let attempt = 1; attempt <= 3; attempt++) {
          if (cancelFlag) break;
          const ctrl = new AbortController();
          activeUploadCtrl = ctrl;
          const timer = setTimeout(() => ctrl.abort(), 60000);
          try {
            const r = await fetch(`/api/upload/chunk?id=${encodeURIComponent(activeUploadId)}&offset=${offset}`, {
              method: "POST",
              headers: { "Content-Type": "application/octet-stream" },
              body: buf,
              signal: ctrl.signal
            });
            clearTimeout(timer);
            if (!r.ok) throw new Error(`HTTP ${r.status}`);
            ok = true;
            break;
          } catch (err) {
            clearTimeout(timer);
            lastErr = err;
            if (cancelFlag) break;
            await new Promise(r => setTimeout(r, 800 * attempt));
          } finally {
            if (activeUploadCtrl === ctrl) activeUploadCtrl = null;
          }
        }
        if (cancelFlag) throw new Error("已取消传输");
        if (!ok) throw lastErr || new Error("分片上传失败");

        offset += buf.byteLength;
        const pct = file.size ? Math.min(100, (offset / file.size) * 100) : 100;
        const elapsed = Math.max(0.1, (performance.now() - startTs) / 1000);
        const kbps = (offset / 1024) / elapsed;
        const remain = kbps > 0 ? Math.max(0, ((file.size - offset) / 1024) / kbps) : 0;
        $("progressBar").style.width = `${pct.toFixed(1)}%`;
        $("progressPct").textContent = `${pct.toFixed(0)}% (${(offset / 1024).toFixed(0)} / ${(file.size / 1024).toFixed(0)} KB)`;
        $("progressSpeed").textContent = `${kbps.toFixed(1)} KB/s · 剩 ${remain.toFixed(0)}s`;
      }

      if (cancelFlag) throw new Error("已取消传输");
      $("progressSpeed").textContent = "校验完整性...";
      const hash = await sha256Hex(file);
      if (cancelFlag) throw new Error("已取消传输");
      const finRes = await fetch("/api/upload/finish", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ uploadId: activeUploadId, sha256: hash })
      });
      if (!finRes.ok) throw new Error(await finRes.text());
      activeUploadId = null;
    } catch (err) {
      if (activeUploadId) {
        const cid = activeUploadId;
        activeUploadId = null;
        await fetch(`/api/upload/cancel?id=${encodeURIComponent(cid)}`, { method: "POST" }).catch(() => {});
      }
      throw cancelFlag ? new Error("已取消传输") : err;
    }
  }

  async function handleFiles(fileList) {
    const files = Array.from(fileList || []).filter(Boolean);
    if (!files.length) return;
    if (uploading) { toast("正在发送文件，请等待当前任务完成"); return; }
    uploading = true;
    cancelFlag = false;
    try {
      for (let i = 0; i < files.length; i++) {
        await uploadSingleFile(files[i], i + 1, files.length);
      }
      toast(`已发送 ${files.length} 个文件`);
      await pollOnce(true);
    } catch (err) {
      toast(String(err.message || err));
    } finally {
      uploading = false;
      activeUploadId = null;
      activeUploadCtrl = null;
      $("progressWrap").style.display = "none";
      $("fileInput").value = "";
    }
  }

  $("cancelBtn").addEventListener("click", () => {
    cancelFlag = true;
    if (activeUploadCtrl) {
      try { activeUploadCtrl.abort(); } catch (_) {}
    }
  });

  const dz = $("dropzone");
  dz.addEventListener("click", () => $("fileInput").click());
  $("fileInput").addEventListener("change", e => handleFiles(e.target.files));
  ["dragenter", "dragover"].forEach(ev => dz.addEventListener(ev, e => { e.preventDefault(); dz.classList.add("drag"); }));
  ["dragleave", "drop"].forEach(ev => dz.addEventListener(ev, e => { e.preventDefault(); dz.classList.remove("drag"); }));
  dz.addEventListener("drop", e => handleFiles(e.dataTransfer.files));

  // 支持直接 Ctrl+V 粘贴截图/文件发送
  document.addEventListener("paste", e => {
    const items = e.clipboardData && e.clipboardData.items;
    if (!items) return;
    const files = [];
    for (const it of items) {
      if (it.kind === "file") {
        const f = it.getAsFile();
        if (f) {
          const named = f.name && f.name !== "image.png" ? f : new File([f], `screenshot_${Date.now()}.png`, { type: f.type || "image/png" });
          files.push(named);
        }
      }
    }
    if (files.length) {
      e.preventDefault();
      handleFiles(files);
    }
  });

  async function sendText() {
    const text = $("textInput").value.trim();
    if (!text) return;
    $("sendTextBtn").disabled = true;
    try {
      const res = await fetch("/api/text", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ text })
      });
      if (!res.ok) throw new Error(await res.text());
      $("textInput").value = "";
      toast("文字已发送");
      await pollOnce(true);
    } catch (err) {
      toast("发送失败：" + (err.message || err));
    } finally {
      $("sendTextBtn").disabled = false;
    }
  }

  $("sendTextBtn").addEventListener("click", sendText);
  $("textInput").addEventListener("keydown", e => {
    if ((e.ctrlKey || e.metaKey) && e.key === "Enter") {
      e.preventDefault();
      sendText();
    }
  });

  $("clearBtn").addEventListener("click", async () => {
    if (!confirm("确认清空页面传输记录？（已保存到本地收件箱的文件不会被删除）")) return;
    await fetch("/api/items", { method: "DELETE" });
    await pollOnce(true);
    toast("记录已清空");
  });

  pollLoop();
})();
</script>
</body>
</html>
"""

HTML_BYTES = HTML_PAGE.encode("utf-8")
HTML_ETAG = '"' + hashlib.md5(HTML_BYTES).hexdigest()[:16] + '"'


def _extract_cookie(header: str, name: str) -> str:
    prefix = f"{name}="
    for part in (header or "").split(";"):
        part = part.strip()
        if part.startswith(prefix):
            return part[len(prefix):]
    return ""


def make_handler(
    store: DropStore,
    role: str,
    auth_token: str = "",
    no_remote_delete: bool = False,
):
    session_cookie_val = secrets.token_hex(16) if auth_token else ""

    class DropHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        timeout = 65

        def log_message(self, format: str, *args: Any) -> None:
            return

        def _send_json(self, obj: Any, status: int = HTTPStatus.OK) -> None:
            raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(raw)

        def _send_err(self, status: int, msg: str) -> None:
            self._send_json({"ok": False, "error": msg}, status=status)

        def _is_token_authorized(self) -> bool:
            if not auth_token:
                return True
            hdr = (self.headers.get("X-SG-Drop-Token") or "").strip()
            if hdr and hmac.compare_digest(hdr, auth_token):
                return True
            authz = (self.headers.get("Authorization") or "").strip()
            if authz.lower().startswith("bearer "):
                cand = authz[7:].strip()
                if cand and hmac.compare_digest(cand, auth_token):
                    return True
            ck = _extract_cookie(self.headers.get("Cookie") or "", "SG_DROP_SESSION")
            if ck and session_cookie_val and hmac.compare_digest(ck, session_cookie_val):
                return True
            return False

        def _check_security(self, require_json: bool = False, require_auth: bool = True) -> bool:
            host = (self.headers.get("Host") or "").strip()
            if not _ALLOWED_HOST_RE.match(host):
                self._send_err(HTTPStatus.FORBIDDEN, "Forbidden Host")
                return False
            origin = self.headers.get("Origin")
            if origin is not None and not _ALLOWED_ORIGIN_RE.match(origin.strip()):
                self._send_err(HTTPStatus.FORBIDDEN, "Forbidden Origin")
                return False
            if require_auth and not self._is_token_authorized():
                self._send_err(HTTPStatus.UNAUTHORIZED, "Unauthorized: valid X-SG-Drop-Token or session required")
                return False
            if require_json:
                ctype = (self.headers.get("Content-Type") or "").strip().lower()
                if not ctype.startswith("application/json"):
                    self._send_err(
                        HTTPStatus.UNSUPPORTED_MEDIA_TYPE,
                        "Content-Type must be application/json",
                    )
                    return False
            return True

        def _read_body(self, max_bytes: int = 8 * 1024 * 1024) -> bytes:
            length = int(self.headers.get("Content-Length", "0"))
            if length < 0 or length > max_bytes:
                raise ValueError(f"请求体过大: {length}")
            if length == 0:
                return b""
            buf = bytearray()
            while len(buf) < length:
                chunk = self.rfile.read(length - len(buf))
                if not chunk:
                    raise EOFError(f"请求体提前结束: expected={length}, got={len(buf)}")
                buf.extend(chunk)
            return bytes(buf)

        def do_HEAD(self) -> None:
            if not self._check_security():
                return
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path

            if path == "/health":
                self._send_json({"ok": True, "role": role, "version": VERSION})
                return

            if path.startswith("/api/download/"):
                item_id = path.split("/api/download/", 1)[1].strip("/")
                self._serve_download(item_id, head_only=True)
                return

            self._send_err(HTTPStatus.NOT_FOUND, "Not Found")

        def do_GET(self) -> None:
            parsed_pre = urllib.parse.urlsplit(self.path)
            is_public_ui = parsed_pre.path in ("/", "/index.html", "/health")
            if not self._check_security(require_auth=not is_public_ui):
                return
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)

            if path in ("/", "/index.html"):
                if self.headers.get("If-None-Match") == HTML_ETAG:
                    self.send_response(HTTPStatus.NOT_MODIFIED)
                    self.send_header("ETag", HTML_ETAG)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(HTML_BYTES)))
                self.send_header("ETag", HTML_ETAG)
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
                self.wfile.write(HTML_BYTES)
                return

            if path == "/api/info":
                self._send_json(store.get_snapshot(role))
                return

            if path == "/api/poll":
                try:
                    rev = int(qs.get("rev", ["0"])[0])
                except ValueError:
                    rev = 0
                self._send_json(store.poll(role, rev))
                return

            if path.startswith("/api/download/"):
                item_id = path.split("/api/download/", 1)[1].strip("/")
                self._serve_download(item_id, head_only=False)
                return

            if path == "/health":
                self._send_json({"ok": True, "role": role, "version": VERSION})
                return

            self._send_err(HTTPStatus.NOT_FOUND, "Not Found")

        def _serve_download(self, item_id: str, head_only: bool = False) -> None:
            it = store.get_file_item(item_id)
            if not it:
                self._send_err(HTTPStatus.NOT_FOUND, "文件记录不存在")
                return
            fpath = Path(it["path"])
            if not fpath.is_file():
                self._send_err(HTTPStatus.NOT_FOUND, "文件已不存在于磁盘")
                return

            file_size = fpath.stat().st_size
            start = 0
            end = file_size - 1
            status = HTTPStatus.OK

            range_hdr = self.headers.get("Range")
            if range_hdr and range_hdr.startswith("bytes="):
                try:
                    part = range_hdr[6:].split(",")[0].strip()
                    s_str, e_str = part.split("-", 1)
                    if file_size == 0:
                        self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                        self.send_header("Content-Range", "bytes */0")
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    if s_str:
                        start = int(s_str)
                        end = int(e_str) if e_str else file_size - 1
                        if start < 0 or start >= file_size or start > end:
                            self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                            self.send_header("Content-Range", f"bytes */{file_size}")
                            self.send_header("Content-Length", "0")
                            self.end_headers()
                            return
                        end = min(end, file_size - 1)
                    else:
                        suffix_len = int(e_str)
                        if suffix_len <= 0:
                            self.send_response(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE)
                            self.send_header("Content-Range", f"bytes */{file_size}")
                            self.send_header("Content-Length", "0")
                            self.end_headers()
                            return
                        start = max(0, file_size - suffix_len)
                        end = file_size - 1
                    status = HTTPStatus.PARTIAL_CONTENT
                except ValueError:
                    start, end, status = 0, file_size - 1, HTTPStatus.OK

            length = max(0, end - start + 1) if file_size > 0 else 0
            fname = it["filename"]
            ascii_name = re.sub(r"[^A-Za-z0-9._-]", "_", fname) or "download.bin"
            utf8_name = urllib.parse.quote(fname, safe="")

            self.send_response(status)
            self.send_header("Content-Type", it.get("mime") or "application/octet-stream")
            self.send_header(
                "Content-Disposition",
                f'attachment; filename="{ascii_name}"; filename*=UTF-8\'\'{utf8_name}',
            )
            self.send_header("Accept-Ranges", "bytes")
            if status == HTTPStatus.PARTIAL_CONTENT:
                self.send_header("Content-Range", f"bytes {start}-{end}/{file_size}")
            self.send_header("Content-Length", str(length))
            self.end_headers()

            if head_only:
                return

            if length > 0:
                try:
                    with open(fpath, "rb") as fp:
                        fp.seek(start)
                        remaining = length
                        while remaining > 0:
                            chunk = fp.read(min(65536, remaining))
                            if not chunk:
                                break
                            self.wfile.write(chunk)
                            remaining -= len(chunk)
                    store.mark_acked(item_id)
                except (BrokenPipeError, ConnectionResetError, TimeoutError, socket.timeout, OSError):
                    self.close_connection = True

        def do_POST(self) -> None:
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)

            require_json = path in ("/api/auth", "/api/text", "/api/upload/init", "/api/upload/finish")
            if not self._check_security(require_json=require_json, require_auth=(path != "/api/auth")):
                return

            try:
                if path == "/api/auth":
                    body = json.loads(self._read_body(max_bytes=4096).decode("utf-8"))
                    tok = str(body.get("token", "") or "")
                    if not auth_token or hmac.compare_digest(tok, auth_token):
                        raw = json.dumps({"ok": True}).encode("utf-8")
                        self.send_response(HTTPStatus.OK)
                        self.send_header("Content-Type", "application/json; charset=utf-8")
                        self.send_header("Content-Length", str(len(raw)))
                        self.send_header("Cache-Control", "no-store")
                        if session_cookie_val:
                            self.send_header("Set-Cookie", f"SG_DROP_SESSION={session_cookie_val}; Path=/; HttpOnly; SameSite=Strict")
                        self.end_headers()
                        self.wfile.write(raw)
                        return
                    self._send_err(HTTPStatus.UNAUTHORIZED, "Invalid token")
                    return

                if path == "/api/text":
                    body = json.loads(self._read_body().decode("utf-8"))
                    item = store.add_text(role, str(body.get("text", "")))
                    self._send_json({"ok": True, "item": item})
                    return

                if path == "/api/upload/init":
                    body = json.loads(self._read_body().decode("utf-8"))
                    res = store.init_upload(
                        role,
                        str(body.get("filename", "file.bin")),
                        int(body.get("size", 0)),
                    )
                    self._send_json({"ok": True, **res})
                    return

                if path == "/api/upload/chunk":
                    upload_id = qs.get("id", [""])[0]
                    offset = int(qs.get("offset", ["0"])[0])
                    data = self._read_body(max_bytes=4 * 1024 * 1024)
                    res = store.append_chunk(upload_id, offset, data, role=role)
                    self._send_json({"ok": True, **res})
                    return

                if path == "/api/upload/finish":
                    body = json.loads(self._read_body().decode("utf-8"))
                    item = store.finish_upload(
                        str(body.get("uploadId", "")),
                        str(body.get("sha256", "")),
                        role=role,
                    )
                    self._send_json({"ok": True, "item": item})
                    return

                if path == "/api/upload/cancel":
                    upload_id = qs.get("id", [""])[0]
                    store.cancel_upload(upload_id, role=role)
                    self._send_json({"ok": True})
                    return

                self._send_err(HTTPStatus.NOT_FOUND, "Not Found")
            except PermissionError as exc:
                self._send_err(HTTPStatus.FORBIDDEN, str(exc))
            except EOFError as exc:
                self.close_connection = True
                try:
                    self._send_err(HTTPStatus.BAD_REQUEST, str(exc))
                except OSError:
                    pass
            except (TimeoutError, socket.timeout):
                self.close_connection = True
                try:
                    self._send_err(HTTPStatus.REQUEST_TIMEOUT, "请求超时")
                except OSError:
                    pass
            except (BrokenPipeError, ConnectionResetError):
                self.close_connection = True
            except (ValueError, KeyError, json.JSONDecodeError) as exc:
                self._send_err(HTTPStatus.BAD_REQUEST, str(exc))
            except Exception as exc:
                self._send_err(HTTPStatus.INTERNAL_SERVER_ERROR, str(exc))

        def do_DELETE(self) -> None:
            if not self._check_security():
                return
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            try:
                if path == "/api/items":
                    if no_remote_delete and role == "remote":
                        self._send_err(HTTPStatus.FORBIDDEN, "远端无权清空本机记录")
                        return
                    store.clear_items()
                    self._send_json({"ok": True})
                    return
                if path.startswith("/api/items/"):
                    item_id = path.split("/api/items/", 1)[1].strip("/")
                    ok = store.delete_item(
                        item_id,
                        delete_disk=False,
                        caller_role=role,
                        restrict_remote=no_remote_delete,
                    )
                    self._send_json({"ok": ok})
                    return
            except PermissionError as exc:
                self._send_err(HTTPStatus.FORBIDDEN, str(exc))
                return
            self._send_err(HTTPStatus.NOT_FOUND, "Not Found")

    return DropHandler


class ReusableThreadingHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True


def _raw_http_request(port: int, raw: bytes) -> bytes:
    with socket.create_connection(("127.0.0.1", port), timeout=5.0) as sock:
        sock.sendall(raw)
        sock.shutdown(socket.SHUT_WR)
        resp = bytearray()
        while True:
            chunk = sock.recv(4096)
            if not chunk:
                break
            resp.extend(chunk)
    return bytes(resp)


def run_selftest() -> None:
    print("=== 运行 SG-Drop 自检 ===")
    with tempfile.TemporaryDirectory() as td:
        store = DropStore(Path(td) / "inbox", local_name="LocalTest", remote_name="RemoteTest")
        srv_local = ReusableThreadingHTTPServer(("127.0.0.1", 0), make_handler(store, "local"))
        srv_remote = ReusableThreadingHTTPServer(("127.0.0.1", 0), make_handler(store, "remote"))
        local_port = srv_local.server_address[1]
        remote_port = srv_remote.server_address[1]
        t_local = threading.Thread(target=srv_local.serve_forever, daemon=True)
        t_remote = threading.Thread(target=srv_remote.serve_forever, daemon=True)
        t_local.start()
        t_remote.start()
        try:
            # 1) Truncated chunk EOF + retry recovery + oversize rejection
            payload = os.urandom(2048)
            sha_hex = hashlib.sha256(payload).hexdigest()

            conn = HTTPConnection("127.0.0.1", remote_port, timeout=5)
            conn.request(
                "POST",
                "/api/upload/init",
                body=json.dumps({"filename": "retry_test.bin", "size": len(payload)}).encode("utf-8"),
                headers={"Host": "127.0.0.1", "Content-Type": "application/json"},
            )
            r = conn.getresponse()
            init_body = json.loads(r.read().decode("utf-8"))
            assert r.status == 200 and init_body.get("ok"), f"init failed: {r.status} {init_body}"
            uid = init_body["uploadId"]
            conn.close()

            # Send truncated first chunk (claims 1024 bytes, closes write side after 400 bytes)
            trunc_req = (
                f"POST /api/upload/chunk?id={uid}&offset=0 HTTP/1.1\r\n"
                f"Host: 127.0.0.1:{remote_port}\r\n"
                f"Content-Type: application/octet-stream\r\n"
                f"Content-Length: 1024\r\n"
                f"Connection: close\r\n\r\n"
            ).encode("ascii") + payload[:400]
            trunc_resp = _raw_http_request(remote_port, trunc_req)
            assert b"400" in trunc_resp.splitlines()[0], f"expected 400 on truncated chunk, got: {trunc_resp[:120]!r}"
            assert store._uploads[uid]["received"] == 0, "truncated chunk must not advance received"

            # Retry full chunk 0 -> succeeds
            conn = HTTPConnection("127.0.0.1", remote_port, timeout=5)
            conn.request(
                "POST",
                f"/api/upload/chunk?id={uid}&offset=0",
                body=payload[:1024],
                headers={"Host": "127.0.0.1", "Content-Type": "application/octet-stream"},
            )
            r = conn.getresponse()
            body0 = json.loads(r.read().decode("utf-8"))
            assert r.status == 200 and body0["received"] == 1024, f"retry chunk0 failed: {r.status} {body0}"

            # Oversize chunk beyond declared size -> rejected 400
            conn.request(
                "POST",
                f"/api/upload/chunk?id={uid}&offset=1024",
                body=b"X" * 1500,
                headers={"Host": "127.0.0.1", "Content-Type": "application/octet-stream"},
            )
            r = conn.getresponse()
            _ = r.read()
            assert r.status == 400, f"oversize chunk should be rejected, got {r.status}"

            # Second chunk + finish
            conn.request(
                "POST",
                f"/api/upload/chunk?id={uid}&offset=1024",
                body=payload[1024:],
                headers={"Host": "127.0.0.1", "Content-Type": "application/octet-stream"},
            )
            r = conn.getresponse()
            body1 = json.loads(r.read().decode("utf-8"))
            assert r.status == 200 and body1["received"] == 2048

            conn.request(
                "POST",
                "/api/upload/finish",
                body=json.dumps({"uploadId": uid, "sha256": sha_hex}).encode("utf-8"),
                headers={"Host": "127.0.0.1", "Content-Type": "application/json"},
            )
            r = conn.getresponse()
            fin = json.loads(r.read().decode("utf-8"))
            assert r.status == 200 and fin.get("ok"), f"finish failed: {r.status} {fin}"
            item_id = fin["item"]["id"]
            conn.close()
            print("[PASS] 分片半截 EOF 不提交 + 重试恢复 + 越界拒绝测试通过")

            # 2) Host / Origin / Content-Type security checks
            # Allow bare Host: 127.0.0.1 (Flutter client)
            raw_ok = _raw_http_request(
                remote_port,
                b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
            )
            assert b"200" in raw_ok.splitlines()[0], f"bare Host 127.0.0.1 rejected: {raw_ok[:120]!r}"

            # Reject evil Host
            raw_bad_host = _raw_http_request(
                remote_port,
                b"GET /api/info HTTP/1.1\r\nHost: evil.example.com:8088\r\nConnection: close\r\n\r\n",
            )
            assert b"403" in raw_bad_host.splitlines()[0], f"bad Host not rejected: {raw_bad_host[:120]!r}"

            # Reject evil Origin
            raw_bad_origin = _raw_http_request(
                remote_port,
                f"GET /api/info HTTP/1.1\r\nHost: 127.0.0.1:{remote_port}\r\nOrigin: https://evil.example.com\r\nConnection: close\r\n\r\n".encode("ascii"),
            )
            assert b"403" in raw_bad_origin.splitlines()[0], f"bad Origin not rejected: {raw_bad_origin[:120]!r}"

            # Allow localhost Origin
            raw_ok_origin = _raw_http_request(
                remote_port,
                f"GET /health HTTP/1.1\r\nHost: localhost:{remote_port}\r\nOrigin: http://localhost:{remote_port}\r\nConnection: close\r\n\r\n".encode("ascii"),
            )
            assert b"200" in raw_ok_origin.splitlines()[0], f"valid Origin rejected: {raw_ok_origin[:120]!r}"

            # Reject non-JSON Content-Type on JSON POST endpoints
            for ep in ("/api/text", "/api/upload/init", "/api/upload/finish"):
                conn = HTTPConnection("127.0.0.1", remote_port, timeout=5)
                conn.request(
                    "POST",
                    ep,
                    body=b'{"text":"csrf"}',
                    headers={"Host": f"127.0.0.1:{remote_port}", "Content-Type": "text/plain"},
                )
                r = conn.getresponse()
                _ = r.read()
                conn.close()
                assert r.status == 415, f"{ep} accepted non-JSON Content-Type: {r.status}"
            print("[PASS] Host / Origin / Content-Type 安全校验测试通过")

            # 3) Range clamping + HEAD support
            conn = HTTPConnection("127.0.0.1", remote_port, timeout=5)
            conn.request("HEAD", "/health", headers={"Host": "127.0.0.1"})
            r = conn.getresponse()
            h_body = r.read()
            assert r.status == 200 and h_body == b"", f"HEAD /health failed: {r.status} {h_body!r}"

            conn.request("HEAD", f"/api/download/{item_id}", headers={"Host": "127.0.0.1"})
            r = conn.getresponse()
            d_head_body = r.read()
            assert r.status == 200 and d_head_body == b""
            assert int(r.getheader("Content-Length", "-1")) == len(payload)
            assert r.getheader("Accept-Ranges") == "bytes"

            conn.request(
                "GET",
                f"/api/download/{item_id}",
                headers={"Host": "127.0.0.1", "Range": "bytes=0-1048575"},
            )
            r = conn.getresponse()
            clamped = r.read()
            assert r.status == 206, f"expected 206 on clamped Range, got {r.status}"
            assert r.getheader("Content-Range") == f"bytes 0-{len(payload) - 1}/{len(payload)}"
            assert clamped == payload

            conn.request(
                "GET",
                f"/api/download/{item_id}",
                headers={"Host": "127.0.0.1", "Range": f"bytes={len(payload)}-{len(payload) + 100}"},
            )
            r = conn.getresponse()
            _ = r.read()
            assert r.status == 416, f"expected 416 when start >= size, got {r.status}"
            conn.close()
            print("[PASS] Range 越界截断 (RFC 9110) + HEAD 接口测试通过")

            # 4) MAX_ITEMS outbox eviction cleanup (evicts outbox files, preserves inbox files)
            inbox_item_path = Path(store.get_file_item(item_id)["path"])
            assert inbox_item_path.is_file()
            out_up = store.init_upload("local", "evict_me.bin", 16)
            store.append_chunk(out_up["uploadId"], 0, b"0123456789abcdef")
            out_item = store.finish_upload(out_up["uploadId"])
            out_path = Path(store.get_file_item(out_item["id"])["path"])
            assert out_path.is_file() and store.outbox_dir in out_path.parents

            for i in range(MAX_ITEMS):
                store.add_text("local", f"msg-{i}")
            assert not out_path.exists(), "evicted outbox file should be unlinked"
            assert inbox_item_path.is_file(), "evicted inbox file must remain on disk"
            print("[PASS] MAX_ITEMS 淘汰自动清理 outbox 临时文件（保留 inbox 文件）测试通过")

            # 5) Stale .part and _uploads pruning
            stale_up = store.init_upload("local", "abandoned.bin", 100)
            stale_uid = stale_up["uploadId"]
            stale_part = store._uploads[stale_uid]["tmp_path"]
            old_ts = time.time() - (STALE_UPLOAD_TTL + 120)
            store._uploads[stale_uid]["created_at"] = old_ts
            store._uploads[stale_uid]["updated_at"] = old_ts
            os.utime(stale_part, (old_ts, old_ts))

            orphan_part = store.tmp_dir / "orphan_stale.part"
            orphan_part.write_bytes(b"stale")
            os.utime(orphan_part, (old_ts, old_ts))

            fresh_up = store.init_upload("local", "fresh.bin", 100)
            fresh_part = store._uploads[fresh_up["uploadId"]]["tmp_path"]
            assert stale_uid not in store._uploads, "stale upload session should be pruned"
            assert not stale_part.exists(), "stale session .part should be deleted"
            assert not orphan_part.exists(), "orphan stale .part should be deleted"
            assert fresh_part.is_file(), "fresh .part should remain"
            store.cancel_upload(fresh_up["uploadId"])
            assert not fresh_part.exists()
            print("[PASS] 过期上传会话与残留 .part 文件清理测试通过")

            # 6) 跨角色上传会话劫持拦截（remote 不得 append/finish/cancel local 的 upload_id）
            loc_up = store.init_upload("local", "owned_by_local.bin", 16)
            loc_uid = loc_up["uploadId"]
            conn = HTTPConnection("127.0.0.1", remote_port, timeout=5)
            conn.request(
                "POST",
                f"/api/upload/chunk?id={loc_uid}&offset=0",
                body=b"0123456789abcdef",
                headers={"Host": f"127.0.0.1:{remote_port}", "Content-Type": "application/octet-stream"},
            )
            r = conn.getresponse()
            r.read()
            assert r.status == 403, f"expected 403 on cross-role chunk, got {r.status}"
            conn.close()
            conn = HTTPConnection("127.0.0.1", remote_port, timeout=5)
            conn.request(
                "POST",
                f"/api/upload/cancel?id={loc_uid}",
                headers={"Host": f"127.0.0.1:{remote_port}"},
            )
            r = conn.getresponse()
            r.read()
            assert r.status == 403, f"expected 403 on cross-role cancel, got {r.status}"
            conn.close()
            store.cancel_upload(loc_uid, role="local")
            print("[PASS] 跨角色上传会话隔离测试通过（403 拦截）")

            # 7) 可选 --auth-token 与 --no-remote-delete 保护测试
            srv_sec = ReusableThreadingHTTPServer(
                ("127.0.0.1", 0),
                make_handler(store, "remote", auth_token="DropTestTok_8888", no_remote_delete=True),
            )
            sec_port = srv_sec.server_address[1]
            t_sec = threading.Thread(target=srv_sec.serve_forever, daemon=True)
            t_sec.start()
            try:
                conn = HTTPConnection("127.0.0.1", sec_port, timeout=5)
                conn.request("GET", "/api/info", headers={"Host": f"127.0.0.1:{sec_port}"})
                r = conn.getresponse()
                r.read()
                assert r.status == 401, f"expected 401 without token, got {r.status}"
                conn.close()

                conn = HTTPConnection("127.0.0.1", sec_port, timeout=5)
                conn.request(
                    "GET",
                    "/api/info",
                    headers={"Host": f"127.0.0.1:{sec_port}", "X-SG-Drop-Token": "DropTestTok_8888"},
                )
                r = conn.getresponse()
                r.read()
                assert r.status == 200, f"expected 200 with token, got {r.status}"
                conn.close()

                conn = HTTPConnection("127.0.0.1", sec_port, timeout=5)
                conn.request(
                    "DELETE",
                    "/api/items",
                    headers={"Host": f"127.0.0.1:{sec_port}", "X-SG-Drop-Token": "DropTestTok_8888"},
                )
                r = conn.getresponse()
                r.read()
                assert r.status == 403, f"expected 403 on remote clear with no_remote_delete, got {r.status}"
                conn.close()
                if os.name != "nt" and store.state_file.exists():
                    assert (store.state_file.stat().st_mode & 0o777) == 0o600
            finally:
                srv_sec.shutdown()
                srv_sec.server_close()
            print("[PASS] 可选鉴权 --auth-token 与 --no-remote-delete 保护测试通过")
        finally:
            srv_local.shutdown()
            srv_remote.shutdown()
            srv_local.server_close()
            srv_remote.server_close()
    print("=== SG-Drop 自检全部通过 ===")


def main() -> None:
    parser = argparse.ArgumentParser(description="SG-Drop 双端仿 LocalSend 免网卡网页互传服务")
    parser.add_argument("--bind", default="127.0.0.1", help="监听地址（默认 127.0.0.1，零外网暴露）")
    parser.add_argument("--local-port", type=int, default=8088, help="本机浏览器访问端口（默认 8088）")
    parser.add_argument("--remote-port", type=int, default=8089, help="经串口桥暴露给对端的端口（默认 8089）")
    parser.add_argument("--local-name", default="Target", help="本机显示名称（默认 Target）")
    parser.add_argument("--remote-name", default="Peer", help="对端显示名称（默认 Peer）")
    parser.add_argument(
        "--inbox",
        default=str(Path(__file__).resolve().parent / "inbox"),
        help="收件箱保存目录（默认同目录 inbox/）",
    )
    parser.add_argument(
        "--auth-token",
        default=os.environ.get("SG_DROP_TOKEN", ""),
        help="可选访问口令（多用户主机建议启用；默认空以兼容零配置 BLE App 互传）",
    )
    parser.add_argument(
        "--no-remote-delete",
        action="store_true",
        help="禁止远端端口清空列表或删除本机创建的记录",
    )
    parser.add_argument("--selftest", action="store_true", help="运行免硬件自检并退出")
    args = parser.parse_args()

    if args.selftest:
        run_selftest()
        return

    store = DropStore(
        inbox_dir=Path(args.inbox),
        local_name=args.local_name,
        remote_name=args.remote_name,
    )

    srv_local = ReusableThreadingHTTPServer(
        (args.bind, args.local_port),
        make_handler(store, "local", auth_token=args.auth_token, no_remote_delete=args.no_remote_delete),
    )
    srv_remote = ReusableThreadingHTTPServer(
        (args.bind, args.remote_port),
        make_handler(store, "remote", auth_token=args.auth_token, no_remote_delete=args.no_remote_delete),
    )

    t_local = threading.Thread(target=srv_local.serve_forever, name="sg-drop-local", daemon=True)
    t_remote = threading.Thread(target=srv_remote.serve_forever, name="sg-drop-remote", daemon=True)
    t_local.start()
    t_remote.start()

    print(
        f"[sg-drop] v{VERSION} 已启动 | "
        f"{args.local_name}: http://{args.bind}:{args.local_port} | "
        f"{args.remote_name}(桥接目标): http://{args.bind}:{args.remote_port} | "
        f"收件箱: {store.inbox_dir}",
        flush=True,
    )

    stop_evt = threading.Event()

    def _on_signal(_signum: int, _frame: Any) -> None:
        stop_evt.set()

    signal.signal(signal.SIGINT, _on_signal)
    signal.signal(signal.SIGTERM, _on_signal)

    try:
        while not stop_evt.is_set():
            stop_evt.wait(0.5)
    finally:
        srv_local.shutdown()
        srv_remote.shutdown()
        srv_local.server_close()
        srv_remote.server_close()
        print("[sg-drop] 已安全退出。", flush=True)


if __name__ == "__main__":
    main()
