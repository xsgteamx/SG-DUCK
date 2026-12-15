#pragma once
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include "USBHIDKeyboard.h"
#include "USBHIDMouse.h"

// ===================== BLE HID 复合无线键鼠 + 多媒体模块 =====================
// 切换 bleMode="hid" 重启后，SG-DUCK 变为标准 BLE HID 键鼠（可直连 iPad / 手机 / 智能电视 / 电脑）
// 搭配 Wi-Fi (Web/App/WebSocket) 或 CH343 串口控制，可作为 USB + BLE 多设备切换器！

static const uint8_t SG_BLE_HID_REPORT_MAP[] = {
  // Report ID 1: Standard Keyboard (8 bytes: mod, reserved, 6 keys)
  0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
  0x85, 0x01,
  0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
  0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
  0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
  0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
  0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
  0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
  0xC0,

  // Report ID 2: Relative Mouse (4 bytes: buttons, dx, dy, wheel)
  0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
  0x85, 0x02,
  0x09, 0x01, 0xA1, 0x00,
  0x05, 0x09, 0x19, 0x01, 0x29, 0x05,
  0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
  0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
  0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38,
  0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x03, 0x81, 0x06,
  0xC0, 0xC0,

  // Report ID 3: Consumer Control (2 bytes: 16-bit usage code)
  0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,
  0x85, 0x03,
  0x15, 0x00, 0x26, 0xFF, 0x03,
  0x19, 0x00, 0x2A, 0xFF, 0x03,
  0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
  0xC0
};

extern volatile bool bleConnected;

static NimBLEHIDDevice* sgBleHidDev = nullptr;
static NimBLECharacteristic* sgBleHidKbdIn = nullptr;
static NimBLECharacteristic* sgBleHidKbdOut = nullptr;
static NimBLECharacteristic* sgBleHidMouseIn = nullptr;
static NimBLECharacteristic* sgBleHidMediaIn = nullptr;
static bool sgBleHidActive = false;
static uint8_t sgBleKbdReport[8] = {0};
static uint8_t sgBleExplicitMods = 0;
static uint8_t sgBleShiftKeyCount = 0;
static uint8_t sgBleMouseButtons = 0;

static inline bool sgBleHidCanSend() {
  return sgBleHidActive && bleConnected;
}

static void sgBleHidResetState() {
  memset(sgBleKbdReport, 0, sizeof(sgBleKbdReport));
  sgBleExplicitMods = 0;
  sgBleShiftKeyCount = 0;
  sgBleMouseButtons = 0;
}

// US-ASCII (0x20..0x7E) -> {hidUsage, needsShift}
static bool sgAsciiToHidUsage(uint8_t ascii, uint8_t* outUsage, bool* outShift) {
  *outShift = false;
  if (ascii >= 'a' && ascii <= 'z') { *outUsage = 0x04 + (ascii - 'a'); return true; }
  if (ascii >= 'A' && ascii <= 'Z') { *outUsage = 0x04 + (ascii - 'A'); *outShift = true; return true; }
  if (ascii >= '1' && ascii <= '9') { *outUsage = 0x1E + (ascii - '1'); return true; }
  switch (ascii) {
    case '0': *outUsage = 0x27; return true;
    case '\n': case '\r': *outUsage = 0x28; return true;
    case '\t': *outUsage = 0x2B; return true;
    case ' ':  *outUsage = 0x2C; return true;
    case '-':  *outUsage = 0x2D; return true;
    case '_':  *outUsage = 0x2D; *outShift = true; return true;
    case '=':  *outUsage = 0x2E; return true;
    case '+':  *outUsage = 0x2E; *outShift = true; return true;
    case '[':  *outUsage = 0x2F; return true;
    case '{':  *outUsage = 0x2F; *outShift = true; return true;
    case ']':  *outUsage = 0x30; return true;
    case '}':  *outUsage = 0x30; *outShift = true; return true;
    case '\\': *outUsage = 0x31; return true;
    case '|':  *outUsage = 0x31; *outShift = true; return true;
    case ';':  *outUsage = 0x33; return true;
    case ':':  *outUsage = 0x33; *outShift = true; return true;
    case '\'': *outUsage = 0x34; return true;
    case '"':  *outUsage = 0x34; *outShift = true; return true;
    case '`':  *outUsage = 0x35; return true;
    case '~':  *outUsage = 0x35; *outShift = true; return true;
    case ',':  *outUsage = 0x36; return true;
    case '<':  *outUsage = 0x36; *outShift = true; return true;
    case '.':  *outUsage = 0x37; return true;
    case '>':  *outUsage = 0x37; *outShift = true; return true;
    case '/':  *outUsage = 0x38; return true;
    case '?':  *outUsage = 0x38; *outShift = true; return true;
    case '!':  *outUsage = 0x1E; *outShift = true; return true;
    case '@':  *outUsage = 0x1F; *outShift = true; return true;
    case '#':  *outUsage = 0x20; *outShift = true; return true;
    case '$':  *outUsage = 0x21; *outShift = true; return true;
    case '%':  *outUsage = 0x22; *outShift = true; return true;
    case '^':  *outUsage = 0x23; *outShift = true; return true;
    case '&':  *outUsage = 0x24; *outShift = true; return true;
    case '*':  *outUsage = 0x25; *outShift = true; return true;
    case '(':  *outUsage = 0x26; *outShift = true; return true;
    case ')':  *outUsage = 0x27; *outShift = true; return true;
    default: return false;
  }
}

