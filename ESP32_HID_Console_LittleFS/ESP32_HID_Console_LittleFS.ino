#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>
#define ARDUINOJSON_STRING_LENGTH_SIZE 4
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <vector>
#include <algorithm>
#include <NimBLEDevice.h>
#include "USB.h"
#include "USBCDC.h"
#include "USBHIDKeyboard.h"
#include "USBHIDMouse.h"

#if !ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
  #error "请保持 Arduino 编译选项 CDCOnBoot=default (USB CDC On Boot: Disabled)，确保 Serial 指向 CH343 (UART0)，USBSerial 指向原生 USB OTG。"
#endif

// ===================== User Config =====================
// 复制 secrets.example.h 为 secrets.h 并修改本地密码，切勿将 secrets.h 提交到 Git 仓库
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

const char* FIRMWARE_VERSION = "2026-12-12-v11-cdc-bridge";
const char* REPO_URL = "https://github.com/xsgteamx/SG-DUCK";
const char* ONLINE_CONSOLE_URL = "https://xsgteamx.github.io/SG-DUCK/";

// Nordic UART Service (NUS) UUIDs — 兼容 Web Bluetooth 与通用 BLE 串口工具
static const char* BLE_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
static const char* BLE_CHAR_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
static const char* BLE_CHAR_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";

// ===================== PSRAM Allocator =====================
class PsramAllocator : public ArduinoJson::Allocator {
 public:
  void* allocate(size_t size) override {
    void* p = psramFound() ? ps_malloc(size) : malloc(size);
    return p ? p : malloc(size);
  }
  void deallocate(void* ptr) override {
    free(ptr);
  }
  void* reallocate(void* ptr, size_t new_size) override {
    void* p = psramFound() ? ps_realloc(ptr, new_size) : realloc(ptr, new_size);
    return p ? p : realloc(ptr, new_size);
  }
};
static PsramAllocator psramAllocator;

char* allocBigBuffer(size_t bytes) {
  char* p = nullptr;
  if (psramFound()) {
    p = (char*)ps_malloc(bytes);
  }
  if (!p) {
    p = (char*)malloc(bytes);
  }
  return p;
}

// ===================== Objects =====================
WebServer server(80);
USBCDC USBSerial(0);
USBHIDKeyboard Keyboard;
USBHIDMouse Mouse;
Preferences prefs;

// ===================== Dual-Serial Bridge (CH343 UART0 <-> USB OTG CDC) =====================
const uint32_t CONSOLE_UART_BAUD = 115200;
const uint32_t DEFAULT_BRIDGE_BAUD = 921600;
const uint32_t MIN_BRIDGE_BAUD = 115200;
const uint32_t MAX_BRIDGE_BAUD = 2000000;
const char* BRIDGE_EXIT_MAGIC = "SG_EXIT_BRIDGE_NOW!\n";
const size_t BRIDGE_EXIT_MAGIC_LEN = 20;
const unsigned long BRIDGE_EXIT_QUIET_MS = 600;
const unsigned long BRIDGE_EXIT_MATCH_TIMEOUT_MS = 250;

bool bridgeActive = false;
bool bridgeAutoStart = false;
uint32_t bridgeBaud = DEFAULT_BRIDGE_BAUD;
bool bridgePendingStart = false;
unsigned long bridgePendingStartAtMs = 0;
uint64_t bridgeUartToUsbBytes = 0;
uint64_t bridgeUsbToUartBytes = 0;
unsigned long bridgeStartedAtMs = 0;
unsigned long bridgeLastActivityMs = 0;
unsigned long bridgeLastUartRxMs = 0;
uint8_t bridgeExitBuf[24];
size_t bridgeExitMatchLen = 0;
unsigned long bridgeExitMatchStartMs = 0;
static uint8_t bridgeIoBuf[1024];

#define CONSOLE_LOG_PRINT(...)   do { if (!bridgeActive && !bridgePendingStart) Serial.print(__VA_ARGS__); } while (0)
#define CONSOLE_LOG_PRINTLN(...) do { if (!bridgeActive && !bridgePendingStart) Serial.println(__VA_ARGS__); } while (0)
#define CONSOLE_LOG_PRINTF(...)  do { if (!bridgeActive && !bridgePendingStart) Serial.printf(__VA_ARGS__); } while (0)

// ===================== Session Auth =====================
String sessionToken = "";
bool littleFsMounted = false;

// ===================== Wi-Fi State =====================
String savedWifiSsid = "";
String savedWifiPass = "";
bool setupPortalActive = false;
bool wifiConnecting = false;
bool wifiFallbackPortalOnFail = false;
bool wifiNotifySerialResult = false;
bool wifiNotifyBleResult = false;
String wifiPendingSsid = "";
unsigned long wifiConnectStartedAt = 0;
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 15000;

// ===================== BLE 5.0 State =====================
const bool DEFAULT_BLE_ENABLED = true;
bool bleEnabled = DEFAULT_BLE_ENABLED;
bool bleInitialized = false;
volatile bool bleConnected = false;
volatile uint16_t bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
volatile uint16_t bleNegotiatedMtu = 23;

NimBLEServer* bleServer = nullptr;
NimBLECharacteristic* bleTxChar = nullptr;
NimBLECharacteristic* bleRxChar = nullptr;

// 线程安全环形缓冲区：NimBLE 回调线程写，Arduino loop() 主线程读
static const size_t BLE_RING_SIZE = 32768;
uint8_t* bleRingBuf = nullptr;
volatile size_t bleRingHead = 0;
volatile size_t bleRingTail = 0;
portMUX_TYPE bleRxMux = portMUX_INITIALIZER_UNLOCKED;

// ===================== RGB Status LED Config =====================
const bool DEFAULT_RGB_ENABLED = true;
const int DEFAULT_RGB_PIN = 48;          // ESP32-S3-DevKitC-1 v1.0=48, v1.1=38, 0=关闭
const int DEFAULT_RGB_BRIGHTNESS = 24;   // 柔和亮度 0..255
bool rgbEnabled = DEFAULT_RGB_ENABLED;
int rgbPin = DEFAULT_RGB_PIN;
int rgbBrightness = DEFAULT_RGB_BRIGHTNESS;
unsigned long ledErrorUntilMs = 0;
unsigned long ledLastUpdateMs = 0;
uint8_t ledLastR = 255, ledLastG = 255, ledLastB = 255;

// ===================== OTA / FS Upload State =====================
bool otaInProgress = false;
bool otaHasError = false;
String otaErrorMsg = "";
size_t otaBytesWritten = 0;

File fsUploadFile;
bool fsUploadOk = false;
String fsUploadPath = "";
String fsUploadErr = "";
size_t fsUploadSize = 0;

// ===================== HID Typing Config =====================
const int DEFAULT_CHAR_DELAY_MS = 2;
const int DEFAULT_RISK_CHAR_DELAY_MS = 2;
const int DEFAULT_LINE_DELAY_MS = 20;
const int DEFAULT_LINE_START_DELAY_MS = 0;
const int DEFAULT_CHUNK_SIZE = 76;
const int DEFAULT_CHUNK_DELAY_MS = 10;
const int DEFAULT_BEFORE_TYPE_DELAY_MS = 2000;

int charDelayMs = DEFAULT_CHAR_DELAY_MS;
int riskCharDelayMs = DEFAULT_RISK_CHAR_DELAY_MS;
int lineDelayMs = DEFAULT_LINE_DELAY_MS;
int lineStartDelayMs = DEFAULT_LINE_START_DELAY_MS;
int chunkSize = DEFAULT_CHUNK_SIZE;
int chunkDelayMs = DEFAULT_CHUNK_DELAY_MS;
int beforeTypeDelayMs = DEFAULT_BEFORE_TYPE_DELAY_MS;

// ===================== Non-blocking Typing Engine =====================
enum TypingState {
  TYPING_IDLE,
  TYPING_COUNTDOWN,
  TYPING_PRE_DELAY,
  TYPING_RUNNING,
  TYPING_POST_DELAY
};

TypingState typingState = TYPING_IDLE;
char* typingBufPtr = nullptr;
size_t typingIndex = 0;
size_t typingTotal = 0;
unsigned long typingNextActionAt = 0;
bool typingAtLineStart = true;
int typingCharsInChunk = 0;
bool typingNotifySerial = false;
bool typingNotifyBle = false;

// ===================== Non-blocking Macro (DuckyScript) Engine =====================
enum MacroState {
  MACRO_IDLE,
  MACRO_COUNTDOWN,
  MACRO_RUNNING,
  MACRO_TYPING_LINE
};

MacroState macroState = MACRO_IDLE;
char* macroBufPtr = nullptr;
size_t macroLen = 0;
size_t macroPos = 0;
size_t macroLineDone = 0;
size_t macroLineTotal = 0;
unsigned long macroNextAt = 0;
bool macroNotifySerial = false;
bool macroNotifyBle = false;
String macroPendingString = "";
size_t macroPendingStringIdx = 0;
bool macroPendingAppendEnter = false;

// ===================== Keep Alive Config =====================
const bool DEFAULT_KEEP_ALIVE_ENABLED = false;
const unsigned long DEFAULT_KEEP_ALIVE_INTERVAL_MS = 180000;
const char* DEFAULT_KEEP_ALIVE_ACTION = "click_f5";

bool keepAliveEnabled = DEFAULT_KEEP_ALIVE_ENABLED;
unsigned long keepAliveIntervalMs = DEFAULT_KEEP_ALIVE_INTERVAL_MS;
unsigned long lastKeepAliveAt = 0;
String keepAliveAction = DEFAULT_KEEP_ALIVE_ACTION;
int keepAliveLoopRemaining = 0;
unsigned long keepAliveNextStepAt = 0;

// ===================== Reset / Shortcut Button Config (GPIO0) =====================
// 1) 开机必须先稳定检测到 GPIO0 == HIGH 持续 300ms 才启用按键检测（防止串口 DTR/RTS 误触发）；
// 2) 短按（80ms ~ 1200ms 松开）：透传模式下立即退出透传；普通模式下切换保活开关；
// 3) 中按（1500ms ~ 3500ms 松开）：普通模式下一键开启双串口透传；
// 4) 真实长按 5 秒恢复出厂设置并重启。
const int RESET_BUTTON_PIN = 0;
const unsigned long RESET_BUTTON_ARM_HIGH_MS = 300;
const unsigned long RESET_BUTTON_SHORT_MIN_MS = 80;
const unsigned long RESET_BUTTON_SHORT_MAX_MS = 1200;
const unsigned long RESET_BUTTON_BRIDGE_MIN_MS = 1500;
const unsigned long RESET_BUTTON_BRIDGE_MAX_MS = 3500;
const unsigned long RESET_BUTTON_LONG_PRESS_MS = 5000;
bool resetButtonArmed = false;
unsigned long resetButtonHighSince = 0;
bool resetButtonDown = false;
bool resetButtonLongHandled = false;
unsigned long resetButtonDownAt = 0;

// ===================== Deferred Reboot =====================
bool rebootScheduled = false;
unsigned long rebootAtMs = 0;

// ===================== Framed Protocol State (UART & BLE) =====================
const size_t SERIAL_MAX_MESSAGE_LEN = 1048576;
const unsigned long SERIAL_RX_TIMEOUT_MS = 30000;

enum FrameRxState {
  RX_WAIT_HEADER,
  RX_READ_BODY
};

struct FrameReceiver {
  FrameRxState state = RX_WAIT_HEADER;
  String headerLine = "";
  char* bodyBuf = nullptr;
  size_t bodyLen = 0;
  size_t expectedLen = 0;
  unsigned long lastByteAt = 0;
};

FrameReceiver serialRx;
FrameReceiver bleRx;

// ===================== Macros Storage Path =====================
static const char* MACROS_FILE_PATH = "/macros.json";
static const size_t MACROS_MAX_BYTES = 65536;

// ===================== HTML Pages =====================
const char LOGIN_HTML[] PROGMEM = R"rawliteral(
<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>SG-DUCK 登录</title><style>
body{margin:0;padding:28px 14px;background:#0f172a;color:#e2e8f0;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",Arial,sans-serif}.card{max-width:400px;margin:80px auto;background:#1e293b;border:1px solid #334155;border-radius:18px;padding:26px;box-shadow:0 20px 50px rgba(0,0,0,.35)}h1{margin:0 0 8px;font-size:22px;color:#fff}p{color:#94a3b8;line-height:1.6;font-size:14px;margin:0 0 16px}input{width:100%;border:1px solid #475569;border-radius:10px;padding:12px;font-size:16px;outline:none;box-sizing:border-box;background:#0f172a;color:#fff}input:focus{border-color:#3b82f6}button{width:100%;margin-top:14px;border:none;border-radius:10px;padding:12px;font-size:15px;font-weight:600;color:#fff;background:#2563eb;cursor:pointer}button:hover{background:#1d4ed8}.foot{margin-top:16px;text-align:center;font-size:12px;color:#64748b}.foot a{color:#38bdf8;text-decoration:none}</style></head><body><div class="card"><h1>SG-DUCK 控制台</h1><p>请输入访问密码以进入设备内置控制台。</p><form method="POST" action="/login"><input name="password" type="password" placeholder="访问密码" autofocus><button type="submit">进入控制台</button></form><div class="foot"><a href="https://github.com/xsgteamx/SG-DUCK" target="_blank" rel="noopener">GitHub: SG-DUCK</a> · <a href="https://xsgteamx.github.io/SG-DUCK/" target="_blank" rel="noopener">在线控制台</a></div></div></body></html>
)rawliteral";

