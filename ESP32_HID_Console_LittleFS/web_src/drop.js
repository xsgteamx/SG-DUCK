// ===================== Web-Native SG-Drop Client (USB / BLE 5.0 / Wi-Fi WS) =====================
// 与 tools/sg_serial_bridge.py (COBS + CRC32 + 滑动窗口 + MuxTunnel) 及 tools/sg_drop.py 完全协议兼容

const _DROP_CRC32_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    t[i] = c >>> 0;
  }
  return t;
})();

function dropCrc32(bytes) {
  let crc = 0xffffffff;
  for (let i = 0; i < bytes.length; i++) {
    crc = _DROP_CRC32_TABLE[(crc ^ bytes[i]) & 0xff] ^ (crc >>> 8);
  }
  return (crc ^ 0xffffffff) >>> 0;
}

function dropCobsEncode(data) {
  const out = [0];
  let codeIdx = 0;
  let code = 1;
  for (let i = 0; i < data.length; i++) {
    const b = data[i];
    if (b === 0) {
      out[codeIdx] = code;
      codeIdx = out.length;
      out.push(0);
      code = 1;
    } else {
      out.push(b);
      code++;
      if (code === 0xff) {
        out[codeIdx] = code;
        codeIdx = out.length;
        out.push(0);
        code = 1;
      }
    }
  }
  out[codeIdx] = code;
  return new Uint8Array(out);
}

function dropCobsDecode(data) {
  const out = [];
  let i = 0;
  const n = data.length;
  while (i < n) {
    const code = data[i];
    if (code === 0 || i + code > n) return null;
    i++;
    const end = i + code - 1;
    for (let j = i; j < end; j++) out.push(data[j]);
    i = end;
    if (code < 0xff && i < n) out.push(0);
  }
  return new Uint8Array(out);
}

function _concatChunks(chunks) {
  let total = 0;
  for (let i = 0; i < chunks.length; i++) total += chunks[i].length;
  const out = new Uint8Array(total);
  let off = 0;
  for (let i = 0; i < chunks.length; i++) {
    out.set(chunks[i], off);
    off += chunks[i].length;
  }
  return out;
}

class SgDropClient {
  constructor({ usbTx, bleTx, wifiTx, onLog, onStateChange }) {
    this.usbTx = usbTx;
    this.bleTx = bleTx;
    this.wifiTx = wifiTx;
    this.onLog = onLog || (() => {});
    this.onStateChange = onStateChange || (() => {});

    this.FT_DATA = 1;
    this.FT_ACK = 2;
    this.FT_RESET = 3;
    this.FT_RESET_ACK = 4;
    this.FT_PING = 5;
    this.FT_PONG = 6;

    this.MSG_OPEN = 1;
    this.MSG_OPEN_OK = 2;
    this.MSG_OPEN_ERR = 3;
    this.MSG_DATA = 4;
    this.MSG_CLOSE = 5;
    this.MSG_EOF = 6;

    this.active = false;
    this.linkMode = ""; // "ble" | "usb" | "ws"
    this.ws = null;

    this.maxFramePayload = 460;
    this.windowSize = 4;
    this.retxMs = 650;
    this.uploadChunkSize = 32 * 1024;
    this.downloadChunkSize = 64 * 1024;

    this.sessionId = 1;
    this.peerSessionId = 0;
    this.txNextSeq = 0;
    this.txUnackedSeq = 0;
    this.rxExpectedSeq = 0;
    this.nextStreamId = 1;

    this.txWindow = new Map();
    this.windowWaiters = [];
    this.resetWaiter = null;
    this.rxBuf = [];
    this.reasmChunks = [];
    this.streams = new Map();
    this.sendMsgChain = Promise.resolve();
    this.retxTimer = null;
    this.bytesTx = 0;
    this.bytesRx = 0;
  }

  get connected() {
    if (!this.active) return false;
    if (this.linkMode === "ble") return this.bleTx.connected;
    if (this.linkMode === "usb") return this.usbTx.bridgeActive;
    if (this.linkMode === "ws") return !!(this.ws && this.ws.readyState === WebSocket.OPEN);
    return false;
  }

