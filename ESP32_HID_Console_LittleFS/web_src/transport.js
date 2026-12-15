// ===================== Unified Tri-Mode Transport (USB / BLE 5.0 / Wi-Fi) =====================
const PREFERRED_USB_VIDS = [0x1A86, 0x303A, 0x10C4, 0x0403];
const BLE_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
const BLE_CHAR_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
const BLE_CHAR_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";
const BLE_BRIDGE_RX_UUID = "6e400004-b5a3-f393-e0a9-e50e24dcca9e";
const BLE_BRIDGE_TX_UUID = "6e400005-b5a3-f393-e0a9-e50e24dcca9e";

class JsonStreamFramer {
  constructor(onJson, onLog) {
    this.buf = "";
    this.onJson = onJson;
    this.onLog = onLog;
  }
  reset() { this.buf = ""; }
  push(chunk) {
    this.buf += chunk;
    if (this.buf.length > 32768) this.buf = this.buf.slice(-16384);
    while (true) {
      const start = this.buf.indexOf("{");
      if (start < 0) {
        if (this.buf.length > 2048) this.buf = this.buf.slice(-512);
        return;
      }
      if (start > 0) this.buf = this.buf.slice(start);
      let depth = 0, inStr = false, esc = false, end = -1;
      for (let i = 0; i < this.buf.length; i++) {
        const ch = this.buf[i];
        if (esc) { esc = false; continue; }
        if (ch === "\\") { esc = true; continue; }
        if (ch === '"') { inStr = !inStr; continue; }
        if (inStr) continue;
        if (ch === "{") depth++;
        else if (ch === "}") { depth--; if (depth === 0) { end = i; break; } }
      }
      if (end < 0) return;
      const raw = this.buf.slice(0, end + 1);
      this.buf = this.buf.slice(end + 1);
      try {
        this.onJson(JSON.parse(raw));
      } catch (e) {
        this.onLog("JSON 解析失败：" + e.message);
      }
    }
  }
}

function newRequestId() {
  return "r" + Date.now().toString(36) + Math.random().toString(36).slice(2, 7);
}

class ResponseQueue {
  constructor() { this.pending = []; }
  static normalizeExpectType(type) {
    const t = type || "";
    if (t.startsWith("msc_")) return "msc_status";
    if (t === "hid_led_clear") return "hid_led_status";
    return t;
  }
  wait(timeoutMs, expectType, requestId) {
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending = this.pending.filter((x) => x.resolve !== resolve);
        reject(new Error("等待设备响应超时 (" + Math.round(timeoutMs / 1000) + "s)"));
      }, timeoutMs);
      this.pending.push({ resolve, reject, timer, expectType: ResponseQueue.normalizeExpectType(expectType), requestId: requestId || "" });
    });
  }
  resolve(obj) {
    if (!obj || obj.msg === "ready" || obj.type === "type_done") return;
    let idx = -1;
    if (obj.requestId) {
      // 固件回显了 requestId：必须精确匹配；超时后迟到的旧响应不得串到新请求上
      idx = this.pending.findIndex((x) => x.requestId && x.requestId === obj.requestId);
      if (idx < 0) return;
    } else {
      idx = obj.type ? this.pending.findIndex((x) => x.expectType === obj.type) : -1;
      if (idx < 0 && (obj.ok === false || !obj.type)) idx = 0;
    }
    if (idx < 0 || idx >= this.pending.length) return;
    const item = this.pending.splice(idx, 1)[0];
    clearTimeout(item.timer);
    item.resolve(obj);
  }
  clear(reason) {
    this.pending.splice(0).forEach((item) => {
      clearTimeout(item.timer);
      item.reject(new Error(reason || "连接已断开"));
    });
  }
}

function buildFramedPacket(obj) {
  const enc = new TextEncoder();
  const body = enc.encode(JSON.stringify(obj));
  const head = enc.encode("\nESPMSG:" + body.length + "\n");
  const pkt = new Uint8Array(head.length + body.length);
  pkt.set(head, 0);
  pkt.set(body, head.length);
  return pkt;
}

function estimateFrameTimeout(obj, byteLen, isBle) {
  if (obj && obj.type === "wifi_scan") return 20000;
  const rate = isBle ? 4500 : 7000;
  if (byteLen > 4096) return Math.max(15000, Math.ceil(byteLen / rate) * 1000 + 15000);
  return 12000;
}

