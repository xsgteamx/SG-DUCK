// ===================== App State & Initialization =====================
const IS_LOCAL = TARGET_MODE === "local";
const DRAFT_KEY = IS_LOCAL ? "sg_duck_draft_local_v10" : "sg_duck_draft_ext_v10";
const MODE_KEY = "sg_duck_mode_v10";
const IP_KEY = "sg_duck_wifi_ip";
const THEME_KEY = "sg_duck_theme";

const DRAFT_IDS = [
  "text", "sendContentMode", "chineseMode", "speedPreset",
  "b64DecodeTarget", "b64TargetFile", "b64AutoGzip",
  "charDelay", "riskDelay", "lineDelay", "lineStartDelay", "chunkSize", "chunkDelay", "startDelay",
  "keepAliveEnabled", "keepAliveInterval", "keepAliveAction",
  "bleEnabled", "rgbEnabled", "rgbPin", "rgbBrightness",
  "wifiDeviceIp", "authToken", "wifiSsid", "wifiPassword"
];

let currentMode = IS_LOCAL ? "wifi" : (localStorage.getItem(MODE_KEY) || "usb");
let isDeviceBusy = false;
let sendCountdownTimer = null;
let typingPollTimer = null;
let wifiPollTimer = null;
let typingStartedAt = 0;
let b64IsGzipped = false;
let b64SourceFile = null;
let lastWifiNetworks = [];
let macrosList = [];
let editingMacroId = null;

const $ = (id) => document.getElementById(id);

function log(msg) {
  const el = $("log");
  if (!el) return;
  const line = "[" + new Date().toLocaleTimeString() + "] " + String(msg).slice(0, 2000) + "\n";
  el.textContent += line;
  if (el.textContent.length > 50000) el.textContent = el.textContent.slice(-36000);
  el.scrollTop = el.scrollHeight;
}
function clearLog() { if ($("log")) $("log").textContent = ""; }

function getToken() { return ($("authToken")?.value || "").trim(); }
function getWifiIp() { return ($("wifiDeviceIp")?.value || "").trim(); }

// ===================== Transports =====================
const usbTx = new UsbTransport(onDeviceMessage, onTransportState, log);
const bleTx = new BleTransport(onDeviceMessage, onTransportState, log, getToken);
const wifiTx = new WifiTransport(onDeviceMessage, log, getWifiIp, getToken, IS_LOCAL);

function activeTransport() {
  if (IS_LOCAL || currentMode === "wifi") return wifiTx;
  if (currentMode === "ble") return bleTx;
  return usbTx;
}

function isCurrentConnected() {
  if (IS_LOCAL) return true;
  if (currentMode === "usb") return usbTx.connected;
  if (currentMode === "ble") return bleTx.connected;
  return wifiTx.connected;
}

function sendMessage(obj) {
  return activeTransport().send(obj);
}

// ===================== Theme & Navigation =====================
function applyTheme(theme) {
  document.documentElement.setAttribute("data-theme", theme);
  localStorage.setItem(THEME_KEY, theme);
  const btn = $("themeBtn");
  if (btn) btn.innerText = theme === "dark" ? "浅色" : "深色";
}
function toggleTheme() {
  const cur = document.documentElement.getAttribute("data-theme") || "light";
  applyTheme(cur === "dark" ? "light" : "dark");
}
function showPage(name) {
  document.querySelectorAll(".page").forEach((el) => el.classList.toggle("active", el.id === "page-" + name));
  document.querySelectorAll(".nav-tab").forEach((b) => b.classList.toggle("active", b.dataset.page === name));
  if (name === "macros" && isCurrentConnected() && !macrosList.length) loadMacrosFromDevice();
  if (name === "system" && isCurrentConnected()) refreshFsList();
}

// ===================== Connection UI =====================
function switchMode(mode) {
  if (IS_LOCAL) return;
  currentMode = ["usb", "ble", "wifi"].includes(mode) ? mode : "usb";
  localStorage.setItem(MODE_KEY, currentMode);
  refreshUiState();
  log("切换控制模式：" + currentMode.toUpperCase());
}

function onTransportState(connected, kind) {
  if (connected && !IS_LOCAL) {
    currentMode = kind;
    localStorage.setItem(MODE_KEY, kind);
  }
  if (!connected && kind === currentMode) {
    isDeviceBusy = false;
    stopSendTimers();
  }
  refreshUiState();
  if (connected) {
    queryStatus().catch(() => {});
    loadMacrosFromDevice().catch(() => {});
  }
}

async function quickConnectAction() {
  if (IS_LOCAL) { queryStatus().catch(() => {}); return; }
  if (currentMode === "usb") {
    if (usbTx.connected) await usbTx.disconnect(false);
    else {
      const ok = await usbTx.reconnectAuthorized(true);
      if (!ok) await usbTx.connect(false);
    }
  } else if (currentMode === "ble") {
    if (bleTx.connected) await bleTx.disconnect(false);
    else await bleTx.connect();
  } else {
    await testWifiConnection();
  }
}

async function usbReconnect() { await usbTx.reconnectAuthorized(false); }
async function usbConnect(all) { await usbTx.connect(all); }
async function usbDisconnect() { await usbTx.disconnect(false); }
async function bleConnect() { await bleTx.connect(); }
async function bleDisconnect() { await bleTx.disconnect(false); }

async function testWifiConnection() {
  const ip = getWifiIp();
  if (!ip) { alert("请先填写开发板 IP"); showPage("network"); return; }
  localStorage.setItem(IP_KEY, ip);
  switchMode("wifi");
  showWifiAlert("warn", "测试 Wi-Fi 连接", "正在请求 http://" + ip + "/api/message ...");
  try {
    await queryStatus();
    showWifiAlert("ok", "Wi-Fi 连接成功", "已连接到 http://" + ip);
  } catch (e) {
    showWifiAlert("err", "Wi-Fi 连接失败", e.message + "（若在公网 HTTPS 页面访问局域网 HTTP，浏览器会拦截混合内容，请改用 USB/BLE 或直接打开设备内置页）");
  }
}

function openDevicePage() {
  const ip = getWifiIp();
  if (!ip) { alert("请先填写开发板 IP"); return; }
  window.open((ip.startsWith("http") ? ip : "http://" + ip), "_blank");
}