  _packFrame(ftype, flags, seq, ack, sid, body) {
    const b = body || new Uint8Array(0);
    const raw = new Uint8Array(8 + b.length + 4);
    const dv = new DataView(raw.buffer);
    dv.setUint8(0, ftype);
    dv.setUint8(1, flags);
    dv.setUint16(2, seq & 0xffff, false);
    dv.setUint16(4, ack & 0xffff, false);
    dv.setUint16(6, sid & 0xffff, false);
    if (b.length) raw.set(b, 8);
    const crc = dropCrc32(raw.subarray(0, 8 + b.length));
    dv.setUint32(8 + b.length, crc, false);
    const enc = dropCobsEncode(raw);
    const wire = new Uint8Array(enc.length + 1);
    wire.set(enc, 0);
    wire[enc.length] = 0;
    return wire;
  }

  _rawWrite(wire) {
    if (!this.active) return;
    this.bytesTx += wire.length;
    if (this.linkMode === "ble") {
      this.bleTx.writeBridgeRaw(wire).catch((e) => {
        if (this.active) this.onLog("SG-Drop BLE 写入异常：" + e.message);
      });
    } else if (this.linkMode === "usb") {
      this.usbTx.writeRawBridge(wire).catch((e) => {
        if (this.active) this.onLog("SG-Drop USB 写入异常：" + e.message);
      });
    } else if (this.linkMode === "ws") {
      if (this.ws && this.ws.readyState === WebSocket.OPEN) {
        try { this.ws.send(wire); } catch (e) {
          if (this.active) this.onLog("SG-Drop WS 写入异常：" + e.message);
        }
      }
    }
  }

  _notifyWindowWaiters() {
    if (!this.windowWaiters.length) return;
    const list = this.windowWaiters.splice(0);
    list.forEach((fn) => fn());
  }

  async _waitWindowSlot(deadlineMs) {
    while (this.txWindow.size >= this.windowSize && this.connected) {
      const rem = deadlineMs - Date.now();
      if (rem <= 0) throw new Error("透传发送窗口超时（请确认目标机 sg-duck-bridge 运行中）");
      await new Promise((resolve) => {
        const t = setTimeout(() => {
          this.windowWaiters = this.windowWaiters.filter((x) => x !== done);
          resolve();
        }, Math.min(rem, 180));
        const done = () => { clearTimeout(t); resolve(); };
        this.windowWaiters.push(done);
      });
    }
    if (!this.connected) throw new Error("SG-Drop 透传通道已断开");
  }

  _sendReliable(payload, timeoutMs = 25000) {
    const p = this.sendMsgChain.catch(() => {}).then(async () => {
      const deadline = Date.now() + timeoutMs;
      let offset = 0;
      let first = true;
      while (true) {
        const end = Math.min(offset + this.maxFramePayload, payload.length);
        const chunk = payload.subarray(offset, end);
        offset = end;
        const more = offset < payload.length ? 1 : 0;
        const flags = more | (first ? 2 : 0);
        first = false;

        await this._waitWindowSlot(deadline);
        const seq = this.txNextSeq;
        this.txNextSeq = (this.txNextSeq + 1) & 0xffff;
        const wire = this._packFrame(this.FT_DATA, flags, seq, this.rxExpectedSeq, this.sessionId, chunk);
        this.txWindow.set(seq, { wire, sentAt: Date.now() });
        this._rawWrite(wire);
        if (!more) break;
      }
    });
    this.sendMsgChain = p;
    return p;
  }

  _sendMux(mtype, streamId, body) {
    const b = body || new Uint8Array(0);
    const msg = new Uint8Array(3 + b.length);
    msg[0] = mtype;
    msg[1] = (streamId >> 8) & 0xff;
    msg[2] = streamId & 0xff;
    if (b.length) msg.set(b, 3);
    return this._sendReliable(msg);
  }

  _onRawBytes(data) {
    if (!this.active || !data || !data.length) return;
    this.bytesRx += data.length;
    for (let i = 0; i < data.length; i++) {
      const b = data[i];
      if (b === 0) {
        if (this.rxBuf.length > 0) {
          const frame = new Uint8Array(this.rxBuf);
          this.rxBuf.length = 0;
          this._handleWireFrame(frame);
        }
      } else {
        this.rxBuf.push(b);
        if (this.rxBuf.length > 16384) this.rxBuf.length = 0;
      }
    }
  }

