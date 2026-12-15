#!/usr/bin/env bash
set -euo pipefail

# SG-DUCK Linux 目标机安全初始化脚本（默认固定提交版本、默认不执行 sudo）
# 推荐用法（先下载预览，再执行）:
#   curl -fsSL https://raw.githubusercontent.com/xsgteamx/SG-DUCK/5ce0c7574ad60f209b336b16edf045cff74e491c/ESP32_HID_Console_LittleFS/tools/init-linux.sh -o init-linux.sh
#   less init-linux.sh
#   bash init-linux.sh --ref 5ce0c7574ad60f209b336b16edf045cff74e491c
# 离线 / 板载 LittleFS 用法（口令经 X-Auth-Token 请求头传递，不写入 URL）:
#   SG_RAW_BASE="http://192.168.4.1" SG_TOKEN="<密码>" bash init-linux.sh
# 可选参数:
#   --ref <tag|sha>       指定 GitHub 固定标签或 Commit SHA（默认固定安全基线）
#   --checksums <path>    使用本地 SHA256SUMS 文件校验每个脚本的 SHA-256
#   --dry-run             仅预览将下载/写入的路径与命令，不修改系统
#   --dir <路径>          指定持久化目录（默认 <桌面>/workspace/sg-duck）
#   --from-local <目录>   从本地目录复制脚本（纯离线 U 盘拷贝后使用）
#   --with-sudo           显式启用 sudo 配置 udev 规则与 dialout 组（默认关闭，遵循最小权限）
#   --no-sudo             跳过 sudo（当前已为默认行为，保留兼容）
#   --no-autostart        跳过 systemd --user 开机自启配置
#   --no-selftest         跳过初始化后 selftest

PINNED_REF_DEFAULT="5ce0c7574ad60f209b336b16edf045cff74e491c"
GIT_REF="${SG_REF:-$PINNED_REF_DEFAULT}"
RAW_BASE_OVERRIDE="${SG_RAW_BASE:-}"
AUTH_TOKEN="${SG_TOKEN:-}"
CHECKSUMS_FILE=""
LOCAL_SRC=""
CUSTOM_DIR=""
DO_SUDO=0
DO_AUTOSTART=1
DO_SELFTEST=1
DRY_RUN=0

need_arg() {
  if [[ "$1" -lt 2 ]]; then
    echo "[ERR] 参数 $2 缺少取值" >&2
    exit 2
  fi
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --ref) need_arg "$#" "$1"; GIT_REF="$2"; shift 2 ;;
    --checksums) need_arg "$#" "$1"; CHECKSUMS_FILE="$2"; shift 2 ;;
    --dir) need_arg "$#" "$1"; CUSTOM_DIR="$2"; shift 2 ;;
    --from-local) need_arg "$#" "$1"; LOCAL_SRC="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    --with-sudo) DO_SUDO=1; shift ;;
    --no-sudo) DO_SUDO=0; shift ;;
    --no-autostart) DO_AUTOSTART=0; shift ;;
    --no-selftest) DO_SELFTEST=0; shift ;;
    -h|--help)
      sed -n '3,21p' "$0"
      exit 0
      ;;
    *) echo "[WARN] 忽略未知参数: $1"; shift ;;
  esac
done

if [[ -n "$RAW_BASE_OVERRIDE" ]]; then
  RAW_BASE="$RAW_BASE_OVERRIDE"
else
  RAW_BASE="https://raw.githubusercontent.com/xsgteamx/SG-DUCK/${GIT_REF}/ESP32_HID_Console_LittleFS/tools"
fi

if [[ "$GIT_REF" == "main" || "$GIT_REF" == "master" ]]; then
  echo "[WARN] 当前指向可变分支 '${GIT_REF}'，强烈建议改用固定 Commit SHA 或 Release Tag（--ref <sha>）并配合 --checksums 校验！" >&2