static bool sgArduinoKeyToBleHid(uint8_t key, uint8_t* outModBit, uint8_t* outUsage, bool* outShift) {
  *outModBit = 0;
  *outUsage = 0;
  *outShift = false;
  switch (key) {
    case KEY_LEFT_CTRL:  *outModBit = 0x01; return true;
    case KEY_LEFT_SHIFT: *outModBit = 0x02; return true;
    case KEY_LEFT_ALT:   *outModBit = 0x04; return true;
    case KEY_LEFT_GUI:   *outModBit = 0x08; return true;
    case KEY_RIGHT_CTRL: *outModBit = 0x10; return true;
    case KEY_RIGHT_SHIFT:*outModBit = 0x20; return true;
    case KEY_RIGHT_ALT:  *outModBit = 0x40; return true;
    case KEY_RIGHT_GUI:  *outModBit = 0x80; return true;
    case KEY_RETURN:     *outUsage = 0x28; return true;
    case KEY_ESC:        *outUsage = 0x29; return true;
    case KEY_BACKSPACE:  *outUsage = 0x2A; return true;
    case KEY_TAB:        *outUsage = 0x2B; return true;
    case KEY_CAPS_LOCK:  *outUsage = 0x39; return true;
    case KEY_F1:         *outUsage = 0x3A; return true;
    case KEY_F2:         *outUsage = 0x3B; return true;
    case KEY_F3:         *outUsage = 0x3C; return true;
    case KEY_F4:         *outUsage = 0x3D; return true;
    case KEY_F5:         *outUsage = 0x3E; return true;
    case KEY_F6:         *outUsage = 0x3F; return true;
    case KEY_F7:         *outUsage = 0x40; return true;
    case KEY_F8:         *outUsage = 0x41; return true;
    case KEY_F9:         *outUsage = 0x42; return true;
    case KEY_F10:        *outUsage = 0x43; return true;
    case KEY_F11:        *outUsage = 0x44; return true;
    case KEY_F12:        *outUsage = 0x45; return true;
    case KEY_PRINT_SCREEN:*outUsage = 0x46; return true;
    case KEY_SCROLL_LOCK:*outUsage = 0x47; return true;
    case KEY_PAUSE:      *outUsage = 0x48; return true;
    case KEY_INSERT:     *outUsage = 0x49; return true;
    case KEY_HOME:       *outUsage = 0x4A; return true;
    case KEY_PAGE_UP:    *outUsage = 0x4B; return true;
    case KEY_DELETE:     *outUsage = 0x4C; return true;
    case KEY_END:        *outUsage = 0x4D; return true;
    case KEY_PAGE_DOWN:  *outUsage = 0x4E; return true;
    case KEY_RIGHT_ARROW:*outUsage = 0x4F; return true;
    case KEY_LEFT_ARROW: *outUsage = 0x50; return true;
    case KEY_DOWN_ARROW: *outUsage = 0x51; return true;
    case KEY_UP_ARROW:   *outUsage = 0x52; return true;
    case KEY_NUM_LOCK:   *outUsage = 0x53; return true;
    case KEY_MENU:       *outUsage = 0x65; return true;
    default:
      if (key >= 0x88) {
        *outUsage = key - 0x88;
        return true;
      }
      return sgAsciiToHidUsage(key, outUsage, outShift);
  }
}

static void sgBleHidInitOnServer(NimBLEServer* srv, const char* devName) {
  if (!srv) return;
  NimBLEDevice::setSecurityAuth(true, false, false);
  sgBleHidDev = new NimBLEHIDDevice(srv);
  sgBleHidKbdIn = sgBleHidDev->getInputReport(1);
  sgBleHidKbdOut = sgBleHidDev->getOutputReport(1);
  sgBleHidMouseIn = sgBleHidDev->getInputReport(2);
  sgBleHidMediaIn = sgBleHidDev->getInputReport(3);
  sgBleHidDev->setManufacturer("SG-DUCK");
  sgBleHidDev->setPnp(0x02, 0x05AC, 0x820A, 0x0110);
  sgBleHidDev->setHidInfo(0x00, 0x02);
  sgBleHidDev->setReportMap((uint8_t*)SG_BLE_HID_REPORT_MAP, sizeof(SG_BLE_HID_REPORT_MAP));
  sgBleHidDev->setBatteryLevel(100);
  srv->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setAppearance(0x03C1); // HID Keyboard
  adv->addServiceUUID(sgBleHidDev->getHidService()->getUUID());
  adv->setName(devName);
  adv->enableScanResponse(true);
  adv->start();
  sgBleHidActive = true;
}