const char PORTAL_HTML[] PROGMEM = R"rawliteral(
<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>SG-DUCK Wi-Fi 配置</title><style>
body{margin:0;padding:20px 14px;background:#0f172a;color:#e2e8f0;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",Arial,sans-serif}.card{max-width:680px;margin:0 auto;background:#1e293b;border:1px solid #334155;border-radius:18px;padding:22px;box-shadow:0 20px 50px rgba(0,0,0,.35)}h1{margin:0 0 8px;font-size:22px;color:#fff}p{color:#94a3b8;line-height:1.6;font-size:14px}.field{margin-top:12px}label{display:block;color:#94a3b8;font-size:13px;margin-bottom:6px}input{width:100%;border:1px solid #475569;border-radius:10px;padding:11px;font-size:15px;outline:none;box-sizing:border-box;background:#0f172a;color:#fff}button,a{display:inline-block;margin-top:14px;margin-right:8px;border:none;border-radius:10px;padding:10px 16px;font-size:14px;font-weight:600;color:#fff;background:#2563eb;text-decoration:none;cursor:pointer}.secondary{background:#334155;color:#e2e8f0}.danger{background:#dc2626;color:#fff}.hint{margin-top:14px;color:#94a3b8;font-size:13px;line-height:1.8;background:#0f172a;border:1px dashed #475569;border-radius:12px;padding:12px}</style></head><body><div class="card"><h1>SG-DUCK Wi-Fi 配网</h1><p>开发板当前处于配网热点模式。保存 Wi-Fi 后，串口 / BLE 会输出新 IP。</p><form method="POST" action="/portal_save"><div class="field"><label>SSID（仅 2.4GHz）</label><input name="ssid" placeholder="输入 Wi-Fi 名称"></div><div class="field"><label>Wi-Fi 密码</label><input name="password" type="password" placeholder="输入 Wi-Fi 密码"></div><button type="submit">保存并连接</button><a class="secondary" href="/portal_scan">扫描 Wi-Fi</a><a class="danger" href="/portal_clear">清空配置</a></form><div class="hint">配网热点名称与密码请在固件 <code>secrets.h</code> 中自定义。<br>ESP32-S3 仅支持 2.4GHz Wi-Fi，也可用蓝牙 BLE 5.0 或 USB 串口直接配网。<br><a class="secondary" href="https://github.com/xsgteamx/SG-DUCK" target="_blank" rel="noopener">GitHub 项目主页</a></div></div></body></html>
)rawliteral";

// ===================== Forward Declarations =====================
bool isValidKeepAliveAction(const String& action);
bool isTypingBusy();
bool isMacroBusy();
bool isAnyHidBusy();
const char* typingStateName();
void setRuntimeDefaults();
void loadAppSettings();
void saveAppSettings();
void clearAppSettingsOnly();
void factoryResetAllSettings();
void handleResetButton();
void startSetupPortal();
void startConnectWifiAsync(const String& ssid, const String& pass, bool fallbackPortal, bool notifySerial, bool notifyBle);
void processWifiConnection();
void processTypingTask();
void processMacroTask();
void processKeepAlive();
void processStatusLed();
void stopTypingTask(bool notifySerial, bool notifyBle, size_t* outSent, size_t* outTotal);
void stopMacroTask(bool notifySerial, bool notifyBle, size_t* outDone, size_t* outTotal);
void sendBleLine(const String& line);
void notifyChannels(const String& line, bool toSerial, bool toBle);
String handleJsonCommand(JsonDocument& doc, bool allowTyping, bool fromSerial, bool fromBle);
void initBleIfNeeded();
void applyRgbColor(uint8_t r, uint8_t g, uint8_t b);
uint32_t clampBridgeBaud(uint32_t baud);
String buildBridgeStatusJson(const char* msg = nullptr);
void enterSerialBridgeNow();
void scheduleSerialBridgeStart(unsigned long delayMs = 45);
void stopSerialBridge(const char* reason = "bridge_stopped");
void processSerialBridge();
void resetFrameReceiver(struct FrameReceiver& rx);

// ===================== Helpers =====================
int clampInt(int value, int minValue, int maxValue) {
  if (value < minValue) return minValue;
  if (value > maxValue) return maxValue;
  return value;
}

int readIntArg(const char* name, int defaultValue, int minValue, int maxValue) {
  if (!server.hasArg(name)) return defaultValue;
  return clampInt(server.arg(name).toInt(), minValue, maxValue);
}

void generateSessionToken() {
  char buf[33];
  uint32_t r1 = esp_random();
  uint32_t r2 = esp_random();
  uint32_t r3 = esp_random();
  uint32_t r4 = esp_random();
  snprintf(buf, sizeof(buf), "%08lx%08lx%08lx%08lx",
           (unsigned long)r1, (unsigned long)r2, (unsigned long)r3, (unsigned long)r4);
  sessionToken = String(buf);
}

bool isAuthenticated() {
  if (sessionToken.length() && server.hasHeader("Cookie")) {
    String cookie = server.header("Cookie");
    String expected = "ESP32_AUTH=" + sessionToken;
    int idx = cookie.indexOf(expected);
    if (idx >= 0) {
      int afterIdx = idx + expected.length();
      if (afterIdx >= (int)cookie.length() ||
          cookie[afterIdx] == ';' || cookie[afterIdx] == ' ' ||
          cookie[afterIdx] == '\r' || cookie[afterIdx] == '\n') {
        return true;
      }
    }
  }
  return false;
}

bool isHttpTokenAuthorized() {
  if (isAuthenticated()) return true;
  if (server.hasHeader("X-Auth-Token") && server.header("X-Auth-Token") == WEB_PASSWORD) return true;
  if (server.hasArg("token") && server.arg("token") == WEB_PASSWORD) return true;
  return false;
}

bool canAccessPortal() {
  if (setupPortalActive && WiFi.status() != WL_CONNECTED) return true;
  return isAuthenticated();
}

void addCorsHeaders() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "POST, GET, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type, X-Auth-Token");
  server.sendHeader("Access-Control-Allow-Private-Network", "true");
}

void sendHttpJson(const String& json, int code = 200) {
  addCorsHeaders();
  server.send(code, "application/json; charset=utf-8", json);
}

void sendHttpOptions() {
  addCorsHeaders();
  server.send(204);
}

String serializeResponse(JsonDocument& doc) {
  doc["firmware"] = FIRMWARE_VERSION;
  String out;
  serializeJson(doc, out);
  return out;
}

String makeJsonOk(const String& msg) {
  JsonDocument doc;
  doc["ok"] = true;
  doc["msg"] = msg;
  return serializeResponse(doc);
}

String makeJsonError(const String& msg) {
  JsonDocument doc;
  doc["ok"] = false;
  doc["msg"] = msg;
  return serializeResponse(doc);
}

void markLedError(unsigned long durationMs = 2000) {
  ledErrorUntilMs = millis() + durationMs;
}

void notifyChannels(const String& line, bool toSerial, bool toBle) {
  if (toSerial && !bridgeActive && !bridgePendingStart) Serial.println(line);
  if (toBle && bleConnected) sendBleLine(line);
}

bool isTypingBusy() {
  return typingState != TYPING_IDLE;
}

bool isMacroBusy() {
  return macroState != MACRO_IDLE;
}

bool isAnyHidBusy() {
  return isTypingBusy() || isMacroBusy();
}

const char* typingStateName() {
  if (isMacroBusy()) {
    return macroState == MACRO_COUNTDOWN ? "countdown" : "macro";
  }
  switch (typingState) {
    case TYPING_COUNTDOWN:  return "countdown";
    case TYPING_PRE_DELAY:
    case TYPING_RUNNING:
    case TYPING_POST_DELAY: return "typing";
    default:                return "idle";
  }
}

void scheduleReboot(unsigned long delayMs) {
  rebootScheduled = true;
  rebootAtMs = millis() + delayMs;
}

// ===================== RGB Status LED =====================
void applyRgbColor(uint8_t r, uint8_t g, uint8_t b) {
  if (!rgbEnabled || rgbPin <= 0) {
    if (rgbPin > 0 && (ledLastR != 0 || ledLastG != 0 || ledLastB != 0)) {
      rgbLedWrite((uint8_t)rgbPin, 0, 0, 0);
      ledLastR = ledLastG = ledLastB = 0;
    }
    return;
  }
  uint8_t sr = (uint8_t)((uint16_t)r * rgbBrightness / 255);
  uint8_t sg = (uint8_t)((uint16_t)g * rgbBrightness / 255);
  uint8_t sb = (uint8_t)((uint16_t)b * rgbBrightness / 255);
  if (sr == ledLastR && sg == ledLastG && sb == ledLastB) return;
  ledLastR = sr;
  ledLastG = sg;
  ledLastB = sb;
  rgbLedWrite((uint8_t)rgbPin, sr, sg, sb);
}

void processStatusLed() {
  unsigned long now = millis();
  if (now - ledLastUpdateMs < 50) return;
  ledLastUpdateMs = now;

  if (!rgbEnabled || rgbPin <= 0) {
    applyRgbColor(0, 0, 0);
    return;
  }

  // 1) OTA 进行中：青色快闪
  if (otaInProgress) {
    bool on = ((now / 150) % 2) == 0;
    applyRgbColor(0, on ? 220 : 20, on ? 255 : 40);
    return;
  }

  // 2) 错误 / 急停提示：红色
  if ((long)(ledErrorUntilMs - now) > 0) {
    applyRgbColor(255, 20, 20);
    return;
  }

  // 2.5) 双串口透传模式：翠绿呼吸 / 数据流动时亮白青闪烁
  if (bridgeActive) {
    bool activeFlow = (now - bridgeLastActivityMs) < 140;
    if (activeFlow) {
      applyRgbColor(110, 255, 220);
    } else {
      uint16_t phase = (now / 8) % 512;
      uint8_t v = phase < 256 ? (uint8_t)phase : (uint8_t)(511 - phase);
      if (v < 45) v = 45;
      applyRgbColor(0, v, (uint8_t)(v * 2 / 3));
    }
    return;
  }

  // 3) 正在打字 / 运行宏：紫色快呼吸
  if (isAnyHidBusy()) {
    uint16_t phase = (now / 4) % 512;
    uint8_t v = phase < 256 ? (uint8_t)phase : (uint8_t)(511 - phase);
    if (v < 40) v = 40;
    applyRgbColor(v, 0, v);
    return;
  }

  // 4) 保活已开启：暖黄色慢呼吸
  if (keepAliveEnabled) {
    uint16_t phase = (now / 12) % 512;
    uint8_t v = phase < 256 ? (uint8_t)phase : (uint8_t)(511 - phase);
    if (v < 35) v = 35;
    applyRgbColor(v, (uint8_t)(v * 2 / 3), 0);
    return;
  }

  // 5) BLE 已连接：亮蓝青常亮
  if (bleConnected) {
    applyRgbColor(0, 180, 255);
    return;
  }

  // 6) Wi-Fi 已连接：柔和绿色常亮
  if (WiFi.status() == WL_CONNECTED) {
    applyRgbColor(0, 200, 60);
    return;
  }

  // 7) 待机 / 配网热点：蓝色慢呼吸
  uint16_t phase = (now / 15) % 512;
  uint8_t v = phase < 256 ? (uint8_t)phase : (uint8_t)(511 - phase);
  if (v < 25) v = 25;
  applyRgbColor(0, (uint8_t)(v / 4), v);
}

// ===================== BLE 5.0 (NimBLE) =====================
void blePushRxBytes(const uint8_t* data, size_t len) {
  if (!bleRingBuf || !data || len == 0) return;
  portENTER_CRITICAL(&bleRxMux);
  for (size_t i = 0; i < len; i++) {
    size_t nextHead = (bleRingHead + 1) % BLE_RING_SIZE;
    if (nextHead == bleRingTail) {
      // 环形缓冲满则丢弃最旧字节防死锁
      bleRingTail = (bleRingTail + 1) % BLE_RING_SIZE;
    }
    bleRingBuf[bleRingHead] = data[i];
    bleRingHead = nextHead;
  }
  portEXIT_CRITICAL(&bleRxMux);
}

int blePopRxByte() {
  if (!bleRingBuf) return -1;
  int out = -1;
  portENTER_CRITICAL(&bleRxMux);
  if (bleRingTail != bleRingHead) {
    out = bleRingBuf[bleRingTail];
    bleRingTail = (bleRingTail + 1) % BLE_RING_SIZE;
  }
  portEXIT_CRITICAL(&bleRxMux);
  return out;
}

class SGServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo) override {
    bleConnected = true;
    bleConnHandle = connInfo.getConnHandle();
    bleNegotiatedMtu = pServer->getPeerMTU(bleConnHandle);
    // 请求低连接间隔并设置 6s 监督超时，避免 Wi-Fi 信道扫描期间断连
    pServer->updateConnParams(bleConnHandle, 6, 12, 0, 600);
    CONSOLE_LOG_PRINTF("BLE connected, handle=%u, mtu=%u\n", bleConnHandle, bleNegotiatedMtu);
  }

  void onDisconnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo, int reason) override {
    (void)connInfo;
    bleConnected = false;
    bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
    bleNegotiatedMtu = 23;
    CONSOLE_LOG_PRINTF("BLE disconnected, reason=%d\n", reason);
    if (bleEnabled) {
      NimBLEDevice::startAdvertising();
    }
  }

  void onMTUChange(uint16_t MTU, NimBLEConnInfo& connInfo) override {
    (void)connInfo;
    bleNegotiatedMtu = MTU;
    CONSOLE_LOG_PRINTF("BLE MTU updated: %u\n", MTU);
  }
};

class SGRxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    (void)connInfo;
    std::string val = pCharacteristic->getValue();
    if (!val.empty()) {
      blePushRxBytes(reinterpret_cast<const uint8_t*>(val.data()), val.size());
    }
  }
};

static SGServerCallbacks sgBleServerCallbacks;
static SGRxCallbacks sgBleRxCallbacks;

void initBleIfNeeded() {
  if (!bleEnabled || bleInitialized) return;
  if (!bleRingBuf) {
    bleRingBuf = (uint8_t*)allocBigBuffer(BLE_RING_SIZE);
    if (!bleRingBuf) {
      Serial.println("BLE ring buffer alloc failed.");
      return;
    }
  }
  NimBLEDevice::init(DEVICE_NAME);
  NimBLEDevice::setMTU(517);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);

  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(&sgBleServerCallbacks);

  NimBLEService* svc = bleServer->createService(BLE_SERVICE_UUID);
  bleTxChar = svc->createCharacteristic(BLE_CHAR_TX_UUID, NIMBLE_PROPERTY::NOTIFY);
  bleRxChar = svc->createCharacteristic(BLE_CHAR_RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  bleRxChar->setCallbacks(&sgBleRxCallbacks);
  svc->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(BLE_SERVICE_UUID);
  adv->setName(DEVICE_NAME);
  adv->enableScanResponse(true);
  adv->start();

  bleInitialized = true;
  Serial.println("BLE 5.0 (NimBLE NUS) advertising started.");
}