function refreshUiState() {
  const connected = isCurrentConnected();
  document.querySelectorAll("#modePills button").forEach((b) => b.classList.toggle("active", b.dataset.mode === currentMode));

  const dot = $("connDot");
  const text = $("connText");
  const topBtn = $("topConnectBtn");
  if (dot && text) {
    dot.className = "dot " + (isDeviceBusy ? "busy" : (connected ? "ok" : "warn"));
    const label = IS_LOCAL ? "内置页在线" : (currentMode === "usb" ? (usbTx.connected ? "USB 已连接" : "USB 未连接") : currentMode === "ble" ? (bleTx.connected ? "BLE 已连接" : "BLE 未连接") : (wifiTx.connected ? "Wi-Fi 就绪" : "未填 IP"));
    text.innerText = isDeviceBusy ? (label + " · 输出中") : label;
  }
  if (topBtn && !IS_LOCAL) {
    if (currentMode === "usb") topBtn.innerText = usbTx.connected ? "断开 USB" : "连接 USB";
    else if (currentMode === "ble") topBtn.innerText = bleTx.connected ? "断开 BLE" : "连接 BLE";
    else topBtn.innerText = "测试 Wi-Fi";
  } else if (topBtn && IS_LOCAL) {
    topBtn.innerText = "刷新状态";
  }

  if ($("usbBadge")) { $("usbBadge").innerText = usbTx.connected ? "已连接" : "未连接"; $("usbBadge").className = "badge " + (usbTx.connected ? "ok" : ""); }
  if ($("bleBadge")) { $("bleBadge").innerText = bleTx.connected ? "已连接" : "未连接"; $("bleBadge").className = "badge " + (bleTx.connected ? "ok" : "ble"); }
  if ($("usbDisconnectBtn")) $("usbDisconnectBtn").disabled = !usbTx.connected;
  if ($("bleDisconnectBtn")) $("bleDisconnectBtn").disabled = !bleTx.connected;

  $("sendBtn").disabled = !connected || isDeviceBusy;
  $("stopBtn").disabled = !connected;
  $("topStopBtn").disabled = !connected;
  $("topStopBtn").classList.toggle("btn-stop-active", isDeviceBusy);
  $("settingsBtn").disabled = !connected;
  $("statusBtn").disabled = !connected;
  $("rebootBtn").disabled = !connected;
  if ($("statChannel")) $("statChannel").innerText = IS_LOCAL ? "本地 HTTP" : currentMode.toUpperCase();
}

// ===================== Config & Draft =====================
function getNum(id) { return Number($(id)?.value || 0); }
function collectConfig() {
  return {
    charDelay: getNum("charDelay"),
    riskDelay: getNum("riskDelay"),
    lineDelay: getNum("lineDelay"),
    lineStartDelay: getNum("lineStartDelay"),
    chunkSize: getNum("chunkSize"),
    chunkDelay: getNum("chunkDelay"),
    startDelay: getNum("startDelay")
  };
}
function applySpeedPreset() {
  const key = $("speedPreset")?.value || "extreme";
  const s = SPEED_PRESETS[key] || SPEED_PRESETS.extreme;
  ["charDelay", "riskDelay", "lineDelay", "lineStartDelay", "chunkSize", "chunkDelay"].forEach((id) => {
    if ($(id) && s[id] !== undefined) $(id).value = s[id];
  });
  saveDraft(false);
  updateCounterAndPreview();
}
function syncSpeedPresetFromInputs() {
  const c = getNum("charDelay"), r = getNum("riskDelay"), l = getNum("lineDelay");
  for (const [k, v] of Object.entries(SPEED_PRESETS)) {
    if (v.charDelay === c && v.riskDelay === r && v.lineDelay === l) {
      if ($("speedPreset")) $("speedPreset").value = k;
      return;
    }
  }
}

function saveDraft(showMsg) {
  const data = {};
  DRAFT_IDS.forEach((id) => {
    const el = $(id);
    if (!el) return;
    data[id] = el.type === "checkbox" ? el.checked : el.value;
  });
  localStorage.setItem(DRAFT_KEY, JSON.stringify(data));
  if (showMsg && $("draftStatus")) $("draftStatus").innerText = "已手动暂存 (" + new Date().toLocaleTimeString() + ")";
}
function loadDraft(showMsg) {
  const raw = localStorage.getItem(DRAFT_KEY);
  if (!raw) { if (showMsg && $("draftStatus")) $("draftStatus").innerText = "无暂存记录"; return; }
  try {
    const d = JSON.parse(raw);
    DRAFT_IDS.forEach((id) => {
      const el = $(id);
      if (!el || d[id] === undefined) return;
      if (el.type === "checkbox") el.checked = !!d[id];
      else el.value = d[id];
    });
    if ($("rgbBrightVal") && $("rgbBrightness")) $("rgbBrightVal").innerText = $("rgbBrightness").value;
    if (showMsg && $("draftStatus")) $("draftStatus").innerText = "已恢复暂存";
  } catch (e) {
    if (showMsg && $("draftStatus")) $("draftStatus").innerText = "暂存损坏";
  }
  updateBase64BoxVisibility();
  updateCounterAndPreview();
}
function clearDraft() {
  localStorage.removeItem(DRAFT_KEY);
  $("text").value = "";
  b64SourceFile = null;
  b64IsGzipped = false;
  updateCounterAndPreview();
  if ($("draftStatus")) $("draftStatus").innerText = "已清空暂存";
}

// ===================== Base64 / File / Text Processing =====================
function updateBase64BoxVisibility() {
  const isB64 = ($("sendContentMode")?.value || "text") === "base64";
  $("base64FileBox")?.classList.toggle("hidden", !isB64);
}

async function refreshBase64FromSourceFile() {
  if (!b64SourceFile) return;
  const info = $("b64FileInfo");
  const target = $("b64DecodeTarget")?.value || "ps";
  const rawBytes = b64SourceFile.rawBytes;
  let sendBytes = rawBytes;
  let usedGzip = false;
  const wantGzip = !!$("b64AutoGzip")?.checked && target !== "transfer_txt";
  if (wantGzip && typeof CompressionStream !== "undefined") {
    const gz = await gzipBytes(rawBytes);
    if (gz && gz.length < rawBytes.length * 0.95) { sendBytes = gz; usedGzip = true; }
  }
  if (sendBytes.length > MAX_B64_FINAL_BYTES) {
    const msg = (usedGzip ? "gzip 压缩后仍" : "文件") + "超过 512 KB 单包上限（" + formatBytes(sendBytes.length) + "）。";
    if (info) info.innerText = msg;
    showSendAlert("err", "文件超限", msg);
    return;
  }
  b64IsGzipped = usedGzip;
  const b64 = normalizeBase64(bytesToBase64(sendBytes), 76);
  $("text").value = b64;
  saveDraft(false);
  updateCounterAndPreview();
  const est = estimateTypingSeconds(b64.length, collectConfig());
  const gzNote = target === "transfer_txt"
    ? "（TXT 原始字节 + SHA-256）"
    : (usedGzip ? " → gzip " + formatBytes(sendBytes.length) + "（省 " + Math.round((1 - sendBytes.length / rawBytes.length) * 100) + "%）" : "（未压缩）");
  if (info) info.innerText = "已载入：" + b64SourceFile.name + " (" + formatBytes(rawBytes.length) + gzNote + ") · Base64 " + b64.length + " 字符 · 预计 " + formatDurationText(est);
}

async function handleBase64FileSelect(file) {
  if (!file) return;
  if ($("sendContentMode").value !== "base64") {
    $("sendContentMode").value = "base64";
    updateBase64BoxVisibility();
  }
  const info = $("b64FileInfo");
  if (file.size === 0) { if (info) info.innerText = "所选文件为空"; return; }
  if (file.size > MAX_B64_PICK_BYTES) {
    const msg = "文件超过 2 MB 上限（" + formatBytes(file.size) + "）。";
    if (info) info.innerText = msg;
    showSendAlert("err", "文件过大", msg);
    return;
  }
  const rawBytes = new Uint8Array(await file.arrayBuffer());
  const safeName = sanitizeTargetFilename(file.name);
  const sha256 = sha256Hex(rawBytes);
  b64SourceFile = { name: safeName, rawBytes, sha256 };
  if ($("b64TargetFile")) $("b64TargetFile").value = safeName;
  await refreshBase64FromSourceFile();
  log("本地转换 Base64：" + safeName + " (" + formatBytes(file.size) + ", SHA256=" + sha256.slice(0, 12) + "...)");
}

