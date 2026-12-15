# 🦆 SG-DUCK

**ESP32-S3 All-in-One Wireless HID Console, Zero-NIC Dual-Serial/BLE Bridge, SG-Drop Bidirectional Share, 4 MB Virtual USB Drive & Mobile App**

SG-DUCK（V12.2）是一个基于 **ESP32-S3（推荐 16MB Flash + 8MB OPI PSRAM + 双 Type-C）** 的多合一开源硬件工具套件，集成了 **USB 串口 / BLE 5.0 / Wi-Fi 三模无线键鼠控制**、**零新增网卡双机高速串口 / BLE 5.0 隧道**、**SG-Drop 双向仿 LocalSend 网页互传**、**4 MB PSRAM 虚拟 U 盘（USB MSC）**、**板载 DuckyScript 宏库**、**Web OTA** 以及配套的 **Flutter 移动控制台 App（`v1.1.1`）**。

- 🌐 **在线控制台（GitHub Pages）**：https://xsgteamx.github.io/SG-DUCK/
- 📦 **开源仓库**：https://github.com/xsgteamx/SG-DUCK
- 📱 **Android APK 下载（双轨 Releases）**：https://github.com/xsgteamx/SG-DUCK/releases

---

## ✨ 核心特性（V12.2）

- **原生 USB OTG 多合一复合设备**：枚举为 `USB CDC (/dev/ttyACM0) + HID 键盘 + HID 鼠标 + 消费者媒体键 + 按需挂载 4 MB 虚拟 U 盘 (USB MSC)`，**目标机零新增虚拟网卡**。
- **4 MB PSRAM 虚拟 U 盘（USB MSC）**：基于片上 OPI PSRAM 构建 FAT16 虚拟盘（支持 Windows / Linux 8.3 短文件名、流式零拷贝读写与可写挂载保护），可在无驱动/无网环境下通过手机或 Web 控制台向目标机快速投递与回传文件。
- **SG-Drop 双向仿 LocalSend 网页互传**：
  - 纯 Python 标准库零依赖（[`sg_drop.py`](ESP32_HID_Console_LittleFS/tools/sg_drop.py)），经由串口/BLE 隧道在目标机与控制机均提供 `http://127.0.0.1:8088` 网页互传面板，按端口自动识别身份。
  - 支持 **128 KB 分片上传 + 自动重试 + SHA-256 校验**、**HTTP Range 流式下载**、**双向文本/剪贴板互传**、**截图粘贴直传** 与安全主机/来源校验。
  - 提供 Windows 一键启动器（[`SG-Drop.cmd`](ESP32_HID_Console_LittleFS/tools/SG-Drop.cmd) / [`sg-drop-win.ps1`](ESP32_HID_Console_LittleFS/tools/sg-drop-win.ps1)）与 Linux 目标机自动初始化脚本（[`init-linux.sh`](ESP32_HID_Console_LittleFS/tools/init-linux.sh)）。
- **零网卡双串口 / BLE 5.0 透传隧道**：
  - 支持 `CH343 ↔ 原生 USB CDC`（最高 `2,000,000 bps`，推荐 `921600 bps`）及 **`BLE 5.0 NUS ↔ USB CDC`** 无线二进制透传，透传期间带外监控与启停保持在线。
  - 配套纯 Python 桥接工具 [`sg_serial_bridge.py`](ESP32_HID_Console_LittleFS/tools/sg_serial_bridge.py)（COBS + CRC32 + 滑动窗口重传 + WinRT BLE 退避与 ACK 合并），支持 **免网卡多路并发 TCP 隧道（SSH / SCP / SFTP / VS Code Remote / SG-Drop）** 与 **免 SSH 双向文件直传（SHA-256 校验）**。
- **三模统一控板（USB Serial / BLE 5.0 NUS / Wi-Fi HTTP）**：支持 1 MB PSRAM 大包缓冲、6 档打字速度（最低 0ms 硬件极速）、中文 `\uXXXX` 转义、文件自动 gzip 转 Base64（PowerShell / Bash / TXT 一键还原）、虚拟触控板与板载 LittleFS DuckyScript 宏库。
- **物理按键盲操 & RGB 状态灯 & Web OTA**：`BOOT (GPIO0)` 短按切保活/退出透传、中按 1.5s 一键进透传、长按 5s 恢复出厂；支持局域网 Web OTA 无线升级与 LittleFS 在线文件管理。
- **Flutter 移动控制台 App（`sg_duck_app/`，v1.1.1）**：
  - 新增 **BLE 5.0 SG-Drop 双向流式互传** 与 **4 MB 虚拟 U 盘管理** 标签页，支持启动自动重连上次 BLE / Wi-Fi 设备。
  - GitHub Actions 内置 `flutter analyze` + `flutter test` 质量门禁、固定 Release 签名（支持手机直接覆盖升级）与 **双轨版本化 APK 发布（`app-v<版本>-b<构建号>` 永久留档 + `app-latest` 固定直链）**。

