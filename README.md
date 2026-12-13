# 🦆 SG-DUCK

**ESP32-S3 All-in-One Wireless HID Console, Zero-NIC Dual-Serial Bridge & Mobile App**

SG-DUCK（V11）是一个基于 **ESP32-S3（推荐 16MB Flash + 8MB OPI PSRAM + 双 Type-C）** 的多合一开源硬件工具套件，集成了 **USB 串口 / BLE 5.0 / Wi-Fi 三模无线键鼠控制**、**零新增网卡双机高速串口隧道**、**板载 DuckyScript 宏库**、**Web OTA** 以及配套的 **Flutter 移动控制台 App**。

- 🌐 **在线控制台（GitHub Pages）**：https://xsgteamx.github.io/SG-DUCK/
- 📦 **开源仓库**：https://github.com/xsgteamx/SG-DUCK

---

## ✨ 核心特性（V11）

- **三合一原生 USB OTG 复合设备**：同时枚举为 `USB CDC (/dev/ttyACM0) + HID 键盘 + HID 鼠标`，**目标机零新增虚拟网卡**。
- **V11 零网卡双串口透传（CH343 ↔ 原生 USB CDC）**：
  - 最高支持 `2,000,000 bps`（推荐 `921600 bps`），透传期间 BLE 5.0 / Wi-Fi 带外监控与启停依然在线。
  - 配套纯 Python 桥接工具 [`sg_serial_bridge.py`](ESP32_HID_Console_LittleFS/tools/sg_serial_bridge.py)（COBS + CRC32 + 滑动窗口重传），支持 **免网卡多路并发 TCP 隧道（SSH / SCP / SFTP / VS Code Remote）** 与 **免 SSH 双向文件直传（SHA-256 校验）**。
- **三模统一控板（USB Serial / BLE 5.0 NUS / Wi-Fi HTTP）**：支持 1MB PSRAM 大包缓冲、6 档打字速度（最低 0ms 硬件极速）、中文 `\uXXXX` 转义、文件自动 gzip 转 Base64（PowerShell / Bash / TXT 一键还原）。
- **虚拟触控板 & 实时键盘 & DuckyScript 宏库**：板载 LittleFS 持久化存储快捷宏，手机端可直连 BLE 5.0 当目标机无线触控板使用。
- **物理按键盲操 & RGB 状态灯 & Web OTA**：`BOOT (GPIO0)` 短按切保活/退出透传、中按 1.5s 一键进透传、长按 5s 恢复出厂；支持局域网 Web OTA 无线升级与 LittleFS 在线文件管理。
- **Flutter 移动控制台 App（`sg_duck_app/`）**：定制赛博极客鸭图标，内置 GitHub Actions 免费云端自动编译 Android APK。

---

## 📁 Monorepo 目录结构

```text
SG-DUCK/
├── index.html                                  # 外部 Web 控制台（供 GitHub Pages 部署）
├── .github/workflows/build-apk.yml             # GitHub Actions 云端自动打包 Android APK
├── ESP32_HID_Console_LittleFS/                 # V11 ESP32-S3 固件 + 内置网页 + 串口桥工具
│   ├── ESP32_HID_Console_LittleFS.ino          # 主固件源码
│   ├── secrets.example.h                       # 密码/热点/设备名配置模板（不含真实密钥）
│   ├── partitions.csv                          # 16MB Flash 分区表（双 6.25MB OTA + LittleFS）
│   ├── data/index.html                         # 烧录进 LittleFS 的设备内置网页
│   ├── web_src/                                # 网页前端源码与构建脚本（build.mjs）
│   └── tools/sg_serial_bridge.py               # V11 零网卡双机 TCP 隧道与文件传输工具
└── sg_duck_app/                                # Flutter 移动端控制台（Android APK / iOS 通用架构）
```

---

## 🔐 本地密码配置（重要）

仓库**严禁提交真实密码与密钥**，仅提供模板文件 [`ESP32_HID_Console_LittleFS/secrets.example.h`](ESP32_HID_Console_LittleFS/secrets.example.h)。

首次编译固件前，请先复制模板创建本地配置（`secrets.h` 已加入 `.gitignore`，不会被提交）：

```bash
cp ESP32_HID_Console_LittleFS/secrets.example.h ESP32_HID_Console_LittleFS/secrets.h
```

编辑 `secrets.h`，将 `WEB_PASSWORD` 和 `SETUP_AP_PASS` 修改为你自己的密码：

```cpp
const char* WEB_PASSWORD  = "YOUR_STRONG_PASSWORD"; // Web 登录、/api/message、BLE 与 OTA 鉴权 Token
const char* SETUP_AP_SSID = "SG_Duck";              // 配网热点名称
const char* SETUP_AP_PASS = "YOUR_AP_PASSWORD_8+";  // 配网热点密码（至少 8 位）
const char* DEVICE_NAME   = "SG_Duck";              // 设备名称 & BLE 广播名
```

---

## 🚀 快速上手

### 1. 烧录 ESP32-S3 固件（Arduino IDE）
- 依赖库：`ArduinoJson`（v7）、`NimBLE-Arduino`（v2）。
- 推荐板卡配置（ESP32-S3 N16R8）：
  - `USB Mode`: `USB-OTG (TinyUSB)`
  - **`USB CDC On Boot`: `Disabled`**（重要：保证 `Serial` 指向 CH343，`USBSerial` 指向原生 USB OTG）
  - `PSRAM`: `OPI PSRAM`
  - `Flash Size`: `16MB`，分区表使用目录内的 `partitions.csv`
- 编译上传 `ESP32_HID_Console_LittleFS/ESP32_HID_Console_LittleFS.ino`，并使用 LittleFS 插件上传 `ESP32_HID_Console_LittleFS/data/` 目录。

### 2. 重新构建 Web 控制台（可选）
修改 `ESP32_HID_Console_LittleFS/web_src/` 后，运行即可同步生成内置页与根目录 GitHub Pages 页：
```bash
node ESP32_HID_Console_LittleFS/web_src/build.mjs
```

### 3. 使用 V11 零网卡双机串口隧道
```bash
# 目标机（Linux /dev/ttyACM0）放行本地 SSH
python3 ESP32_HID_Console_LittleFS/tools/sg_serial_bridge.py tunnel \
  --port /dev/ttyACM0 --allow ssh=127.0.0.1:22

# 控制机（Windows COMx）自动进出透传并映射本地 2222 端口
python ESP32_HID_Console_LittleFS/tools/sg_serial_bridge.py tunnel \
  --port COM3 --auto-bridge --listen 127.0.0.1:2222=ssh

# 连接目标机 SSH（零新增网卡）
ssh -p 2222 user@127.0.0.1
```

### 4. 获取 Android APK（直接下载 `.apk`，无需解压）
- 每次更新 `sg_duck_app/**` 或手动运行 **Actions → Build SG-DUCK Android APK**，GitHub Actions 会自动编译并**直接发布裸 `.apk` 到 GitHub Releases**。
- 打开 **[Releases 页面](https://github.com/xsgteamx/SG-DUCK/releases)** 或直接下载最新包：[`SG-DUCK-latest.apk`](https://github.com/xsgteamx/SG-DUCK/releases/download/app-latest/SG-DUCK-latest.apk)，在手机上安装即可（无需解压 zip）。

---

## 📄 License & Disclaimer

MIT License. 本项目仅用于个人学习、内网开发调试、自动化效率与合法授权环境，请勿用于未授权设备或任何违法场景。
