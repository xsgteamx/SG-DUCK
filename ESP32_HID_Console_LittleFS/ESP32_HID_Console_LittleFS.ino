#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>
#define ARDUINOJSON_STRING_LENGTH_SIZE 4
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <esp_system.h>
#include <mbedtls/sha256.h>
#include <vector>
#include <algorithm>
#include <NimBLEDevice.h>
#include "USB.h"
#include "USBCDC.h"
#include "USBHIDKeyboard.h"
#include "USBHIDMouse.h"
#include "USBHIDConsumerControl.h"
#include "USBHIDGamepad.h"
#include "USBMIDI.h"
#include "sg_psram_msc.h"
#include "sg_ble_hid.h"
#include "sg_ws_server.h"

#if !ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
  #error "请保持 Arduino 编译选项 CDCOnBoot=default (USB CDC On Boot: Disabled)，确保 Serial 指向 CH343 (UART0)，USBSerial 指向原生 USB OTG。"
#endif

// ===================== User Config =====================
// 复制 secrets.example.h 为 secrets.h 并修改本地密码，切勿将 secrets.h 提交到 Git 仓库
// Fail-closed：缺少 secrets.h 时拒绝编译；仅在显式定义 SG_DUCK_ALLOW_EXAMPLE_SECRETS（仅限离线编译测试）时才回退示例文件。
#if __has_include("secrets.h")
#include "secrets.h"
#elif defined(SG_DUCK_ALLOW_EXAMPLE_SECRETS)
#include "secrets.example.h"
#else
#error "Missing ESP32_HID_Console_LittleFS/secrets.h! Copy secrets.example.h to secrets.h and set a unique WEB_PASSWORD (>=8 chars) and SETUP_AP_PASS (>=8 chars). Never commit secrets.h."
#endif

#ifndef EXTRA_ALLOWED_ORIGIN
#define EXTRA_ALLOWED_ORIGIN ""
#endif
#ifndef OTA_PASSWORD
#define OTA_PASSWORD ""
#endif

// 运行时凭据校验：空值 / 过短 / 公开示例值 一律视为未配置，设备 fail closed（所有无线鉴权拒绝，不开配网热点）
bool secretsConfigValid = false;

static bool sgSecretIsBanned(const char* v, const char* const* banned, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (strcasecmp(v, banned[i]) == 0) return true;
  }
  return false;
}

bool validateSecretsConfig() {
  static const char* const BANNED_WEB[] = {
    "CHANGE_ME_WEB_PASSWORD", "YOUR_STRONG_PASSWORD", "12345678", "123456789", "password", "admin", "admin123"
  };
  static const char* const BANNED_AP[] = {
    "CHANGE_ME_12345678", "YOUR_AP_PASSWORD_8+", "12345678", "123456789", "password"
  };
  if (!WEB_PASSWORD || strlen(WEB_PASSWORD) < 8) return false;
  if (sgSecretIsBanned(WEB_PASSWORD, BANNED_WEB, sizeof(BANNED_WEB) / sizeof(BANNED_WEB[0]))) return false;
  if (!SETUP_AP_PASS || strlen(SETUP_AP_PASS) < 8) return false;
  if (sgSecretIsBanned(SETUP_AP_PASS, BANNED_AP, sizeof(BANNED_AP) / sizeof(BANNED_AP[0]))) return false;
  return true;
}

const char* FIRMWARE_VERSION = "2026-12-15-v12.5-sec1";
const char* REPO_URL = "https://github.com/xsgteamx/SG-DUCK";
const char* ONLINE_CONSOLE_URL = "https://xsgteamx.github.io/SG-DUCK/";

// Nordic UART Service (NUS) UUIDs — 兼容 Web Bluetooth 与通用 BLE 串口工具
static const char* BLE_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
static const char* BLE_CHAR_RX_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
static const char* BLE_CHAR_TX_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";
// BLE 5.0 <-> USB OTG CDC 专用二进制透传特征值（需经控制通道鉴权开启 bridge_start mode="ble"）
static const char* BLE_BRIDGE_RX_UUID = "6e400004-b5a3-f393-e0a9-e50e24dcca9e";
static const char* BLE_BRIDGE_TX_UUID = "6e400005-b5a3-f393-e0a9-e50e24dcca9e";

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
USBHIDConsumerControl ConsumerControl;
USBHIDGamepad* GamepadPtr = nullptr;
USBMIDI* MidiPtr = nullptr;
Preferences prefs;

// ===================== V12 Chameleon USB / BLE HID / LED / Eco State =====================
String usbProfile = "standard";          // "standard" (CDC+HID+MSC) | "midi" (CDC+HID+MIDI) | "stealth" (纯键鼠+多媒体)
uint16_t usbVid = 0;                     // 0 = 使用默认 VID
uint16_t usbPid = 0;                     // 0 = 使用默认 PID
String usbManufacturer = "";
String usbProduct = "";
String usbSerialNum = "";
bool usbCdcRuntimeEnabled = true;
bool usbMidiRuntimeEnabled = false;

String bleMode = "nus";                  // "nus" (控板 + BLE 无线透传) | "hid" (标准 BLE 蓝牙键鼠直连手机/iPad/TV)
String hidTarget = "usb";                // "usb" | "ble" | "both"

// HID LED 反向信道（CapsLock / NumLock / ScrollLock 状态与 2-line 比特流接收）
volatile uint8_t hidLedMask = 0;
volatile uint32_t hidLedChangeCount = 0;
bool autoFixCapsLock = true;
bool hidLedChannelEnabled = false;
volatile uint8_t hidLedRxBitAcc = 0;
volatile uint8_t hidLedRxBitCount = 0;
volatile uint8_t hidLedPrevNumLock = 0;
static const size_t HID_LED_RX_MAX = 256;
char hidLedRxBuf[HID_LED_RX_MAX + 1] = {0};
size_t hidLedRxLen = 0;
portMUX_TYPE hidLedMux = portMUX_INITIALIZER_UNLOCKED;

// 非阻塞 USB MIDI 定时 NoteOff 队列（避免 durationMs 阻塞主循环）
struct PendingMidiNoteOff {
  bool active = false;
  uint8_t note = 0;
  uint8_t ch = 1;
  unsigned long offAtMs = 0;
};
static const int MIDI_PENDING_MAX = 16;
PendingMidiNoteOff pendingMidiOffs[MIDI_PENDING_MAX];

void scheduleMidiNoteOff(uint8_t note, uint8_t ch, int durMs) {
  unsigned long target = millis() + (unsigned long)durMs;
  int slot = -1;
  int earliestIdx = 0;
  for (int i = 0; i < MIDI_PENDING_MAX; i++) {
    if (pendingMidiOffs[i].active && pendingMidiOffs[i].note == note && pendingMidiOffs[i].ch == ch) {
      pendingMidiOffs[i].offAtMs = target;
      return;
    }
    if (!pendingMidiOffs[i].active && slot < 0) slot = i;
    if (pendingMidiOffs[i].active && (long)(pendingMidiOffs[i].offAtMs - pendingMidiOffs[earliestIdx].offAtMs) < 0) {
      earliestIdx = i;
    }
  }
  if (slot < 0) {
    if (MidiPtr && usbMidiRuntimeEnabled && pendingMidiOffs[earliestIdx].active) {
      MidiPtr->noteOff(pendingMidiOffs[earliestIdx].note, 0, pendingMidiOffs[earliestIdx].ch);
    }
    slot = earliestIdx;
  }
  pendingMidiOffs[slot].active = true;
  pendingMidiOffs[slot].note = note;
  pendingMidiOffs[slot].ch = ch;
  pendingMidiOffs[slot].offAtMs = target;
}

void cancelMidiNoteOff(uint8_t note, uint8_t ch) {
  for (int i = 0; i < MIDI_PENDING_MAX; i++) {
    if (pendingMidiOffs[i].active && pendingMidiOffs[i].note == note && pendingMidiOffs[i].ch == ch) {
      pendingMidiOffs[i].active = false;
    }
  }
}

void processPendingMidiNotes() {
  if (!MidiPtr || !usbMidiRuntimeEnabled) return;
  unsigned long now = millis();
  for (int i = 0; i < MIDI_PENDING_MAX; i++) {
    if (pendingMidiOffs[i].active && (long)(now - pendingMidiOffs[i].offAtMs) >= 0) {
      pendingMidiOffs[i].active = false;
      MidiPtr->noteOff(pendingMidiOffs[i].note, 0, pendingMidiOffs[i].ch);
    }
  }
}

String getHidLedRxTextCopy() {
  char tmp[HID_LED_RX_MAX + 1];
  size_t len = 0;
  portENTER_CRITICAL(&hidLedMux);
  len = hidLedRxLen;
  if (len > HID_LED_RX_MAX) len = HID_LED_RX_MAX;
  memcpy(tmp, hidLedRxBuf, len);
  tmp[len] = '\0';
  portEXIT_CRITICAL(&hidLedMux);
  return String(tmp);
}

// DuckyScript WAIT_LED 状态
bool macroWaitLedActive = false;
uint8_t macroWaitLedMask = 0;
uint8_t macroWaitLedExpect = 0; // 0=OFF, 1=ON, 2=TOGGLE
uint8_t macroWaitLedInitBit = 0;
unsigned long macroWaitLedDeadlineMs = 0;

// mDNS / Wake-on-LAN / Webhook / BOOT 按键动作
String mdnsHost = "sgduck";
String wolDefaultMac = "";
String webhookUrl = "";
String webhookMethod = "POST";
String webhookBody = "{\"source\":\"sg_duck\",\"event\":\"trigger\"}";
String buttonShortAction = "keepalive";  // "keepalive" | "wol" | "webhook"
String encPassword = "";                 // SGBOX 端到端加密密码（存入 NVS，跨设备同步）

// 统一 HID 输出路由（支持 USB / BLE HID / Both 多设备切换）
inline bool hidUseUsb() { return hidTarget == "usb" || hidTarget == "both" || !sgBleHidActive; }
inline bool hidUseBle() { return sgBleHidActive && (hidTarget == "ble" || hidTarget == "both"); }

void hidOutKeyPress(uint8_t k) {
  if (hidUseUsb()) Keyboard.press(k);
  if (hidUseBle()) sgBleHidKeyPress(k);
}
void hidOutKeyRelease(uint8_t k) {
  if (hidUseUsb()) Keyboard.release(k);
  if (hidUseBle()) sgBleHidKeyRelease(k);
}
void hidOutKeyReleaseAll() {
  if (hidUseUsb()) Keyboard.releaseAll();
  if (hidUseBle()) sgBleHidKeyReleaseAll();
}
void hidOutKeyWrite(uint8_t k) {
  if (hidUseUsb()) Keyboard.write(k);
  if (hidUseBle()) sgBleHidKeyWrite(k);
}
void hidOutKeyTap(uint8_t k, int holdMs) {
  if (holdMs <= 0) {
    hidOutKeyWrite(k);
    return;
  }
  if (hidUseUsb()) Keyboard.press(k);
  if (hidUseBle()) sgBleHidKeyPress(k);
  delay((uint32_t)holdMs);
  if (hidUseUsb()) Keyboard.release(k);
  if (hidUseBle()) sgBleHidKeyRelease(k);
}
void hidOutMouseMove(int8_t dx, int8_t dy, int8_t wheel) {
  if (hidUseUsb()) Mouse.move(dx, dy, wheel);
  if (hidUseBle()) sgBleHidMouseMove(dx, dy, wheel);
}
void hidOutMouseClick(uint8_t btn) {
  if (hidUseUsb()) Mouse.click(btn);
  if (hidUseBle()) sgBleHidMouseClick(btn);
}
void hidOutMousePress(uint8_t btn) {
  if (hidUseUsb()) Mouse.press(btn);
  if (hidUseBle()) sgBleHidMousePress(btn);
}
void hidOutMouseRelease(uint8_t btn) {
  if (hidUseUsb()) Mouse.release(btn);
  if (hidUseBle()) sgBleHidMouseRelease(btn);
}
void hidOutMediaTap(uint16_t usage) {
  if (hidUseUsb()) {
    ConsumerControl.press(usage);
    delay(25);
    ConsumerControl.release();
  }
  if (hidUseBle()) {
    sgBleHidMediaTap(usage);
  }
}

static void onUsbKeyboardLedEvent(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
  (void)arg;
  (void)event_base;
  if (event_id != ARDUINO_USB_HID_KEYBOARD_LED_EVENT || !event_data) return;
  arduino_usb_hid_keyboard_event_data_t* data = (arduino_usb_hid_keyboard_event_data_t*)event_data;
  uint8_t leds = data->leds;
  portENTER_CRITICAL(&hidLedMux);
  hidLedMask = leds;
  hidLedChangeCount++;
  if (hidLedChannelEnabled) {
    uint8_t numBit = (leds & LED_NUMLOCK) ? 1 : 0;
    if (numBit != hidLedPrevNumLock) {
      hidLedPrevNumLock = numBit;
      uint8_t dataBit = (leds & LED_SCROLLLOCK) ? 1 : 0;
      hidLedRxBitAcc = (uint8_t)((hidLedRxBitAcc << 1) | dataBit);
      hidLedRxBitCount++;
      if (hidLedRxBitCount >= 8) {
        char ch = (char)hidLedRxBitAcc;
        hidLedRxBitAcc = 0;
        hidLedRxBitCount = 0;
        if (ch >= 0x09 && ch <= 0x7E) {
          if (hidLedRxLen >= HID_LED_RX_MAX) {
            memmove(hidLedRxBuf, hidLedRxBuf + 64, HID_LED_RX_MAX - 64);
            hidLedRxLen = HID_LED_RX_MAX - 64;
          }
          hidLedRxBuf[hidLedRxLen++] = ch;
          hidLedRxBuf[hidLedRxLen] = '\0';
        }
      }
    }
  }
  portEXIT_CRITICAL(&hidLedMux);
}

// ===================== Dual-Serial / BLE / Wi-Fi WS Bridge (CH343/BLE/WS <-> USB OTG CDC) =====================
static const uint8_t BRIDGE_MODE_NONE = 0;
static const uint8_t BRIDGE_MODE_UART = 1;
static const uint8_t BRIDGE_MODE_BLE  = 2;
static const uint8_t BRIDGE_MODE_WS   = 3;

const uint32_t CONSOLE_UART_BAUD = 115200;
const uint32_t DEFAULT_BRIDGE_BAUD = 921600;
const uint32_t MIN_BRIDGE_BAUD = 115200;
const uint32_t MAX_BRIDGE_BAUD = 2000000;
const char* BRIDGE_EXIT_MAGIC = "SG_EXIT_BRIDGE_NOW!\n";
const size_t BRIDGE_EXIT_MAGIC_LEN = 20;
const unsigned long BRIDGE_EXIT_QUIET_MS = 600;
const unsigned long BRIDGE_EXIT_MATCH_TIMEOUT_MS = 250;

volatile bool bridgeActive = false;
volatile uint8_t bridgeMode = BRIDGE_MODE_NONE;
volatile uint32_t bridgeBleSessionGen = 0;
bool wsBridgeHadClient = false;
uint8_t bridgePendingMode = BRIDGE_MODE_NONE;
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
static uint8_t bridgeUsbTxPending[1024];
static size_t bridgeUsbTxPendingLen = 0;
static size_t bridgeUsbTxPendingOff = 0;

static uint8_t bleBridgeTxPending[512];
static size_t bleBridgeTxPendingLen = 0;
static unsigned long bleBridgeTxRetryAtMs = 0;
static unsigned long bleBridgeCoalesceStartMs = 0;

inline const char* bridgeModeName(uint8_t m) {
  if (m == BRIDGE_MODE_UART) return "uart";
  if (m == BRIDGE_MODE_BLE) return "ble";
  if (m == BRIDGE_MODE_WS) return "ws";
  return "none";
}

inline bool isUartBridgeClaimed() {
  return (bridgeMode == BRIDGE_MODE_UART) ||
         (bridgePendingStart && bridgePendingMode == BRIDGE_MODE_UART);
}

#define CONSOLE_LOG_PRINT(...)   do { if (!isUartBridgeClaimed()) Serial.print(__VA_ARGS__); } while (0)
#define CONSOLE_LOG_PRINTLN(...) do { if (!isUartBridgeClaimed()) Serial.println(__VA_ARGS__); } while (0)
#define CONSOLE_LOG_PRINTF(...)  do { if (!isUartBridgeClaimed()) Serial.printf(__VA_ARGS__); } while (0)

// ===================== Session Auth =====================
String sessionToken = "";
bool littleFsMounted = false;

// ===================== Wi-Fi State =====================
struct WifiProfile {
  String ssid;
  String pass;
};
const size_t MAX_WIFI_PROFILES = 10;
std::vector<WifiProfile> savedWifiProfiles;
bool wifiAutoFallbackTried = false;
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
#ifndef SG_BLE_REQUIRE_ENCRYPTION
#define SG_BLE_REQUIRE_ENCRYPTION 1
#endif

bool bleInitialized = false;
volatile bool bleConnected = false;
volatile bool bleLinkEncrypted = false;
volatile uint16_t bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
volatile uint16_t bleNegotiatedMtu = 23;
volatile uint32_t bleSessionGen = 0;
volatile bool bleDisconnectedPendingCleanup = false;
// 仅当当前 BLE 连接句柄通过 token 鉴权后才允许读写桥接/接收主动通知（防止未授权对端或并发第二连接串用）
volatile uint16_t bleAuthorizedConnHandle = BLE_HS_CONN_HANDLE_NONE;
volatile uint32_t bleAuthorizedSessionGen = 0;
volatile uint16_t bridgeBleConnHandle = BLE_HS_CONN_HANDLE_NONE;
inline bool bleIsAuthorized() {
  return bleConnected && bleConnHandle != BLE_HS_CONN_HANDLE_NONE &&
         bleAuthorizedConnHandle == bleConnHandle && bleAuthorizedSessionGen == bleSessionGen;
}

NimBLEServer* bleServer = nullptr;
NimBLECharacteristic* bleTxChar = nullptr;
NimBLECharacteristic* bleRxChar = nullptr;
NimBLECharacteristic* bleBridgeTxChar = nullptr;
NimBLECharacteristic* bleBridgeRxChar = nullptr;
volatile bool bleBridgeSubscribed = false;

