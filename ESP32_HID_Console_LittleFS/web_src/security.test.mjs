import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import vm from "node:vm";
import { execFileSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, "..", "..");

function makeClassList() {
  const set = new Set();
  return {
    add: (...cls) => cls.forEach((c) => set.add(c)),
    remove: (...cls) => cls.forEach((c) => set.delete(c)),
    toggle: (c, force) => {
      if (force === undefined) {
        if (set.has(c)) { set.delete(c); return false; }
        set.add(c); return true;
      }
      if (force) set.add(c); else set.delete(c);
      return !!force;
    },
    contains: (c) => set.has(c),
  };
}

function makeElement(id, initial = {}) {
  const listeners = new Map();
  return {
    id,
    type: initial.type || "text",
    value: initial.value ?? "",
    checked: !!initial.checked,
    disabled: false,
    innerText: "",
    innerHTML: "",
    textContent: "",
    scrollTop: 0,
    scrollHeight: 0,
    classList: makeClassList(),
    addEventListener: (ev, fn) => {
      if (!listeners.has(ev)) listeners.set(ev, []);
      listeners.get(ev).push(fn);
    },
    dispatch: (ev, payload = {}) => {
      for (const fn of listeners.get(ev) || []) fn(payload);
    },
    focus: () => {},
    querySelectorAll: () => [],
  };
}

