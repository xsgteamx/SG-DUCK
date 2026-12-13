<div align="center">

<img src="assets/icon/sg_duck_icon.png" width="128" height="128" alt="SG-DUCK App Icon" style="border-radius: 26px;" />

# SG-DUCK Mobile Console

**ESP32-S3 无线键鼠 / 虚拟触控板 / DuckyScript 宏库 / V11 双串口透传 移动控制台**

![Flutter](https://img.shields.io/badge/Flutter-3.27-02569B?logo=flutter&logoColor=white)
![Platform](https://img.shields.io/badge/Android-APK%20Ready-3DDC84?logo=android&logoColor=white)
![Transport](https://img.shields.io/badge/Transport-BLE%205.0%20%7C%20Wi--Fi-00E5FF)
![Firmware](https://img.shields.io/badge/Firmware-V11%20Compatible-2563EB)
![License](https://img.shields.io/badge/License-MIT-slate)

[返回主仓库说明](../README.md) · [在线网页控制台](https://xsgteamx.github.io/SG-DUCK/) · [直接下载最新 APK (Releases)](https://github.com/xsgteamx/SG-DUCK/releases)

</div>

---

## 📱 简介

**SG-DUCK Mobile Console** 是 [SG-DUCK](../README.md) 硬件项目的官方配套移动客户端，基于 **Flutter (Material 3)** 构建，支持 **BLE 5.0 (Nordic UART Service)** 与 **Wi-Fi 局域网 HTTP** 双模控板。

配合插在目标电脑上的 ESP32-S3（V11 固件），手机可以**免插串口线、不断手机外网**，瞬间变身目标机的无线触控板、键盘、文件 Base64 注入器、宏发射器以及 V11 双串口透传的带外监控终端。

---

## 📦 直接下载与安装 Android APK（无需解压 zip）

本仓库已配置 GitHub Actions 自动发版流水线（[`.github/workflows/build-apk.yml`](../.github/workflows/build-apk.yml)），构建完成后**直接把裸 `.apk` 发布到 GitHub Releases**：

1. 打开 **[GitHub Releases 页面](https://github.com/xsgteamx/SG-DUCK/releases)**（或直接点直链：[`SG-DUCK-latest.apk`](https://github.com/xsgteamx/SG-DUCK/releases/download/app-latest/SG-DUCK-latest.apk)）。
2. 在手机浏览器直接下载 `.apk` 安装即可，**完全不用下载和解压 `.zip`**（首次安装请允许“安装未知来源应用”）。

> **权限说明**：Android 12+ 扫描蓝牙时请授予「附近设备」权限；Android 11 及以下按系统要求需开启定位权限以扫描 BLE 广播。

---

## ✨ 五大功能页一览

| 页面 | 核心能力 | 典型使用场景 |
| :--- | :--- | :--- |
| **⌨️ 工作台** | 普通文本输入、中文转 `\uXXXX` / 跳过 / 保留、6 档速度（20ms ~ 0ms 极速）、**手机选任意文件自动 `gzip` 转 Base64**（支持 PowerShell / Bash / TXT+SHA-256 / 纯 Base64 还原命令）、发送前预览、实时进度条 | 无网/受限电脑跨设备传代码、传配置文件、敲长命令 |
| **🖱️ 触控板** | 单指滑动（35ms 自动合包防抖）、轻点左键、双击、独立右侧滚轮条、灵敏度调节（`0.6x ~ 4.0x`）、触感震动反馈、短句无倒计时实时直发、常用方向/系统快捷键 | 手机直接当电脑无线键鼠/演示遥控器 |
| **⚡ 宏库** | 常用组合键速发（`Win+L` / `Win+D` / `Win+R` / 任务管理器 / `Alt+Tab` 等）、自定义组合键、同步板载 LittleFS 的 DuckyScript 宏脚本（新建 / 编辑 / 删除 / 一键运行） | 一键锁屏、一键开终端巡检、重复运维脚本自动化 |
| **📡 连接 & 透传** | BLE 5.0 扫描（自动置顶 `SG_Duck`、自动协商 MTU 512）、Wi-Fi IP / 配网热点（`192.168.4.1`）直连、BLE 自动同步开发板 IP、2.4GHz Wi-Fi 配网、**V11 双串口透传监控**（OTG CDC 状态、双向流量统计、切换波特率、远程启停） | 零网卡双机串口隧道运行期间用手机带外监控流量与切回 HID |
| **🔧 设备 & OTA** | 硬件遥测（固件版本、PSRAM、LittleFS、BLE MTU）、防锁屏保活策略、BLE 广播与 RGB 状态灯（GPIO48/38 & 亮度）、**局域网 Web OTA 刷入 `.bin` 固件**、LittleFS 文件上传/删除、实时日志终端 | 手机端免数据线给开发板无线升级固件或更新内置网页 |

---

## 🔗 快速连接指南

### 方式一：BLE 5.0 蓝牙直连（最推荐，不断手机外网）
1. 打开 App，切换到 **「连接」** 页。
2. 在 **「鉴权密码 Token」** 中输入你在固件 [`secrets.h`](../ESP32_HID_Console_LittleFS/secrets.example.h) 里配置的 `WEB_PASSWORD`（App 会自动记住）。
3. 点击 **「扫描附近 SG_Duck」**，点击列表中的 `SG_Duck` 连接。
4. 连上后顶部状态灯变绿，App 会自动同步开发板当前的 Wi-Fi IP 与板载宏库。

### 方式二：Wi-Fi 局域网 / 热点直连（适合大文件与 Web OTA）
1. 确保手机与 SG-DUCK 在同一局域网（或手机直连板载配网热点 `SG_Duck`，IP 为 `192.168.4.1`）。
2. 在 **「连接」** 页切换到 **Wi-Fi 局域网**，填写开发板 IP 与 Token，点击 **「测试并切换 Wi-Fi」** 即可。

---

## 🧩 通信协议与目录结构

App 与 V11 固件采用完全统一的双模 JSON 协议，无需修改固件即可对接：

- **BLE 5.0 (NUS GATT)**：
  - Service UUID: `6e400001-b5a3-f393-e0a9-e50e24dcca9e`
  - RX (Write / Write Without Response): `6e400002-b5a3-f393-e0a9-e50e24dcca9e`
  - TX (Notify): `6e400003-b5a3-f393-e0a9-e50e24dcca9e`
  - 帧格式：`\nESPMSG:<utf8_bytes>\n<json_with_token>`，按协商 MTU 自动分片限速写入。
- **Wi-Fi HTTP**：
  - 控制接口：`POST http://<ip>/api/message`（Header `X-Auth-Token` + JSON `token`）
  - 无线固件升级：`POST http://<ip>/api/ota?token=<token>`（Multipart 字段 `firmware`）
  - LittleFS 上传：`POST http://<ip>/api/fs/upload?token=<token>`（Multipart 字段 `file`）

```text
sg_duck_app/
├── assets/icon/sg_duck_icon.png          # 1024×1024 橡皮鸭主图标（母版）
├── assets/icon/export_icons.py           # 从母版导出 Android mipmap 与 Web logo
├── android/                              # Android 原生配置（BLE 权限、明文 HTTP、全密度自适应图标）
└── lib/
    ├── main.dart                         # 入口、赛博深色/浅色双主题与 5 页导航壳
    ├── models/sg_models.dart             # 状态模型、6 档速度、Unicode/Base64/Gzip/SHA-256 编解码器
    ├── services/
    │   ├── json_framer.dart              # 流式 JSON 拆包器、ESPMSG 封包与请求-响应队列
    │   ├── ble_transport.dart            # BLE 5.0 NUS 扫描、MTU 协商与分片收发引擎
    │   ├── wifi_transport.dart           # HTTP 控制与流式进度 Multipart 上传引擎
    │   └── sg_controller.dart            # 全局状态管理、35ms 鼠标合包与本地持久化
    └── screens/
        ├── workspace_screen.dart         # 输入工作台 & 手机文件转 Base64
        ├── live_screen.dart              # 无线虚拟触控板 & 实时键盘
        ├── macros_screen.dart            # 组合键速发 & LittleFS 宏库
        ├── network_screen.dart           # BLE / Wi-Fi 连接、2.4G 配网 & V11 双串口透传监控
        └── device_screen.dart            # 硬件遥测、保活、RGB/BLE 控制、Web OTA 与日志
```

---

## 🛠️ 本地编译与二次开发

如果你本机已安装 Flutter（`3.27.x`）与 Android SDK（JDK 17 + API 35）：

```bash
cd sg_duck_app
flutter create --platforms=android .   # 仅补齐本地 gradlew，不覆盖已有配置
flutter pub get
flutter analyze
flutter build apk --release
```

产物位于 `build/app/outputs/flutter-apk/app-release.apk`。

> **关于签名**：当前 Release 构建默认使用 debug 签名以便免密钥零配置直接安装；如需上架应用商店，请在 `android/app/build.gradle` 中替换为自定义 keystore 配置（切勿将 `.jks` / `.keystore` 提交至仓库，`.gitignore` 已默认屏蔽）。