// 线程安全环形缓冲区：NimBLE 回调线程写，Arduino loop() 主线程读
static const size_t BLE_RING_SIZE = 32768;
uint8_t* bleRingBuf = nullptr;
volatile size_t bleRingHead = 0;
volatile size_t bleRingTail = 0;
portMUX_TYPE bleRxMux = portMUX_INITIALIZER_UNLOCKED;

// BLE 无线透传专用 RX 环形缓冲区（与 JSON 控制通道完全隔离）
static const size_t BLE_BRIDGE_RING_SIZE = 32768;
uint8_t* bleBridgeRingBuf = nullptr;
volatile size_t bleBridgeRingHead = 0;
volatile size_t bleBridgeRingTail = 0;
portMUX_TYPE bleBridgeRxMux = portMUX_INITIALIZER_UNLOCKED;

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
const int DEFAULT_KEY_HOLD_MS = 0;
const int DEFAULT_BEFORE_TYPE_DELAY_MS = 2000;

int charDelayMs = DEFAULT_CHAR_DELAY_MS;
int riskCharDelayMs = DEFAULT_RISK_CHAR_DELAY_MS;
int lineDelayMs = DEFAULT_LINE_DELAY_MS;
int lineStartDelayMs = DEFAULT_LINE_START_DELAY_MS;
int chunkSize = DEFAULT_CHUNK_SIZE;
int chunkDelayMs = DEFAULT_CHUNK_DELAY_MS;
int keyHoldMs = DEFAULT_KEY_HOLD_MS;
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
size_t typingCurrentLine = 1;
size_t typingCurrentCol = 0;
size_t typingTotalLines = 1;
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
bool keepAliveSuspendedByInput = false;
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
body{margin:0;padding:20px 14px;background:#0f172a;color:#e2e8f0;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI","Microsoft YaHei",Arial,sans-serif}.card{max-width:680px;margin:0 auto;background:#1e293b;border:1px solid #334155;border-radius:18px;padding:22px;box-shadow:0 20px 50px rgba(0,0,0,.35)}h1{margin:0 0 8px;font-size:22px;color:#fff}p{color:#94a3b8;line-height:1.6;font-size:14px}.field{margin-top:12px}label{display:block;color:#94a3b8;font-size:13px;margin-bottom:6px}input{width:100%;border:1px solid #475569;border-radius:10px;padding:11px;font-size:15px;outline:none;box-sizing:border-box;background:#0f172a;color:#fff}button,a{display:inline-block;margin-top:14px;margin-right:8px;border:none;border-radius:10px;padding:10px 16px;font-size:14px;font-weight:600;color:#fff;background:#2563eb;text-decoration:none;cursor:pointer}.secondary{background:#334155;color:#e2e8f0}.danger{background:#dc2626;color:#fff}.hint{margin-top:14px;color:#94a3b8;font-size:13px;line-height:1.8;background:#0f172a;border:1px dashed #475569;border-radius:12px;padding:12px}</style></head><body><div class="card"><h1>SG-DUCK Wi-Fi 配网</h1><p>开发板当前处于配网热点模式。保存 Wi-Fi 后，串口 / BLE 会输出新 IP。</p><form method="POST" action="/portal_save"><div class="field"><label>SSID（仅 2.4GHz）</label><input name="ssid" placeholder="输入 Wi-Fi 名称"></div><div class="field"><label>Wi-Fi 密码</label><input name="password" type="password" placeholder="输入 Wi-Fi 密码"></div><button type="submit">保存并连接</button><a class="secondary" href="/portal_scan">扫描 Wi-Fi</a></form><form method="POST" action="/portal_clear" style="display:inline"><button type="submit" class="danger">清空配置</button></form><div class="hint">配网热点名称与密码请在固件 <code>secrets.h</code> 中自定义。<br>ESP32-S3 仅支持 2.4GHz Wi-Fi，也可用蓝牙 BLE 5.0 或 USB 串口直接配网。<br><a class="secondary" href="https://github.com/xsgteamx/SG-DUCK" target="_blank" rel="noopener">GitHub 项目主页</a></div></div></body></html>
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
String sanitizeFsUploadName(const String& raw);
void processFrameTransferTimeouts();
String handleFrameOtaCommand(const String& type, JsonDocument& doc);
String handleFrameFsCommand(const String& type, JsonDocument& doc);
void startSetupPortal();
void stopSetupPortal();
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
String handleJsonCommand(JsonDocument& doc, bool fromSerial, bool fromBle);
String handleJsonCommandImpl(JsonDocument& doc, bool fromSerial, bool fromBle);
void initBleIfNeeded();
void applyRgbColor(uint8_t r, uint8_t g, uint8_t b);
uint32_t clampBridgeBaud(uint32_t baud);
String buildBridgeStatusJson(const char* msg = nullptr);
void enterSerialBridgeNow(uint8_t mode = BRIDGE_MODE_UART, bool notifyBleEvent = true);
void scheduleSerialBridgeStart(unsigned long delayMs = 45, uint8_t mode = BRIDGE_MODE_UART);
void stopSerialBridge(const char* reason = "bridge_stopped");
void processSerialBridge();
void resetFrameReceiver(struct FrameReceiver& rx);

// ===================== Helpers =====================
int clampInt(int value, int minValue, int maxValue) {
  if (value < minValue) return minValue;
  if (value > maxValue) return maxValue;
  return value;
}

bool isSafeRgbPin(int pin) {
  if (pin < 0 || pin > 48) return false;
  if (pin == 19 || pin == 20) return false; // ESP32-S3 USB OTG D-/D+
  if (pin >= 26 && pin <= 37) return false; // SPI Flash / OPI PSRAM
  return true;
}

String htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 16);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else if (c == '\'') out += "&#39;";
    else out += c;
  }
  return out;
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

// ---------- 会话 / 限流 / 常量时间比较 / 一次性 WS Bridge 令牌 ----------
String gCurrentRequestId = "";
unsigned long sessionExpiresAtMs = 0;
static const unsigned long SESSION_TTL_MS = 12UL * 3600UL * 1000UL;  // 服务端会话 12 小时过期
String wsBridgeToken = "";
unsigned long wsBridgeTokenExpiresAtMs = 0;
static const unsigned long WS_BRIDGE_TOKEN_TTL_MS = 30000UL;         // /bridge 一次性令牌 30 秒过期

String issueWsBridgeToken() {
  char buf[33];
  uint32_t r1 = esp_random();
  uint32_t r2 = esp_random();
  uint32_t r3 = esp_random();
  uint32_t r4 = esp_random();
  snprintf(buf, sizeof(buf), "%08lx%08lx%08lx%08lx",
           (unsigned long)r1, (unsigned long)r2, (unsigned long)r3, (unsigned long)r4);
  wsBridgeToken = String(buf);
  wsBridgeTokenExpiresAtMs = millis() + WS_BRIDGE_TOKEN_TTL_MS;
  if (wsBridgeTokenExpiresAtMs == 0) wsBridgeTokenExpiresAtMs = 1;
  return wsBridgeToken;
}

void consumeWsBridgeToken() {
  wsBridgeToken = "";
  wsBridgeTokenExpiresAtMs = 0;
}

const char* getActiveWsBridgeToken() {
  if (!secretsConfigValid || wsBridgeToken.length() == 0) return nullptr;
  if (wsBridgeTokenExpiresAtMs == 0 || (long)(millis() - wsBridgeTokenExpiresAtMs) >= 0) {
    consumeWsBridgeToken();
    return nullptr;
  }
  return wsBridgeToken.c_str();
}
uint8_t authFailCount = 0;
uint8_t authLockLevel = 0;
unsigned long authLockedUntilMs = 0;
unsigned long authLastFailMs = 0;

bool constantTimeEquals(const String& a, const String& b) {
  size_t la = a.length(), lb = b.length();
  if (la == 0 || lb == 0) return false;
  size_t n = la > lb ? la : lb;
  uint8_t diff = (la != lb) ? 1 : 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t ca = i < la ? (uint8_t)a[i] : 0;
    uint8_t cb = i < lb ? (uint8_t)b[i] : 0;
    diff |= (uint8_t)(ca ^ cb);
  }
  return diff == 0;
}

bool passwordMatches(const String& candidate) {
  return secretsConfigValid && constantTimeEquals(candidate, String(WEB_PASSWORD));
}

bool isAuthRateLimited() {
  unsigned long now = millis();
  if (authFailCount > 0 && authLastFailMs != 0 && (now - authLastFailMs) > 600000UL) {
    authFailCount = 0;
    authLockLevel = 0;
    authLockedUntilMs = 0;
  }
  return authLockedUntilMs != 0 && (long)(now - authLockedUntilMs) < 0;
}

void recordAuthFailure() {
  unsigned long now = millis();
  authLastFailMs = now ? now : 1;
  if (authFailCount < 255) authFailCount++;
  if (authFailCount >= 5) {
    unsigned long lockMs = 15000UL << authLockLevel;
    if (lockMs > 300000UL) lockMs = 300000UL;
    if (authLockLevel < 5) authLockLevel++;
    authLockedUntilMs = now + lockMs;
    if (authLockedUntilMs == 0) authLockedUntilMs = 1;
  }
}

void resetAuthFailures() {
  authFailCount = 0;
  authLockLevel = 0;
  authLockedUntilMs = 0;
  authLastFailMs = 0;
}

// 严格按 ';' 分段并精确匹配 Cookie 名称，避免 FAKE_ESP32_AUTH=xxx 之类的子串误匹配
String extractCookieValue(const String& header, const char* name) {
  String key = String(name) + "=";
  int len = (int)header.length();
  int pos = 0;
  while (pos < len) {
    int end = header.indexOf(';', pos);
    if (end < 0) end = len;
    String part = header.substring(pos, end);
    part.trim();
    if (part.startsWith(key)) return part.substring(key.length());
    pos = end + 1;
  }
  return "";
}

bool isAuthenticated() {
  if (!secretsConfigValid || sessionToken.length() != 32) return false;
  if ((long)(millis() - sessionExpiresAtMs) >= 0) {
    sessionToken = "";
    sessionExpiresAtMs = 0;
    return false;
  }
  if (!server.hasHeader("Cookie")) return false;
  return constantTimeEquals(extractCookieValue(server.header("Cookie"), "ESP32_AUTH"), sessionToken);
}

// HTTP 鉴权：会话 Cookie 或 X-Auth-Token 请求头（不再接受 URL ?token=，避免口令进入 URL/代理日志）
bool isHttpTokenAuthorized() {
  if (isAuthenticated()) return true;
  if (!secretsConfigValid) return false;
  if (!server.hasHeader("X-Auth-Token")) return false;
  if (isAuthRateLimited()) return false;
  if (passwordMatches(server.header("X-Auth-Token"))) {
    resetAuthFailures();
    return true;
  }
  recordAuthFailure();
  return false;
}

// ---------- OTA 可选完整性 / 独立口令 ----------
static mbedtls_sha256_context otaShaCtx;
static bool otaShaActive = false;
static uint8_t otaShaExpected[32];

static void otaShaAbort() {
  if (otaShaActive) {
    mbedtls_sha256_free(&otaShaCtx);
    otaShaActive = false;
  }
}

static bool otaHexNibble(char c, uint8_t& v) {
  if (c >= '0' && c <= '9') { v = (uint8_t)(c - '0'); return true; }
  if (c >= 'a' && c <= 'f') { v = (uint8_t)(c - 'a' + 10); return true; }
  if (c >= 'A' && c <= 'F') { v = (uint8_t)(c - 'A' + 10); return true; }
  return false;
}

static bool otaShaBeginFromHex(const String& hex) {
  if (hex.length() != 64) return false;
  uint8_t tmp[32];
  for (int i = 0; i < 32; i++) {
    uint8_t hi, lo;
    if (!otaHexNibble(hex[i * 2], hi) || !otaHexNibble(hex[i * 2 + 1], lo)) return false;
    tmp[i] = (uint8_t)((hi << 4) | lo);
  }
  otaShaAbort();
  memcpy(otaShaExpected, tmp, sizeof(tmp));
  mbedtls_sha256_init(&otaShaCtx);
  mbedtls_sha256_starts(&otaShaCtx, 0);
  otaShaActive = true;
  return true;
}

static void otaShaUpdate(const uint8_t* data, size_t len) {
  if (otaShaActive && data && len) mbedtls_sha256_update(&otaShaCtx, data, len);
}

// 未提供期望哈希时返回 true（向后兼容）；提供但不匹配返回 false
static bool otaShaVerifyAndFinish() {
  if (!otaShaActive) return true;
  uint8_t out[32];
  mbedtls_sha256_finish(&otaShaCtx, out);
  mbedtls_sha256_free(&otaShaCtx);
  otaShaActive = false;
  uint8_t diff = 0;
  for (int i = 0; i < 32; i++) diff |= (uint8_t)(out[i] ^ otaShaExpected[i]);
  return diff == 0;
}

static bool otaPasswordOk(const String& supplied) {
  if (strlen(OTA_PASSWORD) == 0) return true;
  return constantTimeEquals(supplied, String(OTA_PASSWORD));
}

bool canAccessPortal() {
  if (setupPortalActive && WiFi.status() != WL_CONNECTED) return true;
  return isAuthenticated();
}

static bool originMatchesBase(const String& origin, const String& base) {
  if (origin == base) return true;
  String prefix = base + ":";
  if (!origin.startsWith(prefix)) return false;
  String port = origin.substring(prefix.length());
  if (!port.length() || port.length() > 5) return false;
  for (size_t i = 0; i < port.length(); i++) {
    if (port[i] < '0' || port[i] > '9') return false;
  }
  return true;
}

// 精确 Origin allowlist：GitHub Pages 控制台 / 本机回环 / 设备自身地址 / 编译期额外 Origin
bool isAllowedCorsOrigin(const String& origin) {
  if (!origin.length()) return false;
  if (origin == "https://xsgteamx.github.io") return true;
  static const char* const bases[] = {
    "http://localhost", "https://localhost", "http://127.0.0.1", "https://127.0.0.1", "http://192.168.4.1"
  };
  for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
    if (originMatchesBase(origin, String(bases[i]))) return true;
  }
  if (WiFi.status() == WL_CONNECTED && originMatchesBase(origin, "http://" + WiFi.localIP().toString())) return true;
  if (mdnsHost.length() && originMatchesBase(origin, "http://" + mdnsHost + ".local")) return true;
  if (strlen(EXTRA_ALLOWED_ORIGIN) > 0 && origin == EXTRA_ALLOWED_ORIGIN) return true;
  return false;
}

bool addCorsHeaders() {
  if (!server.hasHeader("Origin")) return false;
  String origin = server.header("Origin");
  if (!isAllowedCorsOrigin(origin)) return false;
  server.sendHeader("Access-Control-Allow-Origin", origin);
  server.sendHeader("Vary", "Origin");
  server.sendHeader("Access-Control-Allow-Methods", "POST, GET, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type, X-Auth-Token, X-Firmware-SHA256, X-OTA-Password");
  if (server.hasHeader("Access-Control-Request-Private-Network") &&
      server.header("Access-Control-Request-Private-Network") == "true") {
    server.sendHeader("Access-Control-Allow-Private-Network", "true");
  }
  return true;
}

void sendHttpJson(const String& json, int code = 200) {
  addCorsHeaders();
  server.send(code, "application/json; charset=utf-8", json);
}

void sendHttpOptions() {
  if (server.hasHeader("Origin") && !isAllowedCorsOrigin(server.header("Origin"))) {
    server.send(403, "text/plain; charset=utf-8", "Forbidden origin");
    return;
  }
  addCorsHeaders();
  server.send(204);
}