  _processAck(ack) {
    if (!this.txWindow.size) return;
    const inFlight = (this.txNextSeq - this.txUnackedSeq) & 0xffff;
    const advance = (ack - this.txUnackedSeq) & 0xffff;
    if (advance > 0 && advance <= inFlight) {
      for (const s of Array.from(this.txWindow.keys())) {
        if (((s - this.txUnackedSeq) & 0xffff) < advance) this.txWindow.delete(s);
      }
      this.txUnackedSeq = ack;
      this._notifyWindowWaiters();
    }
  }

  _handleWireFrame(encoded) {
    const decoded = dropCobsDecode(encoded);
    if (!decoded || decoded.length < 12) return;
    const bodyEnd = decoded.length - 4;
    const dv = new DataView(decoded.buffer, decoded.byteOffset, decoded.byteLength);
    const recvCrc = dv.getUint32(bodyEnd, false);
    const calcCrc = dropCrc32(decoded.subarray(0, bodyEnd));
    if (recvCrc !== calcCrc) return;

    const ftype = dv.getUint8(0);
    const flags = dv.getUint8(1);
    const seq = dv.getUint16(2, false);
    const ack = dv.getUint16(4, false);
    const sid = dv.getUint16(6, false);
    const payload = decoded.subarray(8, bodyEnd);

    if (ftype === this.FT_RESET) {
      this.peerSessionId = sid;
      this.rxExpectedSeq = 0;
      this.txNextSeq = 0;
      this.txUnackedSeq = 0;
      this.txWindow.clear();
      this.reasmChunks = [];
      this._notifyWindowWaiters();
      this._rawWrite(this._packFrame(this.FT_RESET_ACK, 0, 0, 0, this.sessionId, new Uint8Array(0)));
      return;
    }
    if (ftype === this.FT_RESET_ACK) {
      this.peerSessionId = sid;
      if (this.resetWaiter) {
        const fn = this.resetWaiter;
        this.resetWaiter = null;
        fn();
      }
      return;
    }
    if (ftype === this.FT_PING) {
      this._rawWrite(this._packFrame(this.FT_PONG, 0, seq, 0, this.sessionId, payload));
      return;
    }
    if (ftype === this.FT_ACK) {
      this._processAck(ack);
      return;
    }
    if (ftype === this.FT_DATA) {
      this._processAck(ack);
      let deliver = null;
      if (this.peerSessionId === 0) {
        this.peerSessionId = sid;
      } else if (sid !== this.peerSessionId) {
        this.peerSessionId = sid;
        this.rxExpectedSeq = 0;
        this.reasmChunks = [];
      }
      if (seq === this.rxExpectedSeq) {
        this.rxExpectedSeq = (this.rxExpectedSeq + 1) & 0xffff;
        if (flags & 2) this.reasmChunks = [];
        this.reasmChunks.push(new Uint8Array(payload));
        if ((flags & 1) === 0) {
          deliver = _concatChunks(this.reasmChunks);
          this.reasmChunks = [];
        }
      }
      this._rawWrite(this._packFrame(this.FT_ACK, 0, 0, this.rxExpectedSeq, this.sessionId, new Uint8Array(0)));
      if (deliver) this._onMuxMessage(deliver);
    }
  }

  _onMuxMessage(raw) {
    if (raw.length < 3) return;
    const mtype = raw[0];
    const streamId = (raw[1] << 8) | raw[2];
    const body = raw.subarray(3);
    const st = this.streams.get(streamId);
    if (!st) return;

    if (mtype === this.MSG_OPEN_OK) {
      if (st.resolveOpen) { st.resolveOpen("OK"); st.resolveOpen = null; st.rejectOpen = null; }
    } else if (mtype === this.MSG_OPEN_ERR) {
      const err = new TextDecoder().decode(body) || "open_err";
      if (st.resolveOpen) { st.resolveOpen(err); st.resolveOpen = null; st.rejectOpen = null; }
    } else if (mtype === this.MSG_DATA) {
      st.chunks.push(new Uint8Array(body));
      st.received += body.length;
      if (st.onBytes) st.onBytes(st.received);
    } else if (mtype === this.MSG_EOF) {
      st.remoteEof = true;
      if (st.resolveDone) { st.resolveDone(); st.resolveDone = null; st.rejectDone = null; }
    } else if (mtype === this.MSG_CLOSE) {
      st.closed = true;
      const err = new Error("目标机传输流已关闭 (MSG_CLOSE)");
      if (st.rejectOpen) { st.rejectOpen(err); st.resolveOpen = null; st.rejectOpen = null; }
      if (st.rejectDone) { st.rejectDone(err); st.resolveDone = null; st.rejectDone = null; }
    }
  }