function wrapBase64DecodeCommand(pureB64) {
  const target = $("b64DecodeTarget")?.value || "raw";
  if (target === "raw") return pureB64;
  const fn = sanitizeTargetFilename($("b64TargetFile")?.value || "sg_file.bin");
  if (target === "transfer_txt") {
    let size = 0, sha = "";
    if (b64SourceFile && !b64IsGzipped) { size = b64SourceFile.rawBytes.length; sha = b64SourceFile.sha256; }
    else { const dec = base64ToBytes(pureB64); size = dec.length; sha = sha256Hex(dec); }
    return "FILE_NAME=" + fn + "\nFILE_SIZE=" + size + "\nSHA256=" + sha + "\n\n--------------------------------\n\n" + pureB64 + "\n";
  }
  if (target === "ps") {
    if (b64IsGzipped) return "$b=@'\n" + pureB64 + "\n'@\n$ms=New-Object IO.MemoryStream(,[Convert]::FromBase64String($b));$gz=New-Object IO.Compression.GzipStream($ms,[IO.Compression.CompressionMode]::Decompress);$o=[IO.File]::Create('" + fn + "');$gz.CopyTo($o);$o.Close();$gz.Close();$ms.Close()\n";
    return "$b=@'\n" + pureB64 + "\n'@\n[IO.File]::WriteAllBytes('" + fn + "',[Convert]::FromBase64String($b))\n";
  }
  if (target === "bash") {
    if (b64IsGzipped) return "cat <<'SG_B64_EOF' | base64 -d | gzip -d > '" + fn + "'\n" + pureB64 + "\nSG_B64_EOF\n";
    return "cat <<'SG_B64_EOF' | base64 -d > '" + fn + "'\n" + pureB64 + "\nSG_B64_EOF\n";
  }
  return pureB64;
}

function getProcessedText(raw) {
  const mode = $("sendContentMode")?.value || "text";
  if (mode === "base64") {
    const pure = normalizeBase64(raw, 76);
    return pure ? wrapBase64DecodeCommand(pure) : "";
  }
  const cn = $("chineseMode")?.value || "unicode";
  if (cn === "skip") return skipChineseChars(raw);
  if (cn === "unicode") return convertChineseToUnicode(raw);
  return String(raw || "");
}

function updateCounterAndPreview() {
  const raw = $("text")?.value || "";
  const cfg = collectConfig();
  const est = raw.length ? (" · 约 " + formatDurationText(estimateTypingSeconds(raw.length, cfg))) : "";
  if ($("counter")) $("counter").innerText = raw.length + " 字符" + est;
  const pv = $("previewBox");
  if (pv && !pv.classList.contains("hidden")) {
    try {
      const out = getProcessedText(raw);
      pv.textContent = out.length > 4000 ? (out.slice(0, 4000) + "\n... (共 " + out.length + " 字符，已截断预览)") : (out || "(空)");
    } catch (e) {
      pv.textContent = "预览错误：" + e.message;
    }
  }
}
function togglePreview() {
  $("previewBox")?.classList.toggle("hidden");
  updateCounterAndPreview();
}

// ===================== Alerts & Typing Control =====================
function showSendAlert(cls, title, text, meta, pct) {
  const box = $("sendAlert");
  if (!box) return;
  box.className = "alert " + (cls || "");
  $("sendAlertTitle").innerText = title || "";
  $("sendAlertText").innerText = text || "";
  $("sendAlertMeta").innerText = meta || "";
  const wrap = $("sendProgressWrap");
  const fill = $("sendProgressFill");
  if (typeof pct === "number") {
    wrap.classList.remove("hidden");
    fill.style.width = Math.max(0, Math.min(100, pct)) + "%";
  } else {
    wrap.classList.add("hidden");
  }
}

function showWifiAlert(cls, title, text) {
  const box = $("wifiAlert");
  if (!box) return;
  box.className = "alert " + (cls || "");
  $("wifiAlertTitle").innerText = title || "";
  $("wifiAlertText").innerText = text || "";
}

function stopSendTimers() {
  if (sendCountdownTimer) { clearInterval(sendCountdownTimer); sendCountdownTimer = null; }
  if (typingPollTimer) { clearInterval(typingPollTimer); typingPollTimer = null; }
}

function startCountdown(ms, label) {
  if (sendCountdownTimer) clearInterval(sendCountdownTimer);
  let remain = Math.ceil(ms / 1000);
  showSendAlert("warn", label || "准备输出，请切到目标窗口", "倒计时 " + remain + " 秒后开始模拟键盘输出（可随时按 Esc 急停）", remain + "s", 0);
  sendCountdownTimer = setInterval(() => {
    remain--;
    if (remain > 0) {
      showSendAlert("warn", label || "准备输出，请切到目标窗口", "倒计时 " + remain + " 秒后开始模拟键盘输出（可随时按 Esc 急停）", remain + "s", 0);
    } else {
      clearInterval(sendCountdownTimer);
      sendCountdownTimer = null;
      typingStartedAt = Date.now();
      showSendAlert("ok", "正在输出...", "请勿移动光标或切换窗口，按 Esc 可立即中止。", "0%", 2);
    }
  }, 1000);
}

function startProgressPoll() {
  if (typingPollTimer) clearInterval(typingPollTimer);
  typingPollTimer = setInterval(() => {
    if (!isCurrentConnected()) { stopSendTimers(); return; }
    sendMessage({ type: "status" }).catch(() => {});
  }, 1000);
}

async function sendText() {
  const raw = $("text").value || "";
  let text = "";
  try { text = getProcessedText(raw); }
  catch (e) { showSendAlert("err", "文本处理失败", e.message); return; }
  if (!text.length) { showSendAlert("err", "内容为空", "处理后没有可发送的字符。"); return; }
  if (text.length > MAX_SEND_PAYLOAD_CHARS) {
    showSendAlert("err", "内容超限", "长度 " + text.length + " 超过单包上限 " + MAX_SEND_PAYLOAD_CHARS);
    return;
  }
  saveDraft(false);
  const cfg = collectConfig();
  showSendAlert("warn", "正在下发到开发板...", "总长度 " + text.length + " 字符");
  try {
    const resp = await sendMessage({ type: "type", text, config: cfg });
    if (resp && resp.ok === false) { showSendAlert("err", "设备拒绝", resp.msg || "error"); return; }
    isDeviceBusy = true;
    refreshUiState();
    startCountdown(cfg.startDelay);
    startProgressPoll();
    log("已启动非阻塞输入：" + text.length + " 字符");
  } catch (e) {
    isDeviceBusy = false;
    stopSendTimers();
    refreshUiState();
    showSendAlert("err", "发送失败", e.message);
    log("发送失败：" + e.message);
  }
}

async function stopTyping() {
  try {
    showSendAlert("warn", "正在紧急停止...", "已下发停止并释放全部按键");
    await sendMessage({ type: "type_stop" });
  } catch (e) {
    log("急停失败：" + e.message);
  }
}