---

## 📁 Monorepo 目录结构

```text
SG-DUCK/
├── index.html                                  # 外部 Web 控制台（供 GitHub Pages 部署）
├── .github/workflows/build-apk.yml             # GitHub Actions 测试门禁 + 双轨版本化 APK 发布流水线
├── ESP32_HID_Console_LittleFS/                 # V12.2 ESP32-S3 固件 + 内置网页 + 跨平台工具链
│   ├── ESP32_HID_Console_LittleFS.ino          # 主固件源码
│   ├── sg_psram_msc.h                          # 4 MB OPI PSRAM 虚拟 U 盘（FAT16 USB MSC）
│   ├── sg_ble_hid.h                            # BLE 5.0 HID / NUS 无线通道
│   ├── sg_ws_server.h                          # WebSocket 实时控制服务
│   ├── secrets.example.h                       # 密码/热点/设备名配置模板（不含真实密钥）
│   ├── partitions.csv                          # 16MB Flash 分区表（双 6.25MB OTA + LittleFS）
│   ├── data/index.html                         # 烧录进 LittleFS 的设备内置网页
│   ├── web_src/                                # 网页前端源码与构建脚本（build.mjs）
│   └── tools/
│       ├── sg_serial_bridge.py                 # 零网卡双机串口 / BLE 5.0 TCP 隧道与文件直传工具
│       ├── sg_drop.py                          # SG-Drop 双向仿 LocalSend 网页互传服务（纯标准库）
│       ├── SG-Drop.cmd / sg-drop-win.ps1       # Windows 控制机一键启动器（自动连桥并打开网页）
│       ├── init-linux.sh / sg-duck-console.sh  # Linux 目标机自动部署脚本与终端控制台
│       ├── sg_kvm.py / sg_duck_mcp.py          # KVM 辅助与 MCP 集成工具
└── sg_duck_app/                                # Flutter 移动端控制台（v1.1.1，Android APK / iOS 通用架构）
```

---

## 🔐 本地密码配置（重要）

仓库**严禁提交真实密码与密钥**，仅提供模板文件 [`ESP32_HID_Console_LittleFS/secrets.example.h`](ESP32_HID_Console_LittleFS/secrets.example.h)。

首次编译固件前，请先复制模板创建本地配置（`secrets.h` 已加入 `.gitignore`，不会被提交）：

```bash
cp ESP32_HID_Console_LittleFS/secrets.example.h ESP32_HID_Console_LittleFS/secrets.h
```

> **Fail-closed**：固件不再回退到公开示例文件。未创建 `secrets.h` 将**编译失败**；`WEB_PASSWORD` / `SETUP_AP_PASS` 为空、少于 8 位或仍是示例值时，设备在运行时**拒绝全部 HTTP/WS/BLE 鉴权并禁用配网热点**（串口会打印指引）。
>
> **BLE 配对加密**：BLE 5.0 NUS 默认启用链路层配对加密（LE Secure Connections + Bonding），首次连接时手机/浏览器将弹出系统配对确认。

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

### 3. 启动 SG-Drop 双向互传 & 零网卡隧道
```bash
# 1) 目标机（Linux）一键部署串口桥 + SG-Drop 服务（可选离线 --from-local）
bash ESP32_HID_Console_LittleFS/tools/init-linux.sh

# 2) 控制机（Windows）双击运行一键启动器（自动建桥并打开 http://127.0.0.1:8088）
ESP32_HID_Console_LittleFS\tools\SG-Drop.cmd
```

或手动运行命令行隧道（零新增网卡 SSH / 任意 TCP 端口转发）：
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

### 4. 获取 Android APK（双轨 Releases，直接下载 `.apk`）
- 每次更新 `sg_duck_app/**` 或手动触发 **Actions → Build SG-DUCK Android APK**，通过 `flutter analyze` 与 `flutter test` 后，CI 会使用固定签名密钥构建并同步发布两条 Release 轨道：
  - **最新版固定直链（`app-latest`）**：[`SG-DUCK-latest.apk`](https://github.com/xsgteamx/SG-DUCK/releases/download/app-latest/SG-DUCK-latest.apk)（支持手机直接覆盖升级，无需卸载旧版、无需解压 zip）
  - **历史版本永久留档（`app-v<版本>-b<构建号>`）**：在 **[Releases 页面](https://github.com/xsgteamx/SG-DUCK/releases)** 查看各版本变更日志与历史 APK（如 `app-v1.1.1-b8`）。

---

## 📄 License & Disclaimer

MIT License. 本项目仅用于个人学习、内网开发调试、自动化效率与合法授权环境，请勿用于未授权设备或任何违法场景。