  _allocStreamId() {
    const useParity = this.peerSessionId !== 0 && this.peerSessionId !== this.sessionId;
    const wantOdd = this.sessionId > this.peerSessionId;
    while (true) {
      const sid = this.nextStreamId;
      this.nextStreamId = (this.nextStreamId % 60000) + 1;
      if (useParity && ((sid & 1) === 1) !== wantOdd) continue;
      if (!this.streams.has(sid)) return sid;
    }
  }

  async connect(mode, baud = 115200) {
    await this.disconnect(false);
    this.bytesTx = 0;
    this.bytesRx = 0;
    this.sessionId = Math.floor(Math.random() * 60000) + 1;
    this.peerSessionId = 0;
    this.txNextSeq = 0;
    this.txUnackedSeq = 0;
    this.rxExpectedSeq = 0;
    this.txWindow.clear();
    this.rxBuf = [];
    this.reasmChunks = [];
    this.sendMsgChain = Promise.resolve();
    let usbTargetBaud = Number(baud) || 115200;

    if (mode === "ble") {
      if (!this.bleTx.connected) throw new Error("请先连接 BLE 5.0 设备");
      if (!this.bleTx.hasBridgeChars) throw new Error("当前固件未发现 BLE 透传特征值 (6e400004/05)");
      this.maxFramePayload = 460;
      this.windowSize = 4;
      this.retxMs = 650;
      this.uploadChunkSize = 32 * 1024;
      this.downloadChunkSize = 64 * 1024;

      const resp = await this.bleTx.send({ type: "bridge_start", mode: "ble" });
      if (resp && resp.ok === false) throw new Error("开启 BLE 透传失败：" + (resp.msg || "error"));
      if (resp && resp.usbCdcConnected === false) {
        await this.bleTx.send({ type: "bridge_stop" }).catch(() => {});
        throw new Error("开发板 OTG CDC 显示「目标机未打开」，请检查开发板 OTG 线缆及目标机（L25）的 sg-duck-bridge 服务");
      }

      this.linkMode = "ble";
      this.active = true;
      await this.bleTx.subscribeBridge((b) => this._onRawBytes(b));
      this.bleTx.onBridgeDisconnected = () => {
        if (this.active && this.linkMode === "ble") this.disconnect(false);
      };
    } else if (mode === "usb") {
      if (!this.usbTx.connected) throw new Error("请先连接 USB 串口");
      usbTargetBaud = Number(baud) || 115200;
      const highSpeed = usbTargetBaud >= 460800;
      this.maxFramePayload = highSpeed ? 768 : 512;
      this.windowSize = 4;
      this.retxMs = highSpeed ? 260 : 450;
      this.uploadChunkSize = highSpeed ? 64 * 1024 : 32 * 1024;
      this.downloadChunkSize = highSpeed ? 64 * 1024 : 32 * 1024;

      const resp = await this.usbTx.send({ type: "bridge_start", mode: "uart", baud: usbTargetBaud, save: false });
      if (resp && resp.ok === false) throw new Error("开启 USB 透传失败：" + (resp.msg || "error"));
      // 等待固件 45ms 后完成透传切换
      await new Promise((r) => setTimeout(r, 90));
      if (resp && resp.usbCdcConnected === false) {
        // 固件已计划切入透传，主动发送退出魔术字拉回控制台再报错，避免串口卡在透传态
        await this.usbTx.enterRawBridge(usbTargetBaud, () => {});
        await this.usbTx.exitRawBridge(true);
        throw new Error("开发板 OTG CDC 显示「目标机未打开」，请检查开发板 OTG 线缆及目标机（L25）的 sg-duck-bridge 服务");
      }
      this.linkMode = "usb";
      this.active = true;
      await this.usbTx.enterRawBridge(usbTargetBaud, (b) => this._onRawBytes(b));
      this.usbTx.onBridgeDisconnected = () => {
        if (this.active && this.linkMode === "usb") this.disconnect(false);
      };
    } else if (mode === "ws") {
      if (!this.wifiTx.connected) throw new Error("请先在 Wi-Fi 模式配置开发板 IP 或打开设备内置页");
      this.maxFramePayload = 768;
      this.windowSize = 6;
      this.retxMs = 260;
      this.uploadChunkSize = 64 * 1024;
      this.downloadChunkSize = 96 * 1024;

      const resp = await this.wifiTx.send({ type: "bridge_start", mode: "ws" });
      if (resp && resp.ok === false) throw new Error("开启 Wi-Fi WS 透传失败：" + (resp.msg || "error"));
      if (resp && resp.usbCdcConnected === false) {
        await this.wifiTx.send({ type: "bridge_stop" }).catch(() => {});
        throw new Error("开发板 OTG CDC 显示「目标机未打开」，请检查开发板 OTG 线缆及目标机（L25）的 sg-duck-bridge 服务");
      }
      const wsUrl = this.wifiTx.getBridgeWsUrl(resp?.wsToken || "");
      if (!wsUrl) throw new Error("无法构建 WebSocket 桥接地址，请先填写开发板 IP 与鉴权密码");

      this.linkMode = "ws";
      this.active = true;
      await new Promise((resolve, reject) => {
        let ws;
        try {
          ws = new WebSocket(wsUrl);
        } catch (err) {
          const httpsTip = window.location.protocol === "https:"
            ? "浏览器拦截了 HTTPS → ws:// 混合内容：请在地址栏左侧「网站设置 → 不安全内容」设为允许并刷新，或点「打开设备内置页」。"
            : ("创建 WebSocket 失败：" + err.message);
          reject(new Error(httpsTip));
          return;
        }
        ws.binaryType = "arraybuffer";
        let settled = false;
        const timer = setTimeout(() => {
          if (!settled) { settled = true; try { ws.close(); } catch (_) {} reject(new Error("连接 WS /bridge 超时")); }
        }, 6000);
        ws.onopen = () => {
          if (!settled) { settled = true; clearTimeout(timer); this.ws = ws; resolve(); }
        };
        ws.onerror = () => {
          if (!settled) {
            settled = true;
            clearTimeout(timer);
            const tip = window.location.protocol === "https:"
              ? "连接 WS /bridge 被拦截或失败：若在公网 HTTPS 页使用，请将地址栏左侧「网站设置 → 不安全内容」设为允许并刷新，或直接点「打开设备内置页」。"
              : "连接 WS /bridge 失败，请确认固件为 v12.5+ 且开发板端口 81 可达";
            reject(new Error(tip));
          }
        };
        ws.onmessage = (ev) => {
          if (ev.data instanceof ArrayBuffer) this._onRawBytes(new Uint8Array(ev.data));
        };
        ws.onclose = () => {
          if (this.ws === ws) {
            this.ws = null;
            if (this.active && this.linkMode === "ws") this.disconnect(false);
          }
        };
      });
    } else {
      throw new Error("未知透传通道：" + mode);
    }

    this.retxTimer = setInterval(() => {
      if (!this.connected) return;
      if (this.linkMode === "ble" && this.bleTx.bridgeWriting) return;
      const now = Date.now();
      for (const entry of this.txWindow.values()) {
        if (now - entry.sentAt >= this.retxMs) {
          entry.sentAt = now;
          this._rawWrite(entry.wire);
        }
      }
    }, 100);

    const ok = await this._handshake(mode === "ble" ? 7500 : 5500);
    if (!ok) {
      await this.disconnect(true);
      if (mode === "usb" && usbTargetBaud !== 115200) {
        throw new Error("未收到目标机握手响应：Web Serial 切换 " + usbTargetBaud + " bps 重开 CH343 串口可能触发 ESP32-S3 复位，建议改用 USB 115200（免复位）、BLE 5.0 / Wi-Fi 或桌面 SG-Drop.cmd");
      }
      throw new Error("未收到目标机握手响应，请确认目标机（L25）已运行 sg-duck-bridge 且已开放 drop 服务");
    }
    this.onLog("SG-Drop (" + mode.toUpperCase() + ") 握手成功");
    this.onStateChange(true, mode);
  }