static void sgBleHidNotifyReport(const uint8_t* rpt, size_t len) {
  if (!sgBleHidCanSend() || !sgBleHidKbdIn) return;
  sgBleHidKbdIn->setValue(rpt, len);
  for (int attempt = 0; attempt < 4; attempt++) {
    if (sgBleHidKbdIn->notify()) return;
    delay(4);
  }
}

static void sgBleHidSendKbd() {
  sgBleHidNotifyReport(sgBleKbdReport, sizeof(sgBleKbdReport));
}

static void sgBleHidKeyPress(uint8_t key) {
  if (!sgBleHidCanSend()) return;
  uint8_t mod = 0, usage = 0;
  bool shift = false;
  if (!sgArduinoKeyToBleHid(key, &mod, &usage, &shift)) return;
  if (mod) sgBleExplicitMods |= mod;
  if (usage) {
    bool already = false;
    for (int i = 2; i < 8; i++) {
      if (sgBleKbdReport[i] == usage) { already = true; break; }
    }
    if (!already) {
      for (int i = 2; i < 8; i++) {
        if (sgBleKbdReport[i] == 0) {
          sgBleKbdReport[i] = usage;
          if (shift) sgBleShiftKeyCount++;
          break;
        }
      }
    }
  }
  sgBleKbdReport[0] = sgBleExplicitMods | (sgBleShiftKeyCount > 0 ? 0x02 : 0x00);
  sgBleHidSendKbd();
}

static void sgBleHidKeyRelease(uint8_t key) {
  if (!sgBleHidCanSend()) return;
  uint8_t mod = 0, usage = 0;
  bool shift = false;
  if (!sgArduinoKeyToBleHid(key, &mod, &usage, &shift)) return;
  if (mod) sgBleExplicitMods &= (uint8_t)(~mod);
  if (usage) {
    for (int i = 2; i < 8; i++) {
      if (sgBleKbdReport[i] == usage) {
        sgBleKbdReport[i] = 0;
        if (shift && sgBleShiftKeyCount > 0) sgBleShiftKeyCount--;
      }
    }
  }
  sgBleKbdReport[0] = sgBleExplicitMods | (sgBleShiftKeyCount > 0 ? 0x02 : 0x00);
  sgBleHidSendKbd();
}

static void sgBleHidKeyReleaseAll() {
  sgBleExplicitMods = 0;
  sgBleShiftKeyCount = 0;
  memset(sgBleKbdReport, 0, sizeof(sgBleKbdReport));
  sgBleHidSendKbd();
}

static void sgBleHidKeyWrite(uint8_t key) {
  if (!sgBleHidCanSend() || !sgBleHidKbdIn) return;
  uint8_t mod = 0, usage = 0;
  bool shift = false;
  if (!sgArduinoKeyToBleHid(key, &mod, &usage, &shift)) return;
  uint8_t rpt[8];
  memcpy(rpt, sgBleKbdReport, sizeof(rpt));
  rpt[0] |= mod | (shift ? 0x02 : 0x00);
  if (usage) {
    for (int i = 2; i < 8; i++) {
      if (rpt[i] == usage) break;
      if (rpt[i] == 0) { rpt[i] = usage; break; }
    }
  }
  sgBleHidNotifyReport(rpt, sizeof(rpt));
  delay(8);
  sgBleHidNotifyReport(sgBleKbdReport, sizeof(sgBleKbdReport));
  delay(4);
}

static void sgBleHidMouseSend(uint8_t buttons, int8_t dx, int8_t dy, int8_t wheel) {
  if (!sgBleHidCanSend() || !sgBleHidMouseIn) return;
  uint8_t rpt[4] = { buttons, (uint8_t)dx, (uint8_t)dy, (uint8_t)wheel };
  sgBleHidMouseIn->setValue(rpt, sizeof(rpt));
  sgBleHidMouseIn->notify();
}

static void sgBleHidMouseMove(int8_t dx, int8_t dy, int8_t wheel) {
  sgBleHidMouseSend(sgBleMouseButtons, dx, dy, wheel);
}

static void sgBleHidMousePress(uint8_t btn) {
  if (!sgBleHidCanSend()) return;
  sgBleMouseButtons |= btn;
  sgBleHidMouseSend(sgBleMouseButtons, 0, 0, 0);
}

static void sgBleHidMouseRelease(uint8_t btn) {
  sgBleMouseButtons &= (uint8_t)(~btn);
  sgBleHidMouseSend(sgBleMouseButtons, 0, 0, 0);
}

static void sgBleHidMouseClick(uint8_t btn) {
  if (!sgBleHidCanSend()) return;
  sgBleHidMousePress(btn);
  delay(20);
  sgBleHidMouseRelease(btn);
}

static void sgBleHidMediaTap(uint16_t usage) {
  if (!sgBleHidCanSend() || !sgBleHidMediaIn) return;
  uint8_t rpt[2] = { (uint8_t)(usage & 0xFF), (uint8_t)((usage >> 8) & 0xFF) };
  sgBleHidMediaIn->setValue(rpt, sizeof(rpt));
  sgBleHidMediaIn->notify();
  delay(25);
  rpt[0] = 0; rpt[1] = 0;
  sgBleHidMediaIn->setValue(rpt, sizeof(rpt));
  sgBleHidMediaIn->notify();
}