// ===================== Device Commands =====================
async function queryStatus() { return await sendMessage({ type: "status" }); }
async function sendReboot() {
  if (!confirm("确认重启 SG-DUCK 开发板？")) return;
  await sendMessage({ type: "reboot" });
  log("已发送重启指令");
}
async function sendKeepAliveSettings() {
  saveDraft(false);
  await sendMessage({
    type: "settings",
    keepAliveEnabled: $("keepAliveEnabled").checked,
    keepAliveInterval: getNum("keepAliveInterval"),
    keepAliveAction: $("keepAliveAction").value
  });
  log("保活设置已保存");
}
async function sendHardwareSettings() {
  saveDraft(false);
  await sendMessage({
    type: "settings",
    bleEnabled: $("bleEnabled").checked,
    rgbEnabled: $("rgbEnabled").checked,
    rgbPin: getNum("rgbPin"),
    rgbBrightness: getNum("rgbBrightness")
  });
  log("硬件设置（BLE / RGB 灯）已保存");
}

// ===================== Dual-Serial Bridge Controls =====================
function updateBridgeUi(obj) {
  if (!obj || typeof obj !== "object") return;
  const active = !!obj.bridgeActive;
  const baud = obj.bridgeBaud || 921600;
  const cdc = !!obj.usbCdcConnected;
  if ($("statBridge")) $("statBridge").innerText = active ? ("透传 " + baud) : "待机";
  if ($("statUsbCdc")) $("statUsbCdc").innerText = cdc ? "已打开" : "未打开";
  if ($("bridgeBadge")) {
    $("bridgeBadge").innerText = active ? ("透传中 · " + baud + " bps") : "待机";
    $("bridgeBadge").className = "badge " + (active ? "ok" : "");
  }
  if ($("bridgeCdcState")) $("bridgeCdcState").innerText = cdc ? "目标机已连接" : "目标机未打开";
  if ($("bridgeTxStat") && obj.bridgeUartToUsbBytes !== undefined) $("bridgeTxStat").innerText = formatBytes(obj.bridgeUartToUsbBytes);
  if ($("bridgeRxStat") && obj.bridgeUsbToUartBytes !== undefined) $("bridgeRxStat").innerText = formatBytes(obj.bridgeUsbToUartBytes);
  if ($("bridgeBaud") && obj.bridgeBaud) $("bridgeBaud").value = String(obj.bridgeBaud);
  if ($("bridgeAutoStart") && obj.bridgeAutoStart !== undefined) $("bridgeAutoStart").checked = !!obj.bridgeAutoStart;
}

async function startSerialBridge() {
  const baud = parseInt($("bridgeBaud")?.value || "921600", 10) || 921600;
  try {
    const res = await sendMessage({ type: "bridge_start", baud, save: true });
    updateBridgeUi(res);
    log("已开启双串口透传 (" + baud + " bps)");
    if (!IS_LOCAL && currentMode === "usb" && usbTx.connected) {
      await usbTx.disconnect(false);
      log("已自动释放浏览器 COM 口，可立即运行 PC 桥接脚本。");
    }
  } catch (e) { log("开启透传失败：" + e.message); }
}

async function stopSerialBridge() {
  try {
    const res = await sendMessage({ type: "bridge_stop" });
    updateBridgeUi(res);
    log("已退出双串口透传，CH343 恢复 115200 控制台");
  } catch (e) { log("停止透传失败：" + e.message); }
}

async function refreshBridgeStatus() {
  try {
    const res = await sendMessage({ type: "bridge_status" });
    updateBridgeUi(res);
  } catch (e) { log("查询透传状态失败：" + e.message); }
}

async function saveBridgeSettings() {
  try {
    const baud = parseInt($("bridgeBaud")?.value || "921600", 10) || 921600;
    const autoStart = !!$("bridgeAutoStart")?.checked;
    await sendMessage({ type: "settings", bridgeBaud: baud, bridgeAutoStart: autoStart });
    log("双串口透传默认配置已保存：" + baud + " bps，开机自启=" + (autoStart ? "开" : "关"));
  } catch (e) { log("保存透传配置失败：" + e.message); }
}

// ===================== Macros & Shortcuts =====================
async function sendKeyCombo(combo) {
  try {
    await sendMessage({ type: "hid_key", combo });
    log("已发送组合键：" + combo);
  } catch (e) { log("组合键失败：" + e.message); }
}
function sendCustomCombo() {
  const v = ($("customComboInput")?.value || "").trim();
  if (v) sendKeyCombo(v);
}

async function loadMacrosFromDevice() {
  if (!isCurrentConnected()) return;
  try {
    const res = await sendMessage({ type: "macros_get" });
    if (res && Array.isArray(res.macros)) {
      macrosList = res.macros;
      renderMacroGrid();
    }
  } catch (e) { log("读取宏库失败：" + e.message); }
}

function renderMacroGrid() {
  const grid = $("macroGrid");
  if (!grid) return;
  if (!macrosList.length) {
    grid.innerHTML = '<div class="muted">暂无快捷宏，点击右上角“新建宏”添加。</div>';
    return;
  }
  const kindLabel = { key: "组合键", macro: "宏脚本", text: "文本" };
  grid.innerHTML = macrosList.map((m, i) => `
    <div class="macro-card">
      <div class="row-between">
        <div class="macro-name">${escapeHtml(m.name)}</div>
        <span class="badge">${kindLabel[m.kind] || m.kind}</span>
      </div>
      <div class="macro-desc">${escapeHtml(m.desc || "")}</div>
      <div class="macro-code">${escapeHtml(m.content || "")}</div>
      <div class="actions" style="margin-top:auto;padding-top:4px">
        <button class="btn btn-primary btn-xs" onclick="runMacroByIndex(${i})">运行</button>
        <button class="btn btn-secondary btn-xs" onclick="editMacroByIndex(${i})">编辑</button>
        <button class="btn btn-ghost btn-xs" onclick="deleteMacroByIndex(${i})">删除</button>
      </div>
    </div>
  `).join("");
}

async function runMacroByIndex(idx) {
  const m = macrosList[idx];
  if (!m) return;
  try {
    if (m.kind === "key") {
      await sendKeyCombo(m.content);
    } else if (m.kind === "text") {
      const cfg = collectConfig();
      const resp = await sendMessage({ type: "type", text: m.content, config: cfg });
      if (resp && resp.ok !== false) {
        isDeviceBusy = true; refreshUiState();
        startCountdown(cfg.startDelay, "执行文本片段：" + m.name);
        startProgressPoll();
      }
    } else {
      const resp = await sendMessage({ type: "macro_run", script: m.content, startDelay: 1200 });
      if (resp && resp.ok !== false) {
        isDeviceBusy = true; refreshUiState();
        startCountdown(1200, "执行宏脚本：" + m.name);
        startProgressPoll();
      }
    }
    log("已触发快捷宏：" + m.name);
  } catch (e) { log("运行宏失败：" + e.message); }
}

function editMacroByIndex(idx) {
  const m = macrosList[idx];
  if (!m) return;
  editingMacroId = m.id;
  $("macroFormTitle").innerText = "编辑宏：" + m.name;
  $("macroName").value = m.name || "";
  $("macroKind").value = m.kind || "macro";
  $("macroDesc").value = m.desc || "";
  $("macroContent").value = m.content || "";
}

