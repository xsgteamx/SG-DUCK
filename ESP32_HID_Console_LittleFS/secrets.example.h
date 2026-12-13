#pragma once

// 复制本文件为 secrets.h 并填写你自己的本地配置（切勿将 secrets.h 提交到 Git 仓库）
// Copy this file to secrets.h and customize your own values. Do NOT commit secrets.h.

const char* WEB_PASSWORD  = "CHANGE_ME_WEB_PASSWORD"; // 本地 Wi-Fi 网页、/api/message、BLE 与 OTA 鉴权 Token
const char* SETUP_AP_SSID = "SG_Duck";                // 配网热点名称（AP SSID）
const char* SETUP_AP_PASS = "CHANGE_ME_12345678";     // 配网热点密码（至少 8 位）
const char* DEVICE_NAME   = "SG_Duck";                // 设备显示名 & BLE 5.0 广播名