function createWebSandbox({ initialStorage = {}, throwQuotaOnSet = false, fetchImpl, wsInstances = [] } = {}) {
  const elements = new Map();
  const ensureEl = (id, init) => {
    if (!elements.has(id)) elements.set(id, makeElement(id, init));
    return elements.get(id);
  };
  // Pre-seed key DOM inputs used across tests
  ensureEl("sendContentMode", { value: "text" });
  ensureEl("chineseMode", { value: "unicode" });
  ensureEl("speedPreset", { value: "extreme" });
  ensureEl("b64DecodeTarget", { value: "ps" });
  ensureEl("b64TargetFile", { value: "sg_file.bin" });
  ensureEl("b64AutoGzip", { type: "checkbox", checked: true });
  ensureEl("keepAliveEnabled", { type: "checkbox", checked: false });
  ensureEl("bleEnabled", { type: "checkbox", checked: true });
  ensureEl("rgbEnabled", { type: "checkbox", checked: true });
  ensureEl("text", { value: "" });
  ensureEl("authToken", { value: "" });
  ensureEl("wifiDeviceIp", { value: "" });
  ensureEl("wifiSsid", { value: "" });
  ensureEl("wifiPassword", { value: "" });
  ensureEl("encPasswordInput", { value: "" });
  ensureEl("decPasswordInput", { value: "" });
  ensureEl("encRememberLocal", { type: "checkbox", checked: false });
  ensureEl("dropItemList", {});
  ensureEl("wifiList", {});
  ensureEl("draftStatus", {});
  ensureEl("log", {});

  const storageMap = new Map(Object.entries(initialStorage));
  const localStorageMock = {
    getItem: (k) => (storageMap.has(k) ? storageMap.get(k) : null),
    setItem: (k, v) => {
      if (throwQuotaOnSet) {
        const err = new Error("QuotaExceededError");
        err.name = "QuotaExceededError";
        throw err;
      }
      storageMap.set(String(k), String(v));
    },
    removeItem: (k) => { storageMap.delete(String(k)); },
  };

  const windowListeners = new Map();
  class MockWebSocket {
    static CONNECTING = 0;
    static OPEN = 1;
    static CLOSING = 2;
    static CLOSED = 3;
    constructor(url) {
      this.url = url;
      this.readyState = MockWebSocket.CONNECTING;
      this.sent = [];
      wsInstances.push(this);
    }
    send(data) { this.sent.push(String(data)); }
    close() { this.readyState = MockWebSocket.CLOSED; if (this.onclose) this.onclose(); }
    triggerOpen() { this.readyState = MockWebSocket.OPEN; if (this.onopen) this.onopen(); }
    triggerMessage(obj) { if (this.onmessage) this.onmessage({ data: JSON.stringify(obj) }); }
  }

  const sandbox = {
    TARGET_MODE: "external",
    WEB_VERSION: "test-sec1",
    console,
    Date,
    Math,
    JSON,
    Number,
    String,
    Boolean,
    Array,
    Object,
    Set,
    Map,
    RegExp,
    Error,
    Promise,
    Uint8Array,
    TextEncoder,
    TextDecoder,
    AbortController,
    setTimeout,
    clearTimeout,
    setInterval,
    clearInterval,
    btoa: (s) => Buffer.from(s, "binary").toString("base64"),
    atob: (s) => Buffer.from(s, "base64").toString("binary"),
    localStorage: localStorageMock,
    WebSocket: MockWebSocket,
    CompressionStream: class FakeCompressionStream {
      // Minimal stub so typeof CompressionStream !== "undefined" branch is deterministic
      constructor() {
        const chunks = [];
        this.writable = new WritableStream({ write(c) { chunks.push(c); } });
        this.readable = new ReadableStream({
          start(ctrl) {
            // Simulate smaller compressed output so gzip would trigger unless disabled
            ctrl.enqueue(new Uint8Array([0x1f, 0x8b, 0x08, 0x00]));
            ctrl.close();
          },
        });
      }
    },
    fetch: fetchImpl || (async () => ({ ok: true, status: 200, json: async () => ({ ok: true }) })),
    alert: () => {},
    navigator: {},
    document: {
      activeElement: null,
      hidden: false,
      documentElement: { setAttribute: () => {} },
      getElementById: (id) => ensureEl(id),
      querySelectorAll: () => [],
      addEventListener: () => {},
    },
    window: {
      location: { protocol: "http:", hostname: "localhost" },
      matchMedia: () => ({ matches: true }),
      addEventListener: (ev, fn) => {
        if (!windowListeners.has(ev)) windowListeners.set(ev, []);
        windowListeners.get(ev).push(fn);
      },
      dispatch: (ev) => {
        for (const fn of windowListeners.get(ev) || []) fn();
      },
    },
  };
  sandbox.globalThis = sandbox;
  vm.createContext(sandbox);

  const codec = fs.readFileSync(path.join(__dirname, "codec.js"), "utf8");
  const transport = fs.readFileSync(path.join(__dirname, "transport.js"), "utf8");
  const drop = fs.readFileSync(path.join(__dirname, "drop.js"), "utf8");
  const app = fs.readFileSync(path.join(__dirname, "app.js"), "utf8");
  const exportBridge = `
    globalThis.__exp = {
      WifiTransport,
      ResponseQueue,
      SgDropClient,
      usbTx,
      bleTx,
      wifiTx,
      deviceMacByChannel,
      purgeLegacySensitiveStorage,
      saveDraft,
      savePrefsNow,
      loadDraft,
      clearDraft,
      assertDeviceOk,
      sendViaAnyTransport,
      syncDeviceIpToUi,
      refreshBase64FromSourceFile,
      renderWifiList,
      renderDropItems,
      setEncPassword,
      getEncPassword,
      _randomBytes,
      setCurrentMode: (m) => { currentMode = m; },
      getSuppressUnloadSave: () => suppressUnloadSave,
      setB64SourceFile: (f) => { b64SourceFile = f; },
      getB64IsGzipped: () => b64IsGzipped,
      setWifiIpManualOverride: (v) => { wifiIpManualOverride = v; },
      setBoundWifiDeviceMac: (m) => { boundWifiDeviceMac = m; },
      setDropState: (s) => { dropState = s; },
      DRAFT_KEY,
      IP_KEY,
      ENC_PASS_KEY,
      ENC_REMEMBER_KEY,
      SENSITIVE_IDS,
    };
  `;
  vm.runInContext([codec, transport, drop, app, exportBridge].join("\n\n"), sandbox, { filename: "sg_duck_web_bundle.js" });
  return { sandbox, exp: sandbox.__exp, elements, storageMap };
}

test("build.mjs --check passes with zero drift across all 3 HTML outputs", () => {
  const out = execFileSync(process.execPath, [path.join(__dirname, "build.mjs"), "--check"], {
    cwd: repoRoot,
    encoding: "utf8",
  });
  assert.match(out, /\[check\] OK:/);
});

