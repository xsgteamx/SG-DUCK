// ===================== App State & Initialization =====================
const IS_LOCAL = TARGET_MODE === "local";
const DRAFT_KEY = IS_LOCAL ? "sg_duck_draft_local_v10" : "sg_duck_draft_ext_v10";
const LEGACY_DRAFT_KEYS = ["sg_duck_draft_local_v10", "sg_duck_draft_ext_v10"];
const MODE_KEY = "sg_duck_mode_v10";
const IP_KEY = "sg_duck_wifi_ip";
const THEME_KEY = "sg_duck_theme";
const ENC_PASS_KEY = "sg_duck_enc_pass_v1";
const ENC_REMEMBER_KEY = "sg_duck_enc_remember_v1";
const DROP_AUTOSAVE_KEY = "sg_drop_auto_save";
const MAX_LOCALSTORAGE_DRAFT_CHARS = 256 * 1024;

// 仅允许非敏感界面/时序参数自动持久化；敏感字段绝不落盘；正文 text 仅在用户显式点击「暂存」时写入
const PREF_IDS = [
  "sendContentMode", "chineseMode", "sgboxProtectMode", "speedPreset",
  "b64DecodeTarget", "b64TargetFile", "b64AutoGzip",
  "charDelay", "riskDelay", "lineDelay", "lineStartDelay", "chunkSize", "chunkDelay", "keyHold", "startDelay",
  "keepAliveEnabled", "keepAliveInterval", "keepAliveAction",
  "bleEnabled", "rgbEnabled", "rgbPin", "rgbBrightness"
];
const SENSITIVE_IDS = ["authToken", "wifiDeviceIp", "wifiSsid", "wifiPassword", "encPasswordInput", "decPasswordInput"];

function safeStorageGet(key) {
  try { return localStorage.getItem(key); } catch (_) { return null; }
}
function safeStorageSet(key, val) {
  try { localStorage.setItem(key, val); return true; } catch (_) { return false; }
}
function safeStorageRemove(key) {
  try { localStorage.removeItem(key); return true; } catch (_) { return false; }
}

let currentMode = IS_LOCAL ? "wifi" : (safeStorageGet(MODE_KEY) || "usb");
let suppressUnloadSave = false;
let prefsSaveTimer = null;
let previewDebounceTimer = null;
let wifiIpManualOverride = false;
let boundWifiDeviceMac = "";
let deviceMacByChannel = { usb: "", ble: "", wifi: "" };
let gamepadInputActive = false;
let lastWifiAuthError = "";
let isDeviceBusy = false;
let sendCountdownTimer = null;
let typingPollTimer = null;
let wifiPollTimer = null;
let typingStartedAt = 0;
let b64IsGzipped = false;
let b64SourceFile = null;
let b64OriginPlainText = null;
let renderedGutterLines = 0;
let keepAliveSuspendedByUi = false;
let activeTypingBytes = null;
let activeTypingLineStarts = null;
let activeTypingTotalLines = 1;
let lastWifiNetworks = [];
let savedWifiProfiles = [];
let logLineCount = 0;
let deviceSetupPortalActive = false;
let deviceWifiConnected = false;
let deviceUsbMidiEnabled = false;
let deviceMscUsbEnabled = true;
let deviceUsbProfile = "standard";
let frameOtaAbortFlag = false;
let frameFsAbortFlag = false;
let frameXferRunning = false;
let macrosList = [];
let mscFilesList = [];
let fsFilesList = [];
let editingMacroId = null;

const $ = (id) => document.getElementById(id);

function log(msg) {
  const el = $("log");
  if (!el) return;
  const line = "[" + new Date().toLocaleTimeString() + "] " + String(msg).slice(0, 2000) + "\n";
  el.textContent += line;
  if (el.textContent.length > 50000) el.textContent = el.textContent.slice(-36000);
  el.scrollTop = el.scrollHeight;
  logLineCount += 1;
  if ($("logCountBadge")) $("logCountBadge").innerText = logLineCount + " 条";
}
function clearLog() {
  if ($("log")) $("log").textContent = "";
  logLineCount = 0;
  if ($("logCountBadge")) $("logCountBadge").innerText = "0 条";
}
function toggleLogCollapse() {
  const card = $("logCard");
  if (!card) return;
  const collapsed = card.classList.toggle("collapsed");
  if ($("logToggleBtn")) $("logToggleBtn").innerText = collapsed ? "展开" : "折叠";
}
async function copyLog() {
  const text = $("log")?.textContent || "";
  if (!text.trim()) return;
  try {
    await navigator.clipboard.writeText(text);
    log("已复制日志到剪贴板");
  } catch (_) {}
}

const GITHUB_TOOLS_REF = "5ce0c7574ad60f209b336b16edf045cff74e491c";
const GITHUB_TOOLS_RAW_BASE = "https://raw.githubusercontent.com/xsgteamx/SG-DUCK/" + GITHUB_TOOLS_REF + "/ESP32_HID_Console_LittleFS/tools/";

function sanitizeLogPayload(obj) {
  if (!obj || typeof obj !== "object") return String(obj);
  const copy = {};
  for (const [k, v] of Object.entries(obj)) {
    if (/token|pass|secret|cookie/i.test(k)) copy[k] = "[REDACTED]";
    else copy[k] = v;
  }
  return JSON.stringify(copy);
}

function assertDeviceOk(res, fallbackMsg) {
  if (!res || typeof res !== "object") throw new Error(fallbackMsg || "设备未返回有效响应");
  if (res.ok === false) {
    const detail = res.msg || res.error || (res.httpStatus ? ("HTTP " + res.httpStatus) : "") || fallbackMsg || "设备拒绝请求";
    throw new Error(detail);
  }
  return res;
}

function isValidIpv4(ip) {
  const s = String(ip || "").trim();
  const m = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(s);
  if (!m) return false;
  const parts = [Number(m[1]), Number(m[2]), Number(m[3]), Number(m[4])];
  if (parts.some((n) => n < 0 || n > 255)) return false;
  if (parts.every((n) => n === 0)) return false;
  return true;
}

async function copyBridgeInitCmd() {
  const cmd = $("bridgeInitCmd")?.value || "";
  if (!cmd) return;
  try {
    await navigator.clipboard.writeText(cmd);
    log("已复制 Linux 目标机一键初始化命令");
  } catch (_) {
    prompt("请手动复制以下命令：", cmd);
  }
}

async function typeBridgeInitCmd() {
  const cmd = $("bridgeInitCmd")?.value || "";
  if (!cmd) return;
  if (!isCurrentConnected()) { alert("请先连接开发板（USB / BLE / Wi-Fi）"); return; }
  if (!confirm("安全提示：确认通过 HID 键盘向目标机终端输入下载与预览命令？\n该命令会先下载脚本供预览，不会跳过审查直接 piping 到 bash。\n请确保目标机终端已聚焦且关闭中文输入法。")) return;
  try {
    const res = await sendMessage({ type: "hid_text_raw", text: cmd + "\n" });
    assertDeviceOk(res, "HID 发送被设备拒绝");
    log("已通过 HID 向目标机发送 init-linux.sh 下载预览命令");
  } catch (e) {
    alert("HID 发送失败：" + e.message);
  }
}

function downloadBridgeTool(filename) {
  window.open(GITHUB_TOOLS_RAW_BASE + encodeURIComponent(filename), "_blank", "noopener");
  log("正在从 GitHub Raw 下载：" + filename);
}

function getHttpDirectAvailability() {
  if (IS_LOCAL) return { ok: true, warn: "", reason: "" };
  if (currentMode !== "wifi") {
    return {
      ok: false,
      warn: "",
      reason: "当前处于 " + currentMode.toUpperCase() + " 模式，不支持 HTTP 文件上传/OTA（请切至 Wi-Fi 模式或打开设备内置页）。"
    };
  }
  if (!getWifiIp()) {
    return {
      ok: false,
      warn: "",
      reason: "请先在「连接 & Wi-Fi」填写开发板 IP 并测试连接。"
    };
  }
  if (window.location && window.location.protocol === "https:") {
    return {
      ok: false,
      warn: "现代浏览器在 HTTPS 页面（如 GitHub Pages）会拦截对局域网 HTTP/WS 的混合内容（Mixed Content）与 Private Network Access (PNA) 请求。请切至 USB / BLE 5.0 通道，或直接点击「打开设备内置页」(http://<IP>/) 在局域网内访问；不建议全局放开站点的「不安全内容」。",
      reason: "HTTPS 页面无法直接向局域网 HTTP 发起上传/OTA（Mixed Content / PNA 限制），请改用 USB/BLE 或打开设备内置页。"
    };
  }
  return {
    ok: true,
    warn: "安全提示：当前局域网 Wi-Fi 控制台采用明文 HTTP / WS（端口 80/81，尚未启用 TLS），仅建议在受信任的私有局域网或设备热点下使用。",
    reason: ""
  };
}

function syncChannelCapabilityGuards(connected) {
  const httpAvail = getHttpDirectAvailability();

  // 1. OTA & LittleFS 上传：三模全支持（Wi-Fi 走极速 HTTP，BLE/USB 走流式分片帧；未连接时置灰）
  const canOtaOrFs = connected && !frameXferRunning;
  const otaViaFrame = !IS_LOCAL && currentMode !== "wifi";
  if ($("otaFileInput")) $("otaFileInput").disabled = !canOtaOrFs;
  if ($("otaBtn")) {
    $("otaBtn").disabled = !canOtaOrFs;
    $("otaBtn").innerText = otaViaFrame ? ("经 " + currentMode.toUpperCase() + " 分片刷机 (OTA)") : "开始极速升级 (HTTP OTA)";
    $("otaBtn").title = connected ? "" : "请先连接开发板（USB / BLE / Wi-Fi）";
  }
  if ($("otaModeHint")) {
    let msg = "";
    if (!connected) msg = "未连接开发板，请先连接 USB、BLE 5.0 或 Wi-Fi。";
    else if (otaViaFrame) msg = "当前将经 " + currentMode.toUpperCase() + " 走流式分片写入 app1 备用槽（1.5MB 约需 2–3 分钟，中途断线自动回滚不伤原固件）；同 Wi-Fi 下建议切 Wi-Fi 2 秒极速升级。";
    else if (httpAvail.warn) msg = "提示：" + httpAvail.warn;
    $("otaModeHint").classList.toggle("hidden", !msg);
    if (msg) $("otaModeHint").innerText = msg;
  }

  if ($("fsUploadInput")) $("fsUploadInput").disabled = !canOtaOrFs;
  if ($("fsUploadBtn")) {
    $("fsUploadBtn").disabled = !canOtaOrFs;
    $("fsUploadBtn").innerText = otaViaFrame ? ("经 " + currentMode.toUpperCase() + " 分片上传") : "上传到 LittleFS";
    $("fsUploadBtn").title = connected ? "" : "请先连接开发板（USB / BLE / Wi-Fi）";
  }
  if ($("fsModeHint")) {
    let msg = "";
    if (!connected) msg = "未连接开发板，请先建立连接。";
    else if (otaViaFrame) msg = "当前将经 " + currentMode.toUpperCase() + " 走分片临时文件校验后原子替换（175KB 约需 15–25 秒，断线不损坏原网页）。";
    else if (httpAvail.warn) msg = "提示：" + httpAvail.warn;
    $("fsModeHint").classList.toggle("hidden", !msg);
    if (msg) $("fsModeHint").innerText = msg;
  }
  if ($("fsRefreshBtn")) $("fsRefreshBtn").disabled = !connected;

  // 2. PSRAM 虚拟 U 盘：非 standard USB 形态时置灰；USB/BLE 下标明 720KB 帧写入上限与下载需 HTTP
  const mscDisabled = !connected || !deviceMscUsbEnabled;
  ["mscUploadInput", "mscUploadBtn", "mscMountBtn", "mscEjectBtn", "mscWipeBtn"].forEach((id) => {
    if ($(id)) $(id).disabled = mscDisabled;
  });
  if ($("mscRefreshBtn")) $("mscRefreshBtn").disabled = !connected;
  if ($("mscModeHint")) {
    let mscMsg = "";
    if (!connected) {
      mscMsg = "未连接开发板，请先建立连接。";
    } else if (!deviceMscUsbEnabled) {
      mscMsg = "当前 USB 形态为 " + deviceUsbProfile + "，未启用瞬时虚拟 U 盘（需在右侧切换为 standard 并重启）。";
    } else if (!httpAvail.ok) {
      mscMsg = "提示：" + currentMode.toUpperCase() + " 通道写入内存盘单文件上限 720 KB；从内存盘「下载回本机」需切至局域网 Wi-Fi / 设备内置页。";
    }
    $("mscModeHint").classList.toggle("hidden", !mscMsg);
    if (mscMsg) $("mscModeHint").innerText = mscMsg;
  }

  // 3. MIDI 打击垫：仅 usbProfile=midi 时启用
  const midiReady = connected && deviceUsbMidiEnabled;
  document.querySelectorAll("#midiPadBar button").forEach((b) => {
    b.disabled = !midiReady;
    b.title = midiReady ? "" : "需在「设备 & OTA」页将 USB 接口形态切为 midi 并重启";
  });
  if ($("midiModeHint")) {
    const showMidiHint = connected && !deviceUsbMidiEnabled;
    $("midiModeHint").classList.toggle("hidden", !showMidiHint);
    if (showMidiHint) $("midiModeHint").innerText = "当前 USB 形态为 " + deviceUsbProfile + "，MIDI 打击垫已置灰；切换为 midi 并重启后自动启用。";
  }

  // 4. WoL 与 Webhook：依赖开发板已连接 Wi-Fi 局域网
  const wifiNetReady = connected && (deviceWifiConnected || IS_LOCAL);
  ["wolBtn", "webhookBtn"].forEach((id) => {
    if ($(id)) {
      $(id).disabled = !wifiNetReady;
      $(id).title = wifiNetReady ? "" : "需开发板已连接 Wi-Fi 局域网后方可使用";
    }
  });
  if ($("ecoWifiHint")) {
    const showEcoHint = connected && !wifiNetReady;
    $("ecoWifiHint").classList.toggle("hidden", !showEcoHint);
    if (showEcoHint) $("ecoWifiHint").innerText = "开发板当前未连接 Wi-Fi，WoL 与 Webhook 按钮已置灰。";
  }

  // 5. HID 一键敲入初始化命令 & 手动关闭热点 & 加密密码同步 & SG-Drop 通道状态
  if ($("bridgeHidTypeBtn")) $("bridgeHidTypeBtn").disabled = !connected;
  if ($("encSaveBoardBtn")) $("encSaveBoardBtn").disabled = !connected || usbTx.bridgeActive;
  if ($("encPullBoardBtn")) $("encPullBoardBtn").disabled = !connected || usbTx.bridgeActive;
  if (typeof updateDropUiGuards === "function") updateDropUiGuards(connected);
  if ($("apStopBtn")) $("apStopBtn").disabled = !connected || !deviceSetupPortalActive;
  if ($("apStateBadge")) {
    $("apStateBadge").innerText = deviceSetupPortalActive ? "热点运行中 (SG_Duck)" : "热点已关闭";
    $("apStateBadge").className = "badge " + (deviceSetupPortalActive ? "warn" : "");
  }
}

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
  safeStorageSet(THEME_KEY, theme);
  const btn = $("themeBtn");
  if (btn) btn.innerText = theme === "dark" ? "浅色" : "深色";
}
function toggleTheme() {
  const cur = document.documentElement.getAttribute("data-theme") || "light";
  applyTheme(cur === "dark" ? "light" : "dark");
}
function showPage(name) {
  document.querySelectorAll(".page").forEach((el) => el.classList.toggle("active", el.id === "page-" + name));
  document.querySelectorAll(".nav-tab").forEach((b) => {
    const active = b.dataset.page === name;
    b.classList.toggle("active", active);
    b.setAttribute("aria-selected", active ? "true" : "false");
  });
  if (name === "macros" && isCurrentConnected() && !macrosList.length) loadMacrosFromDevice();
  if (name === "network" && isCurrentConnected()) loadSavedWifiProfiles(true);
  if (name === "system" && isCurrentConnected()) refreshFsList();
}

// ===================== Connection UI =====================
function switchMode(mode) {
  if (IS_LOCAL) return;
  currentMode = ["usb", "ble", "wifi"].includes(mode) ? mode : "usb";
  safeStorageSet(MODE_KEY, currentMode);
  refreshUiState();
  log("切换控制模式：" + currentMode.toUpperCase());
}