void setBleAdvertisingState(bool enable) {
  if (enable) {
    if (!bleInitialized) {
      initBleIfNeeded();
    } else if (!bleConnected) {
      NimBLEDevice::startAdvertising();
    }
  } else {
    if (bleInitialized) {
      NimBLEDevice::stopAdvertising();
      if (bleConnected && bleServer && bleConnHandle != BLE_HS_CONN_HANDLE_NONE) {
        bleServer->disconnect(bleConnHandle);
      }
    }
  }
}

void sendBleLine(const String& line) {
  if (!bleInitialized || !bleConnected || !bleTxChar) return;
  String framed = line + "\n";
  size_t total = framed.length();
  uint16_t mtu = bleNegotiatedMtu;
  size_t maxChunk = (mtu > 23) ? (size_t)(mtu - 3) : 20;
  if (maxChunk > 240) maxChunk = 240;

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(framed.c_str());
  size_t offset = 0;
  while (offset < total && bleConnected) {
    size_t n = total - offset;
    if (n > maxChunk) n = maxChunk;
    bleTxChar->notify(ptr + offset, n);
    offset += n;
    if (offset < total) {
      delay(10);
    }
  }
}

// ===================== Wi-Fi =====================
void loadWifiConfig() {
  prefs.begin("wifi", true);
  savedWifiSsid = prefs.getString("ssid", "");
  savedWifiPass = prefs.getString("pass", "");
  prefs.end();
  Serial.print("Saved Wi-Fi SSID: ");
  Serial.println(savedWifiSsid.length() ? savedWifiSsid : "(empty)");
}

void saveWifiConfig(const String& ssid, const String& pass) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  savedWifiSsid = ssid;
  savedWifiPass = pass;
}

void clearWifiConfig() {
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.end();
  savedWifiSsid = "";
  savedWifiPass = "";
}

// ===================== App Settings Persistence =====================
void setRuntimeDefaults() {
  charDelayMs = DEFAULT_CHAR_DELAY_MS;
  riskCharDelayMs = DEFAULT_RISK_CHAR_DELAY_MS;
  lineDelayMs = DEFAULT_LINE_DELAY_MS;
  lineStartDelayMs = DEFAULT_LINE_START_DELAY_MS;
  chunkSize = DEFAULT_CHUNK_SIZE;
  chunkDelayMs = DEFAULT_CHUNK_DELAY_MS;
  beforeTypeDelayMs = DEFAULT_BEFORE_TYPE_DELAY_MS;
  keepAliveEnabled = DEFAULT_KEEP_ALIVE_ENABLED;
  keepAliveIntervalMs = DEFAULT_KEEP_ALIVE_INTERVAL_MS;
  keepAliveAction = DEFAULT_KEEP_ALIVE_ACTION;
  bleEnabled = DEFAULT_BLE_ENABLED;
  rgbEnabled = DEFAULT_RGB_ENABLED;
  rgbPin = DEFAULT_RGB_PIN;
  rgbBrightness = DEFAULT_RGB_BRIGHTNESS;
  bridgeBaud = DEFAULT_BRIDGE_BAUD;
  bridgeAutoStart = false;
}

void loadAppSettings() {
  prefs.begin("app", true);
  charDelayMs = clampInt(prefs.getInt("charDelay", DEFAULT_CHAR_DELAY_MS), 0, 800);
  riskCharDelayMs = clampInt(prefs.getInt("riskDelay", DEFAULT_RISK_CHAR_DELAY_MS), 0, 1000);
  lineDelayMs = clampInt(prefs.getInt("lineDelay", DEFAULT_LINE_DELAY_MS), 0, 2000);
  lineStartDelayMs = clampInt(prefs.getInt("lineStart", DEFAULT_LINE_START_DELAY_MS), 0, 1000);
  chunkSize = clampInt(prefs.getInt("chunkSize", DEFAULT_CHUNK_SIZE), 1, 240);
  chunkDelayMs = clampInt(prefs.getInt("chunkDelay", DEFAULT_CHUNK_DELAY_MS), 0, 1000);
  beforeTypeDelayMs = clampInt(prefs.getInt("startDelay", DEFAULT_BEFORE_TYPE_DELAY_MS), 1000, 30000);
  keepAliveEnabled = prefs.getBool("kaEnabled", DEFAULT_KEEP_ALIVE_ENABLED);
  unsigned long intervalSeconds = prefs.getULong("kaInterval", DEFAULT_KEEP_ALIVE_INTERVAL_MS / 1000UL);
  intervalSeconds = (unsigned long)clampInt((int)intervalSeconds, 10, 86400);
  keepAliveIntervalMs = intervalSeconds * 1000UL;
  keepAliveAction = prefs.getString("kaAction", DEFAULT_KEEP_ALIVE_ACTION);
  bleEnabled = prefs.getBool("bleEnabled", DEFAULT_BLE_ENABLED);
  rgbEnabled = prefs.getBool("rgbEnabled", DEFAULT_RGB_ENABLED);
  rgbPin = clampInt(prefs.getInt("rgbPin", DEFAULT_RGB_PIN), 0, 48);
  rgbBrightness = clampInt(prefs.getInt("rgbBright", DEFAULT_RGB_BRIGHTNESS), 0, 255);
  bridgeBaud = clampBridgeBaud(prefs.getULong("brBaud", DEFAULT_BRIDGE_BAUD));
  bridgeAutoStart = prefs.getBool("brAuto", false);
  prefs.end();
  if (!isValidKeepAliveAction(keepAliveAction)) keepAliveAction = DEFAULT_KEEP_ALIVE_ACTION;
}

void saveAppSettings() {
  if (!isValidKeepAliveAction(keepAliveAction)) keepAliveAction = DEFAULT_KEEP_ALIVE_ACTION;
  prefs.begin("app", false);
  prefs.putInt("charDelay", charDelayMs);
  prefs.putInt("riskDelay", riskCharDelayMs);
  prefs.putInt("lineDelay", lineDelayMs);
  prefs.putInt("lineStart", lineStartDelayMs);
  prefs.putInt("chunkSize", chunkSize);
  prefs.putInt("chunkDelay", chunkDelayMs);
  prefs.putInt("startDelay", beforeTypeDelayMs);
  prefs.putBool("kaEnabled", keepAliveEnabled);
  prefs.putULong("kaInterval", keepAliveIntervalMs / 1000UL);
  prefs.putString("kaAction", keepAliveAction);
  prefs.putBool("bleEnabled", bleEnabled);
  prefs.putBool("rgbEnabled", rgbEnabled);
  prefs.putInt("rgbPin", rgbPin);
  prefs.putInt("rgbBright", rgbBrightness);
  prefs.putULong("brBaud", bridgeBaud);
  prefs.putBool("brAuto", bridgeAutoStart);
  prefs.end();
}

void clearAppSettingsOnly() {
  prefs.begin("app", false);
  prefs.clear();
  prefs.end();
  setRuntimeDefaults();
}

void factoryResetAllSettings() {
  clearAppSettingsOnly();
  clearWifiConfig();
}

// ===================== GPIO0 Button (Short=Toggle KeepAlive, Long=5s Factory Reset) =====================
void handleResetButton() {
  bool down = digitalRead(RESET_BUTTON_PIN) == LOW;
  unsigned long now = millis();

  if (!resetButtonArmed) {
    if (!down) {
      if (resetButtonHighSince == 0) resetButtonHighSince = now;
      if (now - resetButtonHighSince >= RESET_BUTTON_ARM_HIGH_MS) {
        resetButtonArmed = true;
      }
    } else {
      resetButtonHighSince = 0;
    }
    return;
  }

  if (down && !resetButtonDown) {
    resetButtonDown = true;
    resetButtonLongHandled = false;
    resetButtonDownAt = now;
    return;
  }

  if (down && resetButtonDown && !resetButtonLongHandled) {
    unsigned long heldSoFar = now - resetButtonDownAt;
    if (heldSoFar >= RESET_BUTTON_LONG_PRESS_MS) {
      resetButtonLongHandled = true;
      if (bridgeActive || bridgePendingStart) stopSerialBridge("factory_reset");
      applyRgbColor(255, 0, 0);
      factoryResetAllSettings();
      CONSOLE_LOG_PRINTLN("Button long press: factory reset all settings.");
      delay(250);
      ESP.restart();
      return;
    }
    if (!bridgeActive && heldSoFar >= RESET_BUTTON_BRIDGE_MIN_MS && heldSoFar <= RESET_BUTTON_BRIDGE_MAX_MS) {
      // 中按达到 1.5s 亮白青提示松手即进入双串口透传
      applyRgbColor(120, 255, 220);
    }
  }

  if (!down && resetButtonDown) {
    unsigned long heldMs = now - resetButtonDownAt;
    resetButtonDown = false;
    bool wasLong = resetButtonLongHandled;
    resetButtonLongHandled = false;

    if (!wasLong && heldMs >= RESET_BUTTON_SHORT_MIN_MS && heldMs <= RESET_BUTTON_SHORT_MAX_MS) {
      if (bridgeActive || bridgePendingStart) {
        stopSerialBridge("button_bridge_off");
        return;
      }
      keepAliveEnabled = !keepAliveEnabled;
      if (!keepAliveEnabled) keepAliveLoopRemaining = 0;
      lastKeepAliveAt = millis();
      saveAppSettings();
      JsonDocument res;
      res["ok"] = true;
      res["type"] = "settings";
      res["msg"] = keepAliveEnabled ? "button_keepalive_on" : "button_keepalive_off";
      res["keepAliveEnabled"] = keepAliveEnabled;
      res["keepAliveInterval"] = keepAliveIntervalMs / 1000UL;
      res["keepAliveAction"] = keepAliveAction;
      notifyChannels(serializeResponse(res), true, true);
    } else if (!wasLong && !bridgeActive && heldMs >= RESET_BUTTON_BRIDGE_MIN_MS && heldMs <= RESET_BUTTON_BRIDGE_MAX_MS) {
      enterSerialBridgeNow();
    }
  }
}

// ===================== Dual-Serial Bridge Engine =====================
uint32_t clampBridgeBaud(uint32_t baud) {
  if (baud < MIN_BRIDGE_BAUD) return MIN_BRIDGE_BAUD;
  if (baud > MAX_BRIDGE_BAUD) return MAX_BRIDGE_BAUD;
  return baud;
}

String buildBridgeStatusJson(const char* msg) {
  JsonDocument res;
  res["ok"] = true;
  res["type"] = "bridge_status";
  if (msg && msg[0]) res["msg"] = msg;
  res["bridgeActive"] = bridgeActive;
  res["bridgePendingStart"] = bridgePendingStart;
  res["bridgeBaud"] = bridgeBaud;
  res["bridgeAutoStart"] = bridgeAutoStart;
  res["usbCdcConnected"] = (bool)USBSerial;
  res["bridgeUartToUsbBytes"] = bridgeUartToUsbBytes;
  res["bridgeUsbToUartBytes"] = bridgeUsbToUartBytes;
  res["bridgeUptimeSec"] = bridgeActive ? ((millis() - bridgeStartedAtMs) / 1000UL) : 0;
  return serializeResponse(res);
}

void enterSerialBridgeNow() {
  if (isTypingBusy()) stopTypingTask(false, true, nullptr, nullptr);
  if (isMacroBusy()) stopMacroTask(false, true, nullptr, nullptr);
  Keyboard.releaseAll();
  Mouse.release(MOUSE_ALL);
  resetFrameReceiver(serialRx);

  Serial.flush();
  delay(5);
  if (bridgeBaud != CONSOLE_UART_BAUD) {
    Serial.updateBaudRate(bridgeBaud);
  }
  while (Serial.available() > 0) Serial.read();
  while (USBSerial.available() > 0) USBSerial.read();

  bridgePendingStart = false;
  bridgeActive = true;
  bridgeUartToUsbBytes = 0;
  bridgeUsbToUartBytes = 0;
  bridgeStartedAtMs = millis();
  bridgeLastActivityMs = bridgeStartedAtMs;
  bridgeLastUartRxMs = 0;
  bridgeExitMatchLen = 0;
  bridgeExitMatchStartMs = 0;

  if (bleConnected) {
    sendBleLine(buildBridgeStatusJson("bridge_started"));
  }
}

void scheduleSerialBridgeStart(unsigned long delayMs) {
  bridgePendingStart = true;
  bridgePendingStartAtMs = millis() + delayMs;
}

void stopSerialBridge(const char* reason) {
  if (!bridgeActive && !bridgePendingStart) return;
  bridgeActive = false;
  bridgePendingStart = false;
  bridgeExitMatchLen = 0;

  Serial.flush();
  delay(5);
  Serial.updateBaudRate(CONSOLE_UART_BAUD);
  while (Serial.available() > 0) Serial.read();
  resetFrameReceiver(serialRx);

  String payload = buildBridgeStatusJson(reason ? reason : "bridge_stopped");
  if (bleConnected) {
    sendBleLine(payload);
  }
}

void bridgeFlushExitBufToUsb() {
  if (bridgeExitMatchLen == 0) return;
  if ((bool)USBSerial) {
    size_t written = USBSerial.write(bridgeExitBuf, bridgeExitMatchLen);
    bridgeUartToUsbBytes += written;
    if (written > 0) bridgeLastActivityMs = millis();
  }
  bridgeExitMatchLen = 0;
}