String serializeResponse(JsonDocument& doc) {
  doc["firmware"] = FIRMWARE_VERSION;
  if (gCurrentRequestId.length()) doc["requestId"] = gCurrentRequestId;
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
  if (toSerial && !isUartBridgeClaimed()) Serial.println(line);
  if (toBle && bleConnected && bleIsAuthorized()) sendBleLine(line);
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

  // 2.5) 串口/蓝牙/Wi-Fi 透传模式：有线翠绿呼吸 / BLE 或 WS 青蓝呼吸，数据流动时亮闪
  if (bridgeActive) {
    bool activeFlow = (now - bridgeLastActivityMs) < 140;
    if (bridgeMode == BRIDGE_MODE_BLE || bridgeMode == BRIDGE_MODE_WS) {
      if (activeFlow) {
        applyRgbColor(140, 220, 255);
      } else {
        uint16_t phase = (now / 8) % 512;
        uint8_t v = phase < 256 ? (uint8_t)phase : (uint8_t)(511 - phase);
        if (v < 45) v = 45;
        applyRgbColor(0, (uint8_t)(v * 3 / 4), v);
      }
    } else if (activeFlow) {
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

void bleBridgeClearRx() {
  portENTER_CRITICAL(&bleBridgeRxMux);
  bleBridgeRingHead = 0;
  bleBridgeRingTail = 0;
  portEXIT_CRITICAL(&bleBridgeRxMux);
}

void bleBridgePushRxBytes(const uint8_t* data, size_t len) {
  if (!bleBridgeRingBuf || !data || len == 0) return;
  portENTER_CRITICAL(&bleBridgeRxMux);
  for (size_t i = 0; i < len; i++) {
    size_t nextHead = (bleBridgeRingHead + 1) % BLE_BRIDGE_RING_SIZE;
    if (nextHead == bleBridgeRingTail) {
      bleBridgeRingTail = (bleBridgeRingTail + 1) % BLE_BRIDGE_RING_SIZE;
    }
    bleBridgeRingBuf[bleBridgeRingHead] = data[i];
    bleBridgeRingHead = nextHead;
  }
  portEXIT_CRITICAL(&bleBridgeRxMux);
}

size_t bleBridgePopRxBytes(uint8_t* dst, size_t maxLen) {
  if (!bleBridgeRingBuf || !dst || maxLen == 0) return 0;
  size_t count = 0;
  portENTER_CRITICAL(&bleBridgeRxMux);
  while (count < maxLen && bleBridgeRingTail != bleBridgeRingHead) {
    dst[count++] = bleBridgeRingBuf[bleBridgeRingTail];
    bleBridgeRingTail = (bleBridgeRingTail + 1) % BLE_BRIDGE_RING_SIZE;
  }
  portEXIT_CRITICAL(&bleBridgeRxMux);
  return count;
}

class SGServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo) override {
    uint16_t newHandle = connInfo.getConnHandle();
    // 单连接模型：已有活跃连接时拒绝第二个对端，避免会话/句柄被抢占串用
    if (bleConnected && bleConnHandle != BLE_HS_CONN_HANDLE_NONE && bleConnHandle != newHandle) {
      pServer->disconnect(newHandle);
      CONSOLE_LOG_PRINTF("BLE extra connection rejected, handle=%u\n", (unsigned)newHandle);
      return;
    }
    bleSessionGen++;
    bleConnected = true;
    bleLinkEncrypted = connInfo.isEncrypted();
    bleBridgeSubscribed = false;
    bleAuthorizedConnHandle = BLE_HS_CONN_HANDLE_NONE;
    bleAuthorizedSessionGen = 0;
    bridgeBleConnHandle = BLE_HS_CONN_HANDLE_NONE;
    bleConnHandle = newHandle;
    bleNegotiatedMtu = pServer->getPeerMTU(bleConnHandle);
    // 请求低连接间隔并设置 6s 监督超时，避免 Wi-Fi 信道扫描期间断连
    pServer->updateConnParams(bleConnHandle, 6, 12, 0, 600);
    CONSOLE_LOG_PRINTF("BLE connected, handle=%u, mtu=%u, encrypted=%d\n",
                       bleConnHandle, bleNegotiatedMtu, (int)bleLinkEncrypted);
  }

  void onDisconnect(NimBLEServer* pServer, NimBLEConnInfo& connInfo, int reason) override {
    // 忽略被拒绝的第二连接触发的断连事件，避免误清理合法会话
    if (connInfo.getConnHandle() != bleConnHandle) return;
    bleSessionGen++;
    bleConnected = false;
    bleLinkEncrypted = false;
    bleBridgeSubscribed = false;
    bleAuthorizedConnHandle = BLE_HS_CONN_HANDLE_NONE;
    bleAuthorizedSessionGen = 0;
    bridgeBleConnHandle = BLE_HS_CONN_HANDLE_NONE;
    bleConnHandle = BLE_HS_CONN_HANDLE_NONE;
    bleNegotiatedMtu = 23;
    if (bridgeMode == BRIDGE_MODE_BLE) {
      bridgeMode = BRIDGE_MODE_NONE;
      bridgeActive = false;
    }
    bleDisconnectedPendingCleanup = true;
    sgBleHidResetState();
    CONSOLE_LOG_PRINTF("BLE disconnected, reason=%d\n", reason);
    if (bleEnabled) {
      NimBLEDevice::startAdvertising();
    }
  }

  void onMTUChange(uint16_t MTU, NimBLEConnInfo& connInfo) override {
    if (connInfo.getConnHandle() != bleConnHandle) return;
    bleNegotiatedMtu = MTU;
    CONSOLE_LOG_PRINTF("BLE MTU updated: %u\n", MTU);
  }

  void onAuthenticationComplete(NimBLEConnInfo& connInfo) override {
    if (connInfo.getConnHandle() != bleConnHandle) return;
    if (connInfo.isEncrypted()) {
      bleLinkEncrypted = true;
      CONSOLE_LOG_PRINTF("BLE link encrypted & authenticated, handle=%u\n", bleConnHandle);
    } else {
      bleLinkEncrypted = false;
      CONSOLE_LOG_PRINTF("BLE authentication incomplete/unencrypted, handle=%u\n", bleConnHandle);
#if SG_BLE_REQUIRE_ENCRYPTION
      if (bleServer) {
        bleServer->disconnect(bleConnHandle);
      }
#endif
    }
  }
};

class SGRxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    if (connInfo.getConnHandle() != bleConnHandle) return;
#if SG_BLE_REQUIRE_ENCRYPTION
    if (!connInfo.isEncrypted()) {
      CONSOLE_LOG_PRINTF("BLE RX rejected: unencrypted link handle=%u\n", connInfo.getConnHandle());
      return;
    }
    bleLinkEncrypted = true;
#endif
    std::string val = pCharacteristic->getValue();
    if (!val.empty()) {
      blePushRxBytes(reinterpret_cast<const uint8_t*>(val.data()), val.size());
    }
  }
};

class SGBridgeRxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override {
    // 原始桥接数据必须来自已授权且已加密的当前连接句柄，且与桥接会话绑定
    if (!bleConnected || bridgeMode != BRIDGE_MODE_BLE || bleSessionGen != bridgeBleSessionGen) return;
    if (connInfo.getConnHandle() != bridgeBleConnHandle || bridgeBleConnHandle != bleAuthorizedConnHandle) return;
#if SG_BLE_REQUIRE_ENCRYPTION
    if (!connInfo.isEncrypted()) return;
#endif
    std::string val = pCharacteristic->getValue();
    if (!val.empty()) {
      bleBridgePushRxBytes(reinterpret_cast<const uint8_t*>(val.data()), val.size());
    }
  }
};

class SGBridgeTxCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo, uint16_t subValue) override {
    (void)pCharacteristic;
    if (connInfo.getConnHandle() != bleConnHandle) return;
#if SG_BLE_REQUIRE_ENCRYPTION
    if (subValue != 0 && !connInfo.isEncrypted()) {
      bleBridgeSubscribed = false;
      CONSOLE_LOG_PRINTF("BLE bridge subscribe rejected: unencrypted link handle=%u\n", connInfo.getConnHandle());
      return;
    }
#endif
    bleBridgeSubscribed = (subValue != 0);
    CONSOLE_LOG_PRINTF("BLE bridge TX subscribed=%u\n", (unsigned)subValue);
  }
};

static SGServerCallbacks sgBleServerCallbacks;
static SGRxCallbacks sgBleRxCallbacks;
static SGBridgeRxCallbacks sgBleBridgeRxCallbacks;
static SGBridgeTxCallbacks sgBleBridgeTxCallbacks;