  async _handshake(timeoutMs = 6000) {
    const deadline = Date.now() + timeoutMs;
    while (Date.now() < deadline && this.connected) {
      this.txNextSeq = 0;
      this.txUnackedSeq = 0;
      this.rxExpectedSeq = 0;
      this.txWindow.clear();
      const got = await new Promise((resolve) => {
        const t = setTimeout(() => { this.resetWaiter = null; resolve(false); }, 650);
        this.resetWaiter = () => { clearTimeout(t); resolve(true); };
        this._rawWrite(this._packFrame(this.FT_RESET, 0, 0, 0, this.sessionId, new Uint8Array(0)));
      });
      if (got) return true;
    }
    return false;
  }

  async disconnect(sendStop = true) {
    const wasActive = this.active;
    const prevMode = this.linkMode;
    this.active = false;
    this.linkMode = "";
    if (this.retxTimer) { clearInterval(this.retxTimer); this.retxTimer = null; }

    this._notifyWindowWaiters();
    for (const st of this.streams.values()) {
      const err = new Error("SG-Drop 通道已断开");
      if (st.rejectOpen) st.rejectOpen(err);
      if (st.rejectDone) st.rejectDone(err);
    }
    this.streams.clear();
    this.txWindow.clear();
    this.rxBuf = [];
    this.reasmChunks = [];

    if (prevMode === "ble") {
      await this.bleTx.unsubscribeBridge().catch(() => {});
      if (sendStop && wasActive && this.bleTx.connected) {
        await this.bleTx.send({ type: "bridge_stop" }).catch(() => {});
      }
    } else if (prevMode === "usb") {
      if (this.usbTx.rawBridgeMode) {
        await this.usbTx.exitRawBridge(sendStop).catch(() => {});
      }
    } else if (prevMode === "ws") {
      if (this.ws) { try { this.ws.close(); } catch (_) {} this.ws = null; }
      if (sendStop && wasActive && this.wifiTx.connected) {
        await this.wifiTx.send({ type: "bridge_stop" }).catch(() => {});
      }
    }

    if (wasActive) {
      this.onLog("SG-Drop (" + (prevMode || "").toUpperCase() + ") 已断开");
      this.onStateChange(false, prevMode);
    }
  }

