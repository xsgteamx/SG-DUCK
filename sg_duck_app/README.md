# SG-DUCK Mobile Console (Flutter Android App)

面向 **SG-DUCK V11（ESP32-S3）** 的原生移动控制台，支持 **BLE 5.0 (NUS GATT)** 与 **Wi-Fi 局域网 HTTP** 双模控板，内置赛博极客鸭定制启动图标与自适应图标。

## 核心功能

- **BLE 5.0 + Wi-Fi 双模直连**：免插线、不断外网；BLE 连接后自动同步开发板 Wi-Fi IP，鉴权 Token 与固件 `secrets.h` 中配置的 `WEB_PASSWORD` 保持一致。
- **无线虚拟触控板 & 实时键盘**：单指移动（35ms 自动合包）、轻点左键、双击、独立右侧滚轮条、灵敏度调节、触感震动反馈、短句直发与快捷方向/组合键。
- **输入工作台 & 手机文件 Base64 传输**：支持 6 档速度预设、中文转 `\uXXXX` / 跳过 / 保留、从手机选任意文件自动 `gzip` 压缩并生成 PowerShell / Bash / TXT (SHA-256) / 纯 Base64 解码脚本，带进度条与全局急停。
- **板载 LittleFS 快捷宏库**：内置常用组合键速发，支持对板载 DuckyScript 宏脚本的增删改查与一键运行。
- **V11 双串口透传监控与控制**：透传期间手机可经 BLE / Wi-Fi 实时查看 OTG CDC 连接态、CH343 ↔ OTG 双向字节流量、切换波特率（115200 ~ 2000000 bps）、开关开机自启或远程一键退出透传。
- **设备管理 & Web OTA**：硬件遥测（PSRAM / LittleFS / MTU）、防锁屏保活配置、BLE/RGB 灯控制、2.4GHz Wi-Fi 扫描配网、局域网 Web OTA 刷入 `.bin` 固件、LittleFS 文件管理与实时日志终端。

## 零本机安装 SDK：GitHub Actions 免费云端打包 APK

1. 在 GitHub 新建一个私有或公开仓库（例如 `sg-duck-app`）。
2. 在本目录 `sg_duck_app` 下执行：
   ```bash
   git init
   git branch -M main
   git add .
   git commit -m "feat: initial SG-DUCK V11 mobile app with cyber duck icon"
   git remote add origin https://github.com/<你的用户名>/sg-duck-app.git
   git push -u origin main
   ```
3. 打开 GitHub 仓库顶部的 **Actions** 页面，等待 **Build SG-DUCK Android APK** 运行完成（约 3~5 分钟）。
4. 点进该次构建页面，在底部 **Artifacts** 处下载 `SG-DUCK-Android-APK`，解压得到 `SG-DUCK-v1.0.0-release.apk`，传到安卓手机直接安装即可。

## 若未来在本机安装 Flutter 后本地构建

```bash
flutter create --platforms=android .   # 仅补齐 gradlew，不覆盖已有配置
flutter pub get
flutter build apk --release
```
生成的安装包位于 `build/app/outputs/flutter-apk/app-release.apk`。