void initBleIfNeeded() {
  if (!bleEnabled || bleInitialized) return;
  if (bleMode == "hid") {
    NimBLEDevice::init(DEVICE_NAME);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    bleServer = NimBLEDevice::createServer();
    bleServer->setCallbacks(&sgBleServerCallbacks);
    sgBleHidInitOnServer(bleServer, DEVICE_NAME);
    bleInitialized = true;
    Serial.println("BLE 5.0 HID (Keyboard+Mouse+Media) advertising started.");
    return;
  }
  if (!bleRingBuf) {
    bleRingBuf = (uint8_t*)allocBigBuffer(BLE_RING_SIZE);
    if (!bleRingBuf) {
      Serial.println("BLE ring buffer alloc failed.");
      return;
    }
  }
  if (!bleBridgeRingBuf) {
    bleBridgeRingBuf = (uint8_t*)allocBigBuffer(BLE_BRIDGE_RING_SIZE);
    if (!bleBridgeRingBuf) {
      Serial.println("BLE bridge ring buffer alloc failed.");
      return;
    }
  }

  NimBLEDevice::init(DEVICE_NAME);
  NimBLEDevice::setMTU(517);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
#if SG_BLE_REQUIRE_ENCRYPTION
  // 开启 LE Secure Connections + Bonding（Just Works 无屏配对，首次连接触发系统配对弹窗并加密链路）
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
#endif

  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(&sgBleServerCallbacks);

  NimBLEService* svc = bleServer->createService(BLE_SERVICE_UUID);
  bleTxChar = svc->createCharacteristic(BLE_CHAR_TX_UUID, NIMBLE_PROPERTY::NOTIFY);
#if SG_BLE_REQUIRE_ENCRYPTION
  bleRxChar = svc->createCharacteristic(BLE_CHAR_RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC);
#else
  bleRxChar = svc->createCharacteristic(BLE_CHAR_RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
#endif
  bleRxChar->setCallbacks(&sgBleRxCallbacks);
  bleBridgeTxChar = svc->createCharacteristic(BLE_BRIDGE_TX_UUID, NIMBLE_PROPERTY::NOTIFY);
  bleBridgeTxChar->setCallbacks(&sgBleBridgeTxCallbacks);
#if SG_BLE_REQUIRE_ENCRYPTION
  bleBridgeRxChar = svc->createCharacteristic(BLE_BRIDGE_RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::WRITE_ENC);
#else
  bleBridgeRxChar = svc->createCharacteristic(BLE_BRIDGE_RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
#endif
  bleBridgeRxChar->setCallbacks(&sgBleBridgeRxCallbacks);
  svc->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(BLE_SERVICE_UUID);
  adv->setName(DEVICE_NAME);
  adv->enableScanResponse(true);
  adv->start();

  bleInitialized = true;
#if SG_BLE_REQUIRE_ENCRYPTION
  Serial.println("BLE 5.0 (NimBLE NUS, encrypted+bonded) advertising started.");
#else
  Serial.println("BLE 5.0 (NimBLE NUS) advertising started.");
#endif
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
#if SG_BLE_REQUIRE_ENCRYPTION
  if (!bleLinkEncrypted) return;
#endif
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
    bleTxChar->notify(ptr + offset, n, bleConnHandle);
    offset += n;
    if (offset < total) {
      delay(10);
    }
  }
}

// ===================== Wi-Fi =====================
void persistWifiProfiles() {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (size_t i = 0; i < savedWifiProfiles.size() && i < MAX_WIFI_PROFILES; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["s"] = savedWifiProfiles[i].ssid;
    o["p"] = savedWifiProfiles[i].pass;
  }
  String jsonStr;
  serializeJson(doc, jsonStr);

  if (!savedWifiProfiles.empty()) {
    savedWifiSsid = savedWifiProfiles[0].ssid;
    savedWifiPass = savedWifiProfiles[0].pass;
  } else {
    savedWifiSsid = "";
    savedWifiPass = "";
  }

  prefs.begin("wifi", false);
  prefs.putString("ssid", savedWifiSsid);
  prefs.putString("pass", savedWifiPass);
  prefs.putString("profiles", jsonStr);
  prefs.end();
}

void loadWifiConfig() {
  savedWifiProfiles.clear();
  prefs.begin("wifi", true);
  savedWifiSsid = prefs.getString("ssid", "");
  savedWifiPass = prefs.getString("pass", "");
  String profilesJson = prefs.getString("profiles", "");
  prefs.end();

  if (profilesJson.length()) {
    JsonDocument doc;
    if (!deserializeJson(doc, profilesJson) && doc.is<JsonArray>()) {
      for (JsonObject o : doc.as<JsonArray>()) {
        String s = o["s"] | "";
        String p = o["p"] | "";
        if (!s.length()) continue;
        bool dup = false;
        for (const auto& existing : savedWifiProfiles) {
          if (existing.ssid == s) { dup = true; break; }
        }
        if (!dup && savedWifiProfiles.size() < MAX_WIFI_PROFILES) {
          savedWifiProfiles.push_back({s, p});
        }
      }
    }
  }

  // 兼容旧版单组 NVS 升级：若旧 ssid 不在列表里，自动迁入首位
  if (savedWifiSsid.length()) {
    bool found = false;
    for (const auto& existing : savedWifiProfiles) {
      if (existing.ssid == savedWifiSsid) { found = true; break; }
    }
    if (!found) {
      savedWifiProfiles.insert(savedWifiProfiles.begin(), {savedWifiSsid, savedWifiPass});
      if (savedWifiProfiles.size() > MAX_WIFI_PROFILES) savedWifiProfiles.resize(MAX_WIFI_PROFILES);
      persistWifiProfiles();
    }
  } else if (!savedWifiProfiles.empty()) {
    savedWifiSsid = savedWifiProfiles[0].ssid;
    savedWifiPass = savedWifiProfiles[0].pass;
  }

  Serial.print("Saved Wi-Fi SSID: ");
  Serial.print(savedWifiSsid.length() ? savedWifiSsid : "(empty)");
  Serial.print(" | profiles=");
  Serial.println((unsigned)savedWifiProfiles.size());
}

void saveWifiConfig(const String& ssid, const String& pass) {
  if (!ssid.length()) return;
  for (auto it = savedWifiProfiles.begin(); it != savedWifiProfiles.end(); ++it) {
    if (it->ssid == ssid) {
      savedWifiProfiles.erase(it);
      break;
    }
  }
  savedWifiProfiles.insert(savedWifiProfiles.begin(), {ssid, pass});
  if (savedWifiProfiles.size() > MAX_WIFI_PROFILES) {
    savedWifiProfiles.resize(MAX_WIFI_PROFILES);
  }
  persistWifiProfiles();
}

bool findWifiProfilePass(const String& ssid, String& outPass) {
  for (const auto& item : savedWifiProfiles) {
    if (item.ssid == ssid) {
      outPass = item.pass;
      return true;
    }
  }
  return false;
}

bool removeWifiProfile(const String& ssid) {
  bool removed = false;
  for (auto it = savedWifiProfiles.begin(); it != savedWifiProfiles.end(); ++it) {
    if (it->ssid == ssid) {
      savedWifiProfiles.erase(it);
      removed = true;
      break;
    }
  }
  if (removed) {
    persistWifiProfiles();
  }
  return removed;
}

void clearWifiConfig() {
  savedWifiProfiles.clear();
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
  keyHoldMs = DEFAULT_KEY_HOLD_MS;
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
  usbProfile = "standard";
  usbVid = 0;
  usbPid = 0;
  usbManufacturer = "";
  usbProduct = "";
  usbSerialNum = "";
  bleMode = "nus";
  hidTarget = "usb";
  autoFixCapsLock = true;
  hidLedChannelEnabled = false;
  mdnsHost = "sgduck";
  wolDefaultMac = "";
  webhookUrl = "";
  webhookMethod = "POST";
  webhookBody = "{\"source\":\"sg_duck\",\"event\":\"trigger\"}";
  buttonShortAction = "keepalive";
  encPassword = "";
}

void loadAppSettings() {
  prefs.begin("app", true);
  charDelayMs = clampInt(prefs.getInt("charDelay", DEFAULT_CHAR_DELAY_MS), 0, 800);
  riskCharDelayMs = clampInt(prefs.getInt("riskDelay", DEFAULT_RISK_CHAR_DELAY_MS), 0, 1000);
  lineDelayMs = clampInt(prefs.getInt("lineDelay", DEFAULT_LINE_DELAY_MS), 0, 2000);
  lineStartDelayMs = clampInt(prefs.getInt("lineStart", DEFAULT_LINE_START_DELAY_MS), 0, 1000);
  chunkSize = clampInt(prefs.getInt("chunkSize", DEFAULT_CHUNK_SIZE), 1, 240);
  chunkDelayMs = clampInt(prefs.getInt("chunkDelay", DEFAULT_CHUNK_DELAY_MS), 0, 1000);
  keyHoldMs = clampInt(prefs.getInt("keyHold", DEFAULT_KEY_HOLD_MS), 0, 80);
  beforeTypeDelayMs = clampInt(prefs.getInt("startDelay", DEFAULT_BEFORE_TYPE_DELAY_MS), 1000, 30000);
  keepAliveEnabled = prefs.getBool("kaEnabled", DEFAULT_KEEP_ALIVE_ENABLED);
  unsigned long intervalSeconds = prefs.getULong("kaInterval", DEFAULT_KEEP_ALIVE_INTERVAL_MS / 1000UL);
  intervalSeconds = (unsigned long)clampInt((int)intervalSeconds, 10, 86400);
  keepAliveIntervalMs = intervalSeconds * 1000UL;
  keepAliveAction = prefs.getString("kaAction", DEFAULT_KEEP_ALIVE_ACTION);
  bleEnabled = prefs.getBool("bleEnabled", DEFAULT_BLE_ENABLED);
  rgbEnabled = prefs.getBool("rgbEnabled", DEFAULT_RGB_ENABLED);
  rgbPin = clampInt(prefs.getInt("rgbPin", DEFAULT_RGB_PIN), 0, 48);
  if (!isSafeRgbPin(rgbPin)) rgbPin = DEFAULT_RGB_PIN;
  rgbBrightness = clampInt(prefs.getInt("rgbBright", DEFAULT_RGB_BRIGHTNESS), 0, 255);
  bridgeBaud = clampBridgeBaud(prefs.getULong("brBaud", DEFAULT_BRIDGE_BAUD));
  bridgeAutoStart = prefs.getBool("brAuto", false);
  usbProfile = prefs.getString("usbProf", "standard");
  if (usbProfile != "standard" && usbProfile != "midi" && usbProfile != "stealth") usbProfile = "standard";
  usbVid = (uint16_t)prefs.getUShort("usbVid", 0);
  usbPid = (uint16_t)prefs.getUShort("usbPid", 0);
  usbManufacturer = prefs.getString("usbMfg", "");
  usbProduct = prefs.getString("usbProd", "");
  usbSerialNum = prefs.getString("usbSer", "");
  bleMode = prefs.getString("bleMode", "nus");
  if (bleMode != "nus" && bleMode != "hid") bleMode = "nus";
  hidTarget = prefs.getString("hidTgt", "usb");
  if (hidTarget != "usb" && hidTarget != "ble" && hidTarget != "both") hidTarget = "usb";
  autoFixCapsLock = prefs.getBool("fixCaps", true);
  hidLedChannelEnabled = prefs.getBool("ledChan", false);
  mdnsHost = prefs.getString("mdnsHost", "sgduck");
  if (!mdnsHost.length()) mdnsHost = "sgduck";
  wolDefaultMac = prefs.getString("wolMac", "");
  webhookUrl = prefs.getString("whUrl", "");
  webhookMethod = prefs.getString("whMeth", "POST");
  webhookBody = prefs.getString("whBody", "{\"source\":\"sg_duck\",\"event\":\"trigger\"}");
  buttonShortAction = prefs.getString("btnAct", "keepalive");
  if (buttonShortAction != "keepalive" && buttonShortAction != "wol" && buttonShortAction != "webhook") {
    buttonShortAction = "keepalive";
  }
  encPassword = prefs.getString("encPass", "");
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
  prefs.putInt("keyHold", keyHoldMs);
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
  prefs.putString("usbProf", usbProfile);
  prefs.putUShort("usbVid", usbVid);
  prefs.putUShort("usbPid", usbPid);
  prefs.putString("usbMfg", usbManufacturer);
  prefs.putString("usbProd", usbProduct);
  prefs.putString("usbSer", usbSerialNum);
  prefs.putString("bleMode", bleMode);
  prefs.putString("hidTgt", hidTarget);
  prefs.putBool("fixCaps", autoFixCapsLock);
  prefs.putBool("ledChan", hidLedChannelEnabled);
  prefs.putString("mdnsHost", mdnsHost);
  prefs.putString("wolMac", wolDefaultMac);
  prefs.putString("whUrl", webhookUrl);
  prefs.putString("whMeth", webhookMethod);
  prefs.putString("whBody", webhookBody);
  prefs.putString("btnAct", buttonShortAction);
  prefs.putString("encPass", encPassword);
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
      if (buttonShortAction == "wol" && wolDefaultMac.length()) {
        bool ok = sgSendWakeOnLan(wolDefaultMac);
        JsonDocument res;
        res["ok"] = ok;
        res["type"] = "wol_send";
        res["mac"] = wolDefaultMac;
        res["msg"] = ok ? "button_wol_sent" : "button_wol_failed";
        notifyChannels(serializeResponse(res), true, true);
        return;
      }
      if (buttonShortAction == "webhook" && webhookUrl.length()) {
        String resp;
        int code = sgTriggerWebhook(webhookUrl, webhookMethod, webhookBody, &resp);
        JsonDocument res;
        res["ok"] = (code >= 200 && code < 400);
        res["type"] = "webhook_trigger";
        res["code"] = code;
        res["msg"] = "button_webhook_triggered";
        notifyChannels(serializeResponse(res), true, true);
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
    } else if (!wasLong && !bridgeActive && usbCdcRuntimeEnabled && heldMs >= RESET_BUTTON_BRIDGE_MIN_MS && heldMs <= RESET_BUTTON_BRIDGE_MAX_MS) {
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
  res["bridgeMode"] = bridgeModeName(bridgeMode);
  res["bridgePendingStart"] = bridgePendingStart;
  res["bridgeBaud"] = bridgeBaud;
  res["bridgeAutoStart"] = bridgeAutoStart;
  res["usbCdcConnected"] = usbCdcRuntimeEnabled ? (bool)USBSerial : false;
  res["bleConnected"] = (bool)bleConnected;
  res["bleBridgeSubscribed"] = (bool)bleBridgeSubscribed;
  res["bridgeUartToUsbBytes"] = bridgeUartToUsbBytes;
  res["bridgeUsbToUartBytes"] = bridgeUsbToUartBytes;
  res["bridgeUptimeSec"] = bridgeActive ? ((millis() - bridgeStartedAtMs) / 1000UL) : 0;
  return serializeResponse(res);
}

void enterSerialBridgeNow(uint8_t mode, bool notifyBleEvent) {
  if (!usbCdcRuntimeEnabled) {
    bridgePendingStart = false;
    bridgePendingMode = BRIDGE_MODE_NONE;
    return;
  }
  if (mode == BRIDGE_MODE_NONE) mode = BRIDGE_MODE_UART;
  if (mode == BRIDGE_MODE_BLE && (!bleInitialized || !bleConnected || !bleIsAuthorized() || bleMode != "nus" || !bleBridgeTxChar || !bleBridgeRxChar)) {
    bridgePendingStart = false;
    bridgePendingMode = BRIDGE_MODE_NONE;
    return;
  }

  if (mode == BRIDGE_MODE_UART) {
    if (isTypingBusy()) stopTypingTask(false, true, nullptr, nullptr);
    if (isMacroBusy()) stopMacroTask(false, true, nullptr, nullptr);
    hidOutKeyReleaseAll();
    hidOutMouseRelease(MOUSE_ALL);

    resetFrameReceiver(serialRx);
    Serial.flush();
    delay(5);
    if (bridgeBaud != CONSOLE_UART_BAUD) {
      Serial.updateBaudRate(bridgeBaud);
    }
    while (Serial.available() > 0) Serial.read();
  } else {
    if (!bleBridgeRingBuf) {
      bleBridgeRingBuf = (uint8_t*)allocBigBuffer(BLE_BRIDGE_RING_SIZE);
    }
    bleBridgeClearRx();
    bleBridgeTxPendingLen = 0;
    bleBridgeTxRetryAtMs = 0;
    bleBridgeCoalesceStartMs = 0;
  }
  while (USBSerial.available() > 0) USBSerial.read();

  bridgePendingStart = false;
  bridgePendingMode = BRIDGE_MODE_NONE;
  bridgeUsbTxPendingLen = 0;
  bridgeUsbTxPendingOff = 0;
  bridgeBleSessionGen = (mode == BRIDGE_MODE_BLE) ? bleSessionGen : 0;
  wsBridgeHadClient = (mode == BRIDGE_MODE_WS) ? sgWsHasActiveBridge() : false;
  bridgeBleConnHandle = (mode == BRIDGE_MODE_BLE) ? bleAuthorizedConnHandle : BLE_HS_CONN_HANDLE_NONE;
  bridgeMode = mode;
  bridgeActive = true;
  bridgeUartToUsbBytes = 0;
  bridgeUsbToUartBytes = 0;
  bridgeStartedAtMs = millis();
  bridgeLastActivityMs = bridgeStartedAtMs;
  bridgeLastUartRxMs = 0;
  bridgeExitMatchLen = 0;
  bridgeExitMatchStartMs = 0;

  if (notifyBleEvent && bleConnected && bleIsAuthorized()) {
    const char* ev = (mode == BRIDGE_MODE_BLE) ? "ble_bridge_started" : ((mode == BRIDGE_MODE_WS) ? "ws_bridge_started" : "bridge_started");
    sendBleLine(buildBridgeStatusJson(ev));
  }
}

void scheduleSerialBridgeStart(unsigned long delayMs, uint8_t mode) {
  bridgePendingStart = true;
  bridgePendingMode = (mode == BRIDGE_MODE_NONE) ? BRIDGE_MODE_UART : mode;
  bridgePendingStartAtMs = millis() + delayMs;
}

void stopSerialBridge(const char* reason) {
  if (!bridgeActive && !bridgePendingStart && bridgeMode == BRIDGE_MODE_NONE) return;
  bool wasUart = (bridgeMode == BRIDGE_MODE_UART) ||
                 (bridgePendingStart && bridgePendingMode == BRIDGE_MODE_UART);
  bool wasWs = (bridgeMode == BRIDGE_MODE_WS) ||
               (bridgePendingStart && bridgePendingMode == BRIDGE_MODE_WS);
  bridgeActive = false;
  bridgeMode = BRIDGE_MODE_NONE;
  bridgeBleSessionGen = 0;
  wsBridgeHadClient = false;
  bridgeBleConnHandle = BLE_HS_CONN_HANDLE_NONE;
  consumeWsBridgeToken();
  bridgePendingStart = false;
  bridgePendingMode = BRIDGE_MODE_NONE;
  bridgeExitMatchLen = 0;
  bridgeUsbTxPendingLen = 0;
  bridgeUsbTxPendingOff = 0;
  bleBridgeClearRx();
  bleBridgeTxPendingLen = 0;
  bleBridgeTxRetryAtMs = 0;
  bleBridgeCoalesceStartMs = 0;

  if (wasWs) {
    sgWsCloseBridgeClients();
  }
  if (wasUart) {
    Serial.flush();
    delay(5);
    Serial.updateBaudRate(CONSOLE_UART_BAUD);
    while (Serial.available() > 0) Serial.read();
    resetFrameReceiver(serialRx);
  }

  String payload = buildBridgeStatusJson(reason ? reason : "bridge_stopped");
  if (bleConnected && bleIsAuthorized()) {
    sendBleLine(payload);
  }
}

bool bridgeFlushUsbTxPending(unsigned long nowMs) {
  if (bridgeUsbTxPendingOff >= bridgeUsbTxPendingLen) {
    bridgeUsbTxPendingLen = 0;
    bridgeUsbTxPendingOff = 0;
    return true;
  }
  if (!usbCdcRuntimeEnabled || !(bool)USBSerial) return false;
  size_t rem = bridgeUsbTxPendingLen - bridgeUsbTxPendingOff;
  size_t written = USBSerial.write(bridgeUsbTxPending + bridgeUsbTxPendingOff, rem);
  bridgeUartToUsbBytes += written;
  if (written > 0) {
    bridgeUsbTxPendingOff += written;
    bridgeLastActivityMs = nowMs;
  }
  if (bridgeUsbTxPendingOff >= bridgeUsbTxPendingLen) {
    bridgeUsbTxPendingLen = 0;
    bridgeUsbTxPendingOff = 0;
    return true;
  }
  return false;
}

void bridgeWriteToUsb(const uint8_t* data, size_t len, unsigned long nowMs) {
  if (!data || len == 0 || !usbCdcRuntimeEnabled || !(bool)USBSerial) return;
  size_t written = USBSerial.write(data, len);
  bridgeUartToUsbBytes += written;
  if (written > 0) bridgeLastActivityMs = nowMs;
  if (written < len) {
    size_t rem = len - written;
    if (rem > sizeof(bridgeUsbTxPending)) rem = sizeof(bridgeUsbTxPending);
    memcpy(bridgeUsbTxPending, data + written, rem);
    bridgeUsbTxPendingLen = rem;
    bridgeUsbTxPendingOff = 0;
  }
}

void bridgeFlushExitBufToUsb() {
  if (bridgeExitMatchLen == 0) return;
  bridgeWriteToUsb(bridgeExitBuf, bridgeExitMatchLen, millis());
  bridgeExitMatchLen = 0;
}

// Core 1 同步清理跨核 BLE 断连/换代残留，避免旧断连标志误杀新会话的 BLE 透传
void syncBleSessionCleanup() {
  static uint32_t lastHandledBleGen = 0;
  uint32_t curGen = bleSessionGen;
  bool pending = bleDisconnectedPendingCleanup;
  if (curGen == lastHandledBleGen && !pending) return;

  bleDisconnectedPendingCleanup = false;
  lastHandledBleGen = curGen;

  resetFrameReceiver(bleRx);
  bool currentBridgeHealthy =
      bridgeActive && bridgeMode == BRIDGE_MODE_BLE && bleConnected &&
      (bridgeBleSessionGen == curGen);
  if (!currentBridgeHealthy) {
    bleBridgeClearRx();
    bleBridgeTxPendingLen = 0;
    bleBridgeTxRetryAtMs = 0;
    bleBridgeCoalesceStartMs = 0;
    bridgeUsbTxPendingLen = 0;
    bridgeUsbTxPendingOff = 0;
    if ((bridgeActive || bridgePendingStart) &&
        (bridgeMode == BRIDGE_MODE_BLE || bridgePendingMode == BRIDGE_MODE_BLE) &&
        (bridgeBleSessionGen != bleSessionGen || !bleConnected)) {
      stopSerialBridge("ble_disconnected");
    } else if (!bridgeActive) {
      bridgeBleSessionGen = 0;
    }
  }
}

// WebSocket /bridge 二进制下行回调 -> 写入透传环形缓冲
void handleWsBridgeBinary(const uint8_t* data, size_t len) {
  if (!data || len == 0) return;
  if (!bridgeActive || bridgeMode != BRIDGE_MODE_WS) return;
  wsBridgeHadClient = true;
  bleBridgePushRxBytes(data, len);
  bridgeLastActivityMs = millis();
}

void processSerialBridge() {
  unsigned long now = millis();
  syncBleSessionCleanup();
  if (bridgePendingStart && (long)(now - bridgePendingStartAtMs) >= 0) {
    enterSerialBridgeNow(bridgePendingMode, true);
    return;
  }

  if (!bridgeActive || bridgeMode == BRIDGE_MODE_NONE) {
    // 非透传模式下排空 OTG CDC 避免 TinyUSB RX 队列积压溢出
    if (usbCdcRuntimeEnabled) {
      int drain = 256;
      while (drain-- > 0 && USBSerial.available() > 0) {
        USBSerial.read();
      }
    }
    return;
  }

  // ===== 模式 C：Wi-Fi WebSocket 透传 (WS /bridge <-> USB OTG CDC，可与控板并发) =====
  if (bridgeMode == BRIDGE_MODE_WS) {
    bool hasClient = sgWsHasActiveBridge();
    if (hasClient) {
      wsBridgeHadClient = true;
    } else if (wsBridgeHadClient) {
      stopSerialBridge("ws_disconnected");
      return;
    } else if ((now - bridgeStartedAtMs) > 12000UL) {
      stopSerialBridge("ws_connect_timeout");
      return;
    }

    // 1) WS RX (控制机) -> USB OTG CDC (目标机)
    if (usbCdcRuntimeEnabled && (bool)USBSerial) {
      for (int round = 0; round < 16; round++) {
        if (!bridgeFlushUsbTxPending(millis())) break;
        int usbTxFree = USBSerial.availableForWrite();
        size_t maxPop = (usbTxFree > 0) ? (size_t)usbTxFree : sizeof(bridgeIoBuf);
        if (maxPop > sizeof(bridgeIoBuf)) maxPop = sizeof(bridgeIoBuf);
        size_t got = bleBridgePopRxBytes(bridgeIoBuf, maxPop);
        if (got == 0) break;
        bridgeWriteToUsb(bridgeIoBuf, got, millis());
        if (bridgeUsbTxPendingLen > 0) break;
      }
    }

    // 2) USB OTG CDC (目标机) -> WS Binary Frame (控制机)
    if (hasClient && usbCdcRuntimeEnabled) {
      for (int pkt = 0; pkt < 8; pkt++) {
        int usbAvail = USBSerial.available();
        if (usbAvail <= 0) break;
        size_t toRead = (size_t)usbAvail;
        if (toRead > sizeof(bridgeIoBuf)) toRead = sizeof(bridgeIoBuf);
        size_t got = USBSerial.read(bridgeIoBuf, toRead);
        if (got == 0) break;
        if (sgWsSendBridgeBinary(bridgeIoBuf, got)) {
          bridgeUsbToUartBytes += got;
          bridgeLastActivityMs = millis();
        } else {
          break;
        }
      }
    }
    return;
  }

  // ===== 模式 B：BLE 5.0 无线透传 (BLE GATT 6e400004/05 <-> USB OTG CDC) =====
  if (bridgeMode == BRIDGE_MODE_BLE) {
    if (!bleConnected || bleSessionGen != bridgeBleSessionGen) {
      stopSerialBridge("ble_disconnected");
      return;
    }
    if (bridgeBleConnHandle != bleConnHandle || bridgeBleConnHandle != bleAuthorizedConnHandle) {
      stopSerialBridge("ble_unauthorized");
      return;
    }

    // 1) BLE RX (控制机) -> USB OTG CDC (目标机)，带背压暂存防丢字节
    if (usbCdcRuntimeEnabled && (bool)USBSerial) {
      for (int round = 0; round < 8; round++) {
        if (!bridgeFlushUsbTxPending(millis())) break;
        int usbTxFree = USBSerial.availableForWrite();
        size_t maxPop = (usbTxFree > 0) ? (size_t)usbTxFree : 512;
        if (maxPop > 512) maxPop = 512;
        size_t got = bleBridgePopRxBytes(bridgeIoBuf, maxPop);
        if (got == 0) break;
        bridgeWriteToUsb(bridgeIoBuf, got, millis());
        if (bridgeUsbTxPendingLen > 0) break;
      }
    }

    // 2) USB OTG CDC (目标机) -> BLE TX Notify (控制机)
    if (!bleBridgeSubscribed || !bleBridgeTxChar) {
      return;
    }
    uint16_t mtu = bleNegotiatedMtu;
    size_t maxChunk = (mtu > 23) ? (size_t)(mtu - 3) : 20;
    if (maxChunk > 244) maxChunk = 244;

    for (int pkt = 0; pkt < 6; pkt++) {
      unsigned long tNow = millis();
      if (bleBridgeTxPendingLen > 0) {
        if ((long)(tNow - bleBridgeTxRetryAtMs) < 0) break;
        if (bleBridgeTxChar->notify(bleBridgeTxPending, bleBridgeTxPendingLen, bridgeBleConnHandle)) {
          bridgeUsbToUartBytes += bleBridgeTxPendingLen;
          bleBridgeTxPendingLen = 0;
          bridgeLastActivityMs = tNow;
        } else {
          bleBridgeTxRetryAtMs = tNow + 2;
          break;
        }
      }

      int usbAvail = USBSerial.available();
      if (usbAvail <= 0) {
        bleBridgeCoalesceStartMs = 0;
        break;
      }
      if ((size_t)usbAvail < maxChunk) {
        if (bleBridgeCoalesceStartMs == 0) {
          bleBridgeCoalesceStartMs = tNow;
          break;
        }
        if ((tNow - bleBridgeCoalesceStartMs) < 3) {
          break;
        }
      }
      bleBridgeCoalesceStartMs = 0;

      size_t toRead = (size_t)usbAvail;
      if (toRead > maxChunk) toRead = maxChunk;
      size_t got = USBSerial.read(bleBridgeTxPending, toRead);
      if (got == 0) break;
      if (bleBridgeTxChar->notify(bleBridgeTxPending, got, bridgeBleConnHandle)) {
        bridgeUsbToUartBytes += got;
        bridgeLastActivityMs = tNow;
      } else {
        bleBridgeTxPendingLen = got;
        bleBridgeTxRetryAtMs = tNow + 2;
        break;
      }
    }
    return;
  }

  // ===== 模式 A：有线双串口透传 (CH343 UART0 <-> USB OTG CDC) =====
  if (bridgeExitMatchLen > 0 && (now - bridgeExitMatchStartMs) >= BRIDGE_EXIT_MATCH_TIMEOUT_MS) {
    bridgeFlushExitBufToUsb();
  }

  // 每轮最多双向搬运 16 次（每次最多 1024 B），兼顾高吞吐与 Wi-Fi/BLE 响应
  for (int round = 0; round < 16; round++) {
    bool moved = false;

    // 1) CH343 UART0 (控制机) -> USB OTG CDC (目标机)，背压时暂存未发字节防丢失
    if (bridgeFlushUsbTxPending(millis())) {
      int uartAvail = Serial.available();
      if (uartAvail > 0) {
        int usbTxFree = (usbCdcRuntimeEnabled && (bool)USBSerial) ? USBSerial.availableForWrite() : (int)sizeof(bridgeIoBuf);
        int maxRead = (usbTxFree > 0) ? usbTxFree : (int)sizeof(bridgeIoBuf);
        if (maxRead > (int)sizeof(bridgeIoBuf)) maxRead = (int)sizeof(bridgeIoBuf);
        int toRead = uartAvail > maxRead ? maxRead : uartAvail;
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
            if (idx < got && bridgeUsbTxPendingLen == 0) {
              bridgeWriteToUsb(bridgeIoBuf + idx, got - idx, rxNow);
            } else if (idx < got) {
              size_t rem = got - idx;
              size_t avail = sizeof(bridgeUsbTxPending) - bridgeUsbTxPendingLen;
              if (rem > avail) rem = avail;
              if (rem > 0) {
                memcpy(bridgeUsbTxPending + bridgeUsbTxPendingLen, bridgeIoBuf + idx, rem);
                bridgeUsbTxPendingLen += rem;
              }
            }
          } else {
            bridgeWriteToUsb(bridgeIoBuf, got, rxNow);
          }
        }
      }
    }

    // 2) USB OTG CDC (目标机) -> CH343 UART0 (控制机)
    int usbAvail = usbCdcRuntimeEnabled ? USBSerial.available() : 0;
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
  if (!secretsConfigValid) {
    CONSOLE_LOG_PRINTLN("Setup portal refused: secrets.h not configured (fail closed).");
    return;
  }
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

void stopSetupPortal() {
  setupPortalActive = false;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  CONSOLE_LOG_PRINTLN("Setup portal stopped manually.");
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
  wifiAutoFallbackTried = false;
  if (!savedWifiSsid.length()) {
    startSetupPortal();
    return;
  }
  startConnectWifiAsync(savedWifiSsid, savedWifiPass, true, false, false);
}

bool tryFallbackOtherSavedWifi() {
  if (wifiAutoFallbackTried || savedWifiProfiles.size() <= 1) return false;
  wifiAutoFallbackTried = true;
  WiFi.disconnect(false);
  delay(80);
  WiFi.mode(WIFI_STA);
  WiFi.scanDelete();
  int n = WiFi.scanNetworks(false, false, false, 120);
  if (n <= 0) {
    WiFi.scanDelete();
    return false;
  }
  int bestIdx = -1;
  int32_t bestRssi = -999;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (!s.length() || s == wifiPendingSsid) continue;
    int32_t rssi = WiFi.RSSI(i);
    for (size_t p = 0; p < savedWifiProfiles.size(); p++) {
      if (savedWifiProfiles[p].ssid == s && rssi > bestRssi) {
        bestRssi = rssi;
        bestIdx = (int)p;
      }
    }
  }
  WiFi.scanDelete();
  if (bestIdx >= 0) {
    WifiProfile target = savedWifiProfiles[bestIdx];
    CONSOLE_LOG_PRINT("Auto-fallback saved Wi-Fi: ");
    CONSOLE_LOG_PRINTLN(target.ssid);
    saveWifiConfig(target.ssid, target.pass);
    startConnectWifiAsync(target.ssid, target.pass, true, false, false);
    return true;
  }
  return false;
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
    sgEnsureMdns(mdnsHost);
    CONSOLE_LOG_PRINTF("mDNS ready: http://%s.local\n", mdnsHost.c_str());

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
    res["mdnsHost"] = mdnsHost;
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
    bool manualNotify = (wifiNotifySerialResult || wifiNotifyBleResult);
    if (!manualNotify && tryFallbackOtherSavedWifi()) {
      return;
    }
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

String buildWifiProfilesJson(const String& typeName, const String& msgText = "") {
  JsonDocument doc;
  doc["ok"] = true;
  doc["type"] = typeName;
  if (msgText.length()) doc["msg"] = msgText;
  String activeSsid = (WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : "";
  doc["currentSsid"] = activeSsid;
  doc["savedSsid"] = savedWifiSsid;
  doc["maxProfiles"] = (unsigned)MAX_WIFI_PROFILES;
  JsonArray arr = doc["profiles"].to<JsonArray>();
  for (size_t i = 0; i < savedWifiProfiles.size(); i++) {
    JsonObject item = arr.add<JsonObject>();
    item["ssid"] = savedWifiProfiles[i].ssid;
    item["hasPassword"] = savedWifiProfiles[i].pass.length() > 0;
    item["connected"] = (activeSsid.length() > 0 && activeSsid == savedWifiProfiles[i].ssid);
    item["primary"] = (i == 0);
  }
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
  doc["savedProfilesCount"] = (unsigned)savedWifiProfiles.size();
  doc["ip"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
  doc["rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  doc["setupPortalActive"] = setupPortalActive;
  doc["setupApSsid"] = setupPortalActive ? SETUP_AP_SSID : "";
  return serializeResponse(doc);
}

String handleWifiListCommand() {
  return buildWifiProfilesJson("wifi_list");
}

String handleWifiSaveCommand(JsonDocument& doc, bool fromSerial, bool fromBle) {
  String ssid = doc["ssid"] | "";
  ssid.trim();
  String password = doc["password"] | "";
  bool connectNow = doc["connect"].isNull() ? true : (bool)doc["connect"];
  bool useSavedIfEmpty = doc["useSaved"] | false;
  if (!ssid.length()) return makeJsonError("wifi_ssid_empty");

  if (!password.length() && useSavedIfEmpty) {
    String existingPass;
    if (findWifiProfilePass(ssid, existingPass)) {
      password = existingPass;
    }
  }

  saveWifiConfig(ssid, password);
  if (!connectNow) {
    return buildWifiProfilesJson("wifi_list", "wifi_profile_saved");
  }

  wifiAutoFallbackTried = true;
  // 运行期间手动配网失败不再自动弹出配网热点（热点仅在下电重新上电无可用 Wi-Fi 时自动开启）
  startConnectWifiAsync(ssid, password, false, fromSerial, fromBle);

  JsonDocument res;
  res["ok"] = true;
  res["type"] = "wifi_save";
  res["connected"] = false;
  res["connecting"] = true;
  res["ssid"] = ssid;
  res["savedProfilesCount"] = (unsigned)savedWifiProfiles.size();
  res["setupPortalActive"] = setupPortalActive;
  res["ip"] = "";
  res["msg"] = "wifi_connecting";
  return serializeResponse(res);
}

String handleWifiConnectSavedCommand(JsonDocument& doc, bool fromSerial, bool fromBle) {
  String ssid = doc["ssid"] | "";
  ssid.trim();
  if (!ssid.length()) return makeJsonError("wifi_ssid_empty");
  String pass;
  if (!findWifiProfilePass(ssid, pass)) {
    return makeJsonError("wifi_profile_not_found");
  }
  saveWifiConfig(ssid, pass);
  wifiAutoFallbackTried = true;
  startConnectWifiAsync(ssid, pass, false, fromSerial, fromBle);

  JsonDocument res;
  res["ok"] = true;
  res["type"] = "wifi_save";
  res["connected"] = false;
  res["connecting"] = true;
  res["ssid"] = ssid;
  res["savedProfilesCount"] = (unsigned)savedWifiProfiles.size();
  res["setupPortalActive"] = setupPortalActive;
  res["ip"] = "";
  res["msg"] = "wifi_connecting";
  return serializeResponse(res);
}

String handleWifiApStopCommand() {
  stopSetupPortal();
  JsonDocument doc;
  doc["ok"] = true;
  doc["type"] = "wifi_status";
  doc["connected"] = WiFi.status() == WL_CONNECTED;
  doc["connecting"] = wifiConnecting;
  doc["ssid"] = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : "";
  doc["savedSsid"] = savedWifiSsid;
  doc["savedProfilesCount"] = (unsigned)savedWifiProfiles.size();
  doc["ip"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
  doc["rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  doc["setupPortalActive"] = false;
  doc["setupApSsid"] = "";
  doc["msg"] = "ap_stopped";
  return serializeResponse(doc);
}

String handleWifiDeleteCommand(JsonDocument& doc) {
  String ssid = doc["ssid"] | "";
  ssid.trim();
  if (!ssid.length()) return makeJsonError("wifi_ssid_empty");
  if (!removeWifiProfile(ssid)) {
    return makeJsonError("wifi_profile_not_found");
  }
  return buildWifiProfilesJson("wifi_list", "wifi_profile_deleted");
}

String handleWifiClearCommand() {
  clearWifiConfig();
  wifiConnecting = false;
  wifiNotifySerialResult = false;
  wifiNotifyBleResult = false;
  WiFi.disconnect(true);
  // 清空 Wi-Fi 配置后不擅自弹出配网热点；断电重新上电时按需自动开启
  JsonDocument doc;
  doc["ok"] = true;
  doc["type"] = "wifi_clear";
  doc["setupPortalActive"] = setupPortalActive;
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
    hidOutKeyPress(codes[i]);
    delay(6);
  }
  delay(clampInt(holdMs, 10, 500));
  hidOutKeyReleaseAll();
  lastKeepAliveAt = millis();
  return true;
}

uint16_t lookupMediaUsageCode(const String& rawName) {
  String u = rawName;
  u.trim();
  u.toUpperCase();
  if (u == "VOL_UP" || u == "VOLUME_UP" || u == "VOL+") return CONSUMER_CONTROL_VOLUME_INCREMENT;
  if (u == "VOL_DOWN" || u == "VOLUME_DOWN" || u == "VOL-") return CONSUMER_CONTROL_VOLUME_DECREMENT;
  if (u == "MUTE" || u == "VOL_MUTE") return CONSUMER_CONTROL_MUTE;
  if (u == "PLAY" || u == "PAUSE" || u == "PLAY_PAUSE") return CONSUMER_CONTROL_PLAY_PAUSE;
  if (u == "NEXT" || u == "SCAN_NEXT") return CONSUMER_CONTROL_SCAN_NEXT;
  if (u == "PREV" || u == "PREVIOUS" || u == "SCAN_PREVIOUS") return CONSUMER_CONTROL_SCAN_PREVIOUS;
  if (u == "STOP") return CONSUMER_CONTROL_STOP;
  if (u == "BRIGHT_UP" || u == "BRIGHTNESS_UP") return CONSUMER_CONTROL_BRIGHTNESS_INCREMENT;
  if (u == "BRIGHT_DOWN" || u == "BRIGHTNESS_DOWN") return CONSUMER_CONTROL_BRIGHTNESS_DECREMENT;
  if (u == "SLEEP") return CONSUMER_CONTROL_SLEEP;
  if (u == "POWER") return CONSUMER_CONTROL_POWER;
  if (u == "HOME") return CONSUMER_CONTROL_HOME;
  if (u == "BACK") return CONSUMER_CONTROL_BACK;
  if (u == "SEARCH") return CONSUMER_CONTROL_SEARCH;
  return (uint16_t)strtoul(u.c_str(), nullptr, 0);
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
    hidOutMouseMove(sx, sy, sw);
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
  keyHoldMs = clampInt(config["keyHold"] | keyHoldMs, 0, 80);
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

  if (keepAliveEnabled) {
    keepAliveEnabled = false;
    keepAliveSuspendedByInput = true;
  }
  keepAliveLoopRemaining = 0;
  size_t lineCnt = 1;
  for (size_t i = 0; i < textLen; i++) {
    if (buf[i] == '\n' && i + 1 < textLen) lineCnt++;
  }
  typingBufPtr = buf;
  typingIndex = 0;
  typingTotal = textLen;
  typingCurrentLine = 1;
  typingCurrentCol = 0;
  typingTotalLines = lineCnt;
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

  hidOutKeyReleaseAll();
  if (charDelayMs >= 10 || keyHoldMs > 0) {
    // 特殊防抖动 / 保守档位结束时补发释放帧，防止转发链路丢抬键包引发目标系统长按自动连发
    delay(25);
    hidOutKeyReleaseAll();
    delay(25);
    hidOutKeyReleaseAll();
  }
  if (typingBufPtr) {
    free(typingBufPtr);
    typingBufPtr = nullptr;
  }
  typingIndex = 0;
  typingTotal = 0;
  typingCurrentLine = 1;
  typingCurrentCol = 0;
  typingTotalLines = 1;
  typingCharsInChunk = 0;
  typingAtLineStart = true;
  typingNotifySerial = false;
  typingNotifyBle = false;
  typingState = TYPING_IDLE;
  if (keepAliveSuspendedByInput) {
    keepAliveSuspendedByInput = false;
    keepAliveEnabled = true;
  }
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
    if (hidUseUsb()) {
      // 严禁启用 setShiftKeyReports(true)：arduino-esp32 3.3.8 的 USBHIDKeyboard::release()
      // 会将 HID_KEY_SHIFT_LEFT(0xE1) 误判命中 ALT_GR(0x40) 并掩码成 0xA1，导致左 Shift 无法释放、大小写全部错乱。
      Keyboard.setShiftKeyReports(false);
    }
    if (autoFixCapsLock && hidUseUsb() && (hidLedMask & LED_CAPSLOCK)) {
      CONSOLE_LOG_PRINTLN("CapsLock ON detected before typing -> auto toggling OFF.");
      Keyboard.write(KEY_CAPS_LOCK);
    }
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
    hidOutKeyTap(KEY_RETURN, keyHoldMs);
    if (typingIndex < typingTotal) typingCurrentLine++;
    typingCurrentCol = 0;
    typingAtLineStart = true;
    typingCharsInChunk = 0;
    waitMs = (unsigned long)lineDelayMs;
  } else if (c == '\t') {
    hidOutKeyTap(KEY_TAB, keyHoldMs);
    typingCurrentCol++;
    typingCharsInChunk++;
    waitMs = (unsigned long)riskCharDelayMs;
  } else {
    hidOutKeyTap((uint8_t)c, keyHoldMs);
    typingCurrentCol++;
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
  if (keepAliveEnabled) {
    keepAliveEnabled = false;
    keepAliveSuspendedByInput = true;
  }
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

  hidOutKeyReleaseAll();
  hidOutMouseRelease(MOUSE_ALL);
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
  macroWaitLedActive = false;
  macroNotifySerial = false;
  macroNotifyBle = false;
  macroState = MACRO_IDLE;
  if (keepAliveSuspendedByInput) {
    keepAliveSuspendedByInput = false;
    keepAliveEnabled = true;
  }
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
  if (macroWaitLedActive) {
    uint8_t curBit = (hidLedMask & macroWaitLedMask) ? 1 : 0;
    bool matched = false;
    if (macroWaitLedExpect == 0 && curBit == 0) matched = true;
    else if (macroWaitLedExpect == 1 && curBit == 1) matched = true;
    else if (macroWaitLedExpect == 2 && curBit != macroWaitLedInitBit) matched = true;
    if (matched || (long)(now - macroWaitLedDeadlineMs) >= 0) {
      macroWaitLedActive = false;
      macroNextAt = now + 20;
    }
    return;
  }
  if ((long)(now - macroNextAt) < 0) return;

  if (macroState == MACRO_COUNTDOWN) {
    unsigned long nextWait = 0;
    if (autoFixCapsLock && hidUseUsb() && (hidLedMask & LED_CAPSLOCK)) {
      Keyboard.write(KEY_CAPS_LOCK);
      nextWait = 200;
    }
    macroState = MACRO_RUNNING;
    macroNextAt = now + nextWait;
    return;
  }

  if (macroState == MACRO_TYPING_LINE) {
    if (macroPendingStringIdx < macroPendingString.length()) {
      char c = macroPendingString[macroPendingStringIdx++];
      if (c == '\t') hidOutKeyWrite(KEY_TAB);
      else if (c != '\r') hidOutKeyWrite((uint8_t)c);
      unsigned long d = (charDelayMs > 0) ? (unsigned long)charDelayMs : 2UL;
      if (isRiskChar(c) && riskCharDelayMs > (int)d) d = (unsigned long)riskCharDelayMs;
      macroNextAt = millis() + d;
      return;
    }
    if (macroPendingAppendEnter) {
      hidOutKeyWrite(KEY_RETURN);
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
  if (cmdUp == "WAIT_LED") {
    // 格式: WAIT_LED <CAPS|NUM|SCROLL> <ON|OFF|TOGGLE> [timeout_ms]
    arg.trim();
    int p1 = arg.indexOf(' ');
    String ledName = (p1 < 0) ? arg : arg.substring(0, p1);
    String rest = (p1 < 0) ? "TOGGLE" : arg.substring(p1 + 1);
    rest.trim();
    int p2 = rest.indexOf(' ');
    String condStr = (p2 < 0) ? rest : rest.substring(0, p2);
    int timeoutMs = (p2 < 0) ? 15000 : clampInt(rest.substring(p2 + 1).toInt(), 200, 120000);
    ledName.toUpperCase();
    condStr.toUpperCase();
    uint8_t mask = LED_SCROLLLOCK;
    if (ledName.startsWith("CAP")) mask = LED_CAPSLOCK;
    else if (ledName.startsWith("NUM")) mask = LED_NUMLOCK;
    macroWaitLedMask = mask;
    macroWaitLedInitBit = (hidLedMask & mask) ? 1 : 0;
    macroWaitLedExpect = (condStr == "OFF" || condStr == "0") ? 0 : ((condStr == "ON" || condStr == "1") ? 1 : 2);
    macroWaitLedDeadlineMs = now + (unsigned long)timeoutMs;
    macroWaitLedActive = true;
    return;
  }
  if (cmdUp == "MEDIA") {
    uint16_t code = lookupMediaUsageCode(arg);
    if (code) hidOutMediaTap(code);
    macroNextAt = millis() + 40;
    return;
  }
  if (cmdUp == "WOL") {
    arg.trim();
    sgSendWakeOnLan(arg.length() ? arg : wolDefaultMac);
    macroNextAt = millis() + 60;
    return;
  }
  if (cmdUp == "WEBHOOK") {
    arg.trim();
    sgTriggerWebhook(arg.length() ? arg : webhookUrl, webhookMethod, webhookBody);
    macroNextAt = millis() + 60;
    return;
  }
  if (cmdUp == "KEY" || cmdUp == "COMBO" || cmdUp == "PRESS") {
    arg.trim();
    executeHidKeyCombo(arg, 45);
    macroNextAt = millis() + 40;
    return;
  }
  if (cmdUp == "RELEASE") {
    hidOutKeyReleaseAll();
    hidOutMouseRelease(MOUSE_ALL);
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
      hidOutMouseClick(parseMouseButton(rest.length() ? rest : "left"));
    } else if (sub == "DBLCLICK") {
      uint8_t b = parseMouseButton(rest.length() ? rest : "left");
      hidOutMouseClick(b);
      delay(60);
      hidOutMouseClick(b);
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
  hidOutKeyPress(KEY_LEFT_SHIFT);
  delay(50);
  hidOutKeyRelease(KEY_LEFT_SHIFT);
}

void keepAliveMouseMoveOnce() {
  hidOutMouseMove(1, 0, 0);
  delay(40);
  hidOutMouseMove(-1, 0, 0);
}

void keepAliveMouseClickOnce() {
  hidOutMouseClick(MOUSE_LEFT);
  delay(60);
}

void keepAliveF5Once() {
  hidOutKeyPress(KEY_F5);
  delay(60);
  hidOutKeyRelease(KEY_F5);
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
  if (isAnyHidBusy() || otaInProgress || serialRx.state == RX_READ_BODY || bleRx.state == RX_READ_BODY) {
    keepAliveLoopRemaining = 0;
    lastKeepAliveAt = millis();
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

// ===================== Frame-based OTA & Atomic LittleFS Upload (USB / BLE / WS) =====================
bool frameOtaActive = false;
size_t frameOtaExpected = 0;
size_t frameOtaWritten = 0;
uint32_t frameOtaNextSeq = 0;
unsigned long frameOtaLastMs = 0;

bool frameFsActive = false;
File frameFsFile;
String frameFsTargetPath = "";
const char* FRAME_FS_TMP_PATH = "/.__upload.tmp";
size_t frameFsExpected = 0;
size_t frameFsWritten = 0;
uint32_t frameFsNextSeq = 0;
unsigned long frameFsLastMs = 0;

const unsigned long FRAME_XFER_TIMEOUT_MS = 30000;

void abortFrameOta(const char* reason) {
  otaShaAbort();
  if (frameOtaActive) {
    Update.abort();
    CONSOLE_LOG_PRINTF("Frame OTA aborted: %s\n", reason ? reason : "unknown");
  }
  frameOtaActive = false;
  frameOtaExpected = 0;
  frameOtaWritten = 0;
  frameOtaNextSeq = 0;
  otaInProgress = false;
}

void abortFrameFs(const char* reason) {
  if (frameFsFile) frameFsFile.close();
  if (frameFsActive) {
    if (littleFsMounted && LittleFS.exists(FRAME_FS_TMP_PATH)) {
      LittleFS.remove(FRAME_FS_TMP_PATH);
    }
    CONSOLE_LOG_PRINTF("Frame FS upload aborted: %s\n", reason ? reason : "unknown");
  }
  frameFsActive = false;
  frameFsTargetPath = "";
  frameFsExpected = 0;
  frameFsWritten = 0;
  frameFsNextSeq = 0;
}

void processFrameTransferTimeouts() {
  unsigned long now = millis();
  if (frameOtaActive && (now - frameOtaLastMs > FRAME_XFER_TIMEOUT_MS)) {
    abortFrameOta("timeout_30s");
  }
  if (frameFsActive && (now - frameFsLastMs > FRAME_XFER_TIMEOUT_MS)) {
    abortFrameFs("timeout_30s");
  }
}

String handleFrameOtaCommand(const String& type, JsonDocument& doc) {
  if (type == "ota_abort") {
    abortFrameOta("client_abort");
    return makeJsonOk("ota_aborted");
  }
  if (type == "ota_begin") {
    size_t totalSize = (size_t)(doc["size"] | 0);
    String md5 = doc["md5"] | "";
    String otaPw = doc["otaPassword"] | "";
    if (!otaPasswordOk(otaPw)) return makeJsonError("ota_password_required");
    String shaHex = doc["sha256"] | "";
    if (shaHex.length()) {
      if (!otaShaBeginFromHex(shaHex)) return makeJsonError("ota_sha256_invalid");
    } else {
      otaShaAbort();
    }
    if (isTypingBusy()) stopTypingTask(false, false, nullptr, nullptr);
    if (isMacroBusy()) stopMacroTask(false, false, nullptr, nullptr);
    if (bridgeActive || bridgePendingStart) stopSerialBridge("frame_ota_start");
    keepAliveLoopRemaining = 0;
    if (frameOtaActive) abortFrameOta("restart");
    size_t beginSize = totalSize > 0 ? totalSize : UPDATE_SIZE_UNKNOWN;
    if (!Update.begin(beginSize, U_FLASH)) {
      String err = Update.errorString();
      otaInProgress = false;
      return makeJsonError(String("ota_begin_failed:") + err);
    }
    if (md5.length() == 32) {
      Update.setMD5(md5.c_str());
    }
    otaInProgress = true;
    frameOtaActive = true;
    frameOtaExpected = totalSize;
    frameOtaWritten = 0;
    frameOtaNextSeq = 0;
    frameOtaLastMs = millis();
    CONSOLE_LOG_PRINTF("Frame OTA begin: size=%u\n", (unsigned)totalSize);
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "ota_begin";
    res["size"] = (unsigned)totalSize;
    res["msg"] = "ota_ready";
    return serializeResponse(res);
  }
  if (type == "ota_chunk") {
    if (!frameOtaActive) return makeJsonError("ota_not_active");
    uint32_t seq = (uint32_t)(doc["seq"] | 0xFFFFFFFFUL);
    const char* b64 = doc["b64"] | (const char*)nullptr;
    if (seq != frameOtaNextSeq || !b64) {
      abortFrameOta("seq_mismatch");
      return makeJsonError("ota_seq_mismatch");
    }
    size_t b64Len = strlen(b64);
    size_t maxOut = (b64Len * 3) / 4 + 8;
    uint8_t* rawBuf = (uint8_t*)allocBigBuffer(maxOut);
    if (!rawBuf) {
      abortFrameOta("oom");
      return makeJsonError("ota_oom");
    }
    size_t outLen = 0;
    int rc = mbedtls_base64_decode(rawBuf, maxOut, &outLen, reinterpret_cast<const unsigned char*>(b64), b64Len);
    if (rc != 0) {
      free(rawBuf);
      abortFrameOta("b64_decode");
      return makeJsonError("ota_b64_decode_failed");
    }
    size_t written = Update.write(rawBuf, outLen);
    if (written == outLen) otaShaUpdate(rawBuf, outLen);
    free(rawBuf);
    if (written != outLen) {
      String err = Update.errorString();
      abortFrameOta("write_failed");
      return makeJsonError(String("ota_write_failed:") + err);
    }
    frameOtaWritten += written;
    frameOtaNextSeq++;
    frameOtaLastMs = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "ota_chunk";
    res["seq"] = seq;
    res["written"] = (unsigned)frameOtaWritten;
    return serializeResponse(res);
  }
  if (type == "ota_end") {
    if (!frameOtaActive) return makeJsonError("ota_not_active");
    if (frameOtaExpected > 0 && frameOtaWritten != frameOtaExpected) {
      abortFrameOta("size_mismatch");
      return makeJsonError("ota_size_mismatch");
    }
    size_t finalBytes = frameOtaWritten;
    if (!otaShaVerifyAndFinish()) {
      abortFrameOta("sha256_mismatch");
      return makeJsonError("ota_sha256_mismatch");
    }
    if (!Update.end(true)) {
      String err = Update.errorString();
      abortFrameOta("end_failed");
      return makeJsonError(String("ota_end_failed:") + err);
    }
    frameOtaActive = false;
    otaInProgress = false;
    CONSOLE_LOG_PRINTF("Frame OTA success: %u bytes, rebooting...\n", (unsigned)finalBytes);
    scheduleReboot(900);
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "ota_end";
    res["bytes"] = (unsigned)finalBytes;
    res["msg"] = "ota_ok_rebooting";
    return serializeResponse(res);
  }
  return makeJsonError("unknown_ota_cmd");
}

String handleFrameFsCommand(const String& type, JsonDocument& doc) {
  if (type == "fs_abort") {
    abortFrameFs("client_abort");
    return makeJsonOk("fs_aborted");
  }
  if (!littleFsMounted) return makeJsonError("littlefs_not_mounted");
  if (type == "fs_begin") {
    String name = doc["name"] | "";
    size_t totalSize = (size_t)(doc["size"] | 0);
    String target = sanitizeFsUploadName(name);
    if (!target.length()) return makeJsonError("invalid_path");
    if (frameFsActive) abortFrameFs("restart");
    if (LittleFS.exists(FRAME_FS_TMP_PATH)) LittleFS.remove(FRAME_FS_TMP_PATH);
    frameFsFile = LittleFS.open(FRAME_FS_TMP_PATH, "w");
    if (!frameFsFile) return makeJsonError("fs_open_tmp_failed");
    frameFsActive = true;
    frameFsTargetPath = target;
    frameFsExpected = totalSize;
    frameFsWritten = 0;
    frameFsNextSeq = 0;
    frameFsLastMs = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "fs_begin";
    res["path"] = target;
    res["msg"] = "fs_ready";
    return serializeResponse(res);
  }
  if (type == "fs_chunk") {
    if (!frameFsActive || !frameFsFile) return makeJsonError("fs_not_active");
    uint32_t seq = (uint32_t)(doc["seq"] | 0xFFFFFFFFUL);
    const char* b64 = doc["b64"] | (const char*)nullptr;
    if (seq != frameFsNextSeq || !b64) {
      abortFrameFs("seq_mismatch");
      return makeJsonError("fs_seq_mismatch");
    }
    size_t b64Len = strlen(b64);
    size_t maxOut = (b64Len * 3) / 4 + 8;
    uint8_t* rawBuf = (uint8_t*)allocBigBuffer(maxOut);
    if (!rawBuf) {
      abortFrameFs("oom");
      return makeJsonError("fs_oom");
    }
    size_t outLen = 0;
    int rc = mbedtls_base64_decode(rawBuf, maxOut, &outLen, reinterpret_cast<const unsigned char*>(b64), b64Len);
    if (rc != 0) {
      free(rawBuf);
      abortFrameFs("b64_decode");
      return makeJsonError("fs_b64_decode_failed");
    }
    size_t written = frameFsFile.write(rawBuf, outLen);
    free(rawBuf);
    if (written != outLen) {
      abortFrameFs("write_failed");
      return makeJsonError("fs_write_failed");
    }
    frameFsWritten += written;
    frameFsNextSeq++;
    frameFsLastMs = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "fs_chunk";
    res["seq"] = seq;
    res["written"] = (unsigned)frameFsWritten;
    return serializeResponse(res);
  }
  if (type == "fs_end") {
    if (!frameFsActive) return makeJsonError("fs_not_active");
    if (frameFsFile) frameFsFile.close();
    String target = frameFsTargetPath;
    size_t finalSize = frameFsWritten;
    if (frameFsExpected > 0 && frameFsWritten != frameFsExpected) {
      abortFrameFs("size_mismatch");
      return makeJsonError("fs_size_mismatch");
    }
    if (LittleFS.exists(target)) {
      LittleFS.remove(target);
    }
    bool renamed = LittleFS.rename(FRAME_FS_TMP_PATH, target);
    frameFsActive = false;
    frameFsTargetPath = "";
    frameFsExpected = 0;
    frameFsWritten = 0;
    frameFsNextSeq = 0;
    if (!renamed) {
      if (LittleFS.exists(FRAME_FS_TMP_PATH)) LittleFS.remove(FRAME_FS_TMP_PATH);
      return makeJsonError("fs_rename_failed");
    }
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "fs_end";
    res["path"] = target;
    res["size"] = (unsigned)finalSize;
    res["msg"] = "fs_uploaded";
    return serializeResponse(res);
  }
  return makeJsonError("unknown_fs_cmd");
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
String handleJsonCommandImpl(JsonDocument& doc, bool fromSerial, bool fromBle) {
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
    res["keepAliveSuspended"] = keepAliveSuspendedByInput;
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
    res["typingLine"] = isMacroBusy() ? (macroLineDone + 1) : typingCurrentLine;
    res["typingCol"] = isMacroBusy() ? 0 : typingCurrentCol;
    res["typingTotalLines"] = isMacroBusy() ? macroLineTotal : typingTotalLines;
    res["setupPortalActive"] = setupPortalActive;
    res["charDelay"] = charDelayMs;
    res["riskDelay"] = riskCharDelayMs;
    res["lineDelay"] = lineDelayMs;
    res["lineStartDelay"] = lineStartDelayMs;
    res["chunkSize"] = chunkSize;
    res["chunkDelay"] = chunkDelayMs;
    res["keyHold"] = keyHoldMs;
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
    res["bridgeMode"] = bridgeModeName(bridgeMode);
    res["bridgeBaud"] = bridgeBaud;
    res["bridgeAutoStart"] = bridgeAutoStart;
    res["usbCdcConnected"] = usbCdcRuntimeEnabled ? (bool)USBSerial : false;
    res["bleBridgeSubscribed"] = (bool)bleBridgeSubscribed;
    res["bridgeUartToUsbBytes"] = bridgeUartToUsbBytes;
    res["bridgeUsbToUartBytes"] = bridgeUsbToUartBytes;
    res["bridgeUptimeSec"] = bridgeActive ? ((millis() - bridgeStartedAtMs) / 1000UL) : 0;
    // V12 Chameleon / BLE HID / LED / MSC / Eco status
    res["usbProfile"] = usbProfile;
    res["usbVid"] = usbVid;
    res["usbPid"] = usbPid;
    res["usbManufacturer"] = usbManufacturer;
    res["usbProduct"] = usbProduct;
    res["usbSerialNum"] = usbSerialNum;
    res["usbMidiEnabled"] = usbMidiRuntimeEnabled;
    res["bleMode"] = bleMode;
    res["bleHidActive"] = sgBleHidActive;
    res["hidTarget"] = hidTarget;
    res["hidLedMask"] = (uint8_t)hidLedMask;
    res["capsLock"] = (bool)(hidLedMask & LED_CAPSLOCK);
    res["numLock"] = (bool)(hidLedMask & LED_NUMLOCK);
    res["scrollLock"] = (bool)(hidLedMask & LED_SCROLLLOCK);
    res["autoFixCapsLock"] = autoFixCapsLock;
    res["hidLedChannelEnabled"] = hidLedChannelEnabled;
    res["hidLedRxText"] = getHidLedRxTextCopy();
    res["mdnsHost"] = mdnsHost;
    res["wolDefaultMac"] = wolDefaultMac;
    res["webhookUrl"] = webhookUrl;
    res["webhookMethod"] = webhookMethod;
    res["webhookBody"] = webhookBody;
    res["buttonShortAction"] = buttonShortAction;
    res["hasEncPass"] = (encPassword.length() > 0);
    res["wsPort"] = 81;
    res["wsClients"] = sgWsActiveCount();
    res["mscUsbEnabled"] = sgMscUsbRegistered;
    res["mscAllocated"] = (sgMscDiskBuf != nullptr && sgMscFormatted);
    res["mscMounted"] = sgMscMounted;
    res["mscWritable"] = sgMscWritable;
    res["mscUsedKB"] = sgMscUsedBytes() / 1024UL;
    res["mscTotalKB"] = (SG_MSC_TOTAL_CLUSTERS * SG_MSC_CLUSTER_BYTES) / 1024UL;
    return serializeResponse(res);
  }

  if (type == "settings") {
    bool isEphemeral = doc["ephemeral"] | false;
    if (!doc["keepAliveEnabled"].isNull()) {
      if (!isEphemeral) keepAliveSuspendedByInput = false;
      keepAliveEnabled = doc["keepAliveEnabled"].as<bool>();
    }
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
      int nextPin = doc["rgbPin"].as<int>();
      if (isSafeRgbPin(nextPin) && nextPin != rgbPin) {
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
      if (bridgeActive && bridgeMode == BRIDGE_MODE_UART) {
        Serial.flush();
        Serial.updateBaudRate(bridgeBaud);
      }
    }
    if (!doc["bridgeAutoStart"].isNull()) {
      bridgeAutoStart = doc["bridgeAutoStart"].as<bool>();
    }
    if (!doc["usbProfile"].isNull()) {
      String p = doc["usbProfile"].as<String>();
      p.toLowerCase();
      if (p == "standard" || p == "midi" || p == "stealth") usbProfile = p;
    }
    if (!doc["usbVid"].isNull()) usbVid = (uint16_t)doc["usbVid"].as<uint32_t>();
    if (!doc["usbPid"].isNull()) usbPid = (uint16_t)doc["usbPid"].as<uint32_t>();
    if (!doc["usbManufacturer"].isNull()) usbManufacturer = doc["usbManufacturer"].as<String>();
    if (!doc["usbProduct"].isNull()) usbProduct = doc["usbProduct"].as<String>();
    if (!doc["usbSerialNum"].isNull()) usbSerialNum = doc["usbSerialNum"].as<String>();
    if (!doc["bleMode"].isNull()) {
      String bm = doc["bleMode"].as<String>();
      bm.toLowerCase();
      if (bm == "nus" || bm == "hid") bleMode = bm;
    }
    if (!doc["hidTarget"].isNull()) {
      String ht = doc["hidTarget"].as<String>();
      ht.toLowerCase();
      if (ht == "usb" || ht == "ble" || ht == "both") hidTarget = ht;
    }
    if (!doc["autoFixCapsLock"].isNull()) autoFixCapsLock = doc["autoFixCapsLock"].as<bool>();
    if (!doc["hidLedChannelEnabled"].isNull()) {
      hidLedChannelEnabled = doc["hidLedChannelEnabled"].as<bool>();
      if (hidLedChannelEnabled) {
        portENTER_CRITICAL(&hidLedMux);
        hidLedPrevNumLock = (hidLedMask & LED_NUMLOCK) ? 1 : 0;
        hidLedRxBitAcc = 0;
        hidLedRxBitCount = 0;
        portEXIT_CRITICAL(&hidLedMux);
      }
    }
    if (!doc["mdnsHost"].isNull()) {
      String mh = doc["mdnsHost"].as<String>();
      mh.trim();
      if (mh.length()) {
        mdnsHost = mh;
        if (WiFi.status() == WL_CONNECTED) sgEnsureMdns(mdnsHost);
      }
    }
    if (!doc["wolDefaultMac"].isNull()) wolDefaultMac = doc["wolDefaultMac"].as<String>();
    if (!doc["webhookUrl"].isNull()) webhookUrl = doc["webhookUrl"].as<String>();
    if (!doc["webhookMethod"].isNull()) webhookMethod = doc["webhookMethod"].as<String>();
    if (!doc["webhookBody"].isNull()) webhookBody = doc["webhookBody"].as<String>();
    if (!doc["buttonShortAction"].isNull()) {
      String ba = doc["buttonShortAction"].as<String>();
      ba.toLowerCase();
      if (ba == "keepalive" || ba == "wol" || ba == "webhook") buttonShortAction = ba;
    }
    if (!doc["encPass"].isNull()) {
      String ep = doc["encPass"].as<String>();
      if (ep.length() > 128) ep = ep.substring(0, 128);
      encPassword = ep;
    }
    if (!doc["config"].isNull()) {
      applyTypingConfigFromJson(doc["config"].as<JsonObject>());
    }

    if (!keepAliveEnabled) keepAliveLoopRemaining = 0;
    if (!isEphemeral) saveAppSettings();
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
    res["usbProfile"] = usbProfile;
    res["usbVid"] = usbVid;
    res["usbPid"] = usbPid;
    res["usbManufacturer"] = usbManufacturer;
    res["usbProduct"] = usbProduct;
    res["usbSerialNum"] = usbSerialNum;
    res["bleMode"] = bleMode;
    res["hidTarget"] = hidTarget;
    res["autoFixCapsLock"] = autoFixCapsLock;
    res["hidLedChannelEnabled"] = hidLedChannelEnabled;
    res["mdnsHost"] = mdnsHost;
    res["wolDefaultMac"] = wolDefaultMac;
    res["webhookUrl"] = webhookUrl;
    res["webhookMethod"] = webhookMethod;
    res["webhookBody"] = webhookBody;
    res["buttonShortAction"] = buttonShortAction;
    res["hasEncPass"] = (encPassword.length() > 0);
    if (doc["pullEncPass"] | false) {
      res["encPass"] = encPassword;
    }
    return serializeResponse(res);
  }

  if (type == "bridge_status") {
    return buildBridgeStatusJson("bridge_status");
  }

  if (type == "bridge_start") {
    if (!usbCdcRuntimeEnabled) {
      return makeJsonError("usb_cdc_disabled_in_stealth");
    }
    String modeStr = doc["mode"] | "uart";
    modeStr.toLowerCase();
    uint8_t reqMode = BRIDGE_MODE_UART;
    if (modeStr == "ble") reqMode = BRIDGE_MODE_BLE;
    else if (modeStr == "ws" || modeStr == "wifi") reqMode = BRIDGE_MODE_WS;

    if (reqMode == BRIDGE_MODE_WS) {
      if (bridgeActive && bridgeMode != BRIDGE_MODE_WS) {
        stopSerialBridge("switch_to_ws");
      }
      if (!bridgeActive || bridgeMode != BRIDGE_MODE_WS) {
        enterSerialBridgeNow(BRIDGE_MODE_WS, false);
      }
      JsonDocument res;
      res["ok"] = true;
      res["type"] = "bridge_start";
      res["msg"] = "ws_bridge_started";
      res["bridgeActive"] = true;
      res["bridgeMode"] = "ws";
      res["wsPort"] = 81;
      res["wsPath"] = "/bridge";
      res["wsToken"] = issueWsBridgeToken();
      res["wsTokenTtlSec"] = (uint32_t)(WS_BRIDGE_TOKEN_TTL_MS / 1000UL);
      res["usbCdcConnected"] = usbCdcRuntimeEnabled ? (bool)USBSerial : false;
      return serializeResponse(res);
    }

    if (reqMode == BRIDGE_MODE_BLE) {
      if (!bleEnabled || !bleInitialized) {
        return makeJsonError("ble_disabled");
      }
      if (bleMode != "nus" || !bleBridgeTxChar || !bleBridgeRxChar) {
        return makeJsonError("ble_bridge_unavailable_in_hid_mode");
      }
      if (!bleConnected) {
        return makeJsonError("ble_not_connected");
      }
      if (!bleIsAuthorized()) {
        return makeJsonError("ble_not_authorized");
      }
      if (bridgeActive && bridgeMode != BRIDGE_MODE_BLE) {
        stopSerialBridge("switch_to_ble");
      }
      if (bridgeActive && bridgeMode == BRIDGE_MODE_BLE) {
        bleBridgeClearRx();
        bleBridgeTxPendingLen = 0;
        return buildBridgeStatusJson("ble_bridge_already_active");
      }
      // BLE 透传使用独立特征值 6e400004/05，无需等待串口切波特率，立即就绪
      enterSerialBridgeNow(BRIDGE_MODE_BLE, !fromBle);
      JsonDocument res;
      res["ok"] = true;
      res["type"] = "bridge_start";
      res["msg"] = "ble_bridge_started";
      res["bridgeActive"] = true;
      res["bridgeMode"] = "ble";
      res["bridgeBaud"] = bridgeBaud;
      res["usbCdcConnected"] = usbCdcRuntimeEnabled ? (bool)USBSerial : false;
      res["bleMtu"] = (uint16_t)bleNegotiatedMtu;
      res["bleBridgeSubscribed"] = (bool)bleBridgeSubscribed;
      return serializeResponse(res);
    }

    if (!doc["baud"].isNull()) {
      bridgeBaud = clampBridgeBaud(doc["baud"].as<uint32_t>());
    }
    if (doc["save"] | false) {
      saveAppSettings();
    }
    if (bridgeActive && bridgeMode != BRIDGE_MODE_UART) {
      stopSerialBridge("switch_to_uart");
    }
    if (bridgeActive && bridgeMode == BRIDGE_MODE_UART) {
      Serial.flush();
      Serial.updateBaudRate(bridgeBaud);
      return buildBridgeStatusJson("bridge_already_active");
    }
    // 经串口触发时延后 45ms 再切换波特率，确保当前 JSON 回执在 115200 完整发出
    scheduleSerialBridgeStart(fromSerial ? 45 : 15, BRIDGE_MODE_UART);
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "bridge_start";
    res["msg"] = "bridge_starting";
    res["bridgeActive"] = true;
    res["bridgeMode"] = "uart";
    res["bridgeBaud"] = bridgeBaud;
    res["usbCdcConnected"] = usbCdcRuntimeEnabled ? (bool)USBSerial : false;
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
    res["bridgeMode"] = "none";
    res["bridgeBaud"] = bridgeBaud;
    res["bridgeUartToUsbBytes"] = u2c;
    res["bridgeUsbToUartBytes"] = c2u;
    return serializeResponse(res);
  }

  if (type == "wifi_scan") return handleWifiScanCommand();
  if (type == "wifi_status") return handleWifiStatusCommand();
  if (type == "wifi_list") return handleWifiListCommand();
  if (type == "wifi_save") return handleWifiSaveCommand(doc, fromSerial, fromBle);
  if (type == "wifi_connect") return handleWifiConnectSavedCommand(doc, fromSerial, fromBle);
  if (type == "wifi_delete") return handleWifiDeleteCommand(doc);
  if (type == "wifi_ap_stop") return handleWifiApStopCommand();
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
    hidOutKeyReleaseAll();
    hidOutMouseRelease(MOUSE_ALL);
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
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    const char* textPtr = doc["text"] | (const char*)nullptr;
    size_t textLen = textPtr ? strlen(textPtr) : 0;
    if (!textPtr || textLen == 0) return makeJsonError("empty_text");
    JsonObject config = doc["config"].as<JsonObject>();
    if (!config.isNull()) {
      applyTypingConfigFromJson(config);
      saveAppSettings();
    }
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
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    String text = doc["text"] | "";
    if (!text.length() || text.length() > 64) return makeJsonError("invalid_raw_text");
    for (size_t i = 0; i < text.length(); i++) {
      char c = text[i];
      if (c == '\n') hidOutKeyWrite(KEY_RETURN);
      else if (c == '\t') hidOutKeyWrite(KEY_TAB);
      else if (c != '\r') hidOutKeyWrite((uint8_t)c);
    }
    lastKeepAliveAt = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_text_raw";
    return serializeResponse(res);
  }

  // ===== 实时按键按下/弹起事件（供软件 KVM 硬件级转发） =====
  if (type == "hid_key_event") {
    if (isAnyHidBusy()) return makeJsonError("typing_busy");
    String action = doc["action"] | "tap";
    action.toLowerCase();
    if (action == "release_all") {
      hidOutKeyReleaseAll();
      hidOutMouseRelease(MOUSE_ALL);
      return makeJsonOk("released_all");
    }
    uint8_t code = (uint8_t)(doc["code"] | 0);
    if (code == 0) {
      String keyName = doc["key"] | "";
      code = lookupHidKeyCode(keyName);
    }
    if (code == 0) return makeJsonError("invalid_key");
    if (action == "press" || action == "down") hidOutKeyPress(code);
    else if (action == "release" || action == "up") hidOutKeyRelease(code);
    else hidOutKeyWrite(code);
    lastKeepAliveAt = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_key_event";
    return serializeResponse(res);
  }

  // ===== 多媒体遥控键（音量/静音/播放暂停/切歌/亮度） =====
  if (type == "hid_media") {
    uint16_t usage = (uint16_t)(doc["code"] | 0);
    if (usage == 0) {
      String keyName = doc["key"] | "";
      usage = lookupMediaUsageCode(keyName);
    }
    if (usage == 0) return makeJsonError("invalid_media_key");
    hidOutMediaTap(usage);
    lastKeepAliveAt = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_media";
    res["code"] = usage;
    return serializeResponse(res);
  }

  // ===== USB 游戏手柄（摇杆 / 十字键 / 按键） =====
  if (type == "hid_gamepad") {
    if (!GamepadPtr) return makeJsonError("gamepad_disabled_in_stealth");
    String action = doc["action"] | "state";
    action.toLowerCase();
    if (action == "press") {
      int btn = clampInt(doc["button"] | 0, 0, 31);
      GamepadPtr->pressButton((uint8_t)btn);
    } else if (action == "release") {
      int btn = clampInt(doc["button"] | 0, 0, 31);
      GamepadPtr->releaseButton((uint8_t)btn);
    } else if (action == "reset") {
      GamepadPtr->send(0, 0, 0, 0, 0, 0, 0, 0);
    } else {
      int8_t lx = (int8_t)clampInt(doc["lx"] | 0, -127, 127);
      int8_t ly = (int8_t)clampInt(doc["ly"] | 0, -127, 127);
      int8_t rx = (int8_t)clampInt(doc["rx"] | 0, -127, 127);
      int8_t ry = (int8_t)clampInt(doc["ry"] | 0, -127, 127);
      int8_t lt = (int8_t)clampInt(doc["lt"] | 0, -127, 127);
      int8_t rt = (int8_t)clampInt(doc["rt"] | 0, -127, 127);
      uint8_t hat = (uint8_t)clampInt(doc["hat"] | 0, 0, 8);
      uint32_t buttons = doc["buttons"] | 0UL;
      GamepadPtr->send(lx, ly, rx, ry, lt, rt, hat, buttons);
    }
    lastKeepAliveAt = millis();
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_gamepad";
    return serializeResponse(res);
  }

  // ===== USB MIDI 打击垫 / 控制器（需将 usbProfile 切为 midi 并重启） =====
  if (type == "hid_midi") {
    if (!MidiPtr || !usbMidiRuntimeEnabled) return makeJsonError("midi_profile_not_active");
    String action = doc["action"] | "note_on";
    action.toLowerCase();
    uint8_t ch = (uint8_t)clampInt(doc["channel"] | 1, 1, 16);
    if (action == "note_on") {
      uint8_t note = (uint8_t)clampInt(doc["note"] | 60, 0, 127);
      uint8_t vel = (uint8_t)clampInt(doc["velocity"] | 100, 0, 127);
      MidiPtr->noteOn(note, vel, ch);
      int durMs = clampInt(doc["durationMs"] | 0, 0, 2000);
      if (durMs > 0) {
        scheduleMidiNoteOff(note, ch, durMs);
      } else {
        cancelMidiNoteOff(note, ch);
      }
    } else if (action == "note_off") {
      uint8_t note = (uint8_t)clampInt(doc["note"] | 60, 0, 127);
      cancelMidiNoteOff(note, ch);
      MidiPtr->noteOff(note, 0, ch);
    } else if (action == "cc") {
      uint8_t cc = (uint8_t)clampInt(doc["cc"] | 1, 0, 127);
      uint8_t val = (uint8_t)clampInt(doc["value"] | 0, 0, 127);
      MidiPtr->controlChange(cc, val, ch);
    } else if (action == "program") {
      uint8_t prog = (uint8_t)clampInt(doc["program"] | 0, 0, 127);
      MidiPtr->programChange(prog, ch);
    } else {
      return makeJsonError("invalid_midi_action");
    }
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_midi";
    return serializeResponse(res);
  }

  // ===== HID LED 反向信道查询 / 清空 =====
  if (type == "hid_led_status" || type == "hid_led_clear") {
    if (type == "hid_led_clear") {
      portENTER_CRITICAL(&hidLedMux);
      hidLedRxLen = 0;
      hidLedRxBuf[0] = '\0';
      hidLedRxBitAcc = 0;
      hidLedRxBitCount = 0;
      portEXIT_CRITICAL(&hidLedMux);
    }
    JsonDocument res;
    res["ok"] = true;
    res["type"] = "hid_led_status";
    res["hidLedMask"] = (uint8_t)hidLedMask;
    res["capsLock"] = (bool)(hidLedMask & LED_CAPSLOCK);
    res["numLock"] = (bool)(hidLedMask & LED_NUMLOCK);
    res["scrollLock"] = (bool)(hidLedMask & LED_SCROLLLOCK);
    res["changeCount"] = (uint32_t)hidLedChangeCount;
    res["autoFixCapsLock"] = autoFixCapsLock;
    res["hidLedChannelEnabled"] = hidLedChannelEnabled;
    res["hidLedRxText"] = getHidLedRxTextCopy();
    return serializeResponse(res);
  }

  // ===== PSRAM 瞬时虚拟 U 盘（断电即焚 USBMSC） =====
  if (type == "msc_status") {
    return sgMscBuildStatusJson("msc_status");
  }
  if (type == "msc_mount") {
    bool writable = doc["writable"] | false;
    if (!sgMscMount(writable)) return makeJsonError("msc_mount_failed");
    return sgMscBuildStatusJson("msc_mounted");
  }
  if (type == "msc_eject") {
    sgMscEject();
    return sgMscBuildStatusJson("msc_ejected");
  }
  if (type == "msc_wipe") {
    sgMscWipe();
    return sgMscBuildStatusJson("msc_wiped");
  }
  if (type == "msc_delete") {
    String name = doc["name"] | "";
    if (!name.length()) return makeJsonError("msc_name_empty");
    if (sgMscIsMountedWritable()) return makeJsonError("msc_mounted_writable_eject_first");
    if (!sgMscDeleteFile(name)) return makeJsonError("msc_file_not_found");
    return sgMscBuildStatusJson("msc_deleted");
  }
  if (type == "msc_put") {
    String name = doc["name"] | "";
    const char* b64 = doc["b64"] | (const char*)nullptr;
    if (!name.length() || !b64) return makeJsonError("msc_invalid_args");
    if (sgMscIsMountedWritable()) return makeJsonError("msc_mounted_writable_eject_first");
    size_t b64Len = strlen(b64);
    size_t maxOut = (b64Len * 3) / 4 + 8;
    uint8_t* rawBuf = (uint8_t*)allocBigBuffer(maxOut);
    if (!rawBuf) return makeJsonError("msc_oom");
    size_t outLen = 0;
    int rc = mbedtls_base64_decode(rawBuf, maxOut, &outLen, reinterpret_cast<const unsigned char*>(b64), b64Len);
    if (rc != 0) {
      free(rawBuf);
      return makeJsonError("msc_b64_decode_failed");
    }
    String savedName;
    bool ok = sgMscPutFile(name, rawBuf, outLen, &savedName);
    free(rawBuf);
    if (!ok) {
      return makeJsonError(sgMscIsMountedWritable() ? "msc_mounted_writable_eject_first" : "msc_write_failed");
    }
    if (doc["mount"] | false) {
      sgMscMount(doc["writable"] | false);
    }
    return sgMscBuildStatusJson("msc_file_written");
  }

  // ===== Wake-on-LAN / Webhook =====
  if (type == "wol_send") {
    String mac = doc["mac"] | wolDefaultMac;
    String ip = doc["ip"] | "255.255.255.255";
    uint16_t port = (uint16_t)clampInt(doc["port"] | 9, 1, 65535);
    if (!mac.length()) return makeJsonError("wol_mac_empty");
    if (doc["save"] | false) {
      wolDefaultMac = mac;
      saveAppSettings();
    }
    bool ok = sgSendWakeOnLan(mac, ip, port);
    JsonDocument res;
    res["ok"] = ok;
    res["type"] = "wol_send";
    res["mac"] = mac;
    res["msg"] = ok ? "wol_packet_sent" : "wol_send_failed";
    return serializeResponse(res);
  }

  if (type == "webhook_trigger") {
    String url = doc["url"] | webhookUrl;
    String method = doc["method"] | webhookMethod;
    String body = doc["body"] | webhookBody;
    if (!url.length()) return makeJsonError("webhook_url_empty");
    if (doc["save"] | false) {
      webhookUrl = url;
      webhookMethod = method;
      webhookBody = body;
      saveAppSettings();
    }
    String resp;
    int code = sgTriggerWebhook(url, method, body, &resp);
    JsonDocument res;
    res["ok"] = (code >= 200 && code < 400);
    res["type"] = "webhook_trigger";
    res["code"] = code;
    res["response"] = resp;
    res["msg"] = (code > 0) ? "webhook_done" : "webhook_failed";
    return serializeResponse(res);
  }

  // ===== 虚拟触控板 / 实时鼠标 =====
  if (type == "hid_mouse") {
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
      hidOutMouseClick(btn);
      lastKeepAliveAt = millis();
    } else if (action == "dblclick") {
      hidOutMouseClick(btn);
      delay(55);
      hidOutMouseClick(btn);
      lastKeepAliveAt = millis();
    } else if (action == "press") {
      hidOutMousePress(btn);
      lastKeepAliveAt = millis();
    } else if (action == "release") {
      hidOutMouseRelease(btn);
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

  if (type == "ota_begin" || type == "ota_chunk" || type == "ota_end" || type == "ota_abort") {
    return handleFrameOtaCommand(type, doc);
  }
  if (type == "fs_begin" || type == "fs_chunk" || type == "fs_end" || type == "fs_abort") {
    return handleFrameFsCommand(type, doc);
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

// 可选 requestId 回显：旧客户端不带该字段时行为完全不变
String handleJsonCommand(JsonDocument& doc, bool fromSerial, bool fromBle) {
  String rid = "";
  JsonVariantConst v = doc["requestId"];
  if (v.is<const char*>()) rid = v.as<String>();
  else if (v.is<long>()) rid = String(v.as<long>());
  if (rid.length() > 64) rid = "";
  gCurrentRequestId = rid;
  String out = handleJsonCommandImpl(doc, fromSerial, fromBle);
  gCurrentRequestId = "";
  return out;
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

  // BLE 属于无线暴露通道，强制校验 token（常量时间比较 + 失败限流 + 绑定当前连接句柄）
  if (isBle) {
    const char* authErr = "unauthorized";
    bool authOk = false;
    if (!secretsConfigValid) {
      authErr = "secrets_not_configured";
    } else if (isAuthRateLimited()) {
      authErr = "auth_rate_limited";
    } else {
      String token = doc["token"] | "";
      if (passwordMatches(token)) {
        authOk = true;
        resetAuthFailures();
      } else {
        recordAuthFailure();
      }
    }
    if (!authOk) {
      free(payload);
      markLedError(1200);
      sendChannelLine(true, makeJsonError(authErr));
      return;
    }
    bleAuthorizedConnHandle = bleConnHandle;
    bleAuthorizedSessionGen = bleSessionGen;
  }

  bool silent = doc["silent"] | false;
  String result = handleJsonCommand(doc, !isBle, isBle);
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
  syncBleSessionCleanup();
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
    otaShaAbort();
    if (!isHttpTokenAuthorized()) {
      otaHasError = true;
      otaErrorMsg = "unauthorized";
      return;
    }
    if (!otaPasswordOk(server.hasHeader("X-OTA-Password") ? server.header("X-OTA-Password") : String(""))) {
      otaHasError = true;
      otaErrorMsg = "ota_password_required";
      return;
    }
    if (server.hasHeader("X-Firmware-SHA256") && server.header("X-Firmware-SHA256").length()) {
      if (!otaShaBeginFromHex(server.header("X-Firmware-SHA256"))) {
        otaHasError = true;
        otaErrorMsg = "ota_sha256_invalid";
        return;
      }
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
      otaShaUpdate(upload.buf, upload.currentSize);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (otaHasError || !otaInProgress) return;
    if (!otaShaVerifyAndFinish()) {
      Update.abort();
      otaHasError = true;
      otaErrorMsg = "ota_sha256_mismatch";
      otaInProgress = false;
      return;
    }
    if (Update.end(true)) {
      CONSOLE_LOG_PRINTF("Web OTA success: %u bytes\n", (unsigned)otaBytesWritten);
    } else {
      otaHasError = true;
      otaErrorMsg = Update.errorString();
      CONSOLE_LOG_PRINTF("OTA end failed: %s\n", otaErrorMsg.c_str());
    }
    otaInProgress = false;
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    otaShaAbort();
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

// ===================== PSRAM 瞬时 U 盘 HTTP 上传/下载接口 =====================
void handleMscListHttp() {
  if (!isHttpTokenAuthorized()) {
    sendHttpJson(makeJsonError("unauthorized"), 401);
    return;
  }
  sendHttpJson(sgMscBuildStatusJson("msc_list"), 200);
}

void handleMscUploadData() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    sgMscUploadOk = false;
    sgMscUploadErr = "";
    sgMscUploadName = server.hasArg("name") ? server.arg("name") : upload.filename;
    if (!isHttpTokenAuthorized()) {
      sgMscUploadErr = "unauthorized";
      return;
    }
    // 直接流式写入 FAT16 空闲簇，零额外 PSRAM 缓冲
    if (!sgMscStreamBegin(sgMscUploadName, &sgMscUploadErr)) {
      if (!sgMscUploadErr.length()) sgMscUploadErr = "msc_stream_begin_failed";
      return;
    }
    sgMscUploadOk = true;
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (sgMscUploadOk) {
      if (!sgMscStreamWrite(upload.buf, upload.currentSize, &sgMscUploadErr)) {
        sgMscUploadOk = false;
        if (!sgMscUploadErr.length()) sgMscUploadErr = "fat16_write_failed";
      }
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (sgMscUploadOk) {
      String saved;
      if (!sgMscStreamCommit(&saved, &sgMscUploadErr)) {
        sgMscUploadOk = false;
        if (!sgMscUploadErr.length()) sgMscUploadErr = "fat16_write_failed";
      } else {
        sgMscUploadName = saved;
      }
    } else {
      sgMscStreamAbort();
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    sgMscStreamAbort();
    sgMscUploadOk = false;
    sgMscUploadErr = "upload_aborted";
  }
}

void handleMscUploadDone() {
  bool ok = sgMscUploadOk;
  String err = sgMscUploadErr;
  // 每次请求结束强制复位上传状态并清理未提交流，防止空 POST 复用上一次成功标志
  sgMscStreamAbort();
  sgMscUploadOk = false;
  sgMscUploadErr = "";
  sgMscUploadName = "";

  if (!isHttpTokenAuthorized()) {
    sendHttpJson(makeJsonError("unauthorized"), 401);
    return;
  }
  if (!ok) {
    String msg = err.length() ? err : "msc_no_file_uploaded";
    int code = (msg == "msc_mounted_writable_eject_first") ? 409 : 400;
    sendHttpJson(makeJsonError(msg), code);
    return;
  }
  if (server.hasArg("mount") && server.arg("mount") == "1") {
    sgMscMount(server.hasArg("writable") && server.arg("writable") == "1");
  }
  sendHttpJson(sgMscBuildStatusJson("msc_uploaded"), 200);
}

void handleMscDownloadHttp() {
  if (!isHttpTokenAuthorized()) {
    sendHttpJson(makeJsonError("unauthorized"), 401);
    return;
  }
  if (sgMscIsMountedWritable()) {
    sendHttpJson(makeJsonError("msc_mounted_writable_eject_first"), 409);
    return;
  }
  String name = server.arg("name");
  if (!name.length()) {
    sendHttpJson(makeJsonError("msc_name_empty"), 400);
    return;
  }
  SgMscFileMeta meta;
  if (!sgMscFindFileMeta(name, &meta)) {
    sendHttpJson(makeJsonError("msc_file_not_found"), 404);
    return;
  }
  addCorsHeaders();
  server.sendHeader("Content-Disposition", "attachment; filename=\"" + meta.name83 + "\"");
  server.setContentLength(meta.size);
  server.send(200, "application/octet-stream", "");
  // 逐簇流式发送（512 B 栈缓冲），彻底杜绝 4 MB 双份 PSRAM OOM
  uint8_t chunkBuf[SG_MSC_CLUSTER_BYTES];
  uint32_t remaining = meta.size;
  uint16_t cur = meta.firstCluster;
  uint32_t guard = 0;
  while (remaining > 0 && cur >= 2 && cur < SG_MSC_TOTAL_CLUSTERS + 2 && guard++ < SG_MSC_TOTAL_CLUSTERS) {
    uint16_t next = 0;
    size_t want = remaining > SG_MSC_CLUSTER_BYTES ? SG_MSC_CLUSTER_BYTES : (size_t)remaining;
    size_t got = sgMscReadClusterChunk(cur, want, chunkBuf, &next);
    if (got == 0) break;
    server.sendContent_P(reinterpret_cast<const char*>(chunkBuf), got);
    remaining -= (uint32_t)got;
    cur = next;
  }
}

// ===================== WebSocket (Port 81) 消息回调 =====================
void onWsClientDisconnect() {
  // 已鉴权的 WebSocket 控制端断开：释放可能卡住的键鼠（打字/宏任务运行中不打断）
  if (!isAnyHidBusy()) {
    hidOutKeyReleaseAll();
    hidOutMouseRelease(MOUSE_ALL);
  }
}

String handleWsJsonMessage(const String& payload, bool& authorized) {
  JsonDocument doc(&psramAllocator);
  DeserializationError err = deserializeJson(doc, payload.c_str(), payload.length());
  if (err) return makeJsonError("json_parse_failed");
  if (!authorized) {
    if (!secretsConfigValid) return makeJsonError("secrets_not_configured");
    if (isAuthRateLimited()) return makeJsonError("auth_rate_limited");
    String tok = doc["token"] | "";
    if (!passwordMatches(tok)) {
      recordAuthFailure();
      return makeJsonError("unauthorized");
    }
    resetAuthFailures();
    authorized = true;
  }
  bool silent = doc["silent"] | false;
  String result = handleJsonCommand(doc, false, false);
  return silent ? String("") : result;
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
  if (!secretsConfigValid) {
    server.send(503, "text/plain; charset=utf-8", "secrets_not_configured: set secrets.h and reflash.");
    return;
  }
  if (isAuthRateLimited()) {
    long waitSec = (long)((authLockedUntilMs - millis()) / 1000UL) + 1;
    server.sendHeader("Retry-After", String(waitSec));
    server.send(429, "text/plain; charset=utf-8", "Too many failed attempts. Try again later.");
    return;
  }
  String password = server.arg("password");
  if (passwordMatches(password)) {
    resetAuthFailures();
    generateSessionToken();
    sessionExpiresAtMs = millis() + SESSION_TTL_MS;
    String cookie = "ESP32_AUTH=" + sessionToken + "; Max-Age=43200; Path=/; HttpOnly; SameSite=Lax";
    server.sendHeader("Set-Cookie", cookie);
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "");
    return;
  }
  recordAuthFailure();
  server.send(403, "text/html; charset=utf-8", "<meta charset='utf-8'><p>密码错误</p><p><a href='/'>返回</a></p>");
}

void handleLogout() {
  // 服务端立即撤销会话，而不仅仅是清除浏览器 Cookie
  if (isAuthenticated()) {
    sessionToken = "";
    sessionExpiresAtMs = 0;
  }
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
  bool apiAuthed = isAuthenticated();
  if (!apiAuthed) {
    if (!secretsConfigValid) {
      sendHttpJson(makeJsonError("secrets_not_configured"));
      return;
    }
    if (isAuthRateLimited()) {
      sendHttpJson(makeJsonError("auth_rate_limited"), 429);
      return;
    }
    String token = doc["token"] | "";
    String hdrTok = server.hasHeader("X-Auth-Token") ? server.header("X-Auth-Token") : String("");
    if (passwordMatches(token) || passwordMatches(hdrTok)) {
      resetAuthFailures();
      apiAuthed = true;
    } else {
      recordAuthFailure();
    }
  }
  if (!apiAuthed) {
    sendHttpJson(makeJsonError("unauthorized"));
    return;
  }
  String result = handleJsonCommand(doc, false, false);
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
    html += "<p>" + htmlEscape(ssid) + " ｜ RSSI " + String(rssi) + "</p>";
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
  server.send(200, "text/html; charset=utf-8", "<meta charset='utf-8'><p>已提交 Wi-Fi 连接请求，约 5~15 秒内完成连接。</p><pre>" + htmlEscape(result) + "</pre><p><a href='/'>返回</a></p>");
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
  if (!isHttpTokenAuthorized()) {
    server.send(401, "text/plain; charset=utf-8", "Unauthorized");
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
  secretsConfigValid = validateSecretsConfig();
  if (!secretsConfigValid) {
    Serial.println("[SECURITY] secrets.h is missing weak/placeholder values (WEB_PASSWORD / SETUP_AP_PASS must be unique, >=8 chars).");
    Serial.println("[SECURITY] Wireless auth (HTTP/WS/BLE) and the setup hotspot are DISABLED until you fix secrets.h and reflash.");
  }
  Serial.println("ESP32-S3 HID Console + Dual-Serial Bridge Firmware start");
  Serial.print("Firmware: ");
  Serial.println(FIRMWARE_VERSION);
  Serial.print("Repo: ");
  Serial.println(REPO_URL);

  pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);

  // 先读取 NVS 配置，以便在 USB.begin() 前应用 USB 变色龙身份伪装与接口配置
  loadAppSettings();

  if (usbVid != 0) USB.VID(usbVid);
  if (usbPid != 0) USB.PID(usbPid);
  if (usbManufacturer.length()) USB.manufacturerName(usbManufacturer.c_str());
  if (usbProduct.length()) USB.productName(usbProduct.c_str());
  if (usbSerialNum.length()) USB.serialNumber(usbSerialNum.c_str());

  // 原生 USB OTG 复合设备（按 usbProfile 动态组合：standard / midi / stealth）
  usbCdcRuntimeEnabled = (usbProfile != "stealth");
  if (usbCdcRuntimeEnabled) {
    USBSerial.setRxBufferSize(4096);
    USBSerial.setTxTimeoutMs(20);
    USBSerial.enableReboot(false);
    USBSerial.begin();
  }
  Keyboard.onEvent(ARDUINO_USB_HID_KEYBOARD_LED_EVENT, onUsbKeyboardLedEvent);
  Keyboard.begin();
  Mouse.begin();
  ConsumerControl.begin();
  if (usbProfile != "stealth") {
    GamepadPtr = new USBHIDGamepad();
    GamepadPtr->begin();
  }
  if (usbProfile == "midi") {
    MidiPtr = new USBMIDI("SG-DUCK MIDI");
    MidiPtr->begin();
    usbMidiRuntimeEnabled = true;
  } else if (usbProfile == "standard") {
    sgMscInitUsb();
  }
  USB.begin();
  Serial.printf("USB started: profile=%s, VID=0x%04X, PID=0x%04X, bleMode=%s\n",
                usbProfile.c_str(), (unsigned)usbVid, (unsigned)usbPid, bleMode.c_str());

  applyRgbColor(0, 60, 220);

  littleFsMounted = LittleFS.begin(true);
  Serial.println(littleFsMounted ? "LittleFS mounted" : "LittleFS mount failed");

  connectSavedWifiAsync();
  initBleIfNeeded();

  // 会话令牌仅在成功登录后生成（见 handleLogin），启动时不再预激活
  const char* headerKeys[] = {"Cookie", "X-Auth-Token", "Origin", "Access-Control-Request-Private-Network", "X-Firmware-SHA256", "X-OTA-Password"};
  server.collectHeaders(headerKeys, 6);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/index.html", HTTP_GET, handleRoot);
  server.on("/login", HTTP_POST, handleLogin);
  server.on("/logout", HTTP_GET, handleLogout);
  server.on("/logout", HTTP_POST, handleLogout);
  server.on("/api/message", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/message", HTTP_POST, handleApiMessage);
  server.on("/api/ota", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/ota", HTTP_POST, handleOtaDone, handleOtaUpload);
  server.on("/api/fs/list", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/fs/list", HTTP_GET, handleFsListHttp);
  server.on("/api/fs/upload", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/fs/upload", HTTP_POST, handleFsUploadDone, handleFsUploadData);
  server.on("/api/msc/list", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/msc/list", HTTP_GET, handleMscListHttp);
  server.on("/api/msc/upload", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/msc/upload", HTTP_POST, handleMscUploadDone, handleMscUploadData);
  server.on("/api/msc/download", HTTP_OPTIONS, sendHttpOptions);
  server.on("/api/msc/download", HTTP_GET, handleMscDownloadHttp);
  server.on("/portal_scan", HTTP_GET, handlePortalScan);
  server.on("/portal_save", HTTP_POST, handlePortalSave);
  server.on("/portal_clear", HTTP_POST, handlePortalClear);
  server.onNotFound(handleNotFound);

  server.begin();
  sgWsBegin();
  lastKeepAliveAt = millis();
  Serial.println("Web server (80) + WebSocket (81) started (ready).");

  if (bridgeAutoStart && usbCdcRuntimeEnabled) {
    Serial.printf("Bridge auto-start scheduled (%lu bps).\n", (unsigned long)bridgeBaud);
    scheduleSerialBridgeStart(800);
  }
}

void loop() {
  if (!secretsConfigValid) {
    static unsigned long lastSecretsWarnMs = 0;
    if (millis() - lastSecretsWarnMs > 1500) {
      lastSecretsWarnMs = millis();
      markLedError(1200);
    }
  }
  handleResetButton();
  processSerialBridge();
  processWifiConnection();
  server.handleClient();
  sgWsProcess(WEB_PASSWORD, handleWsJsonMessage, handleWsBridgeBinary, getActiveWsBridgeToken(), onWsClientDisconnect, consumeWsBridgeToken);
  if (!isUartBridgeClaimed()) {
    handleSerialInput();
  }
  handleBleInput();
  processTypingTask();
  processMacroTask();
  processPendingMidiNotes();
  processKeepAlive();
  processStatusLed();
  processFrameTransferTimeouts();

  if (rebootScheduled && (long)(millis() - rebootAtMs) >= 0) {
    rebootScheduled = false;
    ESP.restart();
  }
}