void processSerialBridge() {
  unsigned long now = millis();
  if (bridgePendingStart && (long)(now - bridgePendingStartAtMs) >= 0) {
    enterSerialBridgeNow();
    return;
  }

  if (!bridgeActive) {
    // 非透传模式下排空 OTG CDC 避免 TinyUSB RX 队列积压溢出
    int drain = 256;
    while (drain-- > 0 && USBSerial.available() > 0) {
      USBSerial.read();
    }
    return;
  }

  if (bridgeExitMatchLen > 0 && (now - bridgeExitMatchStartMs) >= BRIDGE_EXIT_MATCH_TIMEOUT_MS) {
    bridgeFlushExitBufToUsb();
  }

  // 每轮最多双向搬运 16 次（每次最多 1024 B），兼顾高吞吐与 Wi-Fi/BLE 响应
  for (int round = 0; round < 16; round++) {
    bool moved = false;

    // 1) CH343 UART0 (控制机) -> USB OTG CDC (目标机)
    int uartAvail = Serial.available();
    if (uartAvail > 0) {
      int toRead = uartAvail > (int)sizeof(bridgeIoBuf) ? (int)sizeof(bridgeIoBuf) : uartAvail;
      size_t got = Serial.readBytes(bridgeIoBuf, toRead);
      if (got > 0) {
        moved = true;
        unsigned long rxNow = millis();
        bool wasQuiet = (bridgeLastUartRxMs == 0) || ((rxNow - bridgeLastUartRxMs) >= BRIDGE_EXIT_QUIET_MS);
        bridgeLastUartRxMs = rxNow;

        if (bridgeExitMatchLen > 0 || (wasQuiet && bridgeIoBuf[0] == (uint8_t)BRIDGE_EXIT_MAGIC[0])) {
          size_t idx = 0;
          if (bridgeExitMatchLen == 0) {
            bridgeExitMatchStartMs = rxNow;
          }
          while (idx < got) {
            uint8_t b = bridgeIoBuf[idx];
            if (b == (uint8_t)BRIDGE_EXIT_MAGIC[bridgeExitMatchLen]) {
              bridgeExitBuf[bridgeExitMatchLen++] = b;
              idx++;
              if (bridgeExitMatchLen == BRIDGE_EXIT_MAGIC_LEN) {
                bridgeExitMatchLen = 0;
                stopSerialBridge("magic_exit");
                return;
              }
            } else {
              bridgeFlushExitBufToUsb();
              break;
            }
          }
          if (idx < got && (bool)USBSerial) {
            size_t written = USBSerial.write(bridgeIoBuf + idx, got - idx);
            bridgeUartToUsbBytes += written;
            if (written > 0) bridgeLastActivityMs = rxNow;
          }
        } else if ((bool)USBSerial) {
          size_t written = USBSerial.write(bridgeIoBuf, got);
          bridgeUartToUsbBytes += written;
          if (written > 0) bridgeLastActivityMs = rxNow;
        }
      }
    }

    // 2) USB OTG CDC (目标机) -> CH343 UART0 (控制机)
    int usbAvail = USBSerial.available();
    if (usbAvail > 0) {
      int txFree = Serial.availableForWrite();
      if (txFree > 0) {
        int toRead = usbAvail;
        if (toRead > txFree) toRead = txFree;
        if (toRead > (int)sizeof(bridgeIoBuf)) toRead = (int)sizeof(bridgeIoBuf);
        size_t got = USBSerial.read(bridgeIoBuf, (size_t)toRead);
        if (got > 0) {
          moved = true;
          size_t written = Serial.write(bridgeIoBuf, got);
          bridgeUsbToUartBytes += written;
          if (written > 0) bridgeLastActivityMs = millis();
        }
      }
    }

    if (!moved) break;
  }
}

void startSetupPortal() {
  setupPortalActive = true;
  wifiConnecting = false;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(SETUP_AP_SSID, SETUP_AP_PASS);
  CONSOLE_LOG_PRINTLN("Setup portal started.");
  CONSOLE_LOG_PRINT("AP SSID: ");
  CONSOLE_LOG_PRINTLN(SETUP_AP_SSID);
  CONSOLE_LOG_PRINT("AP IP: ");
  CONSOLE_LOG_PRINTLN(WiFi.softAPIP());
}

void startConnectWifiAsync(const String& ssid, const String& pass, bool fallbackPortal, bool notifySerial, bool notifyBle) {
  if (!ssid.length()) {
    if (fallbackPortal) startSetupPortal();
    return;
  }
  wifiPendingSsid = ssid;
  wifiFallbackPortalOnFail = fallbackPortal;
  wifiNotifySerialResult = notifySerial;
  wifiNotifyBleResult = notifyBle;
  wifiConnecting = true;
  wifiConnectStartedAt = millis();

  WiFi.mode(setupPortalActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.disconnect(false);
  WiFi.begin(ssid.c_str(), pass.c_str());
  CONSOLE_LOG_PRINT("Connecting Wi-Fi (async): ");
  CONSOLE_LOG_PRINTLN(ssid);
}

void connectSavedWifiAsync() {
  loadWifiConfig();
  if (!savedWifiSsid.length()) {
    startSetupPortal();
    return;
  }
  startConnectWifiAsync(savedWifiSsid, savedWifiPass, true, false, false);
}

void processWifiConnection() {
  if (!wifiConnecting) return;

  if (WiFi.status() == WL_CONNECTED) {
    wifiConnecting = false;
    setupPortalActive = false;
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    CONSOLE_LOG_PRINTLN("Wi-Fi connected.");
    CONSOLE_LOG_PRINT("IP address: ");
    CONSOLE_LOG_PRINTLN(WiFi.localIP());

    bool fromSave = wifiNotifySerialResult || wifiNotifyBleResult;
    wifiNotifySerialResult = false;
    wifiNotifyBleResult = false;
    JsonDocument res;
    res["ok"] = true;
    res["type"] = fromSave ? "wifi_save" : "wifi_status";
    res["connected"] = true;
    res["connecting"] = false;
    res["ssid"] = WiFi.SSID();
    res["savedSsid"] = savedWifiSsid;
    res["ip"] = WiFi.localIP().toString();
    res["rssi"] = WiFi.RSSI();
    res["msg"] = "wifi_connected";
    // 无论开机自动连网还是手动配网，连上后均主动向串口与 BLE 广播 IP，便于网页自动回填
    notifyChannels(serializeResponse(res), true, true);
    return;
  }

  unsigned long now = millis();
  if (now - wifiConnectStartedAt >= WIFI_CONNECT_TIMEOUT_MS) {
    wifiConnecting = false;
    CONSOLE_LOG_PRINTLN("Wi-Fi connect timeout.");
    if (wifiFallbackPortalOnFail) {
      startSetupPortal();
    }
    if (wifiNotifySerialResult || wifiNotifyBleResult) {
      bool s = wifiNotifySerialResult;
      bool b = wifiNotifyBleResult;
      wifiNotifySerialResult = false;
      wifiNotifyBleResult = false;
      JsonDocument res;
      res["ok"] = false;
      res["type"] = "wifi_save";
      res["connected"] = false;
      res["connecting"] = false;
      res["ssid"] = wifiPendingSsid;
      res["ip"] = "";
      res["msg"] = "wifi_connect_failed";
      notifyChannels(serializeResponse(res), s, b);
    }
  }
}

String handleWifiScanCommand() {
  CONSOLE_LOG_PRINTLN("Scanning Wi-Fi...");
  // 若 STA 正在尝试连接，必须先暂停 STA 才能正常扫描，否则 esp_wifi_scan_start 会返回 -2
  if (WiFi.status() != WL_CONNECTED) {
    wifiConnecting = false;
    WiFi.disconnect(false);
    delay(80);
  }
  WiFi.mode(setupPortalActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.scanDelete();
  int n = WiFi.scanNetworks(false, false, false, 120);
  if (n < 0) {
    CONSOLE_LOG_PRINTF("Wi-Fi scan retry after err=%d\n", n);
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect(false);
    }
    delay(150);
    WiFi.scanDelete();
    n = WiFi.scanNetworks(false, false, false, 120);
  }

  // 去重（同名 SSID 保留最强信号）并按 RSSI 降序最多返回 20 条，避免 BLE/串口大包超时
  struct ScanEntry {
    String ssid;
    int32_t rssi;
    int32_t channel;
    bool encrypted;
  };
  std::vector<ScanEntry> list;
  if (n > 0) {
    list.reserve((size_t)n);
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      int32_t rssi = WiFi.RSSI(i);
      int32_t ch = WiFi.channel(i);
      bool enc = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
      bool merged = false;
      if (ssid.length() > 0) {
        for (auto& e : list) {
          if (e.ssid == ssid) {
            if (rssi > e.rssi) { e.rssi = rssi; e.channel = ch; e.encrypted = enc; }
            merged = true;
            break;
          }
        }
      }
      if (!merged) list.push_back({ssid, rssi, ch, enc});
    }
    std::sort(list.begin(), list.end(), [](const ScanEntry& a, const ScanEntry& b) {
      return a.rssi > b.rssi;
    });
  }
  WiFi.scanDelete();

  JsonDocument doc;
  doc["ok"] = (n >= 0);
  doc["type"] = "wifi_scan";
  if (n < 0) doc["msg"] = String("wifi_scan_failed_") + String(n);
  JsonArray arr = doc["networks"].to<JsonArray>();
  size_t limit = list.size() > 20 ? 20 : list.size();
  for (size_t i = 0; i < limit; i++) {
    JsonObject item = arr.add<JsonObject>();
    item["ssid"] = list[i].ssid;
    item["rssi"] = list[i].rssi;
    item["channel"] = list[i].channel;
    item["encrypted"] = list[i].encrypted;
  }
  CONSOLE_LOG_PRINTF("Wi-Fi scan done, raw=%d, unique=%u\n", n, (unsigned)limit);
  return serializeResponse(doc);
}