  async _httpRequest(method, path, { body = null, contentType = null, extraHeaders = null, timeoutMs = 45000, onReceiveBytes = null } = {}) {
    if (!this.connected) throw new Error("SG-Drop 通道未连接");
    const sid = this._allocStreamId();
    const st = {
      id: sid,
      chunks: [],
      received: 0,
      onBytes: onReceiveBytes,
      localEof: false,
      remoteEof: false,
      closed: false,
      resolveOpen: null,
      rejectOpen: null,
      resolveDone: null,
      rejectDone: null
    };
    const openPromise = new Promise((res, rej) => { st.resolveOpen = res; st.rejectOpen = rej; });
    const donePromise = new Promise((res, rej) => { st.resolveDone = res; st.rejectDone = rej; });
    this.streams.set(sid, st);

    try {
      await this._sendMux(this.MSG_OPEN, sid, new TextEncoder().encode("drop"));
      const openRes = await Promise.race([
        openPromise,
        new Promise((res) => setTimeout(() => res("timeout"), 10000))
      ]);
      if (openRes !== "OK") {
        throw new Error("目标机未开放 drop 通道 (" + openRes + ")，请确认目标机 sg_drop.py 正在运行");
      }

      const payload = body instanceof Uint8Array ? body : (body ? new Uint8Array(body) : new Uint8Array(0));
      let hdr = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: " + payload.length + "\r\n";
      if (contentType) hdr += "Content-Type: " + contentType + "\r\n";
      if (extraHeaders) {
        for (const [k, v] of Object.entries(extraHeaders)) hdr += k + ": " + v + "\r\n";
      }
      hdr += "\r\n";
      const hdrBytes = new TextEncoder().encode(hdr);
      const fullReq = new Uint8Array(hdrBytes.length + payload.length);
      fullReq.set(hdrBytes, 0);
      if (payload.length) fullReq.set(payload, hdrBytes.length);

      const sliceSize = 2048;
      for (let off = 0; off < fullReq.length; off += sliceSize) {
        await this._sendMux(this.MSG_DATA, sid, fullReq.subarray(off, Math.min(off + sliceSize, fullReq.length)));
      }
      await this._sendMux(this.MSG_EOF, sid);
      st.localEof = true;

      await Promise.race([
        donePromise,
        new Promise((_, rej) => setTimeout(() => rej(new Error("等待目标机 HTTP 响应超时")), timeoutMs))
      ]);
      const rawResp = _concatChunks(st.chunks);
      return this._parseHttpResponse(rawResp);
    } finally {
      this.streams.delete(sid);
      const cleanBothEof = st.localEof && st.remoteEof;
      if (this.connected && !st.closed && !cleanBothEof) {
        this._sendMux(this.MSG_CLOSE, sid).catch(() => {});
      }
    }
  }

