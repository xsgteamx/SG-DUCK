#pragma once

// 复制本文件为 secrets.h 并填写你自己的本地配置（切勿将 secrets.h 提交到 Git 仓库）
// Copy this file to secrets.h and customize your own values. Do NOT commit secrets.h.
//
// Fail-closed：固件不会再回退到本示例文件。未创建 secrets.h 会直接编译失败；
// WEB_PASSWORD / SETUP_AP_PASS 为空、少于 8 位或仍是示例值时，设备在运行时拒绝全部无线鉴权并禁用配网热点。
// The firmware no longer falls back to this example file. Placeholder/short values disable all wireless auth.

const char* WEB_PASSWORD  = "CHANGE_ME_WEB_PASSWORD"; // 本地 Wi-Fi 网页、/api/message、BLE 与 OTA 鉴权 Token（>=8 位且必须修改）
const char* SETUP_AP_SSID = "SG_Duck";                // 配网热点名称（AP SSID）
const char* SETUP_AP_PASS = "CHANGE_ME_12345678";     // 配网热点密码（>=8 位且必须修改）
const char* DEVICE_NAME   = "SG_Duck";                // 设备显示名 & BLE 5.0 广播名

// 可选：额外允许跨域访问设备 API 的控制台 Origin（例如自建的 https://duck.example.com），默认仅放行
// GitHub Pages / localhost / 设备自身地址。 Optional extra CORS origin (exact match).
// #define EXTRA_ALLOWED_ORIGIN "https://duck.example.com"

// 可选：独立 OTA 口令（非空时 /api/ota 与分片 OTA 需额外携带 X-OTA-Password / otaPassword）。
// Optional separate OTA password.
// #define OTA_PASSWORD "change-me-ota-password"