function resetMacroForm() {
  editingMacroId = null;
  $("macroFormTitle").innerText = "新建宏";
  $("macroName").value = "";
  $("macroKind").value = "macro";
  $("macroDesc").value = "";
  $("macroContent").value = "";
}

async function saveMacroItem() {
  const name = ($("macroName").value || "").trim();
  const kind = $("macroKind").value || "macro";
  const desc = ($("macroDesc").value || "").trim();
  const content = $("macroContent").value || "";
  if (!name || !content.trim()) { alert("名称和内容不能为空"); return; }
  if (editingMacroId) {
    const item = macrosList.find((x) => x.id === editingMacroId);
    if (item) Object.assign(item, { name, kind, desc, content });
  } else {
    macrosList.push({ id: "m_" + Date.now().toString(36), name, kind, desc, content });
  }
  renderMacroGrid();
  resetMacroForm();
  try {
    await sendMessage({ type: "macros_save", macros: macrosList });
    log("宏库已保存到板载 LittleFS");
  } catch (e) { log("保存宏库失败：" + e.message); }
}

async function deleteMacroByIndex(idx) {
  const m = macrosList[idx];
  if (!m || !confirm("确认删除宏「" + m.name + "」？")) return;
  macrosList.splice(idx, 1);
  renderMacroGrid();
  try { await sendMessage({ type: "macros_save", macros: macrosList }); }
  catch (e) { log("同步删除失败：" + e.message); }
}

async function testRunMacroForm() {
  const kind = $("macroKind").value;
  const content = $("macroContent").value || "";
  if (!content.trim()) return;
  if (kind === "key") await sendKeyCombo(content);
  else if (kind === "macro") {
    const resp = await sendMessage({ type: "macro_run", script: content, startDelay: 1500 });
    if (resp && resp.ok !== false) { isDeviceBusy = true; refreshUiState(); startCountdown(1500, "试运行宏脚本"); startProgressPoll(); }
  } else {
    await sendMessage({ type: "type", text: content, config: collectConfig() });
  }
}

// ===================== Virtual Touchpad & Live Keyboard =====================
let padDx = 0, padDy = 0, padWheel = 0, padFlushTimer = null;
function schedulePadFlush() {
  if (padFlushTimer) return;
  padFlushTimer = setTimeout(() => {
    padFlushTimer = null;
    const dx = Math.round(padDx), dy = Math.round(padDy), wheel = Math.round(padWheel);
    padDx = 0; padDy = 0; padWheel = 0;
    if ((dx || dy || wheel) && isCurrentConnected() && !isDeviceBusy) {
      sendMessage({ type: "hid_mouse", action: "move", dx, dy, wheel, silent: true }).catch(() => {});
    }
  }, 35);
}

async function sendMouseAction(action, button) {
  if (!isCurrentConnected()) return;
  try { await sendMessage({ type: "hid_mouse", action, button, silent: true }); }
  catch (e) { log("鼠标控制失败：" + e.message); }
}

function initTouchpad() {
  const pad = $("touchpad");
  const scroll = $("scrollStrip");
  if (!pad) return;
  let active = false, lastX = 0, lastY = 0, moved = 0, downAt = 0;

  pad.addEventListener("pointerdown", (e) => {
    active = true; moved = 0; downAt = Date.now();
    lastX = e.clientX; lastY = e.clientY;
    pad.classList.add("active");
    pad.setPointerCapture(e.pointerId);
  });
  pad.addEventListener("pointermove", (e) => {
    if (!active) return;
    const sens = Number($("padSens")?.value || 1.8);
    const dx = (e.clientX - lastX) * sens;
    const dy = (e.clientY - lastY) * sens;
    lastX = e.clientX; lastY = e.clientY;
    moved += Math.abs(dx) + Math.abs(dy);
    padDx += dx; padDy += dy;
    schedulePadFlush();
  });
  const endPad = () => {
    if (!active) return;
    active = false;
    pad.classList.remove("active");
    if (moved < 8 && Date.now() - downAt < 260) {
      sendMouseAction("click", "left");
    }
  };
  pad.addEventListener("pointerup", endPad);
  pad.addEventListener("pointercancel", endPad);
  pad.addEventListener("wheel", (e) => {
    e.preventDefault();
    padWheel += e.deltaY > 0 ? -2 : 2;
    schedulePadFlush();
  }, { passive: false });

  if (scroll) {
    let sAct = false, sY = 0, acc = 0;
    scroll.addEventListener("pointerdown", (e) => { sAct = true; sY = e.clientY; acc = 0; scroll.setPointerCapture(e.pointerId); });
    scroll.addEventListener("pointermove", (e) => {
      if (!sAct) return;
      acc += (sY - e.clientY); sY = e.clientY;
      if (Math.abs(acc) >= 18) {
        padWheel += acc > 0 ? 1 : -1;
        acc = 0;
        schedulePadFlush();
      }
    });
    scroll.addEventListener("pointerup", () => { sAct = false; });
    scroll.addEventListener("pointercancel", () => { sAct = false; });
  }

  const liveInput = $("liveKeyCapture");
  if (liveInput) {
    const specialMap = {
      Enter: "ENTER", Backspace: "BACKSPACE", Tab: "TAB", Escape: "ESC",
      Delete: "DELETE", Insert: "INSERT", Home: "HOME", End: "END",
      PageUp: "PAGEUP", PageDown: "PAGEDOWN", ArrowUp: "UP", ArrowDown: "DOWN",
      ArrowLeft: "LEFT", ArrowRight: "RIGHT", " ": "SPACE"
    };
    liveInput.addEventListener("keydown", (e) => {
      if (!isCurrentConnected() || isDeviceBusy) return;
      if (["Shift", "Control", "Alt", "Meta"].includes(e.key)) return;
      e.preventDefault();
      const parts = [];
      if (e.ctrlKey) parts.push("CTRL");
      if (e.altKey) parts.push("ALT");
      if (e.shiftKey && (parts.length > 0 || specialMap[e.key] || /^F\d+$/.test(e.key))) parts.push("SHIFT");
      if (e.metaKey) parts.push("WIN");

      if (parts.length > 0 || specialMap[e.key] || /^F\d{1,2}$/.test(e.key)) {
        const k = specialMap[e.key] || e.key.toUpperCase();
        parts.push(k);
        sendMessage({ type: "hid_key", combo: parts.join("+"), silent: true }).catch(() => {});
      } else if (e.key.length === 1 && e.key.charCodeAt(0) <= 126) {
        sendMessage({ type: "hid_text_raw", text: e.key, silent: true }).catch(() => {});
      }
      liveInput.value = "";
    });
  }
  const qt = $("liveQuickText");
  if (qt) qt.addEventListener("keydown", (e) => { if (e.key === "Enter") { e.preventDefault(); sendLiveQuickText(); } });
}

async function sendLiveQuickText() {
  const el = $("liveQuickText");
  const txt = el?.value || "";
  if (!txt) return;
  try {
    await sendMessage({ type: "hid_text_raw", text: txt });
    el.value = "";
  } catch (e) { log("直发失败：" + e.message); }
}

// ===================== Wi-Fi Config (Any-Mode Auto Routing & Auto IP Sync) =====================
let lastSyncedIp = "";

