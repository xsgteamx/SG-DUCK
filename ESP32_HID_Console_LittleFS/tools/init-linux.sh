#!/usr/bin/env bash
set -euo pipefail

# SG-DUCK Linux 目标机一键快速初始化脚本
# 用法（在线）:
#   curl -fsSL https://raw.githubusercontent.com/xsgteamx/SG-DUCK/main/ESP32_HID_Console_LittleFS/tools/init-linux.sh | bash
# 用法（从板载 LittleFS 离线）:
#   SG_RAW_BASE="http://192.168.4.1" SG_TOKEN="<密码>" bash init-linux.sh
# 可选参数:
#   --dir <路径>        指定持久化目录（默认 <桌面>/workspace/sg-duck）
#   --from-local <目录> 从本地目录复制脚本（纯离线 U 盘拷贝后使用）
#   --no-sudo           跳过 udev 规则与 dialout 组配置
#   --no-autostart      跳过 systemd --user 开机自启配置
#   --no-selftest       跳过初始化后 selftest

REPO_RAW_DEFAULT="https://raw.githubusercontent.com/xsgteamx/SG-DUCK/main/ESP32_HID_Console_LittleFS/tools"
RAW_BASE="${SG_RAW_BASE:-$REPO_RAW_DEFAULT}"
AUTH_TOKEN="${SG_TOKEN:-}"
LOCAL_SRC=""
CUSTOM_DIR=""
DO_SUDO=1
DO_AUTOSTART=1
DO_SELFTEST=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dir) CUSTOM_DIR="$2"; shift 2 ;;
    --from-local) LOCAL_SRC="$2"; shift 2 ;;
    --no-sudo) DO_SUDO=0; shift ;;
    --no-autostart) DO_AUTOSTART=0; shift ;;
    --no-selftest) DO_SELFTEST=0; shift ;;
    -h|--help)
      sed -n '3,14p' "$0"
      exit 0
      ;;
    *) echo "[WARN] 忽略未知参数: $1"; shift ;;
  esac
done

detect_desktop_dir() {
  if command -v xdg-user-dir >/dev/null 2>&1; then
    local d
    d="$(xdg-user-dir DESKTOP 2>/dev/null || true)"
    if [[ -n "$d" && -d "$d" && "$d" != "$HOME" ]]; then
      echo "$d"
      return 0
    fi
  fi
  if [[ -d "$HOME/桌面" ]]; then echo "$HOME/桌面"; return 0; fi
  if [[ -d "$HOME/Desktop" ]]; then echo "$HOME/Desktop"; return 0; fi
  echo ""
}

DESKTOP_DIR="$(detect_desktop_dir)"
if [[ -n "$CUSTOM_DIR" ]]; then
  BASE_DIR="$CUSTOM_DIR"
elif [[ -n "$DESKTOP_DIR" ]]; then
  BASE_DIR="${DESKTOP_DIR}/workspace/sg-duck"
else
  BASE_DIR="${HOME}/workspace/sg-duck"
fi

echo "============================================================"
echo " SG-DUCK Linux 目标机一键初始化"
echo " 持久化目录 : ${BASE_DIR}"
echo " 桌面目录   : ${DESKTOP_DIR:-(无桌面环境)}"
echo " 脚本来源   : ${LOCAL_SRC:-$RAW_BASE}"
echo "============================================================"

mkdir -p "${BASE_DIR}/inbox" "${HOME}/.local/bin"
PYTHON_BIN="$(command -v python3 || echo /usr/bin/python3)"

FILES=(
  "sg_serial_bridge.py"
  "sg_drop.py"
  "sg_kvm.py"
  "sg_duck_mcp.py"
  "sg-duck-console.sh"
  "init-linux.sh"
)

fetch_file() {
  local name="$1"
  local dst="${BASE_DIR}/${name}"
  if [[ -n "$LOCAL_SRC" ]]; then
    if [[ -f "${LOCAL_SRC}/${name}" ]]; then
      if [[ ! "${LOCAL_SRC}/${name}" -ef "$dst" ]]; then
        cp -f "${LOCAL_SRC}/${name}" "$dst"
        echo "[OK] 本地复制: ${name}"
      else
        echo "[OK] 已在目标目录: ${name}"
      fi
      return 0
    else
      echo "[SKIP] 本地未找到: ${LOCAL_SRC}/${name}"
      return 1
    fi
  fi

  local url="${RAW_BASE%/}/${name}"
  if [[ -n "$AUTH_TOKEN" ]]; then
    url="${url}?token=${AUTH_TOKEN}"
  fi
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL "$url" -o "$dst"
  elif command -v wget >/dev/null 2>&1; then
    wget -qO "$dst" "$url"
  else
    python3 -c "import urllib.request, sys; urllib.request.urlretrieve(sys.argv[1], sys.argv[2])" "$url" "$dst"
  fi
  echo "[OK] 已下载: ${name}"
}