test("purgeLegacySensitiveStorage removes legacy tokens, IPs, SSIDs, passwords, and unmarked drafts", () => {
  const { exp, storageMap } = createWebSandbox({
    initialStorage: {
      sg_duck_wifi_ip: "192.168.1.50",
      sg_duck_draft_ext_v10: JSON.stringify({
        authToken: "fictional-token",
        wifiDeviceIp: "192.168.1.50",
        wifiSsid: "CorpNet",
        wifiPassword: "fictional-wifi-pass",
        text: "auto-saved-secret-clipboard",
        speedPreset: "turbo",
      }),
      sg_duck_draft_local_v10: JSON.stringify({
        authToken: "fictional-local-token",
        text: "explicit-manual-draft",
        _v2ManualDraft: true,
        chineseMode: "keep",
      }),
    },
  });

  exp.purgeLegacySensitiveStorage();

  assert.equal(storageMap.has("sg_duck_wifi_ip"), false);
  const ext = JSON.parse(storageMap.get("sg_duck_draft_ext_v10"));
  assert.equal(ext.authToken, undefined);
  assert.equal(ext.wifiDeviceIp, undefined);
  assert.equal(ext.wifiSsid, undefined);
  assert.equal(ext.wifiPassword, undefined);
  assert.equal(ext.text, undefined);
  assert.equal(ext.speedPreset, "turbo");

  const loc = JSON.parse(storageMap.get("sg_duck_draft_local_v10"));
  assert.equal(loc.authToken, undefined);
  assert.equal(loc.text, "explicit-manual-draft");
  assert.equal(loc._v2ManualDraft, true);
});

test("saveDraft / clearDraft / beforeunload never persist sensitive fields or resurrect cleared drafts", () => {
  const { sandbox, exp, elements, storageMap } = createWebSandbox();
  elements.get("authToken").value = "fictional-secret-pass";
  elements.get("wifiDeviceIp").value = "192.168.4.1";
  elements.get("wifiSsid").value = "TestSSID";
  elements.get("wifiPassword").value = "fictional-psk";
  elements.get("text").value = "un-saved-runtime-text";

  exp.saveDraft(false);
  exp.savePrefsNow();
  const savedAuto = JSON.parse(storageMap.get(exp.DRAFT_KEY));
  for (const sid of exp.SENSITIVE_IDS) {
    assert.equal(savedAuto[sid], undefined, `sensitive field ${sid} must not auto-persist`);
  }
  assert.equal(savedAuto.text, undefined, "un-saved text must not auto-persist");

  exp.saveDraft(true);
  const savedManual = JSON.parse(storageMap.get(exp.DRAFT_KEY));
  assert.equal(savedManual.text, "un-saved-runtime-text");
  assert.equal(savedManual._v2ManualDraft, true);
  assert.equal(savedManual.authToken, undefined);

  exp.clearDraft();
  assert.equal(exp.getSuppressUnloadSave(), true);
  assert.equal(storageMap.has(exp.DRAFT_KEY), false);
  assert.equal(elements.get("authToken").value, "");
  assert.equal(elements.get("text").value, "");

  sandbox.window.dispatch("beforeunload");
  assert.equal(storageMap.has(exp.DRAFT_KEY), false, "beforeunload must not resurrect cleared draft");
});

test("QuotaExceededError on localStorage.setItem is caught gracefully without throwing", () => {
  const { exp, elements } = createWebSandbox({ throwQuotaOnSet: true });
  elements.get("text").value = "hello";
  assert.doesNotThrow(() => exp.saveDraft(true));
  assert.match(elements.get("draftStatus").innerText, /配额不足/);
});