function syncDeviceIpToUi(ip, ssid) {
  const cleanIp = String(ip || "").trim();
  if (!cleanIp || IS_LOCAL) return;
  const ipInput = $("wifiDeviceIp");
  const changed = cleanIp !== lastSyncedIp || (ipInput && ipInput.value.trim() !== cleanIp);
  lastSyncedIp = cleanIp;
  if (ipInput) ipInput.value = cleanIp;
  localStorage.setItem(IP_KEY, cleanIp);
  saveDraft(false);
  if ($("wifiModeBadge")) {
    $("wifiModeBadge").innerText = "已同步 " + cleanIp;
    $("wifiModeBadge").className = "badge ok";
  }
  if ($("statIp")) $("statIp").innerText = cleanIp;
  refreshUiState();
  if (changed) {
    log("已自动同步开发板 Wi-Fi IP：" + cleanIp + (ssid ? " (" + ssid + ")" : ""));
  }
}

function startWifiStatusPoll() {
  if (wifiPollTimer) clearInterval(wifiPollTimer);
  let tries = 0;
  wifiPollTimer = setInterval(() => {
    if (++tries > 12) { clearInterval(wifiPollTimer); wifiPollTimer = null; return; }
    sendViaAnyTransport({ type: "wifi_status" }, true).catch(() => {});
  }, 1600);
}

async function sendViaAnyTransport(obj, quiet) {
  if (IS_LOCAL) return { data: await wifiTx.send(obj), via: "本地 HTTP" };

  // 优先使用当前已连接的通道；若当前模式未就绪（例如顶栏切在 Wi-Fi 但尚未填 IP），自动回退到在线的 USB / BLE / Wi-Fi
  const order = [];
  if (currentMode === "usb") order.push(["USB 串口", usbTx], ["BLE 5.0", bleTx], ["Wi-Fi HTTP", wifiTx]);
  else if (currentMode === "ble") order.push(["BLE 5.0", bleTx], ["USB 串口", usbTx], ["Wi-Fi HTTP", wifiTx]);
  else order.push(["Wi-Fi HTTP", wifiTx], ["USB 串口", usbTx], ["BLE 5.0", bleTx]);

  let lastErr = null;
  for (const [label, tx] of order) {
    if (!tx.connected) continue;
    try {
      const data = await tx.send(obj);
      return { data, via: label };
    } catch (e) {
      lastErr = e;
    }
  }

  // 若全部通道都尚未连接，先静默尝试自动重连已授权 USB 串口
  if (!quiet && !usbTx.connected) {
    const ok = await usbTx.reconnectAuthorized(true);
    if (ok) {
      const data = await usbTx.send(obj);
      return { data, via: "USB 串口" };
    }
  }

  throw lastErr || new Error("当前未连接到开发板，请先连接 USB、BLE 5.0 或填写已有 Wi-Fi IP。");
}

async function scanWifi() {
  showWifiAlert("warn", "正在扫描 Wi-Fi", "正在扫描附近 2.4GHz Wi-Fi（约 2~4 秒）...");
  $("wifiList").innerHTML = '<div class="muted">正在扫描附近 2.4GHz Wi-Fi...</div>';
  try {
    const { data, via } = await sendViaAnyTransport({ type: "wifi_scan" });
    if (data && data.ok === false) {
      $("wifiList").innerHTML = '<div class="muted">扫描失败，请重试。</div>';
      showWifiAlert("err", "扫描失败（" + via + "）", data.msg || "设备返回错误");
      return;
    }
    const count = Array.isArray(data?.networks) ? data.networks.length : 0;
    showWifiAlert("ok", "扫描完成（经 " + via + "）", "共发现 " + count + " 个 2.4GHz Wi-Fi，点击列表项即可填入 SSID。");
  } catch (e) {
    $("wifiList").innerHTML = '<div class="muted">扫描失败：' + escapeHtml(e.message) + '</div>';
    showWifiAlert("err", "无法扫描 Wi-Fi", e.message);
  }
}

async function queryWifiStatus() {
  try {
    const { data, via } = await sendViaAnyTransport({ type: "wifi_status" });
    if (data && data.connected) {
      showWifiAlert("ok", "Wi-Fi 已连接（经 " + via + "）", "SSID: " + data.ssid + " · IP: " + data.ip + " · RSSI: " + data.rssi + " dBm");
    } else if (data && data.connecting) {
      showWifiAlert("warn", "Wi-Fi 连接中（经 " + via + "）", "正在连接 " + (data.savedSsid || "") + "，连上后将自动同步 IP...");
      startWifiStatusPoll();
    } else {
      showWifiAlert("warn", "Wi-Fi 未连接（经 " + via + "）", data?.setupPortalActive ? "设备当前处于配网热点模式（SG_Duck / 192.168.4.1），可直接点击上方扫描并配网。" : "设备暂未连入 Wi-Fi。");
    }
  } catch (e) {
    showWifiAlert("err", "查询 Wi-Fi 状态失败", e.message);
  }
}

async function clearWifiConfig() {
  if (!confirm("确认清空板子保存的 Wi-Fi 配置？")) return;
  try {
    await sendViaAnyTransport({ type: "wifi_clear" });
    showWifiAlert("warn", "已清空 Wi-Fi", "开发板已切回 SG_Duck 配网热点");
  } catch (e) {
    showWifiAlert("err", "清空失败", e.message);
  }
}

async function saveWifi() {
  const ssid = ($("wifiSsid").value || "").trim();
  const password = $("wifiPassword").value || "";
  if (!ssid) { alert("SSID 不能为空"); return; }
  try {
    const { via } = await sendViaAnyTransport({ type: "wifi_save", ssid, password });
    showWifiAlert("warn", "正在连接 Wi-Fi（经 " + via + "）", "已提交 " + ssid + "，连上后会自动同步新 IP 到「开发板 IP」框（最多等待 15 秒）...");
    startWifiStatusPoll();
  } catch (e) {
    showWifiAlert("err", "提交配网失败", e.message);
  }
}

function renderWifiList(networks) {
  lastWifiNetworks = [...(networks || [])].sort((a, b) => (b.rssi || -999) - (a.rssi || -999));
  const box = $("wifiList");
  if (!lastWifiNetworks.length) { box.innerHTML = '<div class="muted">未扫描到 2.4GHz Wi-Fi。</div>'; return; }
  box.innerHTML = lastWifiNetworks.map((n, i) => `
    <div class="list-item clickable" onclick="selectWifi(${i})">
      <div><strong>${escapeHtml(n.ssid || "(隐藏 SSID)")}</strong> <span class="muted">CH ${n.channel || ""} · ${n.encrypted ? "加密" : "开放"}</span></div>
      <span class="badge">${n.rssi} dBm</span>
    </div>
  `).join("");
}
function selectWifi(i) {
  const n = lastWifiNetworks[i];
  if (!n) return;
  $("wifiSsid").value = n.ssid || "";
  document.querySelectorAll("#wifiList .list-item").forEach((el, idx) => el.classList.toggle("selected", idx === i));
}

// ===================== Web OTA & LittleFS Manager =====================
function getHttpBaseForUpload() {
  if (IS_LOCAL) return "";
  const ip = getWifiIp();
  if (!ip) throw new Error("Web OTA / 文件上传需要局域网 HTTP 连接，请先在「连接 & Wi-Fi」填写开发板 IP（或直接打开设备内置页）。");
  return ip.startsWith("http") ? ip.replace(/\/$/, "") : ("http://" + ip);
}