echo "--- [1/5] 获取核心脚本 ---"
for f in "${FILES[@]}"; do
  if ! fetch_file "$f"; then
    if [[ "$f" == "sg_serial_bridge.py" || "$f" == "sg-duck-console.sh" ]]; then
      echo "[ERR] 关键文件 ${f} 获取失败，请检查网络或使用 --from-local 指定离线目录。"
      exit 1
    fi
  fi
done

sed -i 's/\r$//' "${BASE_DIR}/sg-duck-console.sh" "${BASE_DIR}/init-linux.sh" 2>/dev/null || true
chmod +x "${BASE_DIR}"/*.py "${BASE_DIR}"/*.sh 2>/dev/null || true

echo "--- [2/5] 创建快捷软链与桌面图标 ---"
ln -sf "${BASE_DIR}/sg-duck-console.sh" "${HOME}/.local/bin/sg-bridge"
if [[ -n "$DESKTOP_DIR" ]]; then
  mkdir -p "${DESKTOP_DIR}/workspace"
  ln -sf "${BASE_DIR}/sg-duck-console.sh" "${DESKTOP_DIR}/workspace/sg-bridge.sh"
  DESKTOP_FILE="${DESKTOP_DIR}/sg_duck.desktop"
  cat > "$DESKTOP_FILE" <<DESKTOP
[Desktop Entry]
Categories=Utility;System;
Comment[zh_CN]=SG-DUCK 免网卡双机桥接交互式控制台
Comment=Interactive shell console for SG-DUCK zero-NIC bridge
Exec=${BASE_DIR}/sg-duck-console.sh
Icon=utilities-terminal
Name[zh_CN]=sg_duck
Name=sg_duck
Path=${BASE_DIR}
Terminal=true
Type=Application
DESKTOP
  chmod +x "$DESKTOP_FILE"
  gio set "$DESKTOP_FILE" metadata::trusted true 2>/dev/null || true
  echo "[OK] 已创建桌面图标: ${DESKTOP_FILE}"

  DROP_DESKTOP="${DESKTOP_DIR}/SG-Drop.desktop"
  cat > "$DROP_DESKTOP" <<DESKTOP
[Desktop Entry]
Categories=Network;Utility;
Comment[zh_CN]=SG-Drop 免网卡双向文件与文字互传
Comment=SG-Drop Zero-NIC File & Text Share
Exec=xdg-open http://127.0.0.1:8088
Icon=folder-remote
Name[zh_CN]=SG-Drop 互传
Name=SG-Drop
Terminal=false
Type=Application
DESKTOP
  chmod +x "$DROP_DESKTOP"
  gio set "$DROP_DESKTOP" metadata::trusted true 2>/dev/null || true
  echo "[OK] 已创建互传网页图标: ${DROP_DESKTOP}"
fi

echo "--- [3/5] 配置串口权限与 udev 规则（兼容 USB 变色龙任意 VID/PID）---"
if [[ "$DO_SUDO" -eq 1 ]]; then
  if command -v sudo >/dev/null 2>&1; then
    CUR_USER="$(id -un)"
    if sudo -n true 2>/dev/null || [[ -t 0 ]]; then
      sudo usermod -aG dialout "$CUR_USER" || true
      echo 'KERNEL=="ttyACM*", GROUP="dialout", MODE="0660", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/99-sg-duck.rules >/dev/null
      sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=tty || true
      echo "[OK] 已放行 dialout 组与 /etc/udev/rules.d/99-sg-duck.rules (0660 + uaccess)"
    else
      echo "[提示] 非交互终端无法输入 sudo 密码，请手动执行一次："
      echo "       sudo usermod -aG dialout ${CUR_USER} && echo 'KERNEL==\"ttyACM*\", GROUP=\"dialout\", MODE=\"0660\", TAG+=\"uaccess\"' | sudo tee /etc/udev/rules.d/99-sg-duck.rules && sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=tty"
    fi
  fi
fi

echo "--- [4/5] 写入 SG-Drop 隧道放行配置并配置 systemd --user 开机自启 ---"
# 无论是否启用 systemd --user，均确保 bridge 配置放行 drop=127.0.0.1:8089
CONF_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/sg-duck-bridge.conf"
mkdir -p "$(dirname "$CONF_FILE")"
"${PYTHON_BIN}" - "$CONF_FILE" <<'PY'
import sys
from pathlib import Path
conf = Path(sys.argv[1])
target = "drop=127.0.0.1:8089"
lines = conf.read_text(encoding="utf-8").splitlines() if conf.exists() else []
found = False
out = []
for ln in lines:
    if ln.startswith("EXTRA_ALLOW="):
        found = True
        parts = [x.strip() for x in ln.split("=", 1)[1].split(",") if x.strip()]
        if target not in parts:
            parts.append(target)
        out.append("EXTRA_ALLOW=" + ",".join(parts))
    else:
        out.append(ln)
if not found:
    out.append(f"EXTRA_ALLOW={target}")
conf.write_text("\n".join(out) + "\n", encoding="utf-8")
PY

if [[ "$DO_AUTOSTART" -eq 1 ]]; then
  if command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1; then
    mkdir -p "${HOME}/.config/systemd/user"

    if [[ -f "${BASE_DIR}/sg_drop.py" ]]; then
      HOST_LABEL="$(hostname -s 2>/dev/null || echo Linux-Host)"
      cat > "${HOME}/.config/systemd/user/sg-duck-drop.service" <<UNIT
[Unit]
Description=SG-Drop Zero-NIC Bidirectional File & Text Web Service
After=default.target

[Service]
Type=simple
WorkingDirectory="${BASE_DIR}"
ExecStart="${PYTHON_BIN}" -u "${BASE_DIR}/sg_drop.py" --bind 127.0.0.1 --local-port 8088 --remote-port 8089 --local-name "${HOST_LABEL}" --remote-name Peer --inbox "${BASE_DIR}/inbox"
Restart=always
RestartSec=3

[Install]
WantedBy=default.target
UNIT
      systemctl --user daemon-reload
      systemctl --user enable --now sg-duck-drop.service
      systemctl --user restart sg-duck-drop.service
      echo "[OK] sg-duck-drop.service 已启用 (http://127.0.0.1:8088)"
    fi

    cat > "${HOME}/.config/systemd/user/sg-duck-bridge.service" <<UNIT
[Unit]
Description=SG-DUCK Zero-NIC Serial Bridge (SSH Tunnel)
After=network.target

[Service]
Type=simple
WorkingDirectory="${BASE_DIR}"
Environment=SG_BRIDGE_DAEMON_CHILD=1
ExecStart="${BASE_DIR}/sg-duck-console.sh" ssh
Restart=always
RestartSec=3

[Install]
WantedBy=default.target
UNIT
    systemctl --user daemon-reload
    systemctl --user enable --now sg-duck-bridge.service
    systemctl --user restart sg-duck-bridge.service
    echo "[OK] sg-duck-bridge.service 已刷新配置并重启 (${BASE_DIR})"

    LINGER="$(loginctl show-user "$(id -un)" -p Linger 2>/dev/null | cut -d= -f2 || true)"
    if [[ "$LINGER" != "yes" ]]; then
      echo "[提示] 若需开机未登录桌面即启动，可执行：loginctl enable-linger $(id -un)"
    fi
  else
    echo "[SKIP] 当前环境不可用 systemd --user，已跳过开机自启配置。"
  fi
fi

echo "--- [5/5] 运行免硬件全链路自检 ---"
if [[ "$DO_SELFTEST" -eq 1 ]]; then
  "${PYTHON_BIN}" "${BASE_DIR}/sg_serial_bridge.py" selftest
  if [[ -f "${BASE_DIR}/sg_drop.py" ]]; then
    "${PYTHON_BIN}" "${BASE_DIR}/sg_drop.py" --selftest
  fi
fi

echo ""
echo "============================================================"
echo " 初始化完成！"
echo " - 双击桌面图标 sg_duck 或运行: sg-bridge"
echo " - 持久化目录: ${BASE_DIR}"
echo "============================================================"