test("WifiTransport omits ?token= from WS URL, authenticates via first message, and distinguishes configured vs authenticated", async () => {
  const wsInstances = [];
  let nextResp = { ok: true, status: 200, json: async () => ({ ok: true, type: "status" }) };
  const { exp } = createWebSandbox({
    wsInstances,
    fetchImpl: async () => nextResp,
  });

  let endpoint = "192.168.4.1";
  let token = "fictional-ws-token";
  const tx = new exp.WifiTransport(() => {}, () => {}, () => endpoint, () => token, false);

  assert.equal(tx.configured, true);
  assert.equal(tx.authenticated, false);
  assert.equal(tx.connected, false);
  assert.equal(tx.getWsUrl(), "ws://192.168.4.1:81/ws");
  assert.equal(tx.getWsUrl().includes("token"), false);

  const okRes = await tx.send({ type: "status" });
  assert.equal(okRes.ok, true);
  assert.equal(tx.authenticated, true);
  assert.equal(wsInstances.length, 1);
  assert.equal(tx.wsConnected, false);

  wsInstances[0].triggerOpen();
  assert.equal(wsInstances[0].sent.length, 1);
  const firstFrame = JSON.parse(wsInstances[0].sent[0]);
  assert.equal(firstFrame.token, "fictional-ws-token");
  assert.equal(tx.wsConnected, false);

  wsInstances[0].triggerMessage({ ok: true, type: "status" });
  assert.equal(tx.wsConnected, true);

  nextResp = { ok: false, status: 401, json: async () => ({ ok: false, msg: "unauthorized" }) };
  const errRes = await tx.send({ type: "status" });
  assert.equal(errRes.ok, false);
  assert.equal(tx.authenticated, false);
  assert.equal(tx.connected, false);
});

test("ResponseQueue matches requestId strictly and ignores stale late responses", async () => {
  const { exp } = createWebSandbox();
  const q = new exp.ResponseQueue();
  const p2 = q.wait(2000, "status", "req_2");
  // Late response for timed-out req_1 must be ignored
  q.resolve({ ok: true, type: "status", requestId: "req_1", marker: "stale" });
  q.resolve({ ok: true, type: "status", requestId: "req_2", marker: "fresh" });
  const res = await p2;
  assert.equal(res.marker, "fresh");
});

test("assertDeviceOk rejects ok:false and returns ok:true payloads", () => {
  const { exp } = createWebSandbox();
  assert.throws(() => exp.assertDeviceOk({ ok: false, msg: "bad_auth" }), /bad_auth/);
  assert.deepEqual(exp.assertDeviceOk({ ok: true, val: 42 }), { ok: true, val: 42 });
});

test("sendViaAnyTransport blocks mutating fallback after timeout and blocks cross-MAC fallback", async () => {
  const { exp, elements } = createWebSandbox();
  exp.setCurrentMode("wifi");
  elements.get("wifiDeviceIp").value = "192.168.4.1";
  elements.get("authToken").value = "fictional-token";

  let wifiCalls = 0;
  let bleCalls = 0;
  exp.wifiTx.send = async () => { wifiCalls++; throw new Error("timeout"); };
  Object.defineProperty(exp.bleTx, "connected", { get: () => true, configurable: true });
  exp.bleTx.send = async () => { bleCalls++; return { ok: true }; };
  exp.deviceMacByChannel.wifi = "AA:BB:CC:DD:EE:01";
  exp.deviceMacByChannel.ble = "AA:BB:CC:DD:EE:01";

  // Mutating command must NOT fall back to BLE after primary Wi-Fi attempt fails/times out
  await assert.rejects(
    () => exp.sendViaAnyTransport({ type: "wifi_save", ssid: "X" }),
    /禁止自动回退/
  );
  assert.equal(wifiCalls, 1);
  assert.equal(bleCalls, 0);

  // Read-only command with mismatched MACs across channels must also block cross-device fallback
  exp.deviceMacByChannel.ble = "AA:BB:CC:DD:EE:02";
  await assert.rejects(
    () => exp.sendViaAnyTransport({ type: "status" }),
    /MAC 不一致/
  );
  assert.equal(bleCalls, 0);
});

test("syncDeviceIpToUi validates IPv4, respects manual override, and rejects mismatched MAC", () => {
  const { exp, elements } = createWebSandbox();
  const ipEl = elements.get("wifiDeviceIp");

  exp.syncDeviceIpToUi("0.0.0.0", "S", "ble", "AA:01", true);
  assert.equal(ipEl.value, "");
  exp.syncDeviceIpToUi("999.1.2.3", "S", "ble", "AA:01", true);
  assert.equal(ipEl.value, "");

  exp.syncDeviceIpToUi("192.168.1.55", "Home", "ble", "AA:01", false);
  assert.equal(ipEl.value, "192.168.1.55");

  // Different MAC must not overwrite bound device IP even with forceSync=true
  exp.syncDeviceIpToUi("192.168.1.99", "Other", "usb", "BB:02", true);
  assert.equal(ipEl.value, "192.168.1.55");

  // Manual override must not be overwritten by non-forced status sync
  ipEl.value = "192.168.1.200";
  exp.setWifiIpManualOverride(true);
  exp.syncDeviceIpToUi("192.168.1.55", "Home", "ble", "AA:01", false);
  assert.equal(ipEl.value, "192.168.1.200");
});