function startWebOta() {
  const file = $("otaFileInput")?.files?.[0];
  if (!file) { alert("请先选择编译好的 .bin 固件文件"); return; }
  if (!confirm("确认通过 Web OTA 刷入「" + file.name + "」(" + formatBytes(file.size) + ")？升级后设备将自动重启。")) return;
  let base = "";
  try { base = getHttpBaseForUpload(); } catch (e) { alert(e.message); return; }

  const wrap = $("otaProgressWrap"), fill = $("otaProgressFill"), st = $("otaStatus"), btn = $("otaBtn");
  wrap.classList.remove("hidden"); fill.style.width = "0%"; btn.disabled = true;
  st.innerText = "正在上传固件...";

  const xhr = new XMLHttpRequest();
  xhr.open("POST", base + "/api/ota?token=" + encodeURIComponent(getToken()), true);
  xhr.upload.onprogress = (ev) => {
    if (ev.lengthComputable) {
      const pct = Math.round((ev.loaded / ev.total) * 100);
      fill.style.width = pct + "%";
      st.innerText = "上传并刷写中：" + pct + "% (" + formatBytes(ev.loaded) + " / " + formatBytes(ev.total) + ")";
    }
  };
  xhr.onload = () => {
    btn.disabled = false;
    try {
      const data = JSON.parse(xhr.responseText);
      if (xhr.status === 200 && data.ok) {
        fill.style.width = "100%";
        st.innerText = "OTA 升级成功！开发板正在重启，约 3~5 秒后可刷新状态。";
        log("Web OTA 升级成功：" + data.bytes + " 字节");
      } else {
        st.innerText = "OTA 失败：" + (data.msg || xhr.statusText);
      }
    } catch (_) { st.innerText = "OTA 响应异常：HTTP " + xhr.status; }
  };
  xhr.onerror = () => { btn.disabled = false; st.innerText = "OTA 网络错误（公网 HTTPS 无法直连局域网 HTTP，请在设备内置页执行 OTA）。"; };
  const fd = new FormData();
  fd.append("firmware", file, file.name);
  xhr.send(fd);
}

async function refreshFsList() {
  if (!isCurrentConnected()) return;
  try {
    const res = await sendMessage({ type: "fs_list" });
    if (res && Array.isArray(res.files)) renderFsList(res);
  } catch (e) { log("读取文件列表失败：" + e.message); }
}

function renderFsList(res) {
  const box = $("fsList");
  if ($("fsStatus")) $("fsStatus").innerText = "已用 " + (res.usedKB || 0) + " KB / 共 " + (res.totalKB || 0) + " KB";
  if (!box) return;
  if (!res.files || !res.files.length) { box.innerHTML = '<div class="muted">LittleFS 目录为空</div>'; return; }
  box.innerHTML = res.files.map((f) => `
    <div class="list-item">
      <div><code>${escapeHtml(f.name)}</code> <span class="muted">(${formatBytes(f.size || 0)})</span></div>
      ${f.name === "/index.html" ? '<span class="badge ok">核心页</span>' : `<button class="btn btn-ghost btn-xs" onclick="deleteFsFile('${escapeHtml(f.name)}')">删除</button>`}
    </div>
  `).join("");
}

async function deleteFsFile(path) {
  if (!confirm("确认删除板载文件 " + path + "？")) return;
  await sendMessage({ type: "fs_delete", path });
  refreshFsList();
}

function uploadFsFile() {
  const file = $("fsUploadInput")?.files?.[0];
  if (!file) { alert("请先选择要上传的文件（如 index.html）"); return; }
  let base = "";
  try { base = getHttpBaseForUpload(); } catch (e) { alert(e.message); return; }
  const st = $("fsStatus");
  if (st) st.innerText = "正在上传 " + file.name + "...";
  const fd = new FormData();
  fd.append("file", file, file.name);
  fetch(base + "/api/fs/upload?token=" + encodeURIComponent(getToken()), { method: "POST", body: fd })
    .then((r) => r.json())
    .then((d) => {
      if (d.ok) {
        log("LittleFS 上传成功：" + d.path + " (" + formatBytes(d.size) + ")");
        refreshFsList();
      } else {
        if (st) st.innerText = "上传失败：" + d.msg;
      }
    })
    .catch((e) => { if (st) st.innerText = "上传网络错误：" + e.message; });
}