  _parseHttpResponse(raw) {
    let sepIdx = -1;
    for (let i = 0; i <= raw.length - 4; i++) {
      if (raw[i] === 13 && raw[i + 1] === 10 && raw[i + 2] === 13 && raw[i + 3] === 10) {
        sepIdx = i;
        break;
      }
    }
    if (sepIdx < 0) throw new Error("收到不完整的 HTTP 响应 (" + raw.length + " B)");
    const hdrText = new TextDecoder().decode(raw.subarray(0, sepIdx));
    const lines = hdrText.split("\r\n");
    const statusParts = (lines[0] || "").split(" ");
    const statusCode = Number(statusParts[1] || 500);
    const headers = {};
    for (let i = 1; i < lines.length; i++) {
      const idx = lines[i].indexOf(":");
      if (idx > 0) headers[lines[i].slice(0, idx).trim().toLowerCase()] = lines[i].slice(idx + 1).trim();
    }
    let body = raw.subarray(sepIdx + 4);
    if (headers["content-length"] !== undefined) {
      const exp = Number(headers["content-length"]);
      if (body.length < exp) throw new Error("HTTP 响应体截断 (" + body.length + "/" + exp + " B)");
      if (body.length > exp) body = body.subarray(0, exp);
    }
    return { statusCode, headers, body };
  }

  async fetchInfo() {
    const r = await this._httpRequest("GET", "/api/info", { timeoutMs: 15000 });
    if (r.statusCode !== 200) throw new Error("获取 SG-Drop 信息失败 (HTTP " + r.statusCode + ")");
    return JSON.parse(new TextDecoder().decode(r.body));
  }

  async poll(rev) {
    const r = await this._httpRequest("GET", "/api/poll?rev=" + encodeURIComponent(String(rev || 0)), { timeoutMs: 15000 });
    if (r.statusCode !== 200) throw new Error("轮询失败 (HTTP " + r.statusCode + ")");
    return JSON.parse(new TextDecoder().decode(r.body));
  }

  async sendText(text) {
    const body = new TextEncoder().encode(JSON.stringify({ text }));
    const r = await this._httpRequest("POST", "/api/text", { body, contentType: "application/json", timeoutMs: 20000 });
    if (r.statusCode !== 200) throw new Error("发送文字失败：" + new TextDecoder().decode(r.body));
    return JSON.parse(new TextDecoder().decode(r.body));
  }

  async deleteItem(id) {
    const r = await this._httpRequest("DELETE", "/api/items/" + encodeURIComponent(id), { timeoutMs: 15000 });
    if (r.statusCode !== 200) throw new Error("删除失败 (HTTP " + r.statusCode + ")");
  }

  async clearItems() {
    const r = await this._httpRequest("DELETE", "/api/items", { timeoutMs: 15000 });
    if (r.statusCode !== 200) throw new Error("清空失败 (HTTP " + r.statusCode + ")");
  }