fi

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
echo " SG-DUCK Linux 目标机安全初始化"
echo " 持久化目录 : ${BASE_DIR}"
echo " 桌面目录   : ${DESKTOP_DIR:-(无桌面环境)}"
echo " 脚本来源   : ${LOCAL_SRC:-$RAW_BASE}"
echo " 权限模式   : sudo=$([[ "$DO_SUDO" -eq 1 ]] && echo '显式开启(--with-sudo)' || echo '关闭(最小权限默认)')"
echo " 预览模式   : $([[ "$DRY_RUN" -eq 1 ]] && echo 'DRY-RUN（不落盘不执行）' || echo '正常安装')"
echo "============================================================"

FILES=(
  "sg_serial_bridge.py"
  "sg_drop.py"
  "sg_kvm.py"
  "sg_duck_mcp.py"
  "sg-duck-console.sh"
  "init-linux.sh"
)

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "[DRY-RUN] 将创建目录: ${BASE_DIR}/inbox 与 ${HOME}/.local/bin"
  for f in "${FILES[@]}"; do
    if [[ -n "$LOCAL_SRC" ]]; then
      echo "[DRY-RUN] 复制: ${LOCAL_SRC}/${f} -> ${BASE_DIR}/${f}"
    else
      echo "[DRY-RUN] 下载: ${RAW_BASE%/}/${f} -> ${BASE_DIR}/${f} (鉴权走 X-Auth-Token Header)"
    fi
  done
  if [[ -n "$CHECKSUMS_FILE" ]]; then
    echo "[DRY-RUN] SHA-256 校验清单: ${CHECKSUMS_FILE}"
  fi
  echo "[DRY-RUN] 写入配置文件(0600): ${XDG_CONFIG_HOME:-$HOME/.config}/sg-duck-bridge.conf"
  echo "[DRY-RUN] systemd --user 自启: ${DO_AUTOSTART} | sudo udev: ${DO_SUDO} | selftest: ${DO_SELFTEST}"
  echo "[DRY-RUN] 预览结束，未做任何更改。"
  exit 0
fi

mkdir -p "${BASE_DIR}/inbox" "${HOME}/.local/bin"
PYTHON_BIN="$(command -v python3 || echo /usr/bin/python3)"

verify_checksum_if_needed() {
  local name="$1"
  local file_path="$2"
  [[ -z "$CHECKSUMS_FILE" ]] && return 0
  if [[ ! -f "$CHECKSUMS_FILE" ]]; then
    echo "[ERR] 指定的校验清单不存在: ${CHECKSUMS_FILE}" >&2
    return 1
  fi
  local expected actual
  expected="$(awk -v f="$name" '$2 == f || $2 == ("*" f) || $2 ~ ("/" f "$") {print tolower($1); exit}' "$CHECKSUMS_FILE")"
  if [[ -z "$expected" ]]; then
    echo "[ERR] 校验清单中缺少 ${name} 的 SHA-256 条目" >&2
    return 1
  fi
  if command -v sha256sum >/dev/null 2>&1; then
    actual="$(sha256sum "$file_path" | awk '{print tolower($1)}')"
  else
    actual="$("${PYTHON_BIN}" -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$file_path")"
  fi
  if [[ "$actual" != "$expected" ]]; then
    echo "[ERR] SHA-256 校验失败: ${name} (got=${actual}, want=${expected})" >&2
    rm -f "$file_path"
    return 1
  fi
  echo "[OK] SHA-256 校验通过: ${name}"
}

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
      verify_checksum_if_needed "$name" "$dst"
      return $?
    else
      echo "[SKIP] 本地未找到: ${LOCAL_SRC}/${name}"
      return 1
    fi
  fi

  local url="${RAW_BASE%/}/${name}"
  local tmp_dst="${dst}.tmp.$$"
  # 口令仅通过 HTTP X-Auth-Token Header 发送，不再拼接进 URL query string
  if command -v curl >/dev/null 2>&1; then
    if [[ -n "$AUTH_TOKEN" ]]; then
      printf 'header = "X-Auth-Token: %s"\n' "$AUTH_TOKEN" | curl -fsSL -K - "$url" -o "$tmp_dst"
    else
      curl -fsSL "$url" -o "$tmp_dst"
    fi
  elif command -v wget >/dev/null 2>&1; then
    if [[ -n "$AUTH_TOKEN" ]]; then
      SG_TOKEN="$AUTH_TOKEN" "${PYTHON_BIN}" -c 'import os,sys,urllib.request; req=urllib.request.Request(sys.argv[1], headers={"X-Auth-Token": os.environ.get("SG_TOKEN","")}); open(sys.argv[2],"wb").write(urllib.request.urlopen(req, timeout=30).read())' "$url" "$tmp_dst"
    else
      wget -qO "$tmp_dst" "$url"
    fi
  else
    SG_TOKEN="$AUTH_TOKEN" "${PYTHON_BIN}" -c 'import os,sys,urllib.request; tok=os.environ.get("SG_TOKEN",""); hdrs={"X-Auth-Token": tok} if tok else {}; req=urllib.request.Request(sys.argv[1], headers=hdrs); open(sys.argv[2],"wb").write(urllib.request.urlopen(req, timeout=30).read())' "$url" "$tmp_dst"
  fi
  if ! verify_checksum_if_needed "$name" "$tmp_dst"; then
    rm -f "$tmp_dst"
    return 1
  fi
  mv -f "$tmp_dst" "$dst"
  echo "[OK] 已下载: ${name}"
}