// ===================== Incoming Device JSON Handler =====================
function onDeviceMessage(obj) {
  if (!obj || typeof obj !== "object") return;
  if (obj.firmware && $("topFwVer")) $("topFwVer").innerText = "FW: " + obj.firmware;

  if (obj.type === "type_done") {
    isDeviceBusy = false;
    stopSendTimers();
    refreshUiState();
    showSendAlert("ok", obj.msg === "macro_done" ? "宏脚本执行完成" : "输入完成", "已完成 " + (obj.sent || obj.total || 0) + " / " + (obj.total || 0), "100%", 100);
    log("任务完成：" + JSON.stringify(obj));
    return;
  }

  if (obj.type === "type_stop") {
    isDeviceBusy = false;
    stopSendTimers();
    refreshUiState();
    showSendAlert("warn", "已紧急停止", "已中止输出并释放所有按键（已完成 " + (obj.sent || 0) + "/" + (obj.total || 0) + "）");
    log("紧急停止：" + JSON.stringify(obj));
    return;
  }

  if (obj.type === "status") {
    const wasBusy = isDeviceBusy;
    isDeviceBusy = !!obj.typingActive;
    refreshUiState();

    if ($("statIp")) $("statIp").innerText = obj.wifiConnected ? (obj.ip || "已连接") : (obj.setupPortalActive ? "热点 192.168.4.1" : "未连接");
    if ($("statBle")) $("statBle").innerText = obj.bleConnected ? ("已连 MTU " + (obj.bleMtu || 23)) : (obj.bleEnabled ? "广播待机" : "已关闭");
    if ($("statKeepAlive")) $("statKeepAlive").innerText = obj.keepAliveEnabled ? ("开启 (" + obj.keepAliveInterval + "s)") : "关闭";
    if ($("kaBadge")) { $("kaBadge").innerText = obj.keepAliveEnabled ? "运行中" : "关闭"; $("kaBadge").className = "badge " + (obj.keepAliveEnabled ? "warn" : ""); }
    if ($("statPsram")) $("statPsram").innerText = (obj.freePsramKB || 0) + " / " + (obj.psramSizeKB || 0) + " KB";
    if ($("statFs")) $("statFs").innerText = (obj.littleFsUsedKB || 0) + " / " + (obj.littleFsTotalKB || 0) + " KB";
    updateBridgeUi(obj);

    if (obj.wifiConnected && obj.ip) {
      syncDeviceIpToUi(obj.ip, obj.wifiSsid);
    } else if (obj.wifiConnecting) {
      startWifiStatusPoll();
    }

    if ($("keepAliveEnabled")) $("keepAliveEnabled").checked = !!obj.keepAliveEnabled;
    if (obj.keepAliveInterval && $("keepAliveInterval")) $("keepAliveInterval").value = obj.keepAliveInterval;
    if (obj.keepAliveAction && $("keepAliveAction")) $("keepAliveAction").value = obj.keepAliveAction;
    if (obj.bleEnabled !== undefined && $("bleEnabled")) $("bleEnabled").checked = !!obj.bleEnabled;
    if (obj.rgbEnabled !== undefined && $("rgbEnabled")) $("rgbEnabled").checked = !!obj.rgbEnabled;
    if (obj.rgbPin !== undefined && $("rgbPin")) $("rgbPin").value = String(obj.rgbPin);
    if (obj.rgbBrightness !== undefined && $("rgbBrightness")) {
      $("rgbBrightness").value = obj.rgbBrightness;
      if ($("rgbBrightVal")) $("rgbBrightVal").innerText = obj.rgbBrightness;
    }

    ["charDelay", "riskDelay", "lineDelay", "lineStartDelay", "chunkSize", "chunkDelay", "startDelay"].forEach((id) => {
      if ($(id) && obj[id] !== undefined) $(id).value = obj[id];
    });
    syncSpeedPresetFromInputs();

    if (isDeviceBusy && (obj.typingState === "typing" || obj.typingState === "macro")) {
      if (sendCountdownTimer) { clearInterval(sendCountdownTimer); sendCountdownTimer = null; }
      const done = obj.typingProgress || 0, total = obj.typingTotal || 1;
      const pct = Math.round((done / total) * 100);
      const elapsedSec = Math.max(0.5, (Date.now() - (typingStartedAt || Date.now())) / 1000);
      const rate = done > 0 ? Math.round(done / elapsedSec) : 0;
      const eta = rate > 0 ? (" · 约剩 " + formatDurationText(Math.ceil((total - done) / rate))) : "";
      showSendAlert("ok", obj.typingState === "macro" ? "正在运行宏脚本" : "正在模拟键盘输出", "进度：" + done + " / " + total + (rate ? " (" + rate + " 字符/秒" + eta + ")" : ""), pct + "%", pct);
    } else if (!isDeviceBusy && wasBusy && typingPollTimer) {
      stopSendTimers();
      showSendAlert("ok", "输出完成", "开发板已完成全部输出任务。", "100%", 100);
    }
    return;
  }

  if (obj.type === "settings") {
    if ($("keepAliveEnabled") && obj.keepAliveEnabled !== undefined) $("keepAliveEnabled").checked = !!obj.keepAliveEnabled;
    if ($("statKeepAlive")) $("statKeepAlive").innerText = obj.keepAliveEnabled ? ("开启 (" + obj.keepAliveInterval + "s)") : "关闭";
    if ($("kaBadge")) { $("kaBadge").innerText = obj.keepAliveEnabled ? "运行中" : "关闭"; $("kaBadge").className = "badge " + (obj.keepAliveEnabled ? "warn" : ""); }
    log("设置已同步：" + (obj.msg || "ok"));
    return;
  }

  if (obj.type === "wifi_scan" && Array.isArray(obj.networks)) { renderWifiList(obj.networks); return; }
  if (obj.type === "wifi_status" || obj.type === "wifi_save") {
    if (obj.ip) { syncDeviceIpToUi(obj.ip, obj.ssid); }
    if (obj.connected) {
      if (wifiPollTimer) { clearInterval(wifiPollTimer); wifiPollTimer = null; }
      showWifiAlert("ok", "Wi-Fi 已连接（已自动同步 IP）", "SSID: " + obj.ssid + " · IP: " + obj.ip);
      if ($("statIp")) $("statIp").innerText = obj.ip;
    } else if (obj.type === "wifi_save" && !obj.connecting) {
      showWifiAlert("err", "Wi-Fi 连接失败", obj.msg || "请检查密码或 2.4GHz 网络");
    }
    return;
  }
  if (obj.type === "bridge_status" || obj.type === "bridge_start" || obj.type === "bridge_stop") {
    updateBridgeUi(obj);
    log("透传状态：" + (obj.msg || obj.type) + " (active=" + !!obj.bridgeActive + ", baud=" + (obj.bridgeBaud || "-") + ")");
    return;
  }
  if (obj.type === "macros_get" && Array.isArray(obj.macros)) { macrosList = obj.macros; renderMacroGrid(); return; }
  if (obj.type === "fs_list") { renderFsList(obj); return; }
  if (obj.ok === false) { log("设备错误：" + (obj.msg || JSON.stringify(obj))); }
}

// ===================== Bootstrapping & Global Shortcuts =====================
window.addEventListener("DOMContentLoaded", () => {
  const savedTheme = localStorage.getItem(THEME_KEY) || (window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
  applyTheme(savedTheme);

  $("topWebVer").innerText = "Web " + WEB_VERSION;
  if (IS_LOCAL) {
    $("modePills")?.classList.add("hidden");
    $("extConnCards")?.classList.add("hidden");
    $("localModeBadge")?.classList.remove("hidden");
    $("logoutBtn")?.classList.remove("hidden");
  }

  loadDraft(false);
  const savedIp = localStorage.getItem(IP_KEY);
  if (savedIp && $("wifiDeviceIp") && !$("wifiDeviceIp").value.trim()) $("wifiDeviceIp").value = savedIp;
  initTouchpad();

  // Inputs auto-save & live preview
  DRAFT_IDS.forEach((id) => {
    const el = $(id);
    if (!el) return;
    el.addEventListener("input", () => {
      if (id === "text") { b64SourceFile = null; b64IsGzipped = false; }
      saveDraft(false);
      updateCounterAndPreview();
    });
    el.addEventListener("change", () => {
      if (id === "speedPreset") { applySpeedPreset(); if (b64SourceFile) refreshBase64FromSourceFile(); }
      else {
        if (id === "sendContentMode") updateBase64BoxVisibility();
        if ((id === "b64DecodeTarget" || id === "b64AutoGzip") && b64SourceFile) refreshBase64FromSourceFile();
        saveDraft(false);
        updateCounterAndPreview();
      }
    });
  });

  // Drag & drop file onto editor
  const wrap = $("editorWrap");
  if (wrap) {
    ["dragenter", "dragover"].forEach((ev) => wrap.addEventListener(ev, (e) => { e.preventDefault(); wrap.classList.add("drag-over"); }));
    ["dragleave", "drop"].forEach((ev) => wrap.addEventListener(ev, (e) => { e.preventDefault(); wrap.classList.remove("drag-over"); }));
    wrap.addEventListener("drop", (e) => {
      const f = e.dataTransfer?.files?.[0];
      if (f) handleBase64FileSelect(f);
    });
  }

  // Global keyboard shortcuts: Ctrl+Enter send, Esc stop
  window.addEventListener("keydown", (e) => {
    if (document.activeElement === $("liveKeyCapture")) return;
    if ((e.ctrlKey || e.metaKey) && e.key === "Enter" && $("page-workspace").classList.contains("active")) {
      if (!$("sendBtn").disabled) { e.preventDefault(); sendText(); }
    } else if (e.key === "Escape" && isDeviceBusy) {
      e.preventDefault();
      stopTyping();
    }
  });

  refreshUiState();
  log("控制台已就绪 (" + WEB_VERSION + ")");

  if (IS_LOCAL) {
    queryStatus().catch((e) => log("初始化状态查询失败：" + e.message));
    loadMacrosFromDevice().catch(() => {});
  } else if (currentMode === "usb" || (currentMode === "wifi" && !getWifiIp())) {
    usbTx.reconnectAuthorized(true);
  }
});

window.addEventListener("beforeunload", () => saveDraft(false));