  async uploadFile(file, { onProgress = null, isCancelled = () => false } = {}) {
    const bytes = new Uint8Array(await file.arrayBuffer());
    const total = bytes.length;
    const sha256 = sha256Hex(bytes);
    const startAt = Date.now();
    if (onProgress) onProgress(0, "初始化传输...");

    const initResp = await this._httpRequest("POST", "/api/upload/init", {
      body: new TextEncoder().encode(JSON.stringify({ filename: file.name || "file.bin", size: total })),
      contentType: "application/json",
      timeoutMs: 20000
    });
    if (initResp.statusCode !== 200) throw new Error("初始化上传失败：" + new TextDecoder().decode(initResp.body));
    const initJson = JSON.parse(new TextDecoder().decode(initResp.body));
    const uploadId = initJson.uploadId;
    if (!uploadId) throw new Error("未返回 uploadId");

    let offset = 0;
    try {
      while (offset < total) {
        if (isCancelled()) {
          await this._httpRequest("POST", "/api/upload/cancel?id=" + encodeURIComponent(uploadId), { timeoutMs: 10000 }).catch(() => {});
          throw new Error("已取消传输");
        }
        const slice = bytes.subarray(offset, Math.min(total, offset + this.uploadChunkSize));
        let ok = false, lastErr = null;
        for (let attempt = 1; attempt <= 3; attempt++) {
          try {
            const r = await this._httpRequest(
              "POST",
              "/api/upload/chunk?id=" + encodeURIComponent(uploadId) + "&offset=" + offset,
              { body: slice, contentType: "application/octet-stream", timeoutMs: 60000 }
            );
            if (r.statusCode !== 200) throw new Error("HTTP " + r.statusCode);
            ok = true;
            break;
          } catch (e) {
            lastErr = e;
            if (!this.connected || attempt === 3) break;
            await new Promise((r) => setTimeout(r, 400 * attempt));
          }
        }
        if (!ok) throw new Error("分片上传失败：" + (lastErr ? lastErr.message : "unknown"));
        offset += slice.length;
        const sec = Math.max(0.1, (Date.now() - startAt) / 1000);
        const kbps = (offset / 1024 / sec).toFixed(1);
        const pct = total ? Math.min(99, Math.round((offset / total) * 100)) : 100;
        if (onProgress) onProgress(pct, kbps + " KB/s · " + formatBytes(offset) + " / " + formatBytes(total));
      }

      if (onProgress) onProgress(99, "SHA-256 校验落盘中...");
      const finResp = await this._httpRequest("POST", "/api/upload/finish", {
        body: new TextEncoder().encode(JSON.stringify({ uploadId, sha256 })),
        contentType: "application/json",
        timeoutMs: 30000
      });
      if (finResp.statusCode !== 200) throw new Error("校验落盘失败：" + new TextDecoder().decode(finResp.body));
      if (onProgress) onProgress(100, "发送完成");
      return JSON.parse(new TextDecoder().decode(finResp.body));
    } catch (e) {
      if (this.connected) {
        this._httpRequest("POST", "/api/upload/cancel?id=" + encodeURIComponent(uploadId), { timeoutMs: 8000 }).catch(() => {});
      }
      throw e;
    }
  }

  async downloadItem(item, { onProgress = null, isCancelled = () => false } = {}) {
    const total = Number(item.size || 0);
    const startAt = Date.now();
    const parts = [];
    let offset = 0;

    if (total === 0) {
      const r = await this._httpRequest("GET", "/api/download/" + encodeURIComponent(item.id), { timeoutMs: 30000 });
      if (r.statusCode !== 200 && r.statusCode !== 206) throw new Error("下载失败 (HTTP " + r.statusCode + ")");
      if (onProgress) onProgress(100, "下载完成");
      return r.body;
    }

    while (offset < total) {
      if (isCancelled()) throw new Error("已取消下载");
      const end = Math.min(total - 1, offset + this.downloadChunkSize - 1);
      let chunkBytes = null, lastErr = null;
      for (let attempt = 1; attempt <= 3; attempt++) {
        try {
          const r = await this._httpRequest("GET", "/api/download/" + encodeURIComponent(item.id), {
            extraHeaders: { Range: "bytes=" + offset + "-" + end },
            timeoutMs: 60000
          });
          if (r.statusCode !== 206 && r.statusCode !== 200) throw new Error("HTTP " + r.statusCode);
          chunkBytes = r.body;
          break;
        } catch (e) {
          lastErr = e;
          if (!this.connected || attempt === 3) break;
          await new Promise((r) => setTimeout(r, 400 * attempt));
        }
      }
      if (!chunkBytes || !chunkBytes.length) throw new Error("分片下载失败：" + (lastErr ? lastErr.message : "empty"));
      parts.push(chunkBytes);
      offset += chunkBytes.length;
      const sec = Math.max(0.1, (Date.now() - startAt) / 1000);
      const kbps = (offset / 1024 / sec).toFixed(1);
      const pct = Math.min(100, Math.round((offset / total) * 100));
      if (onProgress) onProgress(pct, kbps + " KB/s · " + formatBytes(offset) + " / " + formatBytes(total));
    }
    return _concatChunks(parts);
  }
}