function onTransportState(connected, kind) {
  if (connected && !IS_LOCAL) {
    currentMode = kind;
    safeStorageSet(MODE_KEY, kind);
  }
  if (!connected) {
    deviceMacByChannel[kind] = "";
    if (kind === currentMode) {
      isDeviceBusy = false;
      stopSendTimers();
    }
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

async function releaseInputsBestEffort(tx) {
  if (!tx || !tx.connected) return;
  try {
    await tx.send({ type: "hid_key_event", action: "release_all", silent: true });
    if (gamepadInputActive) {
      await tx.send({ type: "hid_gamepad", action: "reset", silent: true });
      gamepadInputActive = false;
    }
  } catch (_) {}
}
async function usbReconnect() { await usbTx.reconnectAuthorized(false); }
async function usbConnect(all) { await usbTx.connect(all); }
async function usbDisconnect() { await releaseInputsBestEffort(usbTx); await usbTx.disconnect(false); }
async function bleConnect() { await bleTx.connect(); }
async function bleDisconnect() { await releaseInputsBestEffort(bleTx); await bleTx.disconnect(false); }

async function testWifiConnection() {
  const ip = getWifiIp();
  if (!ip) { alert("请先填写开发板 IP"); showPage("network"); return; }
  switchMode("wifi");
  lastWifiAuthError = "";
  const targetUrl = ip.startsWith("http") ? ip.replace(/\/$/, "") : ("http://" + ip);
  showWifiAlert("warn", "测试 Wi-Fi 连接", "正在向 " + targetUrl + "/api/message 验证在线状态与鉴权（明文 HTTP）...");
  try {
    const res = await wifiTx.send({ type: "status" });
    assertDeviceOk(res, "设备拒绝连接或鉴权失败");
    lastWifiAuthError = "";
    refreshUiState();
    showWifiAlert("ok", "Wi-Fi 已认证在线", "已连接并验证 " + targetUrl + (res.mac ? (" · MAC " + res.mac) : "") + "（明文局域网 HTTP，仅限受信内网使用）");
  } catch (e) {
    lastWifiAuthError = e.message || "连接失败";
    refreshUiState();
    const mixedHint = (window.location && window.location.protocol === "https:")
      ? "（公网 HTTPS 页面受 Mixed Content / PNA 限制无法直连局域网 HTTP，请改用 USB/BLE 或点击「打开设备内置页」）"
      : "（请检查开发板 IP、网络连通性与访问密码 Token）";
    showWifiAlert("err", "Wi-Fi 连接或鉴权失败", lastWifiAuthError + " " + mixedHint);
  }
}

function openDevicePage() {
  const ip = getWifiIp();
  if (!ip) { alert("请先填写开发板 IP"); return; }
  window.open((ip.startsWith("http") ? ip : "http://" + ip), "_blank", "noopener");
}

function refreshUiState() {
  const connected = isCurrentConnected();
  const wifiConfigured = !IS_LOCAL && currentMode === "wifi" && wifiTx.configured;
  document.querySelectorAll("#modePills button").forEach((b) => b.classList.toggle("active", b.dataset.mode === currentMode));

  const dot = $("connDot");
  const text = $("connText");
  const topBtn = $("topConnectBtn");
  if (dot && text) {
    dot.className = "dot " + (isDeviceBusy ? "busy" : (connected ? "ok" : "warn"));
    let wifiLabel = "未填 IP";
    if (wifiTx.authenticated) wifiLabel = "Wi-Fi 已认证在线";
    else if (wifiTx.configured) wifiLabel = lastWifiAuthError ? "Wi-Fi 鉴权失败" : "Wi-Fi 已配置(未验证)";
    const label = IS_LOCAL ? (wifiTx.authenticated ? "内置页在线" : "内置页离线")
      : (currentMode === "usb" ? (usbTx.connected ? "USB 已连接" : "USB 未连接")
      : currentMode === "ble" ? (bleTx.connected ? "BLE 已连接" : "BLE 未连接") : wifiLabel);
    text.innerText = isDeviceBusy ? (label + " · 输出中") : label;
  }
  if (topBtn && !IS_LOCAL) {
    if (currentMode === "usb") topBtn.innerText = usbTx.connected ? "断开 USB" : "连接 USB";
    else if (currentMode === "ble") topBtn.innerText = bleTx.connected ? "断开 BLE" : "连接 BLE";
    else topBtn.innerText = wifiTx.authenticated ? "刷新 Wi-Fi" : "测试 Wi-Fi";
  } else if (topBtn && IS_LOCAL) {
    topBtn.innerText = "刷新状态";
  }

  if ($("usbBadge")) { $("usbBadge").innerText = usbTx.connected ? "已连接" : "未连接"; $("usbBadge").className = "badge " + (usbTx.connected ? "ok" : ""); }
  if ($("bleBadge")) { $("bleBadge").innerText = bleTx.connected ? "已连接" : "未连接"; $("bleBadge").className = "badge " + (bleTx.connected ? "ok" : "ble"); }
  if ($("wifiModeBadge") && !IS_LOCAL) {
    if (wifiTx.authenticated) {
      $("wifiModeBadge").innerText = "已认证在线 (HTTP)";
      $("wifiModeBadge").className = "badge ok";
    } else if (wifiTx.configured) {
      $("wifiModeBadge").innerText = lastWifiAuthError ? "鉴权/连接失败" : "已填 IP · 待验证";
      $("wifiModeBadge").className = "badge warn";
    } else {
      $("wifiModeBadge").innerText = "HTTP 明文";
      $("wifiModeBadge").className = "badge";
    }
  }
  if ($("usbDisconnectBtn")) $("usbDisconnectBtn").disabled = !usbTx.connected;
  if ($("bleDisconnectBtn")) $("bleDisconnectBtn").disabled = !bleTx.connected;

  $("sendBtn").disabled = !connected || isDeviceBusy;
  $("stopBtn").disabled = !connected;
  $("topStopBtn").disabled = !connected;
  $("topStopBtn").classList.toggle("btn-stop-active", isDeviceBusy);
  $("settingsBtn").disabled = !connected;
  $("statusBtn").disabled = !(connected || wifiConfigured);
  $("rebootBtn").disabled = !connected;
  if ($("statChannel")) $("statChannel").innerText = IS_LOCAL ? "本地 HTTP" : currentMode.toUpperCase();
  syncChannelCapabilityGuards(connected);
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
    keyHold: getNum("keyHold"),
    startDelay: getNum("startDelay")
  };
}
function applySpeedPreset() {
  const key = $("speedPreset")?.value || "extreme";
  const s = SPEED_PRESETS[key] || SPEED_PRESETS.extreme;
  ["charDelay", "riskDelay", "lineDelay", "lineStartDelay", "chunkSize", "chunkDelay", "keyHold"].forEach((id) => {
    if ($(id) && s[id] !== undefined) $(id).value = s[id];
  });
  schedulePrefsSave();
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

function purgeLegacySensitiveStorage() {
  safeStorageRemove(IP_KEY);
  safeStorageRemove(ENC_PASS_KEY);
  safeStorageRemove(ENC_REMEMBER_KEY);
  LEGACY_DRAFT_KEYS.forEach((key) => {
    const raw = safeStorageGet(key);
    if (!raw) return;
    try {
      const d = JSON.parse(raw);
      if (!d || typeof d !== "object") { safeStorageRemove(key); return; }
      let changed = false;
      SENSITIVE_IDS.forEach((sid) => {
        if (Object.prototype.hasOwnProperty.call(d, sid)) { delete d[sid]; changed = true; }
      });
      // 旧版自动落盘的正文（无显式 _v2ManualDraft 标记）一律清理，避免敏感剪贴板残留
      if (Object.prototype.hasOwnProperty.call(d, "text") && d._v2ManualDraft !== true) {
        delete d.text;
        changed = true;
      }
      if (changed) {
        if (!safeStorageSet(key, JSON.stringify(d))) safeStorageRemove(key);
      }
    } catch (_) {
      safeStorageRemove(key);
    }
  });
}

function collectPrefsObject() {
  const data = {};
  PREF_IDS.forEach((id) => {
    const el = $(id);
    if (!el) return;
    data[id] = el.type === "checkbox" ? el.checked : el.value;
  });
  return data;
}

function savePrefsNow() {
  if (suppressUnloadSave) return true;
  const data = collectPrefsObject();
  // 保留用户此前主动暂存的普通草稿（绝不自动写入当前未手动暂存的 text 或任何敏感字段）
  const prevRaw = safeStorageGet(DRAFT_KEY);
  if (prevRaw) {
    try {
      const prev = JSON.parse(prevRaw);
      if (prev && prev._v2ManualDraft === true && typeof prev.text === "string") {
        data.text = prev.text;
        data._v2ManualDraft = true;
      }
    } catch (_) {}
  }
  return safeStorageSet(DRAFT_KEY, JSON.stringify(data));
}

function schedulePrefsSave() {
  suppressUnloadSave = false;
  if (prefsSaveTimer) clearTimeout(prefsSaveTimer);
  prefsSaveTimer = setTimeout(() => {
    prefsSaveTimer = null;
    savePrefsNow();
  }, 250);
}

// 仅在 showMsg === true（用户显式点击「暂存」）时才持久化正文 text；绝不保存 authToken/IP/SSID/密码
function saveDraft(showMsg) {
  if (!showMsg) {
    schedulePrefsSave();
    return;
  }
  suppressUnloadSave = false;
  const data = collectPrefsObject();
  const txt = $("text")?.value || "";
  if (txt.length > MAX_LOCALSTORAGE_DRAFT_CHARS) {
    if ($("draftStatus")) $("draftStatus").innerText = "文本超过 256 KB，跳过本地暂存（仅保留在当前内存）";
    log("文本长度 " + txt.length + " 字符超过本地暂存上限，未写入 localStorage");
    return;
  }
  if (txt.length > 0) {
    data.text = txt;
    data._v2ManualDraft = true;
  }
  const ok = safeStorageSet(DRAFT_KEY, JSON.stringify(data));
  if ($("draftStatus")) {
    $("draftStatus").innerText = ok
      ? ("已手动暂存普通草稿 (" + new Date().toLocaleTimeString() + "；密码与 IP 不会落盘)")
      : "浏览器存储配额不足，草稿仅保留在当前内存";
  }
}

function loadDraft(showMsg) {
  const raw = safeStorageGet(DRAFT_KEY);
  if (!raw) { if (showMsg && $("draftStatus")) $("draftStatus").innerText = "无暂存记录"; return; }
  try {
    const d = JSON.parse(raw);
    PREF_IDS.forEach((id) => {
      const el = $(id);
      if (!el || d[id] === undefined) return;
      if (el.type === "checkbox") el.checked = !!d[id];
      else {
        el.value = d[id];
        if (el.tagName === "SELECT" && !el.value && el.options.length) el.value = el.options[0].value;
      }
    });
    if (d._v2ManualDraft === true && typeof d.text === "string" && $("text")) {
      $("text").value = d.text;
    }
    if ($("rgbBrightVal") && $("rgbBrightness")) $("rgbBrightVal").innerText = $("rgbBrightness").value;
    if (showMsg && $("draftStatus")) {
      $("draftStatus").innerText = d._v2ManualDraft ? "已恢复手动暂存草稿" : "已恢复界面偏好（无已暂存正文）";
    }
  } catch (e) {
    if (showMsg && $("draftStatus")) $("draftStatus").innerText = "暂存损坏";
  }
  updateBase64BoxVisibility();
  if (typeof updateEncBarUi === "function") updateEncBarUi();
  updateCounterAndPreview();
}
function setOriginPlainText(plain) {
  b64OriginPlainText = plain;
  $("restorePlainBtn")?.classList.toggle("hidden", plain === null);
}

function clearDraft() {
  suppressUnloadSave = true;
  if (prefsSaveTimer) { clearTimeout(prefsSaveTimer); prefsSaveTimer = null; }
  LEGACY_DRAFT_KEYS.forEach((k) => safeStorageRemove(k));
  safeStorageRemove(IP_KEY);
  safeStorageRemove(ENC_PASS_KEY);
  safeStorageRemove(ENC_REMEMBER_KEY);
  if ($("text")) $("text").value = "";
  SENSITIVE_IDS.forEach((id) => { if ($(id)) $(id).value = ""; });
  wifiIpManualOverride = false;
  lastSyncedIp = "";
  boundWifiDeviceMac = "";
  lastWifiAuthError = "";
  wifiTx.markUnverified();
  b64SourceFile = null;
  b64IsGzipped = false;
  setOriginPlainText(null);
  updateCounterAndPreview();
  refreshUiState();
  if ($("draftStatus")) $("draftStatus").innerText = "已清空暂存与敏感字段";
}

// ===================== Base64 / SGBOX / File / Text Processing =====================
function isSgboxEncryptedMode() {
  return ($("sendContentMode")?.value || "text") === "sgbox" && ($("sgboxProtectMode")?.value || "plain") === "aes";
}

function updateBase64BoxVisibility() {
  const mode = $("sendContentMode")?.value || "text";
  $("chineseModeField")?.classList.toggle("hidden", mode !== "text");
  $("sgboxModeField")?.classList.toggle("hidden", mode !== "sgbox");
  $("b64TargetField")?.classList.toggle("hidden", mode !== "base64");
  $("base64FileBox")?.classList.toggle("hidden", mode === "text");
  $("toBase64Btn")?.classList.toggle("hidden", mode === "sgbox");
  updateEncBarUi();
}

async function refreshBase64FromSourceFile() {
  if (!b64SourceFile) return;
  const info = $("b64FileInfo");
  const mode = $("sendContentMode")?.value || "text";
  const target = $("b64DecodeTarget")?.value || "ps";
  const rawBytes = b64SourceFile.rawBytes;
  let sendBytes = rawBytes;
  let usedGzip = false;
  const wantGzip = !!$("b64AutoGzip")?.checked && (mode === "sgbox" || (target !== "transfer_txt" && target !== "raw"));
  if (wantGzip && mode !== "sgbox" && typeof CompressionStream !== "undefined") {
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
  if (mode === "sgbox") {
    $("text").value = "[已载入待发送文件：" + b64SourceFile.name + "，" + formatBytes(rawBytes.length) + "；直接点击发送或预览]";
  } else {
    $("text").value = b64;
  }
  updateCounterAndPreview();
  const est = estimateTypingSeconds(b64.length, collectConfig());
  const gzNote = mode === "sgbox"
    ? (isSgboxEncryptedMode() ? "（SGBOX + AES-256-GCM 加密）" : "（SGBOX 明文封包，免密码）")
    : target === "transfer_txt"
      ? "（TXT 原始字节 + SHA-256）"
      : target === "raw"
        ? "（纯 Base64，已自动关闭 gzip）"
        : (usedGzip ? " → gzip " + formatBytes(sendBytes.length) + "（省 " + Math.round((1 - sendBytes.length / rawBytes.length) * 100) + "%）" : "（未压缩）");
  if (info) info.innerText = "已载入：" + b64SourceFile.name + " (" + formatBytes(rawBytes.length) + gzNote + ") · 预计 " + formatDurationText(est);
}

async function handleBase64FileSelect(file) {
  if (!file) return;
  const curMode = $("sendContentMode")?.value || "text";
  if (curMode === "text") {
    $("sendContentMode").value = "sgbox";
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
  setOriginPlainText(null);
  b64SourceFile = { name: safeName, rawBytes, sha256 };
  if ($("b64TargetFile")) $("b64TargetFile").value = safeName;
  await refreshBase64FromSourceFile();
  log("本地载入文件：" + safeName + " (" + formatBytes(file.size) + ", SHA256=" + sha256.slice(0, 12) + "...)");
}

async function convertEditorTextToBase64() {
  const raw = $("text")?.value || "";
  if (!raw.length) {
    showSendAlert("warn", "内容为空", "请先在输入框中粘贴或输入需要转换的普通文本。");
    return;
  }
  if (b64SourceFile && !confirm("当前内容已是转换后的 Base64，确定要再次进行二次 Base64 编码吗？")) {
    return;
  }
  const prevPlain = b64OriginPlainText !== null ? b64OriginPlainText : raw;
  const rawBytes = new TextEncoder().encode(raw);
  const sha256 = sha256Hex(rawBytes);
  let targetName = ($("b64TargetFile")?.value || "").trim();
  if (!targetName || targetName === "sg_file.bin") {
    targetName = "1.txt";
    if ($("b64TargetFile")) $("b64TargetFile").value = targetName;
  }
  const safeName = sanitizeTargetFilename(targetName);
  b64SourceFile = { name: safeName, rawBytes, sha256 };
  setOriginPlainText(prevPlain);
  if ($("sendContentMode") && $("sendContentMode").value !== "base64") {
    $("sendContentMode").value = "base64";
    updateBase64BoxVisibility();
  }
  await refreshBase64FromSourceFile();
  log("普通文本一键转 Base64：" + formatBytes(rawBytes.length) + " (SHA256=" + sha256.slice(0, 12) + "...)");
}

function restoreEditorPlainText() {
  if (b64OriginPlainText === null) return;
  $("text").value = b64OriginPlainText;
  b64SourceFile = null;
  b64IsGzipped = false;
  setOriginPlainText(null);
  if ($("sendContentMode") && $("sendContentMode").value !== "text") {
    $("sendContentMode").value = "text";
    updateBase64BoxVisibility();
  }
  saveDraft(false);
  updateCounterAndPreview();
  log("已还原为转换前的普通文本");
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

async function getProcessedTextAsync(raw) {
  const s = String(raw || "");
  if (!s.length && !b64SourceFile) return "";
  // 如果编辑器内容已经是完整 SGBOX 块，直接原样下发避免二次封包
  if (s.includes(SGBOX_BEGIN) && s.includes(SGBOX_END)) {
    return s.endsWith("\n") ? s : (s + "\n");
  }
  const mode = $("sendContentMode")?.value || "text";
  if (mode === "sgbox") {
    const encrypt = isSgboxEncryptedMode();
    const password = encrypt ? getEncPassword() : "";
    if (encrypt && !password) throw new Error("已选择 AES-256-GCM 加密，请先填写加密密码");
    const autoGzip = !!$("b64AutoGzip")?.checked;
    let bytes, name, kind;
    if (b64SourceFile) {
      bytes = b64SourceFile.rawBytes;
      name = sanitizeTargetFilename($("b64TargetFile")?.value || b64SourceFile.name);
      kind = b64OriginPlainText !== null ? "text" : "file";
    } else {
      bytes = new TextEncoder().encode(s);
      const customFn = ($("b64TargetFile")?.value || "").trim();
      name = sanitizeTargetFilename((customFn && customFn !== "sg_file.bin") ? customFn : "message.txt");
      kind = "text";
    }
    const packed = await sgboxPack({ bytes, name, kind, autoGzip, encrypt, password });
    return packed.text;
  }
  return getProcessedText(s);
}

function updateLineNumbers() {
  const ta = $("text"), gutter = $("lineGutter");
  const raw = ta?.value || "";
  let count = 1;
  for (let i = 0; i < raw.length; i++) {
    if (raw.charCodeAt(i) === 10) count++;
  }
  if (gutter) {
    if (count !== renderedGutterLines) {
      const nums = new Array(count);
      for (let i = 0; i < count; i++) nums[i] = i + 1;
      gutter.textContent = nums.join("\n");
      renderedGutterLines = count;
    }
    gutter.scrollTop = ta.scrollTop;
  }
  return count;
}

function recordActiveTypingText(text) {
  const bytes = new TextEncoder().encode(text || "");
  const starts = [0];
  for (let i = 0; i < bytes.length; i++) {
    if (bytes[i] === 10) starts.push(i + 1);
  }
  const totalLines = (bytes.length > 0 && bytes[bytes.length - 1] === 10 && starts.length > 1)
    ? (starts.length - 1)
    : starts.length;
  activeTypingBytes = bytes;
  activeTypingLineStarts = starts;
  activeTypingTotalLines = Math.max(1, totalLines);
}

function resolveTypingPosition(doneBytes, obj) {
  if (activeTypingBytes && activeTypingLineStarts && activeTypingLineStarts.length) {
    const clamped = Math.max(0, Math.min(Number(doneBytes || 0), activeTypingBytes.length));
    let lo = 0, hi = activeTypingLineStarts.length - 1;
    while (lo < hi) {
      const mid = (lo + hi + 1) >> 1;
      if (activeTypingLineStarts[mid] <= clamped) lo = mid;
      else hi = mid - 1;
    }
    const lineIdx = Math.min(lo, activeTypingTotalLines - 1);
    const lineStart = activeTypingLineStarts[lineIdx];
    const slice = activeTypingBytes.subarray(lineStart, clamped);
    const col = new TextDecoder().decode(slice).replace(/[\r\n]/g, "").length;
    return { line: lineIdx + 1, totalLines: activeTypingTotalLines, col };
  }
  return {
    line: obj?.typingLine || 1,
    totalLines: obj?.typingTotalLines || 1,
    col: obj?.typingCol || 0
  };
}

let _previewReqSeq = 0;
function updateCounterAndPreview() {
  const raw = $("text")?.value || "";
  const lineCount = updateLineNumbers();
  const cfg = collectConfig();
  const est = raw.length ? (" · 约 " + formatDurationText(estimateTypingSeconds(raw.length, cfg))) : "";
  if ($("counter")) $("counter").innerText = lineCount + " 行 · " + raw.length + " 字符" + est;
  const pv = $("previewBox");
  if (pv && !pv.classList.contains("hidden")) {
    const mySeq = ++_previewReqSeq;
    const isSgbox = ($("sendContentMode")?.value || "text") === "sgbox";
    if (isSgbox) pv.textContent = "正在生成" + (isSgboxEncryptedMode() ? " AES-256-GCM 密文" : " SGBOX 明文封包") + "预览...";
    getProcessedTextAsync(raw).then((out) => {
      if (mySeq !== _previewReqSeq) return;
      pv.textContent = out.length > 4000 ? (out.slice(0, 4000) + "\n... (共 " + out.length + " 字符，已截断预览)") : (out || "(空)");
    }).catch((e) => {
      if (mySeq !== _previewReqSeq) return;
      pv.textContent = "预览错误：" + e.message;
    });
  }
}
function scheduleCounterAndPreview() {
  const len = ($("text")?.value || "").length;
  if (previewDebounceTimer) clearTimeout(previewDebounceTimer);
  if (len <= 8192) {
    previewDebounceTimer = null;
    updateCounterAndPreview();
    return;
  }
  previewDebounceTimer = setTimeout(() => {
    previewDebounceTimer = null;
    updateCounterAndPreview();
  }, 120);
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

function renderKeepAliveIndicators(enabled, intervalSec, suspended) {
  if (suspended) {
    if ($("statKeepAlive")) $("statKeepAlive").innerText = "暂停 (输入中)";
    if ($("kaBadge")) { $("kaBadge").innerText = "输入中暂停"; $("kaBadge").className = "badge"; }
    return;
  }
  if ($("statKeepAlive")) $("statKeepAlive").innerText = enabled ? ("开启 (" + (intervalSec || getNum("keepAliveInterval") || 180) + "s)") : "关闭";
  if ($("kaBadge")) { $("kaBadge").innerText = enabled ? "运行中" : "关闭"; $("kaBadge").className = "badge " + (enabled ? "warn" : ""); }
}

async function suspendKeepAliveForInput() {
  if (keepAliveSuspendedByUi || !$("keepAliveEnabled")?.checked) return;
  keepAliveSuspendedByUi = true;
  renderKeepAliveIndicators(false, getNum("keepAliveInterval"), true);
  try {
    await sendMessage({ type: "settings", keepAliveEnabled: false, ephemeral: true });
    log("输入启动：已自动临时暂停防锁屏保活");
  } catch (e) {
    keepAliveSuspendedByUi = false;
    renderKeepAliveIndicators(true, getNum("keepAliveInterval"), false);
  }
}

async function restoreKeepAliveAfterInput() {
  if (!keepAliveSuspendedByUi) return;
  keepAliveSuspendedByUi = false;
  activeTypingBytes = null;
  activeTypingLineStarts = null;
  if (!$("keepAliveEnabled")?.checked || !isCurrentConnected()) return;
  try {
    await sendMessage({ type: "settings", keepAliveEnabled: true, ephemeral: true });
    renderKeepAliveIndicators(true, getNum("keepAliveInterval"), false);
    log("输入结束：已自动恢复防锁屏保活");
  } catch (e) {
    log("自动恢复保活失败：" + e.message);
  }
}

async function sendText() {
  const raw = $("text").value || "";
  let text = "";
  try { text = await getProcessedTextAsync(raw); }
  catch (e) { showSendAlert("err", "文本处理 / 加密失败", e.message); return; }
  if (!text.length) { showSendAlert("err", "内容为空", "处理后没有可发送的字符。"); return; }
  if (text.length > MAX_SEND_PAYLOAD_CHARS) {
    showSendAlert("err", "内容超限", "长度 " + text.length + " 超过单包上限 " + MAX_SEND_PAYLOAD_CHARS);
    return;
  }
  schedulePrefsSave();
  const cfg = collectConfig();
  recordActiveTypingText(text);
  await suspendKeepAliveForInput();
  showSendAlert("warn", "正在下发到开发板...", "共 " + activeTypingTotalLines + " 行 · 总长度 " + text.length + " 字符");
  try {
    const resp = await sendMessage({ type: "type", text, config: cfg });
    if (resp && resp.ok === false) {
      await restoreKeepAliveAfterInput();
      showSendAlert("err", "设备拒绝", resp.msg || "error");
      return;
    }
    isDeviceBusy = true;
    refreshUiState();
    startCountdown(cfg.startDelay);
    startProgressPoll();
    log("已启动非阻塞输入：共 " + activeTypingTotalLines + " 行，" + text.length + " 字符");
  } catch (e) {
    isDeviceBusy = false;
    stopSendTimers();
    refreshUiState();
    await restoreKeepAliveAfterInput();
    showSendAlert("err", "发送失败", e.message);
    log("发送失败：" + e.message);
  }
}

async function stopTyping() {
  stopSendTimers();
  try {
    showSendAlert("warn", "正在紧急停止...", "已下发停止并释放全部按键");
    const res = await sendMessage({ type: "type_stop" });
    assertDeviceOk(res, "急停被设备拒绝");
  } catch (e) {
    showSendAlert("err", "急停失败", e.message);
    log("急停失败：" + e.message);
  }
}

// ===================== Device Commands =====================
async function queryStatus() {
  const res = await sendMessage({ type: "status" });
  assertDeviceOk(res, "状态查询失败");
  refreshUiState();
  return res;
}
async function sendReboot() {
  if (!confirm("确认重启 SG-DUCK 开发板？")) return;
  try {
    const res = await sendMessage({ type: "reboot" });
    assertDeviceOk(res, "重启被拒绝");
    log("已发送重启指令");
  } catch (e) {
    log("重启失败：" + e.message);
    alert("重启失败：" + e.message);
  }
}
async function sendKeepAliveSettings() {
  keepAliveSuspendedByUi = false;
  schedulePrefsSave();
  try {
    const res = await sendMessage({
      type: "settings",
      keepAliveEnabled: $("keepAliveEnabled").checked,
      keepAliveInterval: getNum("keepAliveInterval"),
      keepAliveAction: $("keepAliveAction").value
    });
    assertDeviceOk(res, "保存保活设置被拒绝");
    log("保活设置已保存");
  } catch (e) {
    log("保存保活设置失败：" + e.message);
    alert("保存保活设置失败：" + e.message);
  }
}
async function sendHardwareSettings() {
  schedulePrefsSave();
  try {
    const res = await sendMessage({
      type: "settings",
      bleEnabled: $("bleEnabled").checked,
      rgbEnabled: $("rgbEnabled").checked,
      rgbPin: getNum("rgbPin"),
      rgbBrightness: getNum("rgbBrightness")
    });
    assertDeviceOk(res, "保存硬件设置被拒绝");
    log("硬件设置（BLE / RGB 灯）已保存");
  } catch (e) {
    log("保存硬件设置失败：" + e.message);
    alert("保存硬件设置失败：" + e.message);
  }
}

// ===================== Dual-Serial Bridge Controls =====================
function updateBridgeUi(obj) {
  if (!obj || typeof obj !== "object") return;
  const active = !!obj.bridgeActive;
  const mode = obj.bridgeMode || (active ? "uart" : "none");
  const baud = obj.bridgeBaud || 921600;
  const cdc = !!obj.usbCdcConnected;
  const modeLabel = mode === "ble" ? "BLE 无线透传" : ("透传 " + baud);
  const badgeLabel = mode === "ble" ? "BLE 无线透传中" : ("透传中 · " + baud + " bps");
  if ($("statBridge")) $("statBridge").innerText = active ? modeLabel : "待机";
  if ($("statUsbCdc")) $("statUsbCdc").innerText = cdc ? "已打开" : "未打开";
  if ($("bridgeBadge")) {
    $("bridgeBadge").innerText = active ? badgeLabel : "待机";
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
    const res = assertDeviceOk(await sendMessage({ type: "bridge_start", baud, save: true }), "开启透传被拒绝");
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
    const res = assertDeviceOk(await sendMessage({ type: "bridge_stop" }), "停止透传被拒绝");
    updateBridgeUi(res);
    log("已退出双串口透传，CH343 恢复 115200 控制台");
  } catch (e) { log("停止透传失败：" + e.message); }
}

async function refreshBridgeStatus() {
  try {
    const res = assertDeviceOk(await sendMessage({ type: "bridge_status" }), "查询透传状态失败");
    updateBridgeUi(res);
  } catch (e) { log("查询透传状态失败：" + e.message); }
}

async function saveBridgeSettings() {
  try {
    const baud = parseInt($("bridgeBaud")?.value || "921600", 10) || 921600;
    const autoStart = !!$("bridgeAutoStart")?.checked;
    assertDeviceOk(await sendMessage({ type: "settings", bridgeBaud: baud, bridgeAutoStart: autoStart }), "保存透传配置被拒绝");
    log("双串口透传默认配置已保存：" + baud + " bps，开机自启=" + (autoStart ? "开" : "关"));
  } catch (e) { log("保存透传配置失败：" + e.message); }
}

// ===================== V12: Media / Gamepad / MIDI / LED / MSC / Chameleon / Eco =====================
async function sendMediaKey(key) {
  try {
    await sendMessage({ type: "hid_media", key, silent: true });
    log("多媒体键：" + key);
  } catch (e) { log("多媒体键失败：" + e.message); }
}

async function sendGamepadBtn(button, down) {
  gamepadInputActive = !!down;
  try { await sendMessage({ type: "hid_gamepad", action: down ? "press" : "release", button, silent: true }); }
  catch (e) { log("手柄失败：" + e.message); }
}

async function sendGamepadHat(hat) {
  gamepadInputActive = hat !== 0;
  try { await sendMessage({ type: "hid_gamepad", action: "state", hat, silent: true }); }
  catch (e) { log("手柄十字键失败：" + e.message); }
}

async function sendGamepadReset() {
  gamepadInputActive = false;
  try { await sendMessage({ type: "hid_gamepad", action: "reset", silent: true }); log("游戏手柄已复位"); }
  catch (e) { log("手柄复位失败：" + e.message); }
}

async function sendMidiPad(note) {
  try { await sendMessage({ type: "hid_midi", action: "note_on", note, velocity: 110, durationMs: 120, silent: true }); }
  catch (e) { log("MIDI 失败：" + e.message); }
}

function updateLedUi(obj) {
  if (!obj) return;
  if ($("ledCapsVal") && obj.capsLock !== undefined) $("ledCapsVal").innerText = obj.capsLock ? "ON" : "OFF";
  if ($("ledNumVal") && obj.numLock !== undefined) $("ledNumVal").innerText = obj.numLock ? "ON" : "OFF";
  if ($("ledScrollVal") && obj.scrollLock !== undefined) $("ledScrollVal").innerText = obj.scrollLock ? "ON" : "OFF";
  if ($("autoFixCapsLock") && obj.autoFixCapsLock !== undefined) $("autoFixCapsLock").checked = !!obj.autoFixCapsLock;
  if ($("hidLedChannelEnabled") && obj.hidLedChannelEnabled !== undefined) $("hidLedChannelEnabled").checked = !!obj.hidLedChannelEnabled;
  if ($("hidLedRxBox") && obj.hidLedRxText !== undefined) $("hidLedRxBox").value = obj.hidLedRxText;
}

async function refreshLedStatus() {
  try { updateLedUi(assertDeviceOk(await sendMessage({ type: "hid_led_status" }), "查询 LED 状态失败")); }
  catch (e) { log("查询 LED 状态失败：" + e.message); }
}

async function clearLedRx() {
  try { updateLedUi(assertDeviceOk(await sendMessage({ type: "hid_led_clear" }), "清空失败")); log("已清空 LED 反向信道缓冲"); }
  catch (e) { log("清空失败：" + e.message); }
}

async function saveLedSettings() {
  try {
    assertDeviceOk(await sendMessage({
      type: "settings",
      autoFixCapsLock: !!$("autoFixCapsLock")?.checked,
      hidLedChannelEnabled: !!$("hidLedChannelEnabled")?.checked,
    }), "保存 LED 配置被拒绝");
    log("HID LED 反向信道配置已保存");
  } catch (e) { log("保存 LED 配置失败：" + e.message); }
}

function renderMscStatus(obj) {
  if (!obj) return;
  const mounted = !!obj.mounted || !!obj.mscMounted;
  const allocated = !!obj.allocated || !!obj.mscAllocated;
  if ($("mscBadge")) {
    $("mscBadge").innerText = mounted ? (obj.writable ? "已挂载 (可写)" : "已挂载 (只读)") : (allocated ? "已就绪 (未挂载)" : "未挂载");
    $("mscBadge").className = "badge " + (mounted ? "ok" : "");
  }
  if ($("mscInfo")) {
    const used = obj.usedKB !== undefined ? obj.usedKB : (obj.mscUsedKB || 0);
    const total = obj.totalKB !== undefined ? obj.totalKB : (obj.mscTotalKB || 4082);
    $("mscInfo").innerText = allocated ? ("已用 " + used + " KB / " + total + " KB（4MB PSRAM FAT16）") : "未分配 PSRAM（上传文件或挂载时自动创建）";
  }
  if ($("mscList") && Array.isArray(obj.files)) {
    mscFilesList = obj.files;
    const el = $("mscList");
    if (!mscFilesList.length) {
      el.innerHTML = "<div class='muted' style='margin-top:6px'>内存盘为空</div>";
    } else {
      const httpAvail = getHttpDirectAvailability();
      el.innerHTML = mscFilesList.map((f, i) =>
        `<div class="list-item"><span><strong>${escapeHtml(f.name)}</strong> · ${formatBytes(f.size)}</span>` +
        `<div style="display:flex;gap:6px"><button class="btn btn-ghost btn-xs" onclick="downloadMscFileByIndex(${i})" ${httpAvail.ok ? "" : `disabled title="${escapeHtml(httpAvail.reason)}"`}>下载</button>` +
        `<button class="btn btn-danger btn-xs" onclick="deleteMscFileByIndex(${i})">删</button></div></div>`
      ).join("");
    }
  }
}

async function refreshMscStatus() {
  try {
    const res = await sendMessage({ type: "msc_status" });
    if (!res || res.ok === false) { log("刷新瞬时 U 盘状态失败：" + (res?.msg || "error")); return; }
    renderMscStatus(res);
  } catch (e) { log("刷新瞬时 U 盘状态失败：" + e.message); }
}

async function mscMount() {
  try {
    const writable = !!$("mscWritable")?.checked;
    const res = await sendMessage({ type: "msc_mount", writable });
    if (!res || res.ok === false) { log("挂载失败：" + (res?.msg || "error")); return; }
    renderMscStatus(res);
    log("PSRAM 瞬时虚拟 U 盘已热挂载给目标机");
  } catch (e) { log("挂载失败：" + e.message); }
}

async function mscEject() {
  try {
    const res = await sendMessage({ type: "msc_eject" });
    if (!res || res.ok === false) { log("弹出失败：" + (res?.msg || "error")); return; }
    renderMscStatus(res);
    log("PSRAM 虚拟 U 盘已弹出");
  } catch (e) { log("弹出失败：" + e.message); }
}

async function mscWipe() {
  try {
    const res = await sendMessage({ type: "msc_wipe" });
    if (!res || res.ok === false) { log("清零失败：" + (res?.msg || "error")); return; }
    renderMscStatus(res);
    log("PSRAM 虚拟 U 盘已弹出并覆写清零释放内存");
  } catch (e) { log("清零失败：" + e.message); }
}

async function deleteMscFile(name) {
  try {
    const res = await sendMessage({ type: "msc_delete", name });
    if (!res || res.ok === false) { log("删除失败：" + (res?.msg || "error")); return; }
    renderMscStatus(res);
    log("已从内存盘删除：" + name);
  } catch (e) { log("删除失败：" + e.message); }
}

async function downloadMscFile(name) {
  try {
    const base = wifiTx.getBaseUrl();
    const headers = {};
    if (!IS_LOCAL) headers["X-Auth-Token"] = getToken();
    const res = await fetch(base + "/api/msc/download?name=" + encodeURIComponent(name), { method: "GET", headers });
    if (!res.ok) {
      let msg = "HTTP " + res.status;
      try { const j = await res.json(); if (j && j.msg) msg = j.msg; } catch (_) {}
      throw new Error(msg);
    }
    const blob = await res.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = name;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 10000);
    log("已下载内存盘文件：" + name);
  } catch (e) { log("下载内存盘文件失败：" + e.message); }
}

function downloadMscFileByIndex(i) {
  const f = mscFilesList[i];
  if (f && f.name) downloadMscFile(f.name);
}

function deleteMscFileByIndex(i) {
  const f = mscFilesList[i];
  if (f && f.name) deleteMscFile(f.name);
}

const MAX_FRAME_MSC_BYTES = 720 * 1024;

async function uploadMscFile() {
  const f = $("mscUploadInput")?.files?.[0];
  if (!f) { alert("请先选择要写入内存 U 盘的文件"); return; }
  try {
    if (IS_LOCAL || currentMode === "wifi") {
      const base = wifiTx.getBaseUrl();
      const fd = new FormData();
      fd.append("file", f, f.name);
      const headers = {};
      if (!IS_LOCAL) headers["X-Auth-Token"] = getToken();
      const res = await fetch(base + "/api/msc/upload?name=" + encodeURIComponent(f.name), { method: "POST", headers, body: fd });
      const data = await res.json();
      if (!res.ok || !data || data.ok === false) {
        log("写入内存盘失败：" + (data?.msg || ("HTTP " + res.status)));
        return;
      }
      renderMscStatus(data);
      log("已通过 HTTP 写入内存盘：" + f.name + " (" + formatBytes(f.size) + ")");
    } else {
      if (f.size > MAX_FRAME_MSC_BYTES) {
        const msg = "USB / BLE 单文件上限 720 KB（当前 " + formatBytes(f.size) + "），请切换 Wi-Fi HTTP 模式上传大文件。";
        alert(msg);
        log("写入内存盘失败：" + msg);
        return;
      }
      const buf = new Uint8Array(await f.arrayBuffer());
      const res = await sendMessage({ type: "msc_put", name: f.name, b64: bytesToBase64(buf), mount: false });
      if (!res || res.ok === false) {
        log("写入内存盘失败：" + (res?.msg || "error"));
        return;
      }
      renderMscStatus(res);
      log("已写入内存盘：" + f.name);
    }
  } catch (e) { log("写入内存盘失败：" + e.message); }
}

function applyUsbSpoofPreset() {
  const p = $("usbPreset")?.value || "";
  const map = {
    default: { vid: "0x0000", pid: "0x0000", mfg: "", prod: "" },
    logitech: { vid: "0x046D", pid: "0xC31C", mfg: "Logitech", prod: "USB Keyboard" },
    dell: { vid: "0x413C", pid: "0x2113", mfg: "Dell", prod: "Dell KB216 Wired Keyboard" },
    apple: { vid: "0x05AC", pid: "0x024F", mfg: "Apple Inc.", prod: "Apple Keyboard" },
  };
  const cfg = map[p];
  if (!cfg) return;
  if ($("usbVid")) $("usbVid").value = cfg.vid;
  if ($("usbPid")) $("usbPid").value = cfg.pid;
  if ($("usbManufacturer")) $("usbManufacturer").value = cfg.mfg;
  if ($("usbProduct")) $("usbProduct").value = cfg.prod;
}

async function saveChameleonSettings(doReboot) {
  try {
    const vid = parseInt(($("usbVid")?.value || "0").trim(), 16) || 0;
    const pid = parseInt(($("usbPid")?.value || "0").trim(), 16) || 0;
    assertDeviceOk(await sendMessage({
      type: "settings",
      usbProfile: $("usbProfile")?.value || "standard",
      usbVid: vid,
      usbPid: pid,
      usbManufacturer: ($("usbManufacturer")?.value || "").trim(),
      usbProduct: ($("usbProduct")?.value || "").trim(),
      bleMode: $("bleMode")?.value || "nus",
      hidTarget: $("hidTarget")?.value || "usb",
    }), "保存变色龙配置被拒绝");
    log("USB 变色龙 / BLE HID 配置已保存" + (doReboot ? "，正在重启..." : "（USB/BLE 模式变更需重启生效）"));
    if (doReboot) assertDeviceOk(await sendMessage({ type: "reboot" }), "重启被拒绝");
  } catch (e) { log("保存变色龙配置失败：" + e.message); }
}

async function saveEcoSettings() {
  try {
    assertDeviceOk(await sendMessage({
      type: "settings",
      mdnsHost: ($("mdnsHost")?.value || "sgduck").trim(),
      wolDefaultMac: ($("wolDefaultMac")?.value || "").trim(),
      buttonShortAction: $("buttonShortAction")?.value || "keepalive",
      webhookUrl: ($("webhookUrl")?.value || "").trim(),
      webhookBody: ($("webhookBody")?.value || "").trim(),
    }), "保存生态配置被拒绝");
    log("无线生态配置（mDNS / WoL / Webhook / BOOT 快捷键）已保存");
  } catch (e) { log("保存生态配置失败：" + e.message); }
}

async function triggerWolNow() {
  try {
    const mac = ($("wolDefaultMac")?.value || "").trim();
    const res = await sendMessage({ type: "wol_send", mac, save: true });
    log("Wake-on-LAN：" + (res.ok ? ("已广播唤醒 " + res.mac) : res.msg));
  } catch (e) { log("WoL 发送失败：" + e.message); }
}

async function triggerWebhookNow() {
  try {
    const url = ($("webhookUrl")?.value || "").trim();
    const body = ($("webhookBody")?.value || "").trim();
    const res = await sendMessage({ type: "webhook_trigger", url, body, save: true });
    log("Webhook 响应：HTTP " + (res.code || "err") + " " + (res.response || ""));
  } catch (e) { log("Webhook 触发失败：" + e.message); }
}

// ===================== Macros & Shortcuts =====================
async function sendKeyCombo(combo) {
  try {
    assertDeviceOk(await sendMessage({ type: "hid_key", combo }), "组合键被拒绝");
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
        <span class="badge">${kindLabel[m.kind] || escapeHtml(m.kind)}</span>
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
      recordActiveTypingText(m.content);
      await suspendKeepAliveForInput();
      assertDeviceOk(await sendMessage({ type: "type", text: m.content, config: cfg }), "文本片段被拒绝");
      isDeviceBusy = true; refreshUiState();
      startCountdown(cfg.startDelay, "执行文本片段：" + m.name);
      startProgressPoll();
    } else {
      await suspendKeepAliveForInput();
      assertDeviceOk(await sendMessage({ type: "macro_run", script: m.content, startDelay: 1200 }), "宏脚本被拒绝");
      isDeviceBusy = true; refreshUiState();
      startCountdown(1200, "执行宏脚本：" + m.name);
      startProgressPoll();
    }
    log("已触发快捷宏：" + m.name);
  } catch (e) { await restoreKeepAliveAfterInput(); log("运行宏失败：" + e.message); }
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
    assertDeviceOk(await sendMessage({ type: "macros_save", macros: macrosList }), "保存宏库被拒绝");
    log("宏库已保存到板载 LittleFS");
  } catch (e) { log("保存宏库失败：" + e.message); }
}

async function deleteMacroByIndex(idx) {
  const m = macrosList[idx];
  if (!m || !confirm("确认删除宏「" + m.name + "」？")) return;
  const backup = macrosList.slice();
  macrosList.splice(idx, 1);
  renderMacroGrid();
  try {
    assertDeviceOk(await sendMessage({ type: "macros_save", macros: macrosList }), "删除宏被拒绝");
    log("已删除宏：" + m.name);
  } catch (e) {
    macrosList = backup;
    renderMacroGrid();
    log("同步删除失败：" + e.message);
  }
}

async function testRunMacroForm() {
  const kind = $("macroKind").value;
  const content = $("macroContent").value || "";
  if (!content.trim()) return;
  if (kind === "key") await sendKeyCombo(content);
  else if (kind === "macro") {
    await suspendKeepAliveForInput();
    const resp = await sendMessage({ type: "macro_run", script: content, startDelay: 1500 });
    if (resp && resp.ok !== false) { isDeviceBusy = true; refreshUiState(); startCountdown(1500, "试运行宏脚本"); startProgressPoll(); }
    else await restoreKeepAliveAfterInput();
  } else {
    const cfg = collectConfig();
    recordActiveTypingText(content);
    await suspendKeepAliveForInput();
    const resp = await sendMessage({ type: "type", text: content, config: cfg });
    if (resp && resp.ok !== false) { isDeviceBusy = true; refreshUiState(); startCountdown(cfg.startDelay, "试运行文本片段"); startProgressPoll(); }
    else await restoreKeepAliveAfterInput();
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
  const endPad = (allowClick) => {
    if (!active) return;
    active = false;
    pad.classList.remove("active");
    if (allowClick && moved < 8 && Date.now() - downAt < 260) {
      sendMouseAction("click", "left");
    }
  };
  pad.addEventListener("pointerup", () => endPad(true));
  pad.addEventListener("pointercancel", () => endPad(false));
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
    assertDeviceOk(await sendMessage({ type: "hid_text_raw", text: txt }), "直发被拒绝");
    el.value = "";
  } catch (e) { log("直发失败：" + e.message); }
}

// ===================== Wi-Fi Config (Any-Mode Auto Routing & Auto IP Sync) =====================
let lastSyncedIp = "";

function syncDeviceIpToUi(ip, ssid, sourceChannel, sourceMac, forceSync) {
  const cleanIp = String(ip || "").trim();
  if (!isValidIpv4(cleanIp) || IS_LOCAL) return;
  const ipInput = $("wifiDeviceIp");
  const curVal = (ipInput?.value || "").trim();
  const srcMac = String(sourceMac || (sourceChannel ? deviceMacByChannel[sourceChannel] : "") || "").trim();

  // 尊重用户手动指定的 IP，且禁止用另一台设备（MAC 不同）的 IP 覆盖当前 Wi-Fi 目标
  const macMismatch = !!(boundWifiDeviceMac && srcMac && boundWifiDeviceMac !== srcMac);
  const canOverwrite = !curVal || curVal === lastSyncedIp || (forceSync && !macMismatch);
  if (macMismatch || (wifiIpManualOverride && !canOverwrite)) {
    if (cleanIp !== curVal) {
      log("检测到设备新 IP " + cleanIp + (srcMac ? (" [" + srcMac + "]") : "") + "，保留当前手动指定的目标地址 " + curVal);
    }
    return;
  }

  const changed = cleanIp !== lastSyncedIp || curVal !== cleanIp;
  lastSyncedIp = cleanIp;
  wifiIpManualOverride = false;
  if (srcMac) boundWifiDeviceMac = srcMac;
  if (ipInput && curVal !== cleanIp) {
    ipInput.value = cleanIp;
    if (sourceChannel !== "wifi") wifiTx.markUnverified();
  }
  if ($("statIp")) $("statIp").innerText = cleanIp;
  refreshUiState();
  if (changed) {
    log("已自动同步开发板 Wi-Fi IP：" + cleanIp + (ssid ? " (" + ssid + ")" : "") + "（仅存内存，未写入 localStorage）");
  }
}

function startWifiStatusPoll() {
  if (wifiPollTimer) clearInterval(wifiPollTimer);
  let tries = 0;
  wifiPollTimer = setInterval(() => {
    if (++tries > 12) { clearInterval(wifiPollTimer); wifiPollTimer = null; return; }
    sendViaAnyTransport({ type: "wifi_status" }, { quiet: true, mutating: false }).catch(() => {});
  }, 1600);
}

const MUTATING_TYPES = new Set([
  "wifi_save", "wifi_connect", "wifi_delete", "wifi_clear", "wifi_ap_stop",
  "type", "settings", "reboot", "macros_save", "macro_run", "fs_delete",
  "bridge_start", "bridge_stop", "msc_mount", "msc_eject", "msc_wipe", "msc_delete", "msc_put"
]);

async function sendViaAnyTransport(obj, opts) {
  const quiet = typeof opts === "boolean" ? opts : !!(opts && opts.quiet);
  const mutating = (opts && typeof opts === "object" && opts.mutating !== undefined)
    ? !!opts.mutating
    : MUTATING_TYPES.has(obj && obj.type);

  if (IS_LOCAL) return { data: await wifiTx.send(obj), via: "本地 HTTP" };

  const order = [];
  if (currentMode === "usb") order.push(["usb", "USB 串口", usbTx], ["ble", "BLE 5.0", bleTx], ["wifi", "Wi-Fi HTTP", wifiTx]);
  else if (currentMode === "ble") order.push(["ble", "BLE 5.0", bleTx], ["usb", "USB 串口", usbTx], ["wifi", "Wi-Fi HTTP", wifiTx]);
  else order.push(["wifi", "Wi-Fi HTTP", wifiTx], ["usb", "USB 串口", usbTx], ["ble", "BLE 5.0", bleTx]);

  // 检测已连接通道是否绑定了不同的开发板 MAC（防止跨设备误投递）
  const activeMacs = new Set(order.filter(([, , tx]) => tx.connected).map(([k]) => deviceMacByChannel[k]).filter(Boolean));
  const primary = order[0];
  let lastErr = null;
  let attemptedSend = false;

  for (let i = 0; i < order.length; i++) {
    const [key, label, tx] = order[i];
    const ready = key === "wifi" ? (tx.authenticated || (i === 0 && tx.configured)) : tx.connected;
    if (!ready) continue;
    // 变更类操作：一旦首选通道已发出请求，禁止超时后回退到其他通道重复执行；跨通道切换时也禁止落到不同 MAC 的设备
    if (i > 0) {
      if (mutating && attemptedSend) break;
      const pMac = deviceMacByChannel[primary[0]];
      const cMac = deviceMacByChannel[key];
      if ((pMac && cMac && pMac !== cMac) || (mutating && activeMacs.size > 1)) {
        throw new Error("检测到多个通道连接到不同开发板（MAC 不一致），已禁止自动跨通道回退，请手动切换目标通道。");
      }
    }
    attemptedSend = true;
    try {
      const data = await tx.send(obj);
      return { data, via: label, channel: key };
    } catch (e) {
      lastErr = e;
      if (mutating) {
        // 变更操作已发送到设备但结果未知（如超时/断连），不再回退其他通道防重复执行
        throw new Error("变更指令通过 " + label + " 发送失败或超时（为防重复执行/误发至其他设备已禁止自动回退）：" + e.message);
      }
    }
  }

  // 若全部通道都尚未连接且未发过请求，静默尝试自动重连已授权 USB 串口
  if (!quiet && !attemptedSend && !usbTx.connected) {
    const ok = await usbTx.reconnectAuthorized(true);
    if (ok) {
      const data = await usbTx.send(obj);
      return { data, via: "USB 串口", channel: "usb" };
    }
  }

  throw lastErr || new Error("当前未连接到开发板，请先连接 USB、BLE 5.0 或先验证 Wi-Fi 连接。");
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
    const { data, via } = await sendViaAnyTransport({ type: "wifi_status" }, { mutating: false });
    assertDeviceOk(data, "查询 Wi-Fi 状态被拒绝");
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
  if (!confirm("确认清空板子保存的全部 Wi-Fi 账密配置？（不会自动弹出热点，断电重新上电后按需开启）")) return;
  try {
    const { data } = await sendViaAnyTransport({ type: "wifi_clear" }, { mutating: true });
    assertDeviceOk(data, "清空 Wi-Fi 配置被拒绝");
    savedWifiProfiles = [];
    if (data && data.setupPortalActive !== undefined) deviceSetupPortalActive = !!data.setupPortalActive;
    deviceWifiConnected = false;
    renderSavedWifiProfiles();
    refreshUiState();
    showWifiAlert("warn", "已清空全部 Wi-Fi", "已断开 Wi-Fi 且未擅自拉起热点；可经 USB/BLE 配网或断电重新上电开启热点。");
  } catch (e) {
    showWifiAlert("err", "清空失败", e.message);
  }
}

async function stopSetupAp() {
  try {
    const { data, via } = await sendViaAnyTransport({ type: "wifi_ap_stop" }, { mutating: true });
    assertDeviceOk(data, "关闭配网热点被拒绝");
    deviceSetupPortalActive = !!(data && data.setupPortalActive);
    refreshUiState();
    showWifiAlert("ok", "已关闭配网热点（经 " + via + "）", "SG_Duck 配网热点已手动关闭，仅在下电重新上电且无可用 Wi-Fi 时自动开启。");
  } catch (e) {
    showWifiAlert("err", "关闭配网热点失败", e.message);
  }
}

async function loadSavedWifiProfiles(quiet = false) {
  try {
    const { data } = await sendViaAnyTransport({ type: "wifi_list" }, { quiet, mutating: false });
    assertDeviceOk(data, "读取已保存 Wi-Fi 被拒绝");
    if (data && Array.isArray(data.profiles)) {
      savedWifiProfiles = data.profiles;
      renderSavedWifiProfiles(data.maxProfiles || 10);
      if (lastWifiNetworks.length) renderWifiList(lastWifiNetworks);
    }
  } catch (e) {
    if (!quiet) showWifiAlert("err", "读取已保存 Wi-Fi 失败", e.message);
  }
}

function renderSavedWifiProfiles(maxProfiles = 10) {
  if ($("savedWifiCountBadge")) $("savedWifiCountBadge").innerText = savedWifiProfiles.length + " / " + maxProfiles;
  const box = $("savedWifiList");
  if (!box) return;
  if (!savedWifiProfiles.length) {
    box.innerHTML = '<div class="muted" style="padding:4px 0">暂无已保存 Wi-Fi，请在下方输入 SSID 与密码保存。</div>';
    return;
  }
  box.innerHTML = savedWifiProfiles.map((p, i) => `
    <div class="list-item">
      <div style="display:flex;align-items:center;gap:8px;flex-wrap:wrap">
        <strong>${escapeHtml(p.ssid)}</strong>
        ${p.connected ? '<span class="badge ok">当前已连</span>' : (p.primary ? '<span class="badge">首选</span>' : '')}
        <span class="muted">${p.hasPassword ? "已存密码" : "开放网络"}</span>
      </div>
      <div style="display:flex;gap:6px">
        <button class="btn btn-primary btn-xs" onclick="connectSavedWifi(${i})" ${p.connected ? "disabled" : ""}>${p.connected ? "已连接" : "一键连接"}</button>
        <button class="btn btn-ghost btn-xs" onclick="fillSavedWifiSsid(${i})">改密码</button>
        <button class="btn btn-danger btn-xs" onclick="deleteSavedWifi(${i})">删除</button>
      </div>
    </div>
  `).join("");
}

function fillSavedWifiSsid(idx) {
  const p = savedWifiProfiles[idx];
  if (!p) return;
  $("wifiSsid").value = p.ssid;
  $("wifiPassword").value = "";
  $("wifiPassword").focus();
}

async function connectSavedWifi(idx) {
  const p = savedWifiProfiles[idx];
  if (!p) return;
  try {
    const { data, via } = await sendViaAnyTransport({ type: "wifi_connect", ssid: p.ssid }, { mutating: true });
    assertDeviceOk(data, "切换 Wi-Fi 被拒绝");
    showWifiAlert("warn", "正在切换 Wi-Fi（经 " + via + "）", "正在使用已保存密码连接 " + p.ssid + "...");
    startWifiStatusPoll();
  } catch (e) {
    showWifiAlert("err", "切换 Wi-Fi 失败", e.message);
  }
}

async function deleteSavedWifi(idx) {
  const p = savedWifiProfiles[idx];
  if (!p || !confirm("确认删除已保存的 Wi-Fi「" + p.ssid + "」？")) return;
  try {
    const { data } = await sendViaAnyTransport({ type: "wifi_delete", ssid: p.ssid }, { mutating: true });
    assertDeviceOk(data, "删除 Wi-Fi 被拒绝");
    if (data && Array.isArray(data.profiles)) {
      savedWifiProfiles = data.profiles;
      renderSavedWifiProfiles(data.maxProfiles || 10);
      if (lastWifiNetworks.length) renderWifiList(lastWifiNetworks);
    }
    showWifiAlert("ok", "已删除 Wi-Fi", "已从板载列表移除 " + p.ssid);
  } catch (e) {
    showWifiAlert("err", "删除失败", e.message);
  }
}

async function saveWifi(connectNow = true) {
  const ssid = ($("wifiSsid").value || "").trim();
  const password = $("wifiPassword").value || "";
  if (!ssid) { alert("SSID 不能为空"); return; }
  const existsSaved = savedWifiProfiles.some((p) => p.ssid === ssid);
  try {
    const { data, via } = await sendViaAnyTransport({
      type: "wifi_save",
      ssid,
      password,
      connect: !!connectNow,
      useSaved: !password && existsSaved
    }, { mutating: true });
    assertDeviceOk(data, "提交配网被设备拒绝");
    if (!connectNow) {
      if (data && Array.isArray(data.profiles)) {
        savedWifiProfiles = data.profiles;
        renderSavedWifiProfiles(data.maxProfiles || 10);
        if (lastWifiNetworks.length) renderWifiList(lastWifiNetworks);
      } else {
        loadSavedWifiProfiles(true);
      }
      showWifiAlert("ok", "已保存 Wi-Fi 账密（经 " + via + "）", "已将 " + ssid + " 写入板载列表（未切换当前网络）。");
      return;
    }
    showWifiAlert("warn", "正在连接 Wi-Fi（经 " + via + "）", "已提交 " + ssid + "，连上后会自动同步新 IP 到「开发板 IP」框（最多等待 15 秒）...");
    startWifiStatusPoll();
    loadSavedWifiProfiles(true);
  } catch (e) {
    showWifiAlert("err", "提交配网失败", e.message);
  }
}

function renderWifiList(networks) {
  lastWifiNetworks = [...(networks || [])].sort((a, b) => (b.rssi || -999) - (a.rssi || -999));
  const box = $("wifiList");
  if (!lastWifiNetworks.length) { box.innerHTML = '<div class="muted">未扫描到 2.4GHz Wi-Fi。</div>'; return; }
  const savedSet = new Set(savedWifiProfiles.map((p) => p.ssid));
  box.innerHTML = lastWifiNetworks.map((n, i) => {
    const isSaved = n.ssid && savedSet.has(n.ssid);
    return `
      <div class="list-item clickable" onclick="selectWifi(${i})">
        <div style="display:flex;align-items:center;gap:8px;flex-wrap:wrap">
          <strong>${escapeHtml(n.ssid || "(隐藏 SSID)")}</strong>
          ${isSaved ? '<span class="badge ok">已存账密</span>' : ''}
          <span class="muted">CH ${escapeHtml(n.channel || "")} · ${n.encrypted ? "加密" : "开放"}</span>
        </div>
        <div style="display:flex;align-items:center;gap:6px">
          ${isSaved ? `<button class="btn btn-primary btn-xs" onclick="event.stopPropagation();connectSavedWifiBySsid(${i})">直连</button>` : ''}
          <span class="badge">${Number(n.rssi || 0)} dBm</span>
        </div>
      </div>
    `;
  }).join("");
}
async function connectSavedWifiBySsid(i) {
  const n = lastWifiNetworks[i];
  if (!n || !n.ssid) return;
  try {
    const { data, via } = await sendViaAnyTransport({ type: "wifi_connect", ssid: n.ssid }, { mutating: true });
    assertDeviceOk(data, "直连 Wi-Fi 被拒绝");
    showWifiAlert("warn", "正在切换 Wi-Fi（经 " + via + "）", "正在使用已保存密码连接 " + n.ssid + "...");
    startWifiStatusPoll();
  } catch (e) {
    showWifiAlert("err", "直连失败", e.message);
  }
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

function cancelFrameTransfer(kind) {
  if (kind === "ota") frameOtaAbortFlag = true;
  if (kind === "fs") frameFsAbortFlag = true;
}

async function runFrameOta(file) {
  const wrap = $("otaProgressWrap"), fill = $("otaProgressFill"), st = $("otaStatus"), btn = $("otaBtn"), cancelBtn = $("otaCancelBtn");
  const chunkBytes = currentMode === "ble" ? 4096 : 8192;
  const bytes = new Uint8Array(await file.arrayBuffer());
  const total = bytes.length;
  frameOtaAbortFlag = false;
  frameXferRunning = true;
  wrap.classList.remove("hidden"); fill.style.width = "0%";
  btn.disabled = true; cancelBtn?.classList.remove("hidden");
  const startedAt = Date.now();
  try {
    st.innerText = "正在初始化 " + currentMode.toUpperCase() + " 分片 OTA（" + formatBytes(total) + "）...";
    const beginRes = await sendMessage({ type: "ota_begin", size: total });
    if (!beginRes || beginRes.ok === false) throw new Error(beginRes?.msg || "ota_begin 失败");

    let seq = 0, offset = 0;
    while (offset < total) {
      if (frameOtaAbortFlag) {
        await sendMessage({ type: "ota_abort" }).catch(() => {});
        st.innerText = "已手动中止 OTA（原固件未受影响）。";
        log("用户中止分片 OTA");
        return;
      }
      const slice = bytes.subarray(offset, Math.min(total, offset + chunkBytes));
      const res = await sendMessage({ type: "ota_chunk", seq, b64: bytesToBase64(slice) });
      if (!res || res.ok === false) throw new Error(res?.msg || ("分片 #" + seq + " 写入失败"));
      offset += slice.length;
      seq++;
      const pct = Math.min(99, Math.round((offset / total) * 100));
      const sec = Math.max(0.5, (Date.now() - startedAt) / 1000);
      const kbps = (offset / 1024 / sec).toFixed(1);
      const eta = Math.ceil(((total - offset) / Math.max(1, offset)) * sec);
      fill.style.width = pct + "%";
      st.innerText = currentMode.toUpperCase() + " 分片刷写中：" + pct + "% (" + formatBytes(offset) + " / " + formatBytes(total) + ") · " + kbps + " KB/s · 约剩 " + formatDurationText(eta);
    }

    st.innerText = "分片已传完，正在校验并激活新固件...";
    const endRes = await sendMessage({ type: "ota_end" });
    if (!endRes || endRes.ok === false) throw new Error(endRes?.msg || "ota_end 校验失败");
    fill.style.width = "100%";
    st.innerText = currentMode.toUpperCase() + " 分片 OTA 成功！开发板正在重启，约 3~5 秒后可重新连接。";
    log(currentMode.toUpperCase() + " 分片 OTA 成功：" + formatBytes(total));
  } catch (e) {
    await sendMessage({ type: "ota_abort" }).catch(() => {});
    st.innerText = "分片 OTA 失败（已自动回滚，原固件完好）：" + e.message;
    log("分片 OTA 失败：" + e.message);
  } finally {
    frameXferRunning = false;
    cancelBtn?.classList.add("hidden");
    refreshUiState();
  }
}

async function runFrameFsUpload(file) {
  const wrap = $("fsProgressWrap"), fill = $("fsProgressFill"), st = $("fsStatus"), btn = $("fsUploadBtn"), cancelBtn = $("fsCancelBtn");
  const chunkBytes = currentMode === "ble" ? 4096 : 8192;
  const bytes = new Uint8Array(await file.arrayBuffer());
  const total = bytes.length;
  frameFsAbortFlag = false;
  frameXferRunning = true;
  wrap?.classList.remove("hidden");
  if (fill) fill.style.width = "0%";
  if (btn) btn.disabled = true;
  cancelBtn?.classList.remove("hidden");
  const startedAt = Date.now();
  try {
    if (st) st.innerText = "正在初始化 " + currentMode.toUpperCase() + " 分片上传 " + file.name + "...";
    const beginRes = await sendMessage({ type: "fs_begin", name: file.name, size: total });
    if (!beginRes || beginRes.ok === false) throw new Error(beginRes?.msg || "fs_begin 失败");

    let seq = 0, offset = 0;
    while (offset < total) {
      if (frameFsAbortFlag) {
        await sendMessage({ type: "fs_abort" }).catch(() => {});
        if (st) st.innerText = "已手动中止上传（原文件未受影响）。";
        return;
      }
      const slice = bytes.subarray(offset, Math.min(total, offset + chunkBytes));
      const res = await sendMessage({ type: "fs_chunk", seq, b64: bytesToBase64(slice) });
      if (!res || res.ok === false) throw new Error(res?.msg || ("分片 #" + seq + " 写入失败"));
      offset += slice.length;
      seq++;
      const pct = Math.min(99, Math.round((offset / total) * 100));
      const sec = Math.max(0.4, (Date.now() - startedAt) / 1000);
      const kbps = (offset / 1024 / sec).toFixed(1);
      if (fill) fill.style.width = pct + "%";
      if (st) st.innerText = currentMode.toUpperCase() + " 上传中：" + pct + "% (" + formatBytes(offset) + " / " + formatBytes(total) + ") · " + kbps + " KB/s";
    }

    const endRes = await sendMessage({ type: "fs_end" });
    if (!endRes || endRes.ok === false) throw new Error(endRes?.msg || "fs_end 原子替换失败");
    if (fill) fill.style.width = "100%";
    const costSec = ((Date.now() - startedAt) / 1000).toFixed(1);
    const isIndex = String(endRes.path || file.name || "").toLowerCase().endsWith("index.html");
    showFsAlert("ok", "上传成功：" + (endRes.path || file.name), "已原子替换写入 " + formatBytes(endRes.size || total) + "（耗时 " + costSec + "s · " + currentMode.toUpperCase() + "）。" + (isIndex ? "点击右侧按钮即可加载新版内置网页。" : ""), isIndex && IS_LOCAL);
    log("LittleFS 分片上传成功（" + currentMode.toUpperCase() + "）：" + endRes.path + " (" + formatBytes(endRes.size) + ")");
    refreshFsList();
  } catch (e) {
    await sendMessage({ type: "fs_abort" }).catch(() => {});
    showFsAlert("err", "分片上传失败（已清理临时文件）", e.message, false);
    log("LittleFS 分片上传失败：" + e.message);
  } finally {
    frameXferRunning = false;
    cancelBtn?.classList.add("hidden");
    refreshUiState();
  }
}

function startWebOta() {
  const file = $("otaFileInput")?.files?.[0];
  if (!file) { alert("请先选择编译好的 .bin 固件文件"); return; }
  if (!isCurrentConnected()) { alert("请先连接开发板"); return; }
  const useFrame = !IS_LOCAL && currentMode !== "wifi";
  const tip = useFrame
    ? ("确认经 " + currentMode.toUpperCase() + " 分片刷入「" + file.name + "」(" + formatBytes(file.size) + ")？\n预计耗时 2~3 分钟，期间请勿断电/断开连接（中断将自动回滚，不会变砖）。")
    : ("确认通过 Web OTA 刷入「" + file.name + "」(" + formatBytes(file.size) + ")？升级后设备将自动重启。");
  if (!confirm(tip)) return;
  if (useFrame) {
    runFrameOta(file);
    return;
  }
  let base = "";
  try { base = getHttpBaseForUpload(); } catch (e) { alert(e.message); return; }

  const wrap = $("otaProgressWrap"), fill = $("otaProgressFill"), st = $("otaStatus"), btn = $("otaBtn");
  wrap.classList.remove("hidden"); fill.style.width = "0%"; btn.disabled = true;
  st.innerText = "正在上传固件...";

  const xhr = new XMLHttpRequest();
  xhr.open("POST", base + "/api/ota", true);
  if (!IS_LOCAL) xhr.setRequestHeader("X-Auth-Token", getToken());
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
  xhr.onerror = () => { btn.disabled = false; st.innerText = "OTA 网络错误（公网 HTTPS 受 Mixed Content/PNA 限制无法直连局域网 HTTP，请改用 USB/BLE 分片 OTA 或在设备内置页执行）。"; };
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
  fsFilesList = Array.isArray(res.files) ? res.files : [];
  if (!fsFilesList.length) { box.innerHTML = '<div class="muted">LittleFS 目录为空</div>'; return; }
  box.innerHTML = fsFilesList.map((f, i) => `
    <div class="list-item">
      <div><code>${escapeHtml(f.name)}</code> <span class="muted">(${formatBytes(f.size || 0)})</span></div>
      ${f.name === "/index.html" ? '<span class="badge ok">核心页</span>' : `<button class="btn btn-ghost btn-xs" onclick="deleteFsFileByIndex(${i})">删除</button>`}
    </div>
  `).join("");
}

function deleteFsFileByIndex(i) {
  const f = fsFilesList[i];
  if (f && f.name) deleteFsFile(f.name);
}

async function deleteFsFile(path) {
  if (!confirm("确认删除板载文件 " + path + "？")) return;
  try {
    assertDeviceOk(await sendMessage({ type: "fs_delete", path }), "删除文件被拒绝");
    log("已删除板载文件：" + path);
    refreshFsList();
  } catch (e) {
    log("删除板载文件失败：" + e.message);
  }
}

function showFsAlert(cls, title, text, showReload = false) {
  const box = $("fsAlert");
  if (!box) return;
  if (!cls) { box.classList.add("hidden"); return; }
  box.className = "alert " + cls;
  if ($("fsAlertTitle")) $("fsAlertTitle").innerText = title || "";
  if ($("fsAlertText")) $("fsAlertText").innerText = text || "";
  $("fsReloadBtn")?.classList.toggle("hidden", !showReload);
}

function uploadFsFile() {
  const file = $("fsUploadInput")?.files?.[0];
  if (!file) { alert("请先选择要上传的文件（如 index.html）"); return; }
  if (!isCurrentConnected()) { alert("请先连接开发板"); return; }
  if (!IS_LOCAL && currentMode !== "wifi") {
    showFsAlert("warn", "正在经 " + currentMode.toUpperCase() + " 分片上传 " + file.name, "请保持连接，传输完成前不会覆盖原文件...", false);
    runFrameFsUpload(file);
    return;
  }
  let base = "";
  try { base = getHttpBaseForUpload(); } catch (e) { alert(e.message); return; }
  const wrap = $("fsProgressWrap"), fill = $("fsProgressFill"), btn = $("fsUploadBtn");
  const startedAt = Date.now();
  wrap?.classList.remove("hidden");
  if (fill) fill.style.width = "0%";
  if (btn) { btn.disabled = true; btn.innerText = "上传中..."; }
  showFsAlert("warn", "正在上传 " + file.name + " (" + formatBytes(file.size) + ")", "正在写入 LittleFS，请稍候...", false);

  const xhr = new XMLHttpRequest();
  xhr.open("POST", base + "/api/fs/upload", true);
  if (!IS_LOCAL) xhr.setRequestHeader("X-Auth-Token", getToken());
  xhr.upload.onprogress = (ev) => {
    if (ev.lengthComputable) {
      const pct = Math.min(99, Math.round((ev.loaded / ev.total) * 100));
      if (fill) fill.style.width = pct + "%";
      showFsAlert("warn", "正在上传 " + file.name + " · " + pct + "%", formatBytes(ev.loaded) + " / " + formatBytes(ev.total), false);
    }
  };
  xhr.onload = () => {
    if (btn) { btn.disabled = false; btn.innerText = "上传到 LittleFS"; }
    try {
      const d = JSON.parse(xhr.responseText);
      if (xhr.status === 200 && d.ok) {
        if (fill) fill.style.width = "100%";
        const costSec = ((Date.now() - startedAt) / 1000).toFixed(2);
        const isIndex = String(d.path || file.name || "").toLowerCase().endsWith("index.html");
        showFsAlert(
          "ok",
          "✓ 上传成功：" + (d.path || file.name),
          "已写入 " + formatBytes(d.size || file.size) + "（耗时 " + costSec + "s · " + new Date().toLocaleTimeString() + "）。" + (isIndex ? (IS_LOCAL ? "点击右侧按钮立即刷新生效。" : "刷新设备内置页即可生效。") : ""),
          isIndex && IS_LOCAL
        );
        log("LittleFS 上传成功：" + d.path + " (" + formatBytes(d.size) + ")");
        refreshFsList();
      } else {
        showFsAlert("err", "上传失败", d.msg || ("HTTP " + xhr.status), false);
      }
    } catch (_) {
      showFsAlert("err", "上传响应异常", "HTTP " + xhr.status, false);
    }
  };
  xhr.onerror = () => {
    if (btn) { btn.disabled = false; btn.innerText = "上传到 LittleFS"; }
    showFsAlert("err", "上传网络错误", "请确认与开发板在同一局域网（公网 HTTPS 需在网站设置放行不安全内容或改用内置页）。", false);
  };
  const fd = new FormData();
  fd.append("file", file, file.name);
  xhr.send(fd);
}

// ===================== Incoming Device JSON Handler =====================
function onDeviceMessage(obj, sourceChannel) {
  if (!obj || typeof obj !== "object") return;
  if (obj.firmware && $("topFwVer")) $("topFwVer").innerText = "FW: " + obj.firmware;
  if (obj.mac && sourceChannel && Object.prototype.hasOwnProperty.call(deviceMacByChannel, sourceChannel)) {
    deviceMacByChannel[sourceChannel] = String(obj.mac);
    if (sourceChannel === "wifi") boundWifiDeviceMac = String(obj.mac);
  }

  if (obj.type === "type_done") {
    const pos = obj.msg === "macro_done" ? null : resolveTypingPosition(obj.sent || obj.total || 0, obj);
    isDeviceBusy = false;
    stopSendTimers();
    refreshUiState();
    restoreKeepAliveAfterInput();
    const lineSummary = pos ? ("（共 " + pos.totalLines + " 行）") : "";
    showSendAlert("ok", obj.msg === "macro_done" ? "宏脚本执行完成" : "输入完成", "已完成 " + (obj.sent || obj.total || 0) + " / " + (obj.total || 0) + lineSummary, "100%", 100);
    log("任务完成：" + sanitizeLogPayload(obj));
    return;
  }

  if (obj.type === "type_stop") {
    const pos = resolveTypingPosition(obj.sent || 0, obj);
    isDeviceBusy = false;
    stopSendTimers();
    refreshUiState();
    restoreKeepAliveAfterInput();
    const stopLoc = activeTypingLineStarts ? ("，停在第 " + pos.line + "/" + pos.totalLines + " 行 · 第 " + pos.col + " 列") : "";
    showSendAlert("warn", "已紧急停止", "已中止输出并释放所有按键（已完成 " + (obj.sent || 0) + "/" + (obj.total || 0) + stopLoc + "）");
    log("紧急停止：" + sanitizeLogPayload(obj));
    return;
  }

  if (obj.type === "status") {
    const wasBusy = isDeviceBusy;
    isDeviceBusy = !!obj.typingActive;
    if (obj.setupPortalActive !== undefined) deviceSetupPortalActive = !!obj.setupPortalActive;
    if (obj.wifiConnected !== undefined) deviceWifiConnected = !!obj.wifiConnected;
    if (obj.usbMidiEnabled !== undefined) deviceUsbMidiEnabled = !!obj.usbMidiEnabled;
    if (obj.mscUsbEnabled !== undefined) deviceMscUsbEnabled = !!obj.mscUsbEnabled;
    if (obj.usbProfile) deviceUsbProfile = obj.usbProfile;
    refreshUiState();

    if ($("statIp")) $("statIp").innerText = obj.wifiConnected ? (obj.ip || "已连接") : (obj.setupPortalActive ? "热点 192.168.4.1" : "未连接");
    if ($("statBle")) $("statBle").innerText = obj.bleConnected ? ("已连 MTU " + (obj.bleMtu || 23)) : (obj.bleEnabled ? "广播待机" : "已关闭");
    renderKeepAliveIndicators(obj.keepAliveEnabled, obj.keepAliveInterval, keepAliveSuspendedByUi || !!obj.keepAliveSuspended);
    if ($("statPsram")) $("statPsram").innerText = (obj.freePsramKB || 0) + " / " + (obj.psramSizeKB || 0) + " KB";
    if ($("statFs")) $("statFs").innerText = (obj.littleFsUsedKB || 0) + " / " + (obj.littleFsTotalKB || 0) + " KB";
    updateBridgeUi(obj);

    if (obj.wifiConnected && obj.ip) {
      syncDeviceIpToUi(obj.ip, obj.wifiSsid, sourceChannel, obj.mac, false);
    } else if (obj.wifiConnecting) {
      startWifiStatusPoll();
    }

    const setValIdle = (id, val) => {
      const el = $(id);
      if (el && document.activeElement !== el) el.value = val;
    };
    const setChkIdle = (id, val) => {
      const el = $(id);
      if (el && document.activeElement !== el) el.checked = !!val;
    };

    if (!keepAliveSuspendedByUi && !obj.keepAliveSuspended) setChkIdle("keepAliveEnabled", obj.keepAliveEnabled);
    if (obj.keepAliveInterval) setValIdle("keepAliveInterval", obj.keepAliveInterval);
    if (obj.keepAliveAction) setValIdle("keepAliveAction", obj.keepAliveAction);
    if (obj.bleEnabled !== undefined) setChkIdle("bleEnabled", obj.bleEnabled);
    if (obj.rgbEnabled !== undefined) setChkIdle("rgbEnabled", obj.rgbEnabled);
    if (obj.rgbPin !== undefined) setValIdle("rgbPin", String(obj.rgbPin));
    if (obj.rgbBrightness !== undefined && $("rgbBrightness") && document.activeElement !== $("rgbBrightness")) {
      $("rgbBrightness").value = obj.rgbBrightness;
      if ($("rgbBrightVal")) $("rgbBrightVal").innerText = obj.rgbBrightness;
    }

    ["charDelay", "riskDelay", "lineDelay", "lineStartDelay", "chunkSize", "chunkDelay", "keyHold", "startDelay"].forEach((id) => {
      if (obj[id] !== undefined) setValIdle(id, obj[id]);
    });
    updateLedUi(obj);
    renderMscStatus(obj);
    if (obj.usbProfile) setValIdle("usbProfile", obj.usbProfile);
    if ($("chameleonBadge") && obj.usbProfile) $("chameleonBadge").innerText = obj.usbProfile + " · " + (obj.bleMode || "nus");
    if ($("midiModeBadge")) {
      $("midiModeBadge").innerText = obj.usbMidiEnabled ? "MIDI 已激活" : "MIDI 需切配置";
      $("midiModeBadge").className = "badge " + (obj.usbMidiEnabled ? "ok" : "");
    }
    if (obj.usbVid !== undefined) setValIdle("usbVid", "0x" + Number(obj.usbVid).toString(16).toUpperCase().padStart(4, "0"));
    if (obj.usbPid !== undefined) setValIdle("usbPid", "0x" + Number(obj.usbPid).toString(16).toUpperCase().padStart(4, "0"));
    if (obj.usbManufacturer !== undefined) setValIdle("usbManufacturer", obj.usbManufacturer);
    if (obj.usbProduct !== undefined) setValIdle("usbProduct", obj.usbProduct);
    if (obj.bleMode) setValIdle("bleMode", obj.bleMode);
    if (obj.hidTarget) setValIdle("hidTarget", obj.hidTarget);
    if (obj.mdnsHost) setValIdle("mdnsHost", obj.mdnsHost);
    if (obj.wolDefaultMac !== undefined) setValIdle("wolDefaultMac", obj.wolDefaultMac);
    if (obj.webhookUrl !== undefined) setValIdle("webhookUrl", obj.webhookUrl);
    if (obj.webhookBody !== undefined) setValIdle("webhookBody", obj.webhookBody);
    if (obj.buttonShortAction) setValIdle("buttonShortAction", obj.buttonShortAction);
    if (obj.hasEncPass && !getEncPassword() && $("encSyncHint")) {
      $("encSyncHint").innerText = "板载已存加密密码（需时请点「读板子」）";
    }
    syncSpeedPresetFromInputs();

    if (isDeviceBusy && (obj.typingState === "typing" || obj.typingState === "macro")) {
      if (sendCountdownTimer) { clearInterval(sendCountdownTimer); sendCountdownTimer = null; }
      const done = obj.typingProgress || 0, total = obj.typingTotal || 1;
      const pct = Math.round((done / total) * 100);
      const elapsedSec = Math.max(0.5, (Date.now() - (typingStartedAt || Date.now())) / 1000);
      const rate = done > 0 ? Math.round(done / elapsedSec) : 0;
      const eta = rate > 0 ? (" · 约剩 " + formatDurationText(Math.ceil((total - done) / rate))) : "";
      if (obj.typingState === "macro") {
        showSendAlert("ok", "正在运行宏脚本", "第 " + Math.min(done + 1, total) + " / " + total + " 行" + eta, pct + "%", pct);
      } else {
        const pos = resolveTypingPosition(done, obj);
        const locText = "第 " + pos.line + " / " + pos.totalLines + " 行 · 第 " + pos.col + " 列";
        showSendAlert("ok", "正在模拟键盘输出", locText + " ｜ 已输出 " + done + " / " + total + " 字符" + (rate ? " (" + rate + " 字符/秒" + eta + ")" : ""), "第 " + pos.line + "/" + pos.totalLines + " 行 · " + pct + "%", pct);
      }
    } else if (!isDeviceBusy && (wasBusy || keepAliveSuspendedByUi)) {
      if (typingPollTimer) {
        stopSendTimers();
        showSendAlert("ok", "输出完成", "开发板已完成全部输出任务。", "100%", 100);
      }
      restoreKeepAliveAfterInput();
    }
    return;
  }

  if (obj.type === "settings") {
    if (!keepAliveSuspendedByUi) {
      if ($("keepAliveEnabled") && obj.keepAliveEnabled !== undefined) $("keepAliveEnabled").checked = !!obj.keepAliveEnabled;
      renderKeepAliveIndicators(obj.keepAliveEnabled, obj.keepAliveInterval, false);
      log("设置已同步：" + (obj.msg || "ok"));
    } else {
      renderKeepAliveIndicators(false, obj.keepAliveInterval, true);
    }
    return;
  }

  if (obj.type === "wifi_scan" && Array.isArray(obj.networks)) { renderWifiList(obj.networks); return; }
  if (obj.type === "wifi_list" && Array.isArray(obj.profiles)) {
    savedWifiProfiles = obj.profiles;
    renderSavedWifiProfiles(obj.maxProfiles || 10);
    if (lastWifiNetworks.length) renderWifiList(lastWifiNetworks);
    return;
  }
  if (obj.type === "wifi_status" || obj.type === "wifi_save") {
    if (obj.setupPortalActive !== undefined) deviceSetupPortalActive = !!obj.setupPortalActive;
    if (obj.connected !== undefined) deviceWifiConnected = !!obj.connected;
    refreshUiState();
    if (obj.ip) { syncDeviceIpToUi(obj.ip, obj.ssid, sourceChannel, obj.mac, obj.type === "wifi_save" && sourceChannel === currentMode); }
    if (obj.connected) {
      if (wifiPollTimer) { clearInterval(wifiPollTimer); wifiPollTimer = null; }
      showWifiAlert("ok", "Wi-Fi 已连接（已自动同步 IP）", "SSID: " + obj.ssid + " · IP: " + obj.ip);
      if ($("statIp")) $("statIp").innerText = obj.ip;
      loadSavedWifiProfiles(true);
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
  if (obj.ok === false) { log("设备错误：" + (obj.msg || sanitizeLogPayload(obj))); }
}

// ===================== Bootstrapping & Global Shortcuts =====================
window.addEventListener("DOMContentLoaded", () => {
  const savedTheme = safeStorageGet(THEME_KEY) || (window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
  applyTheme(savedTheme);

  $("topWebVer").innerText = "Web " + WEB_VERSION;
  if (IS_LOCAL) {
    $("modePills")?.classList.add("hidden");
    $("extConnCards")?.classList.add("hidden");
    $("localModeBadge")?.classList.remove("hidden");
    $("logoutBtn")?.classList.remove("hidden");
  }

  // 启动即清洗历史遗留的敏感本地存储字段（authToken / IP / SSID / 旧版自动暂存正文）
  purgeLegacySensitiveStorage();
  loadDraft(false);
  initEncAndDecryptUi();
  initDropUi();
  initTouchpad();

  if (window.location.hash === "#decrypt" || window.location.search.includes("decrypt")) {
    showPage("decrypt");
    setTimeout(() => focusDecryptInput(), 60);
  }

  const taEl = $("text");
  if (taEl) {
    taEl.addEventListener("scroll", () => {
      if ($("lineGutter")) $("lineGutter").scrollTop = taEl.scrollTop;
    });
  }

  // 仅非敏感偏好参数自动防抖保存
  PREF_IDS.forEach((id) => {
    const el = $(id);
    if (!el) return;
    el.addEventListener("input", () => {
      schedulePrefsSave();
      scheduleCounterAndPreview();
    });
    el.addEventListener("change", () => {
      if (id === "speedPreset") { applySpeedPreset(); if (b64SourceFile) refreshBase64FromSourceFile(); }
      else {
        if (id === "sendContentMode") updateBase64BoxVisibility();
        if (id === "sgboxProtectMode") updateEncBarUi();
        if ((id === "sendContentMode" || id === "sgboxProtectMode" || id === "b64DecodeTarget" || id === "b64AutoGzip") && b64SourceFile) refreshBase64FromSourceFile();
        schedulePrefsSave();
        scheduleCounterAndPreview();
      }
    });
  });

  // 正文 text 仅实时计数与防抖预览，绝不自动写入 localStorage
  if ($("text")) {
    $("text").addEventListener("input", () => {
      b64SourceFile = null;
      b64IsGzipped = false;
      setOriginPlainText(null);
      scheduleCounterAndPreview();
    });
  }

  // 敏感字段仅留内存；变更 IP/Token 时立即使旧 Wi-Fi 在线/WS 状态失效
  if ($("wifiDeviceIp")) {
    $("wifiDeviceIp").addEventListener("input", () => {
      wifiIpManualOverride = !!$("wifiDeviceIp").value.trim();
      boundWifiDeviceMac = "";
      lastWifiAuthError = "";
      wifiTx.markUnverified();
      refreshUiState();
    });
  }
  if ($("authToken")) {
    $("authToken").addEventListener("input", () => {
      lastWifiAuthError = "";
      wifiTx.markUnverified();
      refreshUiState();
    });
  }

  // 页面失焦或切后台时自动复位手柄/按键，防卡键
  const releaseOnBlur = () => {
    if (gamepadInputActive && isCurrentConnected()) {
      sendGamepadReset().catch(() => {});
    }
  };
  window.addEventListener("blur", releaseOnBlur);
  document.addEventListener("visibilitychange", () => { if (document.hidden) releaseOnBlur(); });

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

window.addEventListener("beforeunload", () => {
  if (!suppressUnloadSave) savePrefsNow();
  if (dropClient && dropClient.active && dropClient.linkMode === "ws" && dropClient.ws) {
    try { dropClient.ws.close(); } catch (_) {}
  }
});

// ===================== AES-256-GCM Encryption Password Sync & Offline Decrypt Tab =====================
let lastDecodedResult = null;
let decAutoTimer = null;

function togglePassVis(inputId, btn) {
  const el = $(inputId);
  if (!el) return;
  const show = el.type === "password";
  el.type = show ? "text" : "password";
  if (btn) btn.innerText = show ? "隐藏" : "显示";
}

function getEncPassword() {
  return ($("encPasswordInput")?.value || "").trim();
}

// SGBOX 加密密码仅保存在当前页面内存，绝不写入 localStorage（防范 GitHub Pages 同源或共享浏览器泄露）
function setEncPassword(val) {
  const v = String(val || "");
  if ($("encPasswordInput") && $("encPasswordInput").value !== v) $("encPasswordInput").value = v;
  if ($("decPasswordInput") && $("decPasswordInput").value !== v) $("decPasswordInput").value = v;
  safeStorageRemove(ENC_PASS_KEY);
}

function updateEncBarUi() {
  const showEncRow = isSgboxEncryptedMode();
  $("encConfigRow")?.classList.toggle("hidden", !showEncRow);
  const eng = sgCryptoEngineName();
  if ($("encEngineBadge")) $("encEngineBadge").innerText = eng;
  if ($("decEngineBadge")) $("decEngineBadge").innerText = "离线可用 · " + eng;
}

async function saveEncPassToDevice() {
  const pass = getEncPassword();
  if (!isCurrentConnected()) { alert("请先连接开发板（USB / BLE / Wi-Fi）"); return; }
  if (!pass && !confirm("密码为空，确认清空保存在 SG-DUCK 板子里的加密密码？")) return;
  try {
    const res = await sendMessage({ type: "settings", encPass: pass });
    if (res && res.ok === false) throw new Error(res.msg || "error");
    if ($("encSyncHint")) $("encSyncHint").innerText = pass ? "已存入 SG-DUCK NVS" : "已清空板载密码";
    log(pass ? "已将 SGBOX 加密密码同步保存到 SG-DUCK NVS" : "已清空 SG-DUCK 板载加密密码");
  } catch (e) {
    if ($("encSyncHint")) $("encSyncHint").innerText = "同步失败：" + e.message;
    log("保存加密密码到板子失败：" + e.message);
  }
}

async function pullEncPassFromDevice() {
  if (!isCurrentConnected()) { alert("请先连接开发板（USB / BLE / Wi-Fi）"); return; }
  try {
    const res = assertDeviceOk(await sendMessage({ type: "settings", pullEncPass: true }), "读取板载加密密码被拒绝");
    if (res && typeof res.encPass === "string" && res.encPass.length > 0) {
      setEncPassword(res.encPass);
      if ($("encSyncHint")) $("encSyncHint").innerText = "已从板子拉取密码（仅存当前内存）";
      log("已从 SG-DUCK NVS 读取加密密码（仅存内存，未写入 localStorage）");
      updateCounterAndPreview();
    } else {
      if ($("encSyncHint")) $("encSyncHint").innerText = "板子上尚未保存密码";
      log("SG-DUCK NVS 中未保存加密密码");
    }
  } catch (e) {
    if ($("encSyncHint")) $("encSyncHint").innerText = "读取失败：" + e.message;
    log("读取板载加密密码失败：" + e.message);
  }
}

function showDecAlert(cls, title, text) {
  const box = $("decAlert");
  if (!box) return;
  if (!cls) { box.classList.add("hidden"); return; }
  box.className = "alert " + cls;
  if ($("decAlertTitle")) $("decAlertTitle").innerText = title || "";
  if ($("decAlertText")) $("decAlertText").innerText = text || "";
}

function toggleL25FocusMode(force) {
  const next = typeof force === "boolean" ? force : !document.body.classList.contains("l25-focus");
  document.body.classList.toggle("l25-focus", next);
  $("l25ExitBar")?.classList.toggle("hidden", !next);
  if ($("l25FocusBtn")) $("l25FocusBtn").innerText = next ? "退出纯净模式" : "纯净接收模式";
  if (next) {
    showPage("decrypt");
    focusDecryptInput();
  }
}

function focusDecryptInput() {
  const el = $("decInput");
  if (el) { el.focus(); el.setSelectionRange(el.value.length, el.value.length); }
}

function clearDecryptBox() {
  if ($("decInput")) $("decInput").value = "";
  lastDecodedResult = null;
  $("decResultCard")?.classList.add("hidden");
  showDecAlert("", "", "");
  if ($("decStateBadge")) { $("decStateBadge").innerText = "等待输入"; $("decStateBadge").className = "badge"; }
  if ($("decInputMeta")) $("decInputMeta").innerText = "0 字符 · 拷贝本页面 index.html 到目标机后可直接离线打开（支持 index.html#decrypt 直达本页）";
  focusDecryptInput();
}

function handleDecryptInputChange() {
  const raw = $("decInput")?.value || "";
  const det = sgboxDetect(raw);
  let stateText = "等待输入";
  let stateCls = "badge";
  if (raw.trim().length > 0) {
    if (det.type === "sgbox") {
      if (!det.complete) {
        stateText = "正在接收 SGBOX...";
        stateCls = "badge warn";
      } else {
        stateText = det.encrypted ? "完整 SGBOX 密文" : "完整 SGBOX 明文包";
        stateCls = "badge ok";
      }
    } else if (det.type === "transfer_txt") {
      stateText = "检测到 transfer_txt";
      stateCls = "badge ok";
    } else {
      stateText = "Base64 内容";
      stateCls = "badge";
    }
  }
  if ($("decStateBadge")) { $("decStateBadge").innerText = stateText; $("decStateBadge").className = stateCls; }
  if ($("decInputMeta")) $("decInputMeta").innerText = raw.length + " 字符 · " + stateText;

  if (decAutoTimer) { clearTimeout(decAutoTimer); decAutoTimer = null; }
  if ($("decAutoDecode")?.checked && det.type === "sgbox" && det.complete) {
    decAutoTimer = setTimeout(() => runDecrypt(true), 180);
  }
}

async function runDecrypt(isAuto = false) {
  const raw = $("decInput")?.value || "";
  if (!raw.trim()) {
    if (!isAuto) showDecAlert("warn", "接收区为空", "请先敲入或粘贴 SGBOX 密文 / Base64 内容。");
    return;
  }
  const pass = ($("decPasswordInput")?.value || "").trim();
  try {
    if ($("decStateBadge")) { $("decStateBadge").innerText = "正在解密..."; $("decStateBadge").className = "badge warn"; }
    const res = await sgboxUnpack(raw, pass);
    lastDecodedResult = res;

    $("decResultCard")?.classList.remove("hidden");
    if ($("decResName")) $("decResName").innerText = res.name;
    if ($("decResSize")) $("decResSize").innerText = formatBytes(res.size);
    const flagParts = [];
    if (res.encrypted) flagParts.push("AES-256-GCM 已认证");
    if (res.gzipped) flagParts.push("gzip 已解压");
    if (!flagParts.length) flagParts.push(res.format.toUpperCase());
    if ($("decResFlags")) {
      $("decResFlags").innerText = flagParts.join(" · ");
      $("decResFlags").className = "badge " + (res.encrypted ? "ok" : "");
    }
    if ($("decResSha")) {
      $("decResSha").innerText = res.shaOk ? ("SHA256 OK · " + res.sha256.slice(0, 10)) : "SHA256 校验失败!";
      $("decResSha").className = "badge " + (res.shaOk ? "ok" : "warn");
    }

    const isTextView = res.textPreview !== null;
    $("decTextPreview")?.classList.toggle("hidden", !isTextView);
    $("decCopyTextBtn")?.classList.toggle("hidden", !isTextView);
    $("decSendToWorkBtn")?.classList.toggle("hidden", !isTextView);
    $("decBinaryNote")?.classList.toggle("hidden", isTextView);
    if (isTextView && $("decTextPreview")) $("decTextPreview").textContent = res.textPreview;

    if ($("decStateBadge")) { $("decStateBadge").innerText = res.shaOk ? "解密还原成功" : "校验异常"; $("decStateBadge").className = "badge " + (res.shaOk ? "ok" : "warn"); }
    if (!res.shaOk) {
      showDecAlert("warn", "SHA-256 校验不一致", "期望 " + res.expectedSha256.slice(0, 16) + "...，实际 " + res.sha256.slice(0, 16) + "...（可能敲字漏字符）。");
    } else {
      showDecAlert("ok", (res.encrypted ? "AES-256-GCM 解密成功" : "解码成功"), "已还原：" + res.name + " (" + formatBytes(res.size) + ")" + (res.gzipped ? "，已自动解压 gzip" : "") + "。");
    }

    if (isAuto && $("decAutoDownload")?.checked && res.shaOk && res.kind === "file") {
      downloadDecodedFile();
    }
  } catch (e) {
    lastDecodedResult = null;
    $("decResultCard")?.classList.add("hidden");
    if ($("decStateBadge")) { $("decStateBadge").innerText = e.code === "NEED_PASSWORD" ? "需要密码" : "解密失败"; $("decStateBadge").className = "badge warn"; }
    if (e.code === "NEED_PASSWORD") {
      showDecAlert("warn", "需要输入解密密码", "已接收到完整 AES-256-GCM 密文，请在上方填入密码后点击「立即解密 / 解码」。");
      $("decPasswordInput")?.focus();
    } else {
      showDecAlert("err", "解密 / 解码失败", e.message);
    }
  }
}

function downloadDecodedFile() {
  if (!lastDecodedResult) return;
  const blob = new Blob([lastDecodedResult.bytes], { type: "application/octet-stream" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = lastDecodedResult.name || "sg_decoded.bin";
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  setTimeout(() => URL.revokeObjectURL(url), 1500);
}

async function copyDecodedText() {
  if (!lastDecodedResult || lastDecodedResult.textPreview === null) return;
  try {
    await navigator.clipboard.writeText(lastDecodedResult.textPreview);
    showDecAlert("ok", "已复制明文", "明文内容已复制到剪贴板。");
  } catch (e) {
    showDecAlert("err", "复制失败", e.message);
  }
}

function sendDecodedToWorkspace() {
  if (!lastDecodedResult || lastDecodedResult.textPreview === null) return;
  $("text").value = lastDecodedResult.textPreview;
  if ($("sendContentMode")) $("sendContentMode").value = "text";
  updateBase64BoxVisibility();
  saveDraft(false);
  updateCounterAndPreview();
  toggleL25FocusMode(false);
  showPage("workspace");
}

async function encryptFromDecryptBox() {
  const raw = $("decInput")?.value || "";
  if (!raw.length) { showDecAlert("warn", "内容为空", "请先在下方输入要加密的文本。"); return; }
  const pass = ($("decPasswordInput")?.value || "").trim();
  if (!pass) {
    showDecAlert("warn", "缺少密码", "请先在上方密码框输入加密密码。");
    $("decPasswordInput")?.focus();
    return;
  }
  try {
    const bytes = new TextEncoder().encode(raw);
    const packed = await sgboxPack({ bytes, name: "message.txt", kind: "text", autoGzip: true, encrypt: true, password: pass });
    $("decInput").value = packed.text;
    handleDecryptInputChange();
    showDecAlert("ok", "已生成 AES-256-GCM 密文", "SGBOX 密文长度 " + packed.text.length + " 字符（原文 " + formatBytes(packed.rawSize) + (packed.gzipped ? "，已 gzip 压缩" : "") + "）。");
  } catch (e) {
    showDecAlert("err", "加密失败", e.message);
  }
}

function initEncAndDecryptUi() {
  // 清洗历史版本落盘的明文 SGBOX 加密密码，不再持久化到 localStorage
  safeStorageRemove(ENC_PASS_KEY);
  safeStorageRemove(ENC_REMEMBER_KEY);
  if ($("encRememberLocal")) $("encRememberLocal").checked = false;

  $("encPasswordInput")?.addEventListener("input", () => {
    setEncPassword($("encPasswordInput").value);
    updateCounterAndPreview();
  });
  $("decPasswordInput")?.addEventListener("input", () => {
    setEncPassword($("decPasswordInput").value);
  });
  $("decPasswordInput")?.addEventListener("keydown", (e) => {
    if (e.key === "Enter") { e.preventDefault(); runDecrypt(false); }
  });

  const decEl = $("decInput");
  if (decEl) {
    decEl.addEventListener("input", handleDecryptInputChange);
    ["dragenter", "dragover"].forEach((ev) => decEl.addEventListener(ev, (e) => { e.preventDefault(); decEl.style.borderColor = "var(--primary)"; }));
    ["dragleave", "drop"].forEach((ev) => decEl.addEventListener(ev, (e) => { e.preventDefault(); decEl.style.borderColor = "var(--border)"; }));
    decEl.addEventListener("drop", async (e) => {
      const f = e.dataTransfer?.files?.[0];
      if (!f) return;
      if (f.size <= 2 * 1024 * 1024) {
        decEl.value = await f.text();
        handleDecryptInputChange();
        if ($("decAutoDecode")?.checked) runDecrypt(true);
      }
    });
  }
  updateEncBarUi();
}

// ===================== Web-Native SG-Drop Tab Controller =====================
let dropClient = null;
let dropPollTimer = null;
let dropState = { rev: 0, me: null, peer: null, inboxDir: "", items: [] };
let dropTransferring = false;
let dropCancelFlag = false;
let dropSeenIncoming = new Set();
let dropInitializedList = false;

function showDropAlert(cls, title, text) {
  const box = $("dropAlert");
  if (!box) return;
  if (!cls) { box.classList.add("hidden"); return; }
  box.className = "alert " + cls;
  if ($("dropAlertTitle")) $("dropAlertTitle").innerText = title || "";
  if ($("dropAlertText")) $("dropAlertText").innerText = text || "";
}

function setDropProgress(visible, name, pct, speedText) {
  const box = $("dropProgBox");
  if (!box) return;
  box.classList.toggle("hidden", !visible);
  if (!visible) return;
  if ($("dropProgName")) $("dropProgName").innerText = name || "传输中...";
  if ($("dropProgFill")) $("dropProgFill").style.width = Math.max(0, Math.min(100, pct || 0)) + "%";
  if ($("dropProgPct")) $("dropProgPct").innerText = Math.round(pct || 0) + "%";
  if ($("dropProgSpeed")) $("dropProgSpeed").innerText = speedText || "";
}

function onDropStateChange(connected, mode) {
  $("dropTabDot")?.classList.toggle("hidden", !connected);
  $("dropConnectBtn")?.classList.toggle("hidden", connected);
  $("dropDisconnectBtn")?.classList.toggle("hidden", !connected);
  if ($("dropSendTextBtn")) $("dropSendTextBtn").disabled = !connected;
  if ($("dropRefreshBtn")) $("dropRefreshBtn").disabled = !connected;
  if ($("dropClearBtn")) $("dropClearBtn").disabled = !connected;
  if ($("dropConnBadge")) {
    $("dropConnBadge").innerText = connected ? ("已连接 · " + String(mode || "").toUpperCase()) : "未连接";
    $("dropConnBadge").className = "badge " + (connected ? "ok" : "");
  }
  if (!connected) {
    if (dropPollTimer) { clearInterval(dropPollTimer); dropPollTimer = null; }
    if ($("dropPeerBadge")) { $("dropPeerBadge").innerText = "对端离线"; $("dropPeerBadge").className = "badge"; }
    if ($("dropInboxHint")) $("dropInboxHint").innerText = "目标机收件箱：未连接";
    setDropProgress(false);
  }
  refreshUiState();
}

function updateDropUiGuards(connected) {
  const mode = IS_LOCAL ? "wifi" : currentMode;
  if ($("dropUsbBaud")) $("dropUsbBaud").classList.toggle("hidden", mode !== "usb");
  if ($("dropConnectBtn") && !(dropClient && dropClient.connected)) {
    const labelMap = { ble: "经 BLE 5.0 连接互传（并发）", usb: "经 USB 串口连接互传（免脚本）", wifi: "经 Wi-Fi WS 连接互传（并发）" };
    $("dropConnectBtn").innerText = labelMap[mode] || "连接互传通道";
    $("dropConnectBtn").disabled = !connected;
  }
  if ($("dropDisconnectBtn") && dropClient && dropClient.connected) {
    $("dropDisconnectBtn").innerText = dropClient.linkMode === "usb" ? "断开并恢复 USB 控板" : "断开互传";
  }
}

async function dropConnect() {
  if (!isCurrentConnected()) {
    showDropAlert("warn", "请先连接开发板", "请先在顶部连接 USB 串口、BLE 5.0 或 Wi-Fi 开发板。");
    return;
  }
  const mode = (IS_LOCAL || currentMode === "wifi") ? "ws" : currentMode;
  const baud = Number($("dropUsbBaud")?.value || 921600);
  if ($("dropConnectBtn")) $("dropConnectBtn").disabled = true;
  showDropAlert("warn", "正在建立 SG-Drop 通道 (" + mode.toUpperCase() + ")", "正在通知开发板进入透传并与目标机握手...");
  try {
    await dropClient.connect(mode, baud);
    const info = await dropClient.fetchInfo();
    dropState.rev = info.rev || 0;
    dropState.me = info.me || null;
    dropState.peer = info.peer || null;
    dropState.inboxDir = info.inboxDir || "";
    dropState.items = Array.isArray(info.items) ? info.items : [];
    dropInitializedList = false;
    dropSeenIncoming.clear();
    renderDropItems();
    dropInitializedList = true;

    const note = mode === "usb"
      ? "USB 串口已切换 921600 bps 透传（互传完毕点「断开并恢复 USB 控板」即可秒回控制模式）。"
      : (mode === "ble" ? "BLE 5.0 独立特征值并发运行中，可同时切回工作台使用 HID 键鼠/宏。" : "Wi-Fi WebSocket /bridge 并发运行中，可同时切回工作台使用 HID 键鼠/宏。");
    showDropAlert("ok", "SG-Drop 已就绪 (" + mode.toUpperCase() + ")", note);
    dropStartPoll();
  } catch (e) {
    showDropAlert("err", "连接 SG-Drop 失败", e.message);
    onDropStateChange(false, mode);
  }
}

async function dropDisconnect() {
  if (!dropClient) return;
  showDropAlert("warn", "正在断开 SG-Drop...", "正在释放透传通道...");
  await dropClient.disconnect(true);
  showDropAlert("ok", "已断开 SG-Drop", "透传通道已安全关闭。");
}

function dropStartPoll() {
  if (dropPollTimer) clearInterval(dropPollTimer);
  let busy = false;
  dropPollTimer = setInterval(async () => {
    if (busy || dropTransferring || !dropClient || !dropClient.connected) return;
    busy = true;
    try {
      const p = await dropClient.poll(dropState.rev);
      if (dropState.peer) dropState.peer.online = !!p.peerOnline;
      if ($("dropPeerBadge")) {
        const pn = dropState.peer?.name || "目标机";
        $("dropPeerBadge").innerText = p.peerOnline ? (pn + " · 在线") : (pn + " · 待机");
        $("dropPeerBadge").className = "badge " + (p.peerOnline ? "ok" : "");
      }
      if (p.changed) {
        dropState.rev = p.rev || dropState.rev;
        dropState.items = Array.isArray(p.items) ? p.items : [];
        renderDropItems();
      }
    } catch (_) {
    } finally {
      busy = false;
    }
  }, 2200);
}

async function dropManualRefresh() {
  if (!dropClient || !dropClient.connected) return;
  try {
    const info = await dropClient.fetchInfo();
    dropState.rev = info.rev || 0;
    dropState.me = info.me || null;
    dropState.peer = info.peer || null;
    dropState.inboxDir = info.inboxDir || "";
    dropState.items = Array.isArray(info.items) ? info.items : [];
    renderDropItems();
  } catch (e) {
    showDropAlert("err", "刷新失败", e.message);
  }
}

function renderDropItems() {
  const peerName = dropState.peer?.name || "目标机";
  if ($("dropTargetName")) $("dropTargetName").innerText = "目标：" + peerName;
  if ($("dropPeerBadge")) {
    const on = !!dropState.peer?.online;
    $("dropPeerBadge").innerText = on ? (peerName + " · 在线") : (peerName + " · 待机");
    $("dropPeerBadge").className = "badge " + (on ? "ok" : "");
  }
  if ($("dropInboxHint")) $("dropInboxHint").innerText = "目标机收件箱：" + (dropState.inboxDir || "--");
  const items = dropState.items || [];
  if ($("dropCountBadge")) $("dropCountBadge").innerText = String(items.length);

  const list = $("dropItemList");
  if (!list) return;
  if (!items.length) {
    list.innerHTML = '<div class="muted" style="text-align:center;padding:36px 12px">暂无传输记录。拖入文件或发送文字，目标机网页将同步收到。</div>';
    return;
  }

  const myRole = dropState.me?.role || "remote";
  const autoSave = !!$("dropAutoSaveChk")?.checked;
  const toAutoDownload = [];

  list.innerHTML = items.map((it) => {
    const incoming = it.fromRole !== myRole;
    if (incoming && it.kind === "file") {
      if (!dropSeenIncoming.has(it.id)) {
        dropSeenIncoming.add(it.id);
        if (dropInitializedList && autoSave) toAutoDownload.push(it);
      }
    }
    const dirLabel = incoming ? ("来自 " + (it.fromName || peerName)) : ("发往 " + (it.toName || peerName));
    const ts = it.createdAt ? new Date(it.createdAt * 1000).toLocaleTimeString() : "";
    if (it.kind === "text") {
      return `
        <div class="drop-item ${incoming ? "in" : "out"}">
          <div class="row-between">
            <span class="badge ${incoming ? "ok" : ""}">${escapeHtml(dirLabel)} · 文字</span>
            <span class="muted">${escapeHtml(ts)}</span>
          </div>
          <div class="drop-item-text">${escapeHtml(it.text || "")}</div>
          <div class="actions" style="margin-top:6px">
            <button class="btn btn-secondary btn-xs" data-drop-id="${escapeHtml(it.id)}" onclick="dropCopyText(this.dataset.dropId)">复制文字</button>
            <button class="btn btn-ghost btn-xs" data-drop-id="${escapeHtml(it.id)}" onclick="dropDeleteItem(this.dataset.dropId)">删除</button>
          </div>
        </div>`;
    }
    return `
      <div class="drop-item ${incoming ? "in" : "out"}">
        <div class="row-between">
          <span class="badge ${incoming ? "ok" : ""}">${escapeHtml(dirLabel)} · 文件</span>
          <span class="muted">${escapeHtml(ts)}</span>
        </div>
        <div style="font-weight:700;margin-top:5px;word-break:break-all">📄 ${escapeHtml(it.filename || "file.bin")}</div>
        <div class="muted" style="margin-top:2px">${formatBytes(Number(it.size || 0))}${it.sha256 ? (" · SHA256 " + escapeHtml(String(it.sha256).slice(0, 12))) : ""}</div>
        <div class="actions" style="margin-top:8px">
          <button class="btn btn-primary btn-xs" data-drop-id="${escapeHtml(it.id)}" onclick="dropDownloadItem(this.dataset.dropId)">保存到本机</button>
          <button class="btn btn-ghost btn-xs" data-drop-id="${escapeHtml(it.id)}" onclick="dropDeleteItem(this.dataset.dropId)">删除</button>
        </div>
      </div>`;
  }).join("");

  if (toAutoDownload.length && !dropTransferring) {
    (async () => {
      for (const item of toAutoDownload) {
        if (!dropClient || !dropClient.connected) break;
        await dropDownloadItem(item.id);
      }
    })();
  }
}

function dropCancelTransfer() {
  dropCancelFlag = true;
}

async function dropUploadFiles(fileList) {
  if (!dropClient || !dropClient.connected) {
    showDropAlert("warn", "请先连接 SG-Drop", "点击上方「连接互传通道」后再拖入或选择文件。");
    return;
  }
  const files = Array.from(fileList || []).filter((f) => f && f.size >= 0);
  if (!files.length) return;
  if (dropTransferring) { showDropAlert("warn", "正在传输中", "请等待当前任务完成或先点击取消。"); return; }

  dropTransferring = true;
  dropCancelFlag = false;
  try {
    for (let i = 0; i < files.length; i++) {
      const f = files[i];
      if (dropCancelFlag) break;
      const prefix = files.length > 1 ? ("[" + (i + 1) + "/" + files.length + "] ") : "";
      setDropProgress(true, "发送 " + prefix + f.name, 0, "准备中...");
      await dropClient.uploadFile(f, {
        onProgress: (pct, speed) => setDropProgress(true, "发送 " + prefix + f.name, pct, speed),
        isCancelled: () => dropCancelFlag
      });
      log("SG-Drop 已发送文件：" + f.name + " (" + formatBytes(f.size) + ")");
    }
    setDropProgress(false);
    await dropManualRefresh();
    showDropAlert("ok", "文件发送完成", "目标机已接收并完成 SHA-256 校验落盘。");
  } catch (e) {
    setDropProgress(false);
    showDropAlert(e.message.includes("取消") ? "warn" : "err", "文件发送中止", e.message);
  } finally {
    dropTransferring = false;
    dropCancelFlag = false;
  }
}

async function dropDownloadItem(id) {
  if (!dropClient || !dropClient.connected) return;
  const it = (dropState.items || []).find((x) => x.id === id);
  if (!it) return;
  if (dropTransferring) { showDropAlert("warn", "正在传输中", "请等待当前传输完成后再下载。"); return; }

  dropTransferring = true;
  dropCancelFlag = false;
  setDropProgress(true, "下载 " + (it.filename || "file.bin"), 0, "连接目标机...");
  try {
    const bytes = await dropClient.downloadItem(it, {
      onProgress: (pct, speed) => setDropProgress(true, "下载 " + (it.filename || "file.bin"), pct, speed),
      isCancelled: () => dropCancelFlag
    });
    const blob = new Blob([bytes], { type: "application/octet-stream" });
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = it.filename || "sg_drop_file.bin";
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    setTimeout(() => URL.revokeObjectURL(url), 1500);
    setDropProgress(false);
    log("SG-Drop 已下载文件：" + (it.filename || "file.bin") + " (" + formatBytes(bytes.length) + ")");
  } catch (e) {
    setDropProgress(false);
    showDropAlert(e.message.includes("取消") ? "warn" : "err", "下载失败", e.message);
  } finally {
    dropTransferring = false;
    dropCancelFlag = false;
  }
}

async function dropSendText() {
  if (!dropClient || !dropClient.connected) return;
  const el = $("dropTextInput");
  const txt = (el?.value || "").trim();
  if (!txt) return;
  try {
    await dropClient.sendText(txt);
    if (el) el.value = "";
    await dropManualRefresh();
    log("SG-Drop 已发送文字 (" + txt.length + " 字符)");
  } catch (e) {
    showDropAlert("err", "发送文字失败", e.message);
  }
}

async function dropCopyText(id) {
  const it = (dropState.items || []).find((x) => x.id === id);
  if (!it || !it.text) return;
  try {
    await navigator.clipboard.writeText(it.text);
    showDropAlert("ok", "已复制", "已复制到剪贴板。");
  } catch (e) {
    showDropAlert("err", "复制失败", e.message);
  }
}

async function dropDeleteItem(id) {
  if (!dropClient || !dropClient.connected) return;
  try {
    await dropClient.deleteItem(id);
    await dropManualRefresh();
  } catch (e) {
    showDropAlert("err", "删除失败", e.message);
  }
}

async function dropClearAll() {
  if (!dropClient || !dropClient.connected) return;
  if (!confirm("确认清空双方互传记录？")) return;
  try {
    await dropClient.clearItems();
    await dropManualRefresh();
  } catch (e) {
    showDropAlert("err", "清空失败", e.message);
  }
}

function initDropUi() {
  dropClient = new SgDropClient({
    usbTx,
    bleTx,
    wifiTx,
    onLog: log,
    onStateChange: onDropStateChange
  });
  if ($("dropAutoSaveChk")) {
    $("dropAutoSaveChk").checked = safeStorageGet(DROP_AUTOSAVE_KEY) === "1";
    $("dropAutoSaveChk").addEventListener("change", () => {
      safeStorageSet(DROP_AUTOSAVE_KEY, $("dropAutoSaveChk").checked ? "1" : "0");
    });
  }
  const dz = $("dropZone");
  if (dz) {
    ["dragenter", "dragover"].forEach((ev) => dz.addEventListener(ev, (e) => { e.preventDefault(); dz.classList.add("drag-over"); }));
    ["dragleave", "drop"].forEach((ev) => dz.addEventListener(ev, (e) => { e.preventDefault(); dz.classList.remove("drag-over"); }));
    dz.addEventListener("drop", (e) => {
      if (e.dataTransfer?.files?.length) dropUploadFiles(e.dataTransfer.files);
    });
  }
  $("dropTextInput")?.addEventListener("keydown", (e) => {
    if ((e.ctrlKey || e.metaKey) && e.key === "Enter") {
      e.preventDefault();
      dropSendText();
    }
  });
  window.addEventListener("paste", (e) => {
    if (!$("page-drop")?.classList.contains("active")) return;
    if (!dropClient || !dropClient.connected) return;
    const files = [];
    for (const item of (e.clipboardData?.items || [])) {
      if (item.kind === "file") {
        const f = item.getAsFile();
        if (f) {
          const name = f.name && f.name !== "image.png" ? f.name : ("screenshot_" + Date.now() + ".png");
          files.push(new File([f], name, { type: f.type || "application/octet-stream" }));
        }
      }
    }
    if (files.length) {
      e.preventDefault();
      dropUploadFiles(files);
    }
  });
}