String handleWifiStatusCommand() {
  JsonDocument doc;
  doc["ok"] = true;
  doc["type"] = "wifi_status";
  doc["connected"] = WiFi.status() == WL_CONNECTED;
  doc["connecting"] = wifiConnecting;
  doc["ssid"] = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : "";
  doc["savedSsid"] = savedWifiSsid;
  doc["ip"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
  doc["rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  doc["setupPortalActive"] = setupPortalActive;
  doc["setupApSsid"] = setupPortalActive ? SETUP_AP_SSID : "";
  return serializeResponse(doc);
}

String handleWifiSaveCommand(JsonDocument& doc, bool fromSerial, bool fromBle) {
  String ssid = doc["ssid"] | "";
  String password = doc["password"] | "";
  if (!ssid.length()) return makeJsonError("wifi_ssid_empty");
  saveWifiConfig(ssid, password);
  startConnectWifiAsync(ssid, password, true, fromSerial, fromBle);

  JsonDocument res;
  res["ok"] = true;
  res["type"] = "wifi_save";
  res["connected"] = false;
  res["connecting"] = true;
  res["ssid"] = ssid;
  res["ip"] = "";
  res["msg"] = "wifi_connecting";
  return serializeResponse(res);
}

String handleWifiClearCommand() {
  clearWifiConfig();
  wifiConnecting = false;
  wifiNotifySerialResult = false;
  wifiNotifyBleResult = false;
  WiFi.disconnect(true);
  startSetupPortal();
  JsonDocument doc;
  doc["ok"] = true;
  doc["type"] = "wifi_clear";
  doc["msg"] = "wifi_config_cleared";
  return serializeResponse(doc);
}

// ===================== HID Key / Combo / Mouse Helpers =====================
uint8_t lookupHidKeyCode(const String& rawToken) {
  String t = rawToken;
  t.trim();
  if (!t.length()) return 0;

  if (t.length() == 1) {
    char c = t[0];
    if (c >= 'A' && c <= 'Z') return (uint8_t)(c + 32); // 组合键中字母用小写，避免自动附带 Shift
    return (uint8_t)c;
  }

  String u = t;
  u.toUpperCase();

  if (u == "CTRL" || u == "LCTRL" || u == "CONTROL") return KEY_LEFT_CTRL;
  if (u == "RCTRL") return KEY_RIGHT_CTRL;
  if (u == "SHIFT" || u == "LSHIFT") return KEY_LEFT_SHIFT;
  if (u == "RSHIFT") return KEY_RIGHT_SHIFT;
  if (u == "ALT" || u == "LALT") return KEY_LEFT_ALT;
  if (u == "RALT" || u == "ALTGR") return KEY_RIGHT_ALT;
  if (u == "WIN" || u == "GUI" || u == "META" || u == "CMD" || u == "SUPER" || u == "LGUI") return KEY_LEFT_GUI;
  if (u == "RGUI" || u == "RWIN") return KEY_RIGHT_GUI;

  if (u == "ENTER" || u == "RETURN") return KEY_RETURN;
  if (u == "ESC" || u == "ESCAPE") return KEY_ESC;
  if (u == "TAB") return KEY_TAB;
  if (u == "BACKSPACE" || u == "BS") return KEY_BACKSPACE;
  if (u == "SPACE") return KEY_SPACE;
  if (u == "DELETE" || u == "DEL") return KEY_DELETE;
  if (u == "INSERT" || u == "INS") return KEY_INSERT;
  if (u == "HOME") return KEY_HOME;
  if (u == "END") return KEY_END;
  if (u == "PAGEUP" || u == "PGUP") return KEY_PAGE_UP;
  if (u == "PAGEDOWN" || u == "PGDN") return KEY_PAGE_DOWN;
  if (u == "UP" || u == "UPARROW") return KEY_UP_ARROW;
  if (u == "DOWN" || u == "DOWNARROW") return KEY_DOWN_ARROW;
  if (u == "LEFT" || u == "LEFTARROW") return KEY_LEFT_ARROW;
  if (u == "RIGHT" || u == "RIGHTARROW") return KEY_RIGHT_ARROW;
  if (u == "CAPSLOCK" || u == "CAPS") return KEY_CAPS_LOCK;
  if (u == "NUMLOCK") return KEY_NUM_LOCK;
  if (u == "PRINTSCREEN" || u == "PRTSC" || u == "PRINT") return KEY_PRINT_SCREEN;
  if (u == "SCROLLLOCK") return KEY_SCROLL_LOCK;
  if (u == "PAUSE" || u == "BREAK") return KEY_PAUSE;
  if (u == "MENU" || u == "APP") return KEY_MENU;

  if (u == "F1") return KEY_F1;
  if (u == "F2") return KEY_F2;
  if (u == "F3") return KEY_F3;
  if (u == "F4") return KEY_F4;
  if (u == "F5") return KEY_F5;
  if (u == "F6") return KEY_F6;
  if (u == "F7") return KEY_F7;
  if (u == "F8") return KEY_F8;
  if (u == "F9") return KEY_F9;
  if (u == "F10") return KEY_F10;
  if (u == "F11") return KEY_F11;
  if (u == "F12") return KEY_F12;
  if (u == "PLUS") return (uint8_t)'+';
  if (u == "MINUS") return (uint8_t)'-';
  return 0;
}

bool executeHidKeyCombo(const String& combo, int holdMs = 45) {
  if (!combo.length()) return false;
  uint8_t codes[8];
  int count = 0;

  int start = 0;
  while (start < (int)combo.length() && count < 8) {
    int sep = combo.indexOf('+', start);
    String part = (sep < 0) ? combo.substring(start) : combo.substring(start, sep);
    part.trim();
    if (part.length()) {
      uint8_t code = lookupHidKeyCode(part);
      if (code == 0) return false;
      codes[count++] = code;
    }
    if (sep < 0) break;
    start = sep + 1;
  }

  if (count == 0) return false;
  for (int i = 0; i < count; i++) {
    Keyboard.press(codes[i]);
    delay(6);
  }
  delay(clampInt(holdMs, 10, 500));
  Keyboard.releaseAll();
  lastKeepAliveAt = millis();
  return true;
}

uint8_t parseMouseButton(const String& btn) {
  String b = btn;
  b.toLowerCase();
  if (b == "right" || b == "r") return MOUSE_RIGHT;
  if (b == "middle" || b == "m") return MOUSE_MIDDLE;
  if (b == "back" || b == "backward") return MOUSE_BACKWARD;
  if (b == "forward") return MOUSE_FORWARD;
  return MOUSE_LEFT;
}

void moveMouseRelative(int dx, int dy, int wheel = 0) {
  int remX = clampInt(dx, -2000, 2000);
  int remY = clampInt(dy, -2000, 2000);
  int remW = clampInt(wheel, -120, 120);
  while (remX != 0 || remY != 0 || remW != 0) {
    int8_t sx = (int8_t)clampInt(remX, -127, 127);
    int8_t sy = (int8_t)clampInt(remY, -127, 127);
    int8_t sw = (int8_t)clampInt(remW, -127, 127);
    Mouse.move(sx, sy, sw);
    remX -= sx;
    remY -= sy;
    remW -= sw;
    if (remX != 0 || remY != 0 || remW != 0) delay(2);
  }
  lastKeepAliveAt = millis();
}

// ===================== HID Non-blocking Typing =====================
bool isRiskChar(char c) {
  return c == '"' || c == '\'' || c == '(' || c == ')' ||
         c == '{' || c == '}' || c == '[' || c == ']' ||
         c == '<' || c == '>' || c == ':' || c == ';' ||
         c == '+' || c == '-' || c == '_' || c == '=' ||
         c == '!' || c == '@' || c == '#' || c == '$' ||
         c == '%' || c == '^' || c == '&' || c == '*' ||
         c == '\\' || c == '/' || c == '|' || c == '`' ||
         c == '~' || c == ',' || c == '.';
}

void applyTypingConfigFromJson(JsonObject config) {
  if (config.isNull()) return;
  charDelayMs = clampInt(config["charDelay"] | charDelayMs, 0, 800);
  riskCharDelayMs = clampInt(config["riskDelay"] | riskCharDelayMs, 0, 1000);
  lineDelayMs = clampInt(config["lineDelay"] | lineDelayMs, 0, 2000);
  lineStartDelayMs = clampInt(config["lineStartDelay"] | lineStartDelayMs, 0, 1000);
  chunkSize = clampInt(config["chunkSize"] | chunkSize, 1, 240);
  chunkDelayMs = clampInt(config["chunkDelay"] | chunkDelayMs, 0, 1000);
  beforeTypeDelayMs = clampInt(config["startDelay"] | beforeTypeDelayMs, 1000, 30000);
}

bool startTypingTask(const char* textPtr, size_t textLen, bool notifySerial, bool notifyBle) {
  if (isAnyHidBusy() || !textPtr || textLen == 0) return false;
  char* buf = allocBigBuffer(textLen);
  if (!buf) {
    CONSOLE_LOG_PRINTLN("Typing alloc failed (OOM).");
    return false;
  }
  memcpy(buf, textPtr, textLen);
  if (typingBufPtr) free(typingBufPtr);

  keepAliveLoopRemaining = 0;
  typingBufPtr = buf;
  typingIndex = 0;
  typingTotal = textLen;
  typingAtLineStart = true;
  typingCharsInChunk = 0;
  typingNotifySerial = notifySerial;
  typingNotifyBle = notifyBle;
  typingState = TYPING_COUNTDOWN;
  typingNextActionAt = millis() + (unsigned long)beforeTypeDelayMs;
  CONSOLE_LOG_PRINTF("Typing scheduled (PSRAM), len=%u, startDelay=%d\n", (unsigned)typingTotal, beforeTypeDelayMs);
  return true;
}

void finishTypingTask(bool stopped) {
  size_t sent = typingIndex;
  size_t total = typingTotal;
  bool notifyS = typingNotifySerial;
  bool notifyB = typingNotifyBle;

  Keyboard.releaseAll();
  if (typingBufPtr) {
    free(typingBufPtr);
    typingBufPtr = nullptr;
  }
  typingIndex = 0;
  typingTotal = 0;
  typingCharsInChunk = 0;
  typingAtLineStart = true;
  typingNotifySerial = false;
  typingNotifyBle = false;
  typingState = TYPING_IDLE;
  lastKeepAliveAt = millis();

  if (stopped) {
    markLedError(1500);
    CONSOLE_LOG_PRINTF("Typing stopped at %u/%u\n", (unsigned)sent, (unsigned)total);
  } else {
    CONSOLE_LOG_PRINTLN("Typing done.");
  }

  if ((notifyS || notifyB) && !stopped) {
    JsonDocument doc;
    doc["ok"] = true;
    doc["type"] = "type_done";
    doc["msg"] = "type_done";
    doc["sent"] = sent;
    doc["total"] = total;
    notifyChannels(serializeResponse(doc), notifyS, notifyB);
  }
}

void stopTypingTask(bool notifySerial, bool notifyBle, size_t* outSent, size_t* outTotal) {
  if (outSent) *outSent = typingIndex;
  if (outTotal) *outTotal = typingTotal;
  if (!isTypingBusy()) return;
  typingNotifySerial = notifySerial;
  typingNotifyBle = notifyBle;
  finishTypingTask(true);
}

void processTypingTask() {
  if (typingState == TYPING_IDLE) return;

  unsigned long now = millis();
  if ((long)(now - typingNextActionAt) < 0) return;

  if (typingState == TYPING_COUNTDOWN) {
    CONSOLE_LOG_PRINTLN("Typing start...");
    typingState = TYPING_PRE_DELAY;
    typingNextActionAt = now + 300;
    return;
  }
  if (typingState == TYPING_PRE_DELAY) {
    typingState = TYPING_RUNNING;
    typingNextActionAt = now;
    return;
  }
  if (typingState == TYPING_POST_DELAY) {
    finishTypingTask(false);
    return;
  }

  while (typingBufPtr && typingIndex < typingTotal && typingBufPtr[typingIndex] == '\r') {
    typingIndex++;
  }
  if (!typingBufPtr || typingIndex >= typingTotal) {
    typingState = TYPING_POST_DELAY;
    typingNextActionAt = now + 300;
    return;
  }

  if (typingAtLineStart && lineStartDelayMs > 0) {
    typingAtLineStart = false;
    typingNextActionAt = now + (unsigned long)lineStartDelayMs;
    return;
  }
  typingAtLineStart = false;

  char c = typingBufPtr[typingIndex++];
  unsigned long waitMs = (unsigned long)charDelayMs;

  if (c == '\n') {
    Keyboard.write(KEY_RETURN);
    typingAtLineStart = true;
    typingCharsInChunk = 0;
    waitMs = (unsigned long)lineDelayMs;
  } else if (c == '\t') {
    Keyboard.write(KEY_TAB);
    typingCharsInChunk++;
    waitMs = (unsigned long)riskCharDelayMs;
  } else {
    Keyboard.write((uint8_t)c);
    typingCharsInChunk++;
    if (isRiskChar(c)) waitMs = (unsigned long)riskCharDelayMs;
    else if (c == ' ') waitMs = (charDelayMs > 0) ? (unsigned long)(charDelayMs + 30) : 0UL;
    else waitMs = (unsigned long)charDelayMs;
  }

  if (chunkSize > 0 && typingCharsInChunk >= chunkSize) {
    typingCharsInChunk = 0;
    waitMs += (unsigned long)chunkDelayMs;
  }

  typingNextActionAt = millis() + waitMs;
}

// ===================== Non-blocking Macro (DuckyScript) Engine =====================
bool startMacroTask(const char* scriptPtr, size_t scriptLen, int startDelayMs, bool notifySerial, bool notifyBle) {
  if (isAnyHidBusy() || !scriptPtr || scriptLen == 0) return false;
  char* buf = allocBigBuffer(scriptLen + 1);
  if (!buf) return false;
  memcpy(buf, scriptPtr, scriptLen);
  buf[scriptLen] = '\0';

  if (macroBufPtr) free(macroBufPtr);
  keepAliveLoopRemaining = 0;

  size_t lines = 1;
  for (size_t i = 0; i < scriptLen; i++) {
    if (buf[i] == '\n') lines++;
  }

  macroBufPtr = buf;
  macroLen = scriptLen;
  macroPos = 0;
  macroLineDone = 0;
  macroLineTotal = lines;
  macroNotifySerial = notifySerial;
  macroNotifyBle = notifyBle;
  macroPendingString = "";
  macroPendingStringIdx = 0;
  macroPendingAppendEnter = false;
  macroState = MACRO_COUNTDOWN;
  macroNextAt = millis() + (unsigned long)clampInt(startDelayMs, 0, 30000);
  CONSOLE_LOG_PRINTF("Macro scheduled, len=%u, lines=%u\n", (unsigned)scriptLen, (unsigned)lines);
  return true;
}

void finishMacroTask(bool stopped) {
  size_t done = macroLineDone;
  size_t total = macroLineTotal;
  bool notifyS = macroNotifySerial;
  bool notifyB = macroNotifyBle;

  Keyboard.releaseAll();
  Mouse.release(MOUSE_ALL);
  if (macroBufPtr) {
    free(macroBufPtr);
    macroBufPtr = nullptr;
  }
  macroLen = 0;
  macroPos = 0;
  macroLineDone = 0;
  macroLineTotal = 0;
  macroPendingString = "";
  macroPendingStringIdx = 0;
  macroPendingAppendEnter = false;
  macroNotifySerial = false;
  macroNotifyBle = false;
  macroState = MACRO_IDLE;
  lastKeepAliveAt = millis();

  if (stopped) {
    markLedError(1500);
    CONSOLE_LOG_PRINTF("Macro stopped at %u/%u\n", (unsigned)done, (unsigned)total);
  } else {
    CONSOLE_LOG_PRINTLN("Macro done.");
  }

  if ((notifyS || notifyB) && !stopped) {
    JsonDocument doc;
    doc["ok"] = true;
    doc["type"] = "type_done";
    doc["msg"] = "macro_done";
    doc["sent"] = done;
    doc["total"] = total;
    notifyChannels(serializeResponse(doc), notifyS, notifyB);
  }
}

void stopMacroTask(bool notifySerial, bool notifyBle, size_t* outDone, size_t* outTotal) {
  if (outDone) *outDone = macroLineDone;
  if (outTotal) *outTotal = macroLineTotal;
  if (!isMacroBusy()) return;
  macroNotifySerial = notifySerial;
  macroNotifyBle = notifyBle;
  finishMacroTask(true);
}

void processMacroTask() {
  if (macroState == MACRO_IDLE) return;
  unsigned long now = millis();
  if ((long)(now - macroNextAt) < 0) return;

  if (macroState == MACRO_COUNTDOWN) {
    macroState = MACRO_RUNNING;
    macroNextAt = now;
    return;
  }

  if (macroState == MACRO_TYPING_LINE) {
    if (macroPendingStringIdx < macroPendingString.length()) {
      char c = macroPendingString[macroPendingStringIdx++];
      if (c == '\t') Keyboard.write(KEY_TAB);
      else if (c != '\r') Keyboard.write((uint8_t)c);
      unsigned long d = (charDelayMs > 0) ? (unsigned long)charDelayMs : 2UL;
      if (isRiskChar(c) && riskCharDelayMs > (int)d) d = (unsigned long)riskCharDelayMs;
      macroNextAt = millis() + d;
      return;
    }
    if (macroPendingAppendEnter) {
      Keyboard.write(KEY_RETURN);
      macroPendingAppendEnter = false;
      macroNextAt = millis() + (unsigned long)clampInt(lineDelayMs, 20, 1000);
      macroState = MACRO_RUNNING;
      return;
    }
    macroState = MACRO_RUNNING;
    macroNextAt = millis() + 20;
    return;
  }

  // MACRO_RUNNING: 读取下一行命令
  if (!macroBufPtr || macroPos >= macroLen) {
    finishMacroTask(false);
    return;
  }

  size_t lineStart = macroPos;
  while (macroPos < macroLen && macroBufPtr[macroPos] != '\n') {
    macroPos++;
  }
  size_t lineEnd = macroPos;
  if (macroPos < macroLen && macroBufPtr[macroPos] == '\n') macroPos++;
  macroLineDone++;

  String line = "";
  line.reserve(lineEnd - lineStart + 1);
  for (size_t i = lineStart; i < lineEnd; i++) {
    if (macroBufPtr[i] != '\r') line += macroBufPtr[i];
  }
  line.trim();
  if (!line.length() || line.startsWith("#")) {
    macroNextAt = now;
    return;
  }

  int sp = line.indexOf(' ');
  String cmd = (sp < 0) ? line : line.substring(0, sp);
  String arg = (sp < 0) ? "" : line.substring(sp + 1);
  String cmdUp = cmd;
  cmdUp.toUpperCase();

  if (cmdUp == "REM" || cmdUp == "//") {
    macroNextAt = now;
    return;
  }
  if (cmdUp == "DELAY" || cmdUp == "SLEEP" || cmdUp == "WAIT") {
    int ms = clampInt(arg.toInt(), 1, 30000);
    macroNextAt = now + (unsigned long)ms;
    return;
  }
  if (cmdUp == "STRING" || cmdUp == "STRINGLN") {
    macroPendingString = arg;
    macroPendingStringIdx = 0;
    macroPendingAppendEnter = (cmdUp == "STRINGLN");
    macroState = MACRO_TYPING_LINE;
    macroNextAt = now;
    return;
  }
  if (cmdUp == "KEY" || cmdUp == "COMBO" || cmdUp == "PRESS") {
    arg.trim();
    executeHidKeyCombo(arg, 45);
    macroNextAt = millis() + 40;
    return;
  }
  if (cmdUp == "RELEASE") {
    Keyboard.releaseAll();
    Mouse.release(MOUSE_ALL);
    macroNextAt = millis() + 20;
    return;
  }
  if (cmdUp == "MOUSE") {
    arg.trim();
    int sp2 = arg.indexOf(' ');
    String sub = (sp2 < 0) ? arg : arg.substring(0, sp2);
    String rest = (sp2 < 0) ? "" : arg.substring(sp2 + 1);
    sub.toUpperCase();
    rest.trim();
    if (sub == "CLICK") {
      Mouse.click(parseMouseButton(rest.length() ? rest : "left"));
    } else if (sub == "DBLCLICK") {
      uint8_t b = parseMouseButton(rest.length() ? rest : "left");
      Mouse.click(b);
      delay(60);
      Mouse.click(b);
    } else if (sub == "MOVE") {
      int sp3 = rest.indexOf(' ');
      if (sp3 > 0) {
        int dx = rest.substring(0, sp3).toInt();
        int dy = rest.substring(sp3 + 1).toInt();
        moveMouseRelative(dx, dy, 0);
      }
    } else if (sub == "SCROLL") {
      moveMouseRelative(0, 0, rest.toInt());
    }
    macroNextAt = millis() + 40;
    return;
  }

  // 支持简写按键行（如 ENTER / TAB / ESC / WIN+R / CTRL+C）
  if (executeHidKeyCombo(line, 45)) {
    macroNextAt = millis() + 40;
    return;
  }

  macroNextAt = now;
}

// ===================== Keep Alive (Non-blocking Loop) =====================
bool isValidKeepAliveAction(const String& action) {
  return action == "shift" ||
         action == "mouse_move" ||
         action == "mouse_click" ||
         action == "f5" ||
         action == "click_f5" ||
         action == "click_f5_loop";
}

void keepAliveShiftOnce() {
  Keyboard.press(KEY_LEFT_SHIFT);
  delay(50);
  Keyboard.release(KEY_LEFT_SHIFT);
}

void keepAliveMouseMoveOnce() {
  Mouse.move(1, 0);
  delay(40);
  Mouse.move(-1, 0);
}

void keepAliveMouseClickOnce() {
  Mouse.click(MOUSE_LEFT);
  delay(60);
}

void keepAliveF5Once() {
  Keyboard.press(KEY_F5);
  delay(60);
  Keyboard.release(KEY_F5);
}

void keepAliveClickAndF5Once() {
  keepAliveMouseClickOnce();
  keepAliveF5Once();
}

void triggerKeepAlive() {
  CONSOLE_LOG_PRINT("Keep alive action: ");
  CONSOLE_LOG_PRINTLN(keepAliveAction);

  if (keepAliveAction == "shift") { keepAliveShiftOnce(); return; }
  if (keepAliveAction == "mouse_move") { keepAliveMouseMoveOnce(); return; }
  if (keepAliveAction == "mouse_click") { keepAliveMouseClickOnce(); return; }
  if (keepAliveAction == "f5") { keepAliveF5Once(); return; }
  if (keepAliveAction == "click_f5") { keepAliveClickAndF5Once(); return; }
  if (keepAliveAction == "click_f5_loop") {
    keepAliveClickAndF5Once();
    keepAliveLoopRemaining = 9;
    keepAliveNextStepAt = millis() + 1000;
    return;
  }
  keepAliveClickAndF5Once();
}

void processKeepAlive() {
  if (isAnyHidBusy() || otaInProgress) {
    keepAliveLoopRemaining = 0;
    return;
  }

  unsigned long now = millis();
  if (keepAliveLoopRemaining > 0) {
    if ((long)(now - keepAliveNextStepAt) >= 0) {
      keepAliveClickAndF5Once();
      keepAliveLoopRemaining--;
      keepAliveNextStepAt = millis() + 1000;
      lastKeepAliveAt = millis();
    }
    return;
  }

  if (keepAliveEnabled && now - lastKeepAliveAt >= keepAliveIntervalMs) {
    triggerKeepAlive();
    lastKeepAliveAt = millis();
  }
}

// ===================== LittleFS Macros & Files Helpers =====================
String readMacrosJsonRaw() {
  if (littleFsMounted && LittleFS.exists(MACROS_FILE_PATH)) {
    File f = LittleFS.open(MACROS_FILE_PATH, "r");
    if (f) {
      String s = f.readString();
      f.close();
      if (s.length() > 2) return s;
    }
  }
  return F("[{\"id\":\"m1\",\"name\":\"锁屏 (Win+L)\",\"kind\":\"key\",\"content\":\"WIN+L\",\"desc\":\"立即锁定 Windows\"},{\"id\":\"m2\",\"name\":\"任务管理器\",\"kind\":\"key\",\"content\":\"CTRL+SHIFT+ESC\",\"desc\":\"打开任务管理器\"},{\"id\":\"m3\",\"name\":\"打开 PowerShell\",\"kind\":\"macro\",\"content\":\"KEY WIN+R\\nDELAY 400\\nSTRINGLN powershell\",\"desc\":\"Win+R 启动 PowerShell\"},{\"id\":\"m4\",\"name\":\"打开记事本\",\"kind\":\"macro\",\"content\":\"KEY WIN+R\\nDELAY 400\\nSTRINGLN notepad\",\"desc\":\"Win+R 启动记事本\"}]");
}

bool writeMacrosJsonRaw(const String& raw) {
  if (!littleFsMounted || raw.length() > MACROS_MAX_BYTES) return false;
  File f = LittleFS.open(MACROS_FILE_PATH, "w");
  if (!f) return false;
  size_t written = f.print(raw);
  f.close();
  return written == raw.length();
}

String buildFsListJson() {
  JsonDocument res;
  res["ok"] = true;
  res["type"] = "fs_list";
  res["mounted"] = littleFsMounted;
  res["totalKB"] = littleFsMounted ? (LittleFS.totalBytes() / 1024UL) : 0;
  res["usedKB"] = littleFsMounted ? (LittleFS.usedBytes() / 1024UL) : 0;
  JsonArray files = res["files"].to<JsonArray>();
  if (littleFsMounted) {
    File root = LittleFS.open("/");
    if (root && root.isDirectory()) {
      File f = root.openNextFile();
      while (f) {
        JsonObject item = files.add<JsonObject>();
        String name = String(f.name());
        if (!name.startsWith("/")) name = "/" + name;
        item["name"] = name;
        item["size"] = (unsigned long)f.size();
        f = root.openNextFile();
      }
    }
  }
  return serializeResponse(res);
}

// ===================== JSON Command =====================
String handleJsonCommand(JsonDocument& doc, bool allowTyping, bool fromSerial, bool fromBle) {
  String type = doc["type"] | "";

  if (type == "status") {
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "status";
    res["deviceName"] = DEVICE_NAME;
    res["firmware"] = FIRMWARE_VERSION;
    res["repoUrl"] = REPO_URL;
    res["onlineConsoleUrl"] = ONLINE_CONSOLE_URL;
    res["mac"] = WiFi.macAddress();
    res["keepAliveEnabled"] = keepAliveEnabled;
    res["keepAliveInterval"] = keepAliveIntervalMs / 1000UL;
    res["keepAliveAction"] = keepAliveAction;
    res["wifiConnected"] = WiFi.status() == WL_CONNECTED;
    res["wifiConnecting"] = wifiConnecting;
    res["wifiSsid"] = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : "";
    res["savedWifiSsid"] = savedWifiSsid;
    res["ip"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
    res["rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
    res["bleEnabled"] = bleEnabled;
    res["bleConnected"] = (bool)bleConnected;
    res["bleMtu"] = (uint16_t)bleNegotiatedMtu;
    res["bleName"] = DEVICE_NAME;
    res["rgbEnabled"] = rgbEnabled;
    res["rgbPin"] = rgbPin;
    res["rgbBrightness"] = rgbBrightness;
    res["typingActive"] = isAnyHidBusy();
    res["typingState"] = typingStateName();
    res["typingProgress"] = isMacroBusy() ? macroLineDone : typingIndex;
    res["typingTotal"] = isMacroBusy() ? macroLineTotal : typingTotal;
    res["setupPortalActive"] = setupPortalActive;
    res["charDelay"] = charDelayMs;
    res["riskDelay"] = riskCharDelayMs;
    res["lineDelay"] = lineDelayMs;
    res["lineStartDelay"] = lineStartDelayMs;
    res["chunkSize"] = chunkSize;
    res["chunkDelay"] = chunkDelayMs;
    res["startDelay"] = beforeTypeDelayMs;
    res["uptimeSec"] = millis() / 1000UL;
    res["freeHeap"] = ESP.getFreeHeap();
    res["flashSizeMB"] = ESP.getFlashChipSize() / (1024UL * 1024UL);
    res["psramSizeKB"] = ESP.getPsramSize() / 1024UL;
    res["freePsramKB"] = ESP.getFreePsram() / 1024UL;
    res["littleFsMounted"] = littleFsMounted;
    res["littleFsTotalKB"] = littleFsMounted ? (LittleFS.totalBytes() / 1024UL) : 0;
    res["littleFsUsedKB"] = littleFsMounted ? (LittleFS.usedBytes() / 1024UL) : 0;
    res["maxMessageBytes"] = SERIAL_MAX_MESSAGE_LEN;
    res["bridgeActive"] = bridgeActive;
    res["bridgeBaud"] = bridgeBaud;
    res["bridgeAutoStart"] = bridgeAutoStart;
    res["usbCdcConnected"] = (bool)USBSerial;
    res["bridgeUartToUsbBytes"] = bridgeUartToUsbBytes;
    res["bridgeUsbToUartBytes"] = bridgeUsbToUartBytes;
    res["bridgeUptimeSec"] = bridgeActive ? ((millis() - bridgeStartedAtMs) / 1000UL) : 0;
    return serializeResponse(res);
  }

  if (type == "settings") {
    if (!doc["keepAliveEnabled"].isNull()) keepAliveEnabled = doc["keepAliveEnabled"].as<bool>();
    if (!doc["keepAliveInterval"].isNull()) {
      int intervalSeconds = clampInt(doc["keepAliveInterval"].as<int>(), 10, 86400);
      keepAliveIntervalMs = (unsigned long)intervalSeconds * 1000UL;
    }
    if (!doc["keepAliveAction"].isNull()) {
      String action = doc["keepAliveAction"].as<String>();
      keepAliveAction = isValidKeepAliveAction(action) ? action : DEFAULT_KEEP_ALIVE_ACTION;
    }
    if (!doc["bleEnabled"].isNull()) {
      bool nextBle = doc["bleEnabled"].as<bool>();
      if (nextBle != bleEnabled) {
        bleEnabled = nextBle;
        setBleAdvertisingState(bleEnabled);
      }
    }
    if (!doc["rgbEnabled"].isNull()) rgbEnabled = doc["rgbEnabled"].as<bool>();
    if (!doc["rgbPin"].isNull()) {
      int nextPin = clampInt(doc["rgbPin"].as<int>(), 0, 48);
      if (nextPin != rgbPin) {
        if (rgbPin > 0) rgbLedWrite((uint8_t)rgbPin, 0, 0, 0);
        rgbPin = nextPin;
        ledLastR = ledLastG = ledLastB = 255;
      }
    }
    if (!doc["rgbBrightness"].isNull()) {
      rgbBrightness = clampInt(doc["rgbBrightness"].as<int>(), 0, 255);
      ledLastR = ledLastG = ledLastB = 255;
    }
    if (!doc["bridgeBaud"].isNull()) {
      uint32_t nextBaud = clampBridgeBaud(doc["bridgeBaud"].as<uint32_t>());
      bridgeBaud = nextBaud;
      if (bridgeActive) {
        Serial.flush();
        Serial.updateBaudRate(bridgeBaud);
      }
    }
    if (!doc["bridgeAutoStart"].isNull()) {
      bridgeAutoStart = doc["bridgeAutoStart"].as<bool>();
    }
    if (!doc["config"].isNull()) {
      applyTypingConfigFromJson(doc["config"].as<JsonObject>());
    }

    if (!keepAliveEnabled) keepAliveLoopRemaining = 0;
    saveAppSettings();
    lastKeepAliveAt = millis();

    JsonDocument res;
    res["ok"] = true;
    res["type"] = "settings";
    res["msg"] = "settings_updated";
    res["keepAliveEnabled"] = keepAliveEnabled;
    res["keepAliveInterval"] = keepAliveIntervalMs / 1000UL;
    res["keepAliveAction"] = keepAliveAction;
    res["bleEnabled"] = bleEnabled;
    res["rgbEnabled"] = rgbEnabled;
    res["rgbPin"] = rgbPin;
    res["rgbBrightness"] = rgbBrightness;
    res["bridgeBaud"] = bridgeBaud;
    res["bridgeAutoStart"] = bridgeAutoStart;
    return serializeResponse(res);
  }

  if (type == "bridge_status") {
    return buildBridgeStatusJson("bridge_status");
  }

  if (type == "bridge_start") {
    if (!doc["baud"].isNull()) {
      bridgeBaud = clampBridgeBaud(doc["baud"].as<uint32_t>());
    }
    if (doc["save"] | false) {
      saveAppSettings();
    }
    if (bridgeActive) {
      Serial.flush();
      Serial.updateBaudRate(bridgeBaud);
      return buildBridgeStatusJson("bridge_already_active");
    }
    // 经串口触发时延后 45ms 再切换波特率，确保当前 JSON 回执在 115200 完整发出
    scheduleSerialBridgeStart(fromSerial ? 45 : 15);
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "bridge_start";
    res["msg"] = "bridge_starting";
    res["bridgeActive"] = true;
    res["bridgeBaud"] = bridgeBaud;
    res["usbCdcConnected"] = (bool)USBSerial;
    return serializeResponse(res);
  }

  if (type == "bridge_stop") {
    uint64_t u2c = bridgeUartToUsbBytes;
    uint64_t c2u = bridgeUsbToUartBytes;
    stopSerialBridge("bridge_stopped");
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "bridge_stop";
    res["msg"] = "bridge_stopped";
    res["bridgeActive"] = false;
    res["bridgeBaud"] = bridgeBaud;
    res["bridgeUartToUsbBytes"] = u2c;
    res["bridgeUsbToUartBytes"] = c2u;
    return serializeResponse(res);
  }

  if (type == "wifi_scan") return handleWifiScanCommand();
  if (type == "wifi_status") return handleWifiStatusCommand();
  if (type == "wifi_save") return handleWifiSaveCommand(doc, fromSerial, fromBle);
  if (type == "wifi_clear") return handleWifiClearCommand();

  if (type == "reboot") {
    scheduleReboot(350);
    return makeJsonOk("rebooting");
  }

  if (type == "type_stop") {
    size_t sent = 0, total = 0;
    bool wasBusy = isAnyHidBusy();
    if (isTypingBusy()) stopTypingTask(false, false, &sent, &total);
    if (isMacroBusy()) stopMacroTask(false, false, &sent, &total);
    Keyboard.releaseAll();
    Mouse.release(MOUSE_ALL);
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "type_stop";
    res["stopped"] = wasBusy;
    res["sent"] = sent;
    res["total"] = total;
    res["msg"] = wasBusy ? "type_stopped" : "not_typing";
    return serializeResponse(res);
  }

  if (type == "type") {
    if (!allowTyping) return makeJsonError("typing_not_allowed");
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    const char* textPtr = doc["text"] | (const char*)nullptr;
    size_t textLen = textPtr ? strlen(textPtr) : 0;
    if (!textPtr || textLen == 0) return makeJsonError("empty_text");
    JsonObject config = doc["config"].as<JsonObject>();
    applyTypingConfigFromJson(config);
    saveAppSettings();
    if (!startTypingTask(textPtr, textLen, fromSerial, fromBle)) {
      return makeJsonError("typing_alloc_or_busy");
    }
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "type";
    res["msg"] = "type_started";
    res["total"] = typingTotal;
    res["startDelay"] = beforeTypeDelayMs;
    return serializeResponse(res);
  }

  // ===== 即时组合键 / 单键 =====
  if (type == "hid_key") {
    if (!allowTyping) return makeJsonError("typing_not_allowed");
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    String combo = doc["combo"] | "";
    if (!combo.length()) combo = doc["key"] | "";
    int holdMs = doc["holdMs"] | 45;
    if (!executeHidKeyCombo(combo, holdMs)) {
      return makeJsonError("invalid_key_combo");
    }
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_key";
    res["combo"] = combo;
    return serializeResponse(res);
  }

  // ===== 实时键盘直通文本（短串无倒计时） =====
  if (type == "hid_text_raw") {
    if (!allowTyping) return makeJsonError("typing_not_allowed");
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    String text = doc["text"] | "";
    if (!text.length() || text.length() > 64) return makeJsonError("invalid_raw_text");
    for (size_t i = 0; i < text.length(); i++) {
      char c = text[i];
      if (c == '\n') Keyboard.write(KEY_RETURN);
      else if (c == '\t') Keyboard.write(KEY_TAB);
      else if (c != '\r') Keyboard.write((uint8_t)c);
    }
    lastKeepAliveAt = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_text_raw";
    return serializeResponse(res);
  }

  // ===== 虚拟触控板 / 实时鼠标 =====
  if (type == "hid_mouse") {
    if (!allowTyping) return makeJsonError("typing_not_allowed");
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    String action = doc["action"] | "move";
    String btnName = doc["button"] | "left";
    uint8_t btn = parseMouseButton(btnName);
    int dx = doc["dx"] | 0;
    int dy = doc["dy"] | 0;
    int wheel = doc["wheel"] | 0;

    if (action == "move") {
      moveMouseRelative(dx, dy, wheel);
    } else if (action == "click") {
      Mouse.click(btn);
      lastKeepAliveAt = millis();
    } else if (action == "dblclick") {
      Mouse.click(btn);
      delay(55);
      Mouse.click(btn);
      lastKeepAliveAt = millis();
    } else if (action == "press") {
      Mouse.press(btn);
      lastKeepAliveAt = millis();
    } else if (action == "release") {
      Mouse.release(btn);
      lastKeepAliveAt = millis();
    } else if (action == "scroll") {
      moveMouseRelative(0, 0, wheel);
    } else {
      return makeJsonError("invalid_mouse_action");
    }

    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_mouse";
    return serializeResponse(res);
  }

  // ===== 简易 DuckyScript 宏执行 =====
  if (type == "macro_run") {
    if (!allowTyping) return makeJsonError("typing_not_allowed");
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    const char* scriptPtr = doc["script"] | (const char*)nullptr;
    size_t scriptLen = scriptPtr ? strlen(scriptPtr) : 0;
    if (!scriptPtr || scriptLen == 0) return makeJsonError("empty_macro_script");
    int startDelay = doc["startDelay"] | 1000;
    if (!startMacroTask(scriptPtr, scriptLen, startDelay, fromSerial, fromBle)) {
      return makeJsonError("macro_alloc_or_busy");
    }
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "macro_run";
    res["msg"] = "macro_started";
    res["total"] = macroLineTotal;
    res["startDelay"] = clampInt(startDelay, 0, 30000);
    return serializeResponse(res);
  }

  // ===== 宏库 LittleFS 读写 =====
  if (type == "macros_get") {
    String raw = readMacrosJsonRaw();
    JsonDocument res(&psramAllocator);
    res["ok"] = true;
    res["type"] = "macros_get";
    JsonDocument arrDoc(&psramAllocator);
    if (deserializeJson(arrDoc, raw) == DeserializationError::Ok && arrDoc.is<JsonArray>()) {
      res["macros"] = arrDoc.as<JsonArray>();
    } else {
      res["macros"].to<JsonArray>();
    }
    return serializeResponse(res);
  }

  if (type == "macros_save") {
    if (!doc["macros"].is<JsonArray>()) return makeJsonError("invalid_macros_array");
    String raw;
    serializeJson(doc["macros"], raw);
    if (!writeMacrosJsonRaw(raw)) return makeJsonError("macros_write_failed");
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "macros_save";
    res["msg"] = "macros_saved";
    res["bytes"] = raw.length();
    return serializeResponse(res);
  }

  // ===== LittleFS 文件列表 / 删除 =====
  if (type == "fs_list") {
    return buildFsListJson();
  }

  if (type == "fs_delete") {
    if (!littleFsMounted) return makeJsonError("littlefs_not_mounted");
    String path = doc["path"] | "";
    if (!path.startsWith("/")) path = "/" + path;
    if (path.indexOf("..") >= 0 || path == "/" || path == "/index.html") {
      return makeJsonError("protected_or_invalid_path");
    }
    if (!LittleFS.exists(path)) return makeJsonError("file_not_found");
    if (!LittleFS.remove(path)) return makeJsonError("delete_failed");
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "fs_delete";
    res["path"] = path;
    res["msg"] = "file_deleted";
    return serializeResponse(res);
  }

  return makeJsonError("unknown_type");
}

// ===================== Framed Receiver (Shared by UART & BLE) =====================
void resetFrameReceiver(struct FrameReceiver& rx) {
  rx.state = RX_WAIT_HEADER;
  rx.headerLine = "";
  if (rx.bodyBuf) {
    free(rx.bodyBuf);
    rx.bodyBuf = nullptr;
  }
  rx.bodyLen = 0;
  rx.expectedLen = 0;
}

void sendChannelLine(bool isBle, const String& line) {
  if (isBle) sendBleLine(line);
  else Serial.println(line);
}

void processFramedJsonMessage(char* payload, size_t len, bool isBle) {
  JsonDocument doc(&psramAllocator);
  DeserializationError error = deserializeJson(doc, payload, len);
  if (error) {
    free(payload);
    markLedError(1200);
    JsonDocument errDoc;
    errDoc["ok"] = false;
    errDoc["msg"] = "json_parse_failed";
    errDoc["detail"] = error.c_str();
    sendChannelLine(isBle, serializeResponse(errDoc));
    return;
  }

  // BLE 属于无线暴露通道，强制校验 token
  if (isBle) {
    String token = doc["token"] | "";
    if (token != WEB_PASSWORD) {
      free(payload);
      markLedError(1200);
      sendChannelLine(true, makeJsonError("unauthorized"));
      return;
    }
  }

  bool silent = doc["silent"] | false;
  String result = handleJsonCommand(doc, true, !isBle, isBle);
  free(payload);
  if (!silent) {
    sendChannelLine(isBle, result);
  }
}

void feedFrameByte(struct FrameReceiver& rx, char ch, bool isBle) {
  rx.lastByteAt = millis();

  if (rx.state == RX_WAIT_HEADER) {
    if (ch == '\r') return;
    if (ch == '\n') {
      rx.headerLine.trim();
      if (rx.headerLine.length() == 0) {
        rx.headerLine = "";
        return;
      }
      int markerIdx = rx.headerLine.indexOf("ESPMSG:");
      if (markerIdx >= 0) {
        long len = rx.headerLine.substring(markerIdx + 7).toInt();
        if (len <= 0 || (size_t)len > SERIAL_MAX_MESSAGE_LEN) {
          sendChannelLine(isBle, makeJsonError("invalid_length"));
          resetFrameReceiver(rx);
          return;
        }
        if (rx.bodyBuf) {
          free(rx.bodyBuf);
          rx.bodyBuf = nullptr;
        }
        rx.expectedLen = (size_t)len;
        rx.bodyBuf = allocBigBuffer(rx.expectedLen + 1);
        if (!rx.bodyBuf) {
          sendChannelLine(isBle, makeJsonError("out_of_memory"));
          resetFrameReceiver(rx);
          return;
        }
        rx.bodyLen = 0;
        rx.state = RX_READ_BODY;
        // 串口保持 v9 ready 握手回执；BLE 仅对较大包回执 ready 减少高频触控流量
        if (!isBle || rx.expectedLen >= 256) {
          JsonDocument readyDoc;
          readyDoc["ok"] = true;
          readyDoc["msg"] = "ready";
          readyDoc["len"] = rx.expectedLen;
          sendChannelLine(isBle, serializeResponse(readyDoc));
        }
      } else if (rx.headerLine.length() >= 3) {
        sendChannelLine(isBle, makeJsonError("invalid_header"));
        resetFrameReceiver(rx);
      }
      rx.headerLine = "";
      return;
    }
    if ((uint8_t)ch < 0x20 || (uint8_t)ch > 0x7E) return;
    if (rx.headerLine.length() >= 80) {
      rx.headerLine = rx.headerLine.substring(rx.headerLine.length() - 32);
    }
    rx.headerLine += ch;
    return;
  }

  if (rx.state == RX_READ_BODY) {
    if (!rx.bodyBuf) {
      resetFrameReceiver(rx);
      return;
    }
    rx.bodyBuf[rx.bodyLen++] = ch;
    if (rx.bodyLen >= rx.expectedLen) {
      rx.bodyBuf[rx.expectedLen] = '\0';
      char* payload = rx.bodyBuf;
      size_t len = rx.expectedLen;
      rx.bodyBuf = nullptr;
      rx.bodyLen = 0;
      rx.expectedLen = 0;
      rx.state = RX_WAIT_HEADER;
      rx.headerLine = "";
      processFramedJsonMessage(payload, len, isBle);
    }
  }
}

void handleSerialInput() {
  if (serialRx.state == RX_READ_BODY && millis() - serialRx.lastByteAt > SERIAL_RX_TIMEOUT_MS) {
    sendChannelLine(false, makeJsonError("serial_rx_timeout"));
    resetFrameReceiver(serialRx);
  }
  while (Serial.available() > 0) {
    feedFrameByte(serialRx, (char)Serial.read(), false);
    if (serialRx.state == RX_WAIT_HEADER && serialRx.headerLine.length() == 0) {
      // 刚处理完一帧允许回到 loop() 处理其他任务
      break;
    }
  }
}

void handleBleInput() {
  if (!bleInitialized) return;
  if (bleRx.state == RX_READ_BODY && millis() - bleRx.lastByteAt > SERIAL_RX_TIMEOUT_MS) {
    sendChannelLine(true, makeJsonError("ble_rx_timeout"));
    resetFrameReceiver(bleRx);
  }
  int budget = 2048;
  while (budget-- > 0) {
    int b = blePopRxByte();
    if (b < 0) break;
    feedFrameByte(bleRx, (char)b, true);
  }
}

// ===================== LittleFS Static Serving =====================
String guessContentType(const String& path) {
  if (path.endsWith(".html") || path.endsWith(".htm")) return "text/html; charset=utf-8";
  if (path.endsWith(".js"))   return "application/javascript; charset=utf-8";
  if (path.endsWith(".css"))  return "text/css; charset=utf-8";
  if (path.endsWith(".json")) return "application/json; charset=utf-8";
  if (path.endsWith(".svg"))  return "image/svg+xml";
  if (path.endsWith(".png"))  return "image/png";
  if (path.endsWith(".ico"))  return "image/x-icon";
  if (path.endsWith(".txt"))  return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

bool streamLittleFsFile(const char* path, const char* contentType, bool cacheable = false) {
  if (!littleFsMounted || !LittleFS.exists(path)) {
    CONSOLE_LOG_PRINT("LittleFS missing file: ");
    CONSOLE_LOG_PRINTLN(path);
    return false;
  }
  File file = LittleFS.open(path, "r");
  if (!file || file.isDirectory()) {
    if (file) file.close();
    return false;
  }
  if (cacheable) {
    server.sendHeader("Cache-Control", "public, max-age=3600");
  }
  server.streamFile(file, contentType);
  file.close();
  return true;
}

// ===================== Web OTA & LittleFS Upload Handlers =====================
void handleOtaUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    otaHasError = false;
    otaErrorMsg = "";
    otaBytesWritten = 0;
    if (!isHttpTokenAuthorized()) {
      otaHasError = true;
      otaErrorMsg = "unauthorized";
      return;
    }
    if (isTypingBusy()) stopTypingTask(false, false, nullptr, nullptr);
    if (isMacroBusy()) stopMacroTask(false, false, nullptr, nullptr);
    if (bridgeActive || bridgePendingStart) stopSerialBridge("ota_start");
    keepAliveLoopRemaining = 0;
    otaInProgress = true;
    CONSOLE_LOG_PRINTF("Web OTA start: %s\n", upload.filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      otaHasError = true;
      otaErrorMsg = Update.errorString();
      otaInProgress = false;
      CONSOLE_LOG_PRINTF("OTA begin failed: %s\n", otaErrorMsg.c_str());
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (otaHasError || !otaInProgress) return;
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      otaHasError = true;
      otaErrorMsg = Update.errorString();
      Update.abort();
      otaInProgress = false;
      CONSOLE_LOG_PRINTF("OTA write failed: %s\n", otaErrorMsg.c_str());
    } else {
      otaBytesWritten += upload.currentSize;
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (otaHasError || !otaInProgress) return;
    if (Update.end(true)) {
      CONSOLE_LOG_PRINTF("Web OTA success: %u bytes\n", (unsigned)otaBytesWritten);
    } else {
      otaHasError = true;
      otaErrorMsg = Update.errorString();
      CONSOLE_LOG_PRINTF("OTA end failed: %s\n", otaErrorMsg.c_str());
    }
    otaInProgress = false;
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    if (otaInProgress) {
      Update.abort();
      otaInProgress = false;
    }
    otaHasError = true;
    otaErrorMsg = "ota_aborted";
  }
}

void handleOtaDone() {
  if (!isHttpTokenAuthorized()) {
    sendHttpJson(makeJsonError("unauthorized"), 401);
    return;
  }
  if (otaHasError || otaBytesWritten == 0) {
    markLedError(2500);
    sendHttpJson(makeJsonError(otaErrorMsg.length() ? otaErrorMsg : "ota_failed"), 400);
    return;
  }
  JsonDocument res;
  res["ok"] = true;
  res["type"] = "ota";
  res["msg"] = "ota_ok_rebooting";
  res["bytes"] = otaBytesWritten;
  sendHttpJson(serializeResponse(res), 200);
  scheduleReboot(800);
}

String sanitizeFsUploadName(const String& raw) {
  String s = raw;
  int slash = s.lastIndexOf('/');
  if (slash >= 0) s = s.substring(slash + 1);
  int bslash = s.lastIndexOf('\\');
  if (bslash >= 0) s = s.substring(bslash + 1);
  s.trim();
  if (!s.length() || s.indexOf("..") >= 0) return "";
  return "/" + s;
}

void handleFsUploadData() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    fsUploadOk = false;
    fsUploadErr = "";
    fsUploadSize = 0;
    if (!isHttpTokenAuthorized()) {
      fsUploadErr = "unauthorized";
      return;
    }
    if (!littleFsMounted) {
      fsUploadErr = "littlefs_not_mounted";
      return;
    }
    String target = server.hasArg("path") ? sanitizeFsUploadName(server.arg("path")) : sanitizeFsUploadName(upload.filename);
    if (!target.length()) {
      fsUploadErr = "invalid_filename";
      return;
    }
    fsUploadPath = target;
    fsUploadFile = LittleFS.open(fsUploadPath, "w");
    if (!fsUploadFile) {
      fsUploadErr = "open_failed";
      return;
    }
    fsUploadOk = true;
    CONSOLE_LOG_PRINTF("LittleFS upload start: %s\n", fsUploadPath.c_str());
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (fsUploadOk && fsUploadFile) {
      size_t w = fsUploadFile.write(upload.buf, upload.currentSize);
      if (w != upload.currentSize) {
        fsUploadOk = false;
        fsUploadErr = "write_failed";
        fsUploadFile.close();
      } else {
        fsUploadSize += w;
      }
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (fsUploadFile) {
      fsUploadFile.close();
    }
    CONSOLE_LOG_PRINTF("LittleFS upload done: %s (%u bytes)\n", fsUploadPath.c_str(), (unsigned)fsUploadSize);
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    if (fsUploadFile) fsUploadFile.close();
    fsUploadOk = false;
    fsUploadErr = "upload_aborted";
  }
}

void handleFsUploadDone() {
  if (!isHttpTokenAuthorized()) {
    sendHttpJson(makeJsonError("unauthorized"), 401);
    return;
  }
  if (!fsUploadOk) {
    sendHttpJson(makeJsonError(fsUploadErr.length() ? fsUploadErr : "upload_failed"), 400);
    return;
  }
  JsonDocument res;
  res["ok"] = true;
  res["type"] = "fs_upload";
  res["path"] = fsUploadPath;
  res["size"] = fsUploadSize;
  res["usedKB"] = littleFsMounted ? (LittleFS.usedBytes() / 1024UL) : 0;
  res["totalKB"] = littleFsMounted ? (LittleFS.totalBytes() / 1024UL) : 0;
  sendHttpJson(serializeResponse(res), 200);
}

void handleFsListHttp() {
  if (!isHttpTokenAuthorized()) {
    sendHttpJson(makeJsonError("unauthorized"), 401);
    return;
  }
  sendHttpJson(buildFsListJson(), 200);
}

// ===================== HTTP Routes =====================
void sendLoginPage() {
  server.send(200, "text/html; charset=utf-8", LOGIN_HTML);
}

void handleRoot() {
  if (setupPortalActive && WiFi.status() != WL_CONNECTED) {
    server.send(200, "text/html; charset=utf-8", PORTAL_HTML);
    return;
  }
  if (!isAuthenticated()) {
    sendLoginPage();
    return;
  }
  if (!streamLittleFsFile("/index.html", "text/html; charset=utf-8", false)) {
    server.send(500, "text/plain; charset=utf-8", "LittleFS /index.html not found. Upload data/index.html first.");
  }
}

void handleLogin() {
  String password = server.arg("password");
  if (password == WEB_PASSWORD) {
    String cookie = "ESP32_AUTH=" + sessionToken + "; Max-Age=86400; Path=/; HttpOnly; SameSite=Lax";
    server.sendHeader("Set-Cookie", cookie);
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "");
    return;
  }
  server.send(403, "text/html; charset=utf-8", "<meta charset='utf-8'><p>密码错误</p><p><a href='/'>返回</a></p>");
}

void handleLogout() {
  server.sendHeader("Set-Cookie", "ESP32_AUTH=0; Max-Age=0; Path=/; HttpOnly; SameSite=Lax");
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "");
}

void handleApiMessage() {
  if (!server.hasArg("plain")) {
    sendHttpJson(makeJsonError("empty_body"));
    return;
  }
  const String& body = server.arg("plain");
  JsonDocument doc(&psramAllocator);
  DeserializationError error = deserializeJson(doc, body.c_str(), body.length());
  if (error) {
    sendHttpJson(makeJsonError("json_parse_failed"));
    return;
  }
  String token = doc["token"] | "";
  if (!isAuthenticated() && token != WEB_PASSWORD &&
      !(server.hasHeader("X-Auth-Token") && server.header("X-Auth-Token") == WEB_PASSWORD)) {
    sendHttpJson(makeJsonError("unauthorized"));
    return;
  }
  String result = handleJsonCommand(doc, true, false, false);
  sendHttpJson(result);
}

void handlePortalScan() {
  if (!canAccessPortal()) {
    server.send(403, "text/plain; charset=utf-8", "Forbidden: login required when Wi-Fi is connected.");
    return;
  }
  String json = handleWifiScanCommand();
  JsonDocument doc;
  deserializeJson(doc, json);
  String html = "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>扫描 Wi-Fi</title></head><body><h2>扫描结果</h2>";
  JsonArray arr = doc["networks"].as<JsonArray>();
  for (JsonObject item : arr) {
    String ssid = item["ssid"] | "";
    int rssi = item["rssi"] | 0;
    html += "<p>" + ssid + " ｜ RSSI " + String(rssi) + "</p>";
  }
  html += "<p><a href='/'>返回</a></p></body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

void handlePortalSave() {
  if (!canAccessPortal()) {
    server.send(403, "text/plain; charset=utf-8", "Forbidden: login required when Wi-Fi is connected.");
    return;
  }
  String ssid = server.arg("ssid");
  String password = server.arg("password");
  if (!ssid.length()) {
    server.send(400, "text/html; charset=utf-8", "<meta charset='utf-8'><p>SSID 不能为空</p><p><a href='/'>返回</a></p>");
    return;
  }
  JsonDocument doc;
  doc["ssid"] = ssid;
  doc["password"] = password;
  String result = handleWifiSaveCommand(doc, false, false);
  server.send(200, "text/html; charset=utf-8", "<meta charset='utf-8'><p>已提交 Wi-Fi 连接请求，约 5~15 秒内完成连接。</p><pre>" + result + "</pre><p><a href='/'>返回</a></p>");
}

void handlePortalClear() {
  if (!canAccessPortal()) {
    server.send(403, "text/plain; charset=utf-8", "Forbidden: login required when Wi-Fi is connected.");
    return;
  }
  handleWifiClearCommand();
  server.send(200, "text/html; charset=utf-8", "<meta charset='utf-8'><p>Wi-Fi 配置已清空。</p><p><a href='/'>返回</a></p>");
}

void handleNotFound() {
  String uri = server.uri();
  if (uri.indexOf("..") >= 0) {
    server.send(400, "text/plain; charset=utf-8", "Bad path");
    return;
  }
  if (uri == "/index.html") {
    handleRoot();
    return;
  }
  if (littleFsMounted && uri.length() > 1 && LittleFS.exists(uri)) {
    String ct = guessContentType(uri);
    if (streamLittleFsFile(uri.c_str(), ct.c_str(), true)) return;
  }
  server.send(404, "text/plain; charset=utf-8", "Not Found: " + uri);
}

// ===================== setup / loop =====================
void setup() {
  Serial.setRxBufferSize(8192);
  Serial.setTxBufferSize(4096);
  Serial.begin(CONSOLE_UART_BAUD);
  delay(400);
  Serial.println();
  Serial.println("ESP32-S3 HID Console + Dual-Serial Bridge Firmware start");
  Serial.print("Firmware: ");
  Serial.println(FIRMWARE_VERSION);
  Serial.print("Repo: ");
  Serial.println(REPO_URL);

  pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);

  // 原生 USB OTG 复合设备：USB CDC (目标机 /dev/ttyACM0) + HID 键盘 + HID 鼠标（零新增网卡）
  USBSerial.setRxBufferSize(4096);
  USBSerial.setTxTimeoutMs(20);
  USBSerial.enableReboot(false);
  USBSerial.begin();
  Keyboard.begin();
  Mouse.begin();
  USB.begin();

  loadAppSettings();
  applyRgbColor(0, 60, 220);

  littleFsMounted = LittleFS.begin(true);
  Serial.println(littleFsMounted ? "LittleFS mounted" : "LittleFS mount failed");

  connectSavedWifiAsync();
  initBleIfNeeded();
  generateSessionToken();

  const char* headerKeys[] = {"Cookie", "X-Auth-Token"};
  server.collectHeaders(headerKeys, 2);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/index.html", HTTP_GET, handleRoot);
  server.on("/login", HTTP_POST, handleLogin);
  server.on("/logout", HTTP_GET, handleLogout);
  server.on("/api/message", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/message", HTTP_POST, handleApiMessage);
  server.on("/api/ota", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/ota", HTTP_POST, handleOtaDone, handleOtaUpload);
  server.on("/api/fs/list", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/fs/list", HTTP_GET, handleFsListHttp);
  server.on("/api/fs/upload", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/fs/upload", HTTP_POST, handleFsUploadDone, handleFsUploadData);
  server.on("/portal_scan", HTTP_GET, handlePortalScan);
  server.on("/portal_save", HTTP_POST, handlePortalSave);
  server.on("/portal_clear", HTTP_GET, handlePortalClear);
  server.onNotFound(handleNotFound);

  server.begin();
  lastKeepAliveAt = millis();
  Serial.println("Web server started (ready).");

  if (bridgeAutoStart) {
    Serial.printf("Bridge auto-start scheduled (%lu bps).\n", (unsigned long)bridgeBaud);
    scheduleSerialBridgeStart(800);
  }
}

void loop() {
  handleResetButton();
  processSerialBridge();
  processWifiConnection();
  server.handleClient();
  if (!bridgeActive && !bridgePendingStart) {
    handleSerialInput();
  }
  handleBleInput();
  processTypingTask();
  processMacroTask();
  processKeepAlive();
  processStatusLed();

  if (rebootScheduled && (long)(millis() - rebootAtMs) >= 0) {
    rebootScheduled = false;
    ESP.restart();
  }
}