echo "--- [1/5] 获取核心脚本 ---"
for f in "${FILES[@]}"; do
  if ! fetch_file "$f"; then
    if [[ "$f" == "sg_serial_bridge.py" || "$f" == "sg-duck-console.sh" ]]; then
      echo "[ERR] 关键文件 ${f} 获取或校验失败，请检查网络/校验清单或使用 --from-local 指定离线目录。"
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

echo "--- [3/5] 串口权限与 udev 规则（默认最小权限跳过 sudo）---"
CUR_USER="$(id -un)"
if [[ "$DO_SUDO" -eq 1 ]]; then
  if command -v sudo >/dev/null 2>&1; then
    if sudo -n true 2>/dev/null || [[ -t 0 ]]; then
      sudo usermod -aG dialout "$CUR_USER" || true
      echo 'KERNEL=="ttyACM*", GROUP="dialout", MODE="0660", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/99-sg-duck.rules >/dev/null
      sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=tty || true
      echo "[OK] 已放行 dialout 组与 /etc/udev/rules.d/99-sg-duck.rules (0660 + uaccess)"
    else
      echo "[提示] 非交互终端无法输入 sudo 密码，请手动审核后执行："
      echo "       sudo usermod -aG dialout ${CUR_USER} && echo 'KERNEL=="ttyACM*", GROUP="dialout", MODE="0660", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/99-sg-duck.rules && sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=tty"
    fi
  fi
else
  echo "[INFO] 遵循最小权限原则，默认不执行 sudo；如 /dev/ttyACM* 无读写权限，可重跑加 --with-sudo 或手动执行："
  echo "       sudo usermod -aG dialout ${CUR_USER} && echo 'KERNEL=="ttyACM*", GROUP="dialout", MODE="0660", TAG+="uaccess"' | sudo tee /etc/udev/rules.d/99-sg-duck.rules && sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=tty"
fi

echo "--- [4/5] 写入 SG-Drop 隧道放行配置并配置 systemd --user 开机自启 ---"
CONF_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/sg-duck-bridge.conf"
mkdir -p "$(dirname "$CONF_FILE")"
"${PYTHON_BIN}" - "$CONF_FILE" <<'PY'
import os, sys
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
try:
    os.chmod(conf, 0o600)
except OSError:
    pass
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

    LINGER="$(loginctl show-user "$CUR_USER" -p Linger 2>/dev/null | cut -d= -f2 || true)"
    if [[ "$LINGER" != "yes" ]]; then
      echo "[提示] 若需开机未登录桌面即启动，可执行：loginctl enable-linger ${CUR_USER}"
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