class UsbTransport {
  constructor(onMessage, onState, onLog) {
    this.port = null;
    this.writer = null;
    this.reader = null;
    this.reading = false;
    this.rawBridgeMode = false;
    this.onRawBridgeBytes = null;
    this.onBridgeDisconnected = null;
    this._rawWriteChain = Promise.resolve();
    this.onMessage = onMessage;
    this.onState = onState;
    this.onLog = onLog;
    this.queue = new ResponseQueue();
    this.framer = new JsonStreamFramer((obj) => {
      this.queue.resolve(obj);
      this.onMessage(obj, "usb");
    }, onLog);
    this._onDisconnect = () => {
      this.onLog("检测到 USB 串口物理断开");
      if (this.rawBridgeMode && this.onBridgeDisconnected) this.onBridgeDisconnected();
      this.disconnect(true);
    };
  }
  get connected() { return !!this.writer; }
  get bridgeActive() { return this.rawBridgeMode && !!this.writer; }
  async openPort(selected, label) {
    if (this.port) await this.disconnect(true);
    this.port = selected;
    try {
      await this.port.open({ baudRate: 115200 });
      try { await this.port.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (_) {}
      this.framer.reset();
      this.port.addEventListener("disconnect", this._onDisconnect);
      this.writer = this.port.writable.getWriter();
      this.reading = true;
      this._readLoop();
      this.onState(true, "usb");
      this.onLog((label || "USB 串口已连接") + "（已释放 DTR/RTS）");
      await new Promise((r) => setTimeout(r, 180));
      try { if (this.writer) await this.writer.write(new Uint8Array([0x0A])); } catch (_) {}
      await new Promise((r) => setTimeout(r, 60));
      return true;
    } catch (e) {
      await this.disconnect(true);
      this.onLog("打开 USB 串口失败：" + e.message);
      return false;
    }
  }
  async reconnectAuthorized(silent) {
    if (!("serial" in navigator)) {
      if (!silent) alert("当前浏览器不支持 Web Serial，请使用 Chrome 或 Edge。");
      return false;
    }
    try {
      const ports = await navigator.serial.getPorts();
      if (!ports.length) {
        if (!silent) this.onLog("暂无已授权串口，请点击“首次授权连接”。");
        return false;
      }
      const pref = ports.find((p) => {
        try { const info = p.getInfo ? p.getInfo() : {}; return PREFERRED_USB_VIDS.includes(info.usbVendorId); }
        catch (_) { return false; }
      }) || ports[0];
      return await this.openPort(pref, "已自动重连授权串口");
    } catch (e) {
      if (!silent) this.onLog("USB 自动重连失败：" + e.message);
      return false;
    }
  }
  async connect(allowAll) {
    if (!("serial" in navigator)) { alert("当前浏览器不支持 Web Serial，请使用 Chrome 或 Edge。"); return false; }
    try {
      const opts = allowAll ? {} : { filters: PREFERRED_USB_VIDS.map((v) => ({ usbVendorId: v })) };
      const p = await navigator.serial.requestPort(opts);
      return await this.openPort(p, "USB 串口已连接");
    } catch (e) {
      this.onLog("USB 连接取消/失败：" + e.message);
      return false;
    }
  }
  async disconnect(silent) {
    this.reading = false;
    this.rawBridgeMode = false;
    this.onRawBridgeBytes = null;
    this._rawWriteChain = Promise.resolve();
    this.queue.clear("USB 串口已断开");
    if (this.port) { try { this.port.removeEventListener("disconnect", this._onDisconnect); } catch (_) {} }
    if (this.reader) { try { await this.reader.cancel(); } catch (_) {} this.reader = null; }
    if (this.writer) { try { this.writer.releaseLock(); } catch (_) {} this.writer = null; }
    if (this.port) {
      try { await this.port.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (_) {}
      try { await this.port.close(); } catch (_) {}
      this.port = null;
    }
    this.framer.reset();
    this.onState(false, "usb");
    if (!silent) this.onLog("USB 串口已断开");
  }
  async enterRawBridge(baud, onBytes) {
    if (!this.port || !this.writer) throw new Error("请先连接 USB 串口");
    const savedPort = this.port;
    this.reading = false;
    this.queue.clear("已切换至 USB SG-Drop 透传");
    if (this.reader) { try { await this.reader.cancel(); } catch (_) {} this.reader = null; }
    if (this.writer) { try { this.writer.releaseLock(); } catch (_) {} this.writer = null; }
    try { await savedPort.close(); } catch (_) {}
    await new Promise((r) => setTimeout(r, 80));
    await savedPort.open({ baudRate: Number(baud) || 921600 });
    try { await savedPort.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (_) {}
    this.port = savedPort;
    this.rawBridgeMode = true;
    this.onRawBridgeBytes = onBytes;
    this._rawWriteChain = Promise.resolve();
    this.writer = savedPort.writable.getWriter();
    this.reading = true;
    this._rawReadLoop();
    this.onLog("USB 串口已无缝切换至 " + (Number(baud) || 921600) + " bps 透传模式");
  }
  async _rawReadLoop() {
    try {
      this.reader = this.port.readable.getReader();
      while (this.reading && this.rawBridgeMode) {
        const { value, done } = await this.reader.read();
        if (done) break;
        if (value && value.length && this.onRawBridgeBytes) {
          this.onRawBridgeBytes(new Uint8Array(value));
        }
      }
    } catch (e) {
      if (this.reading && this.rawBridgeMode) this.onLog("USB 透传读取异常：" + e.message);
    } finally {
      try { if (this.reader) this.reader.releaseLock(); } catch (_) {}
      this.reader = null;
    }
  }
  writeRawBridge(bytes) {
    if (!this.rawBridgeMode || !this.writer) return Promise.reject(new Error("USB 透传未就绪"));
    const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const op = this._rawWriteChain.then(() => {
      if (!this.rawBridgeMode || !this.writer) return;
      return this.writer.write(data);
    });
    this._rawWriteChain = op.catch(() => {});
    return op;
  }
  async exitRawBridge(sendExitMagic = true) {
    if (!this.rawBridgeMode) return;
    const savedPort = this.port;
    this.onRawBridgeBytes = null;
    if (sendExitMagic && this.writer) {
      try {
        // 等待固件静默窗口 (BRIDGE_EXIT_QUIET_MS = 600ms) 后发送退出魔术字
        await new Promise((r) => setTimeout(r, 650));
        await this.writer.write(new TextEncoder().encode("SG_EXIT_BRIDGE_NOW!\n"));
        await new Promise((r) => setTimeout(r, 150));
      } catch (_) {}
    }
    this.reading = false;
    this.rawBridgeMode = false;
    this._rawWriteChain = Promise.resolve();
    if (this.reader) { try { await this.reader.cancel(); } catch (_) {} this.reader = null; }
    if (this.writer) { try { this.writer.releaseLock(); } catch (_) {} this.writer = null; }
    if (savedPort) {
      try { savedPort.removeEventListener("disconnect", this._onDisconnect); } catch (_) {}
      try { await savedPort.close(); } catch (_) {}
      this.port = null;
      await new Promise((r) => setTimeout(r, 100));
      await this.openPort(savedPort, "已退出透传并恢复 USB 115200 控制台");
    }
  }
  async _readLoop() {
    const dec = new TextDecoder();
    try {
      this.reader = this.port.readable.getReader();
      while (this.reading) {
        const { value, done } = await this.reader.read();
        if (done) break;
        if (value) this.framer.push(dec.decode(value, { stream: true }));
      }
    } catch (e) {
      if (this.reading) this.onLog("USB 读取异常：" + e.message);
    } finally {
      try { if (this.reader) this.reader.releaseLock(); } catch (_) {}
      this.reader = null;
    }
  }
  async send(obj) {
    if (this.rawBridgeMode) throw new Error("USB 串口当前正用于 SG-Drop 透传，请先点击「断开互传」恢复控制台");
    if (!this.writer) throw new Error("请先连接 USB 串口");
    const payload = obj.silent ? obj : Object.assign({}, obj, { requestId: newRequestId() });
    const pkt = buildFramedPacket(payload);
    const wait = obj.silent ? Promise.resolve({ ok: true }) : this.queue.wait(estimateFrameTimeout(obj, pkt.length, false), obj.type, payload.requestId);
    if (pkt.length <= 4096) {
      await this.writer.write(pkt);
    } else {
      const step = 2048;
      for (let off = 0; off < pkt.length; off += step) {
        await this.writer.write(pkt.subarray(off, Math.min(off + step, pkt.length)));
        if (off + step < pkt.length) await new Promise((r) => setTimeout(r, 12));
      }
    }
    return wait;
  }
}

class BleTransport {
  constructor(onMessage, onState, onLog, getToken) {
    this.device = null;
    this.server = null;
    this.rxChar = null;
    this.txChar = null;
    this.bridgeRxChar = null;
    this.bridgeTxChar = null;
    this.writeChain = Promise.resolve();
    this.bridgeWriteChain = Promise.resolve();
    this.bridgeWriting = false;
    this._onBridgeBytes = null;
    this.onBridgeDisconnected = null;
    this.onMessage = onMessage;
    this.onState = onState;
    this.onLog = onLog;
    this.getToken = getToken;
    this.queue = new ResponseQueue();
    this.decoder = new TextDecoder();
    this.framer = new JsonStreamFramer((obj) => {
      this.queue.resolve(obj);
      this.onMessage(obj, "ble");
    }, onLog);
    this._onDisconnected = () => {
      this.onLog("BLE 蓝牙连接已断开");
      this.rxChar = null;
      this.txChar = null;
      this.bridgeRxChar = null;
      this.bridgeTxChar = null;
      this.server = null;
      this.writeChain = Promise.resolve();
      this.bridgeWriteChain = Promise.resolve();
      this.bridgeWriting = false;
      this._onBridgeBytes = null;
      this.queue.clear("BLE 已断开");
      if (this.onBridgeDisconnected) this.onBridgeDisconnected();
      this.onState(false, "ble");
    };
    this._onNotify = (ev) => {
      const dv = ev.target.value;
      const chunk = this.decoder.decode(dv.buffer.slice(dv.byteOffset, dv.byteOffset + dv.byteLength), { stream: true });
      this.framer.push(chunk);
    };
    this._onBridgeNotify = (ev) => {
      if (!this._onBridgeBytes) return;
      const dv = ev.target.value;
      const bytes = new Uint8Array(dv.buffer.slice(dv.byteOffset, dv.byteOffset + dv.byteLength));
      this._onBridgeBytes(bytes);
    };
  }
  get connected() { return !!(this.server && this.server.connected && this.rxChar); }
  get hasBridgeChars() { return !!(this.bridgeRxChar && this.bridgeTxChar); }
  async connect() {
    if (!navigator.bluetooth) {
      alert("当前浏览器不支持 Web Bluetooth。\n桌面端与安卓请使用 Chrome/Edge（HTTPS 或 localhost），iOS Safari 暂不支持。");
      return false;
    }
    try {
      this.onLog("正在搜索 BLE 5.0 设备（SG_Duck）...");
      const dev = await navigator.bluetooth.requestDevice({
        filters: [{ services: [BLE_SERVICE_UUID] }, { namePrefix: "SG_Duck" }],
        optionalServices: [BLE_SERVICE_UUID]
      });
      if (this.device) {
        try { this.device.removeEventListener("gattserverdisconnected", this._onDisconnected); } catch (_) {}
      }
      this.device = dev;
      this.device.addEventListener("gattserverdisconnected", this._onDisconnected);
      this.server = await dev.gatt.connect();
      const svc = await this.server.getPrimaryService(BLE_SERVICE_UUID);
      this.rxChar = await svc.getCharacteristic(BLE_CHAR_RX_UUID);
      this.txChar = await svc.getCharacteristic(BLE_CHAR_TX_UUID);
      try {
        this.bridgeRxChar = await svc.getCharacteristic(BLE_BRIDGE_RX_UUID);
        this.bridgeTxChar = await svc.getCharacteristic(BLE_BRIDGE_TX_UUID);
      } catch (_) {
        this.bridgeRxChar = null;
        this.bridgeTxChar = null;
      }
      this.framer.reset();
      await this.txChar.startNotifications();
      this.txChar.addEventListener("characteristicvaluechanged", this._onNotify);
      this.onState(true, "ble");
      this.onLog("BLE 5.0 已连接：" + (dev.name || "SG_Duck"));
      return true;
    } catch (e) {
      this.onLog("BLE 连接失败：" + e.message);
      this.onState(false, "ble");
      return false;
    }
  }
  async subscribeBridge(onBytes) {
    if (!this.connected || !this.bridgeTxChar || !this.bridgeRxChar) {
      throw new Error("当前 BLE 固件未开放 6e400004/05 透传特征值，请升级至 V12+ 固件");
    }
    this._onBridgeBytes = onBytes;
    try { this.bridgeTxChar.removeEventListener("characteristicvaluechanged", this._onBridgeNotify); } catch (_) {}
    await this.bridgeTxChar.startNotifications();
    this.bridgeTxChar.addEventListener("characteristicvaluechanged", this._onBridgeNotify);
  }
  async unsubscribeBridge() {
    this._onBridgeBytes = null;
    if (this.bridgeTxChar) {
      try { this.bridgeTxChar.removeEventListener("characteristicvaluechanged", this._onBridgeNotify); } catch (_) {}
      try { await this.bridgeTxChar.stopNotifications(); } catch (_) {}
    }
  }
  writeBridgeRaw(bytes) {
    if (!this.connected || !this.bridgeRxChar) return Promise.reject(new Error("BLE 透传未就绪"));
    const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const op = this.bridgeWriteChain.then(async () => {
      if (!this.connected || !this.bridgeRxChar) return;
      this.bridgeWriting = true;
      try {
        const chunkSize = 180;
        const canNoResp = typeof this.bridgeRxChar.writeValueWithoutResponse === "function" &&
          (!this.bridgeRxChar.properties || this.bridgeRxChar.properties.writeWithoutResponse);
        const canResp = typeof this.bridgeRxChar.writeValueWithResponse === "function";
        for (let off = 0; off < data.length; off += chunkSize) {
          const slice = data.subarray(off, Math.min(off + chunkSize, data.length));
          let written = false;
          for (let attempt = 0; attempt < 3 && !written; attempt++) {
            try {
              if (canNoResp) await this.bridgeRxChar.writeValueWithoutResponse(slice);
              else if (canResp) await this.bridgeRxChar.writeValueWithResponse(slice);
              else await this.bridgeRxChar.writeValue(slice);
              written = true;
            } catch (e) {
              if (attempt === 2) throw e;
              await new Promise((r) => setTimeout(r, 15 * (attempt + 1)));
            }
          }
          if (off + chunkSize < data.length && canNoResp) {
            await new Promise((r) => setTimeout(r, 3));
          }
        }
      } finally {
        this.bridgeWriting = false;
      }
    });
    this.bridgeWriteChain = op.catch(() => {});
    return op;
  }
  async disconnect(silent) {
    this.queue.clear("BLE 已断开");
    await this.unsubscribeBridge();
    if (this.txChar) {
      try { this.txChar.removeEventListener("characteristicvaluechanged", this._onNotify); } catch (_) {}
      try { await this.txChar.stopNotifications(); } catch (_) {}
    }
    if (this.device && this.device.gatt && this.device.gatt.connected) {
      try { this.device.gatt.disconnect(); } catch (_) {}
    }
    this.rxChar = null;
    this.txChar = null;
    this.bridgeRxChar = null;
    this.bridgeTxChar = null;
    this.server = null;
    this.writeChain = Promise.resolve();
    this.bridgeWriteChain = Promise.resolve();
    this.bridgeWriting = false;
    this.framer.reset();
    this.onState(false, "ble");
    if (!silent) this.onLog("BLE 已断开");
  }
  async _writeChunked(bytes) {
    const chunkSize = 180;
    const canWithResp = typeof this.rxChar.writeValueWithResponse === "function" && (!this.rxChar.properties || this.rxChar.properties.write);
    const canNoResp = typeof this.rxChar.writeValueWithoutResponse === "function" && this.rxChar.properties && this.rxChar.properties.writeWithoutResponse;
    // 大包强制走带 ATT 确认写入防无线丢分片与环形缓冲溢出；小包保持无确认低延迟
    const preferAck = bytes.length > 2048;
    for (let off = 0; off < bytes.length; off += chunkSize) {
      const slice = bytes.subarray(off, Math.min(off + chunkSize, bytes.length));
      if (!preferAck && canNoResp) {
        await this.rxChar.writeValueWithoutResponse(slice);
        if (bytes.length > chunkSize) await new Promise((r) => setTimeout(r, 6));
      } else if (canWithResp) {
        await this.rxChar.writeValueWithResponse(slice);
      } else {
        await this.rxChar.writeValue(slice);
      }
    }
  }
  send(obj) {
    if (!this.connected) return Promise.reject(new Error("请先连接 BLE 5.0 设备"));
    const payload = Object.assign({}, obj, { token: this.getToken() });
    if (!obj.silent) payload.requestId = newRequestId();
    const pkt = buildFramedPacket(payload);
    const wait = obj.silent ? Promise.resolve({ ok: true }) : this.queue.wait(estimateFrameTimeout(obj, pkt.length, true), obj.type, payload.requestId);
    const writeOp = this.writeChain.then(() => this._writeChunked(pkt));
    this.writeChain = writeOp.catch(() => {});
    return writeOp.then(
      () => wait,
      (err) => {
        this.onLog("BLE 发送分片失败：" + err.message);
        if (!obj.silent) wait.catch(() => {});
        throw err;
      }
    );
  }
}

class WifiTransport {
  constructor(onMessage, onLog, getEndpoint, getToken, isLocal) {
    this.onMessage = onMessage;
    this.onLog = onLog;
    this.getEndpoint = getEndpoint;
    this.getToken = getToken;
    this.isLocal = isLocal;
    this.ws = null;
    this.wsUrl = "";
    this.wsKey = "";
    this.wsAuthenticated = false;
    this._wsRetryAfter = 0;
    this._verifiedKey = "";      // 已通过设备业务鉴权校验的 endpoint+token 指纹
    this._localOnline = true;
  }
  _key() { return (this.getEndpoint() || "") + "\n" + (this.getToken() || ""); }
  // 已配置：仅表示填写了地址（或本身就是设备内置页）
  get configured() {
    return this.isLocal || !!this.getEndpoint();
  }
  // 已认证在线：最近一次请求获得了设备的业务成功响应，且地址/口令未被修改
  get authenticated() {
    if (this.isLocal) return this._localOnline !== false;
    return !!this._verifiedKey && this._verifiedKey === this._key();
  }
  get connected() {
    return this.authenticated;
  }
  get wsConnected() {
    return !!(this.ws && this.ws.readyState === WebSocket.OPEN && this.wsAuthenticated);
  }
  markUnverified() {
    this._verifiedKey = "";
    this.closeWs();
  }
  closeWs() {
    if (this.ws) { try { this.ws.close(); } catch (_) {} }
    this.ws = null;
    this.wsUrl = "";
    this.wsKey = "";
    this.wsAuthenticated = false;
  }
  getBaseUrl() {
    if (this.isLocal) return "";
    const ip = this.getEndpoint();
    if (!ip) throw new Error("请先填写开发板 IP 或 sgduck.local");
    return ip.startsWith("http") ? ip.replace(/\/$/, "") : ("http://" + ip);
  }
  // 口令不再放进 URL：WebSocket 地址不带 token，鉴权在连接建立后的首条 JSON 帧完成
  getWsUrl() {
    const rawTok = (this.getToken() || "").trim();
    if (!rawTok) return "";
    const host = this.isLocal ? window.location.hostname : this.getEndpoint().replace(/^https?:\/\//i, "").split(/[/:]/)[0];
    if (!host) return "";
    return "ws://" + host + ":81/ws";
  }
  // /bridge 仅接受 bridge_start 签发的一次性短期随机令牌，严禁回退将长期密码拼入 URL
  getBridgeWsUrl(overrideToken) {
    const rawTok = String(overrideToken || "").trim();
    if (!rawTok) return "";
    const host = this.isLocal ? window.location.hostname : this.getEndpoint().replace(/^https?:\/\//i, "").split(/[/:]/)[0];
    if (!host) return "";
    return "ws://" + host + ":81/bridge?token=" + encodeURIComponent(rawTok);
  }
  ensureWs() {
    const url = this.getWsUrl();
    if (!url) {
      this.closeWs();
      return;
    }
    const key = url + "\n" + (this.getToken() || "").trim();
    if (this.ws && this.wsKey === key && (this.ws.readyState === WebSocket.OPEN || this.ws.readyState === WebSocket.CONNECTING)) return;
    if (Date.now() < this._wsRetryAfter) return;
    this.closeWs();
    this.wsUrl = url;
    this.wsKey = key;
    try {
      const ws = new WebSocket(url);
      ws.onopen = () => {
        try {
          ws.send(JSON.stringify({ type: "status", token: (this.getToken() || "").trim(), requestId: newRequestId() }));
        } catch (_) {}
      };
      ws.onmessage = (ev) => {
        let obj = null;
        try { obj = JSON.parse(ev.data); } catch (_) { return; }
        if (obj && obj.ok === false && (obj.msg === "unauthorized" || obj.msg === "auth_rate_limited" || obj.msg === "secrets_not_configured")) {
          this.wsAuthenticated = false;
          this._wsRetryAfter = Date.now() + 5000;
          try { ws.close(); } catch (_) {}
        } else if (!this.wsAuthenticated && obj && obj.ok !== false) {
          this.wsAuthenticated = true;
          this._wsRetryAfter = 0;
          this.onLog("WebSocket 低延迟通道已连接并鉴权 (端口 81，明文 ws://)");
        }
        this.onMessage(obj, "wifi");
      };
      ws.onclose = () => {
        if (this.ws === ws) {
          this.ws = null;
          this.wsAuthenticated = false;
          this._wsRetryAfter = Math.max(this._wsRetryAfter, Date.now() + 5000);
        }
      };
      ws.onerror = () => {};
      this.ws = ws;
    } catch (_) {
      this._wsRetryAfter = Date.now() + 5000;
    }
  }
  async send(obj) {
    const payload = Object.assign({}, obj);
    if (!obj.silent) payload.requestId = newRequestId();
    if (!this.isLocal || this.wsConnected) payload.token = this.getToken();
    // 高频实时操控指令优先走已鉴权的 WebSocket (端口 81)
    if (obj.silent && (obj.type === "hid_mouse" || obj.type === "hid_gamepad" || obj.type === "hid_midi" || obj.type === "hid_key_event")) {
      this.ensureWs();
      if (this.wsConnected) {
        this.ws.send(JSON.stringify(payload));
        return { ok: true, via: "ws" };
      }
    }
    const base = this.getBaseUrl();
    const bodyStr = JSON.stringify(payload);
    const ctrl = new AbortController();
    const timeoutMs = obj.type === "wifi_scan" ? 20000 : Math.max(10000, Math.ceil(bodyStr.length / 20000) * 1000 + 10000);
    const timer = setTimeout(() => ctrl.abort(), timeoutMs);
    try {
      const headers = { "Content-Type": "application/json" };
      if (!this.isLocal) headers["X-Auth-Token"] = this.getToken();
      let res;
      try {
        res = await fetch(base + "/api/message", { method: "POST", headers, body: bodyStr, signal: ctrl.signal });
      } catch (e) {
        if (this.isLocal) this._localOnline = false;
        else this.markUnverified();
        throw e;
      }
      let data;
      try {
        data = await res.json();
      } catch (_) {
        data = { ok: false, msg: "HTTP " + res.status + "（响应非 JSON）", httpStatus: res.status };
      }
      if (!data || typeof data !== "object") data = { ok: false, msg: "HTTP " + res.status + "（响应格式无效）", httpStatus: res.status };
      if (!res.ok && data.ok !== false) data = Object.assign({}, data, { ok: false, msg: data.msg || ("HTTP " + res.status), httpStatus: res.status });
      if (data.ok === false && (data.msg === "unauthorized" || res.status === 401 || res.status === 403)) {
        if (this.isLocal) this._localOnline = true; else this.markUnverified();
      } else if (res.ok && data.ok !== false) {
        this._localOnline = true;
        if (!this.isLocal) this._verifiedKey = this._key();
      }
      if (!obj.silent) this.onMessage(data, "wifi");
      if (this.authenticated && (this.isLocal || base.startsWith("http://"))) this.ensureWs();
      return data;
    } finally {
      clearTimeout(timer);
    }
  }
}