test("refreshBase64FromSourceFile disables silent gzip when b64DecodeTarget is raw", async () => {
  const { exp, elements } = createWebSandbox();
  elements.get("b64AutoGzip").checked = true;
  elements.get("b64DecodeTarget").value = "raw";
  const rawBytes = new Uint8Array(Buffer.from("SG-DUCK-RAW-PAYLOAD-TEST"));
  exp.setB64SourceFile({ name: "demo.txt", rawBytes, sha256: "0".repeat(64) });

  await exp.refreshBase64FromSourceFile();

  assert.equal(exp.getB64IsGzipped(), false);
  const decoded = Buffer.from(elements.get("text").value.replace(/\s+/g, ""), "base64");
  assert.deepEqual(new Uint8Array(decoded), rawBytes);
});

test("renderWifiList HTML-escapes SSID and channel values to prevent XSS", () => {
  const { exp, elements } = createWebSandbox();
  exp.renderWifiList([
    { ssid: '<img src=x onerror="alert(1)">', channel: '<svg/onload=alert(2)>', rssi: -45, encrypted: true },
  ]);
  const html = elements.get("wifiList").innerHTML;
  assert.equal(html.includes("<img"), false);
  assert.equal(html.includes("<svg"), false);
  assert.equal(html.includes("&lt;img"), true);
  assert.equal(html.includes("&lt;svg"), true);
});

test("NEW-S1: purgeLegacySensitiveStorage & setEncPassword never persist SGBOX encPassword to localStorage", () => {
  const { exp, storageMap } = createWebSandbox({
    initialStorage: {
      sg_duck_enc_pass_v1: "fictional-sgbox-pass",
      sg_duck_enc_remember_v1: "1",
    },
  });
  exp.purgeLegacySensitiveStorage();
  assert.equal(storageMap.has(exp.ENC_PASS_KEY), false);
  assert.equal(storageMap.has(exp.ENC_REMEMBER_KEY), false);

  exp.setEncPassword("fictional-runtime-sgbox-pass");
  assert.equal(exp.getEncPassword(), "fictional-runtime-sgbox-pass");
  assert.equal(storageMap.has(exp.ENC_PASS_KEY), false);
});

test("NEW-S2: WifiTransport.getBridgeWsUrl refuses long-term authToken fallback and requires one-time token", () => {
  const { exp } = createWebSandbox();
  const tx = new exp.WifiTransport(() => {}, () => {}, () => "192.168.4.1", () => "fictional-long-term-password", false);
  assert.equal(tx.getBridgeWsUrl(""), "");
  assert.equal(tx.getBridgeWsUrl(), "");
  assert.equal(tx.getBridgeWsUrl("oneTimeToken123"), "ws://192.168.4.1:81/bridge?token=oneTimeToken123");
});

test("NEW-S3: renderDropItems binds item IDs via data-drop-id without JS string interpolation", () => {
  const { exp, elements } = createWebSandbox();
  exp.setDropState({
    rev: 1,
    me: { role: "remote", name: "Browser" },
    peer: { name: "Target", online: true },
    inboxDir: "/inbox",
    items: [
      { id: "abc');alert(1);//", kind: "text", fromRole: "local", text: "hi" },
      { id: "f1'\"<script>", kind: "file", fromRole: "local", filename: "a.bin", size: 10 },
    ],
  });
  exp.renderDropItems();
  const html = elements.get("dropItemList").innerHTML;
  assert.equal(html.includes("dropCopyText('"), false);
  assert.equal(html.includes("dropDeleteItem('"), false);
  assert.equal(html.includes("dropDownloadItem('"), false);
  assert.equal(html.includes("this.dataset.dropId"), true);
  assert.equal(html.includes("<script>"), false);
});

test("NEW-S4: _randomBytes fails closed when crypto.getRandomValues is unavailable", () => {
  const { exp } = createWebSandbox();
  assert.throws(() => exp._randomBytes(16), /crypto\.getRandomValues/);
});
