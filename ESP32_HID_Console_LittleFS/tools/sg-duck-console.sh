#!/usr/bin/env bash
set -euo pipefail

# SG-DUCK 免网卡桥接交互式控制台（仿 tail_cat 风格，支持双击桌面图标启动与 CLI 直跑）
SCRIPT_PATH="$(readlink -f "${BASH_SOURCE[0]}")"
BASE_DIR="$(cd "$(dirname "$SCRIPT_PATH")" && pwd)"
BRIDGE_PY="${BASE_DIR}/sg_serial_bridge.py"
LOG_FILE="${BASE_DIR}/bridge.log"
PID_FILE="/tmp/sg-duck-bridge.pid"

CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}"
CONFIG_FILE="${CONFIG_DIR}/sg-duck-bridge.conf"
mkdir -p "$CONFIG_DIR"

# 默认配置
DEFAULT_PORT="auto"
DEFAULT_BAUD="921600"
DEFAULT_SSH_TARGET="127.0.0.1:22"
DEFAULT_EXTRA_ALLOW=""
DEFAULT_SOCKS_LISTEN="127.0.0.1:1080"
DEFAULT_INBOX_DIR="${BASE_DIR}/inbox"

PORT="$DEFAULT_PORT"
BAUD="$DEFAULT_BAUD"
SSH_TARGET="$DEFAULT_SSH_TARGET"
EXTRA_ALLOW="$DEFAULT_EXTRA_ALLOW"
SOCKS_LISTEN="$DEFAULT_SOCKS_LISTEN"
INBOX_DIR="$DEFAULT_INBOX_DIR"

# 颜色定义
if [ -t 1 ]; then
  C_RESET=$'\033[0m'
  C_BOLD=$'\033[1m'
  C_CYAN=$'\033[36m'
  C_GREEN=$'\033[32m'
  C_YELLOW=$'\033[33m'
  C_RED=$'\033[31m'
  C_DIM=$'\033[2m'
else
  C_RESET=""; C_BOLD=""; C_CYAN=""; C_GREEN=""; C_YELLOW=""; C_RED=""; C_DIM=""
fi

load_config() {
  if [ -f "$CONFIG_FILE" ]; then
    while IFS='=' read -r k v; do
      [ -z "$k" ] && continue
      [[ "$k" =~ ^[[:space:]]*# ]] && continue
      v="${v%$'\r'}"
      case "$k" in
        PORT) PORT="$v" ;;
        BAUD) BAUD="$v" ;;
        SSH_TARGET) SSH_TARGET="$v" ;;
        EXTRA_ALLOW) EXTRA_ALLOW="$v" ;;
        SOCKS_LISTEN) SOCKS_LISTEN="$v" ;;
        INBOX_DIR) INBOX_DIR="$v" ;;
      esac
    done < "$CONFIG_FILE"
  else
    save_config
  fi
}

save_config() {
  cat > "$CONFIG_FILE" <<CONF
# sg-duck-bridge 持久化配置文件
PORT=$PORT
BAUD=$BAUD
SSH_TARGET=$SSH_TARGET
EXTRA_ALLOW=$EXTRA_ALLOW
SOCKS_LISTEN=$SOCKS_LISTEN
INBOX_DIR=$INBOX_DIR
CONF
}

clean_path() {
  local p="$1"
  p="${p#"${p%%[![:space:]]*}"}"
  p="${p%"${p##*[![:space:]]}"}"
  if [[ "$p" == \'*\' && ${#p} -ge 2 ]]; then
    p="${p:1:${#p}-2}"
  elif [[ "$p" == \"*\" && ${#p} -ge 2 ]]; then
    p="${p:1:${#p}-2}"
  fi
  if [[ "$p" == "~" ]]; then
    p="$HOME"
  elif [[ "$p" == "~/"* ]]; then
    p="$HOME/${p#~/}"
  fi
  printf '%s' "$p"
}

detect_port() {
  if [[ "$PORT" != "auto" && -n "$PORT" ]]; then
    echo "$PORT"
    return 0
  fi
  local p
  for p in /dev/ttyACM*; do
    if [[ -e "$p" ]]; then
      echo "$p"
      return 0
    fi
  done
  return 1
}

check_backend_label() {
  if python3 -c "import serial" 2>/dev/null; then
    echo "pyserial"
  else
    echo "termios (纯标准库零依赖)"
  fi
}

SERVICE_NAME="sg-duck-bridge.service"

has_systemd_user() {
  command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1
}

is_service_active() {
  has_systemd_user && systemctl --user is-active --quiet "$SERVICE_NAME" 2>/dev/null
}

is_service_enabled() {
  has_systemd_user && systemctl --user is-enabled --quiet "$SERVICE_NAME" 2>/dev/null
}

is_daemon_running() {
  if [[ -f "$PID_FILE" ]]; then
    local pid
    pid="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
      echo "$pid"
      return 0
    fi
  fi
  return 1
}

stop_existing() {
  if is_service_active; then
    systemctl --user stop "$SERVICE_NAME" 2>/dev/null || true
    echo -e "${C_GREEN}[OK]${C_RESET} 已停止 systemd 服务 (${SERVICE_NAME})"
  fi
  if [[ -f "$PID_FILE" ]]; then
    local pid
    pid="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [[ -n "$pid" && "$pid" != "$$" ]] && kill -0 "$pid" 2>/dev/null; then
      pkill -P "$pid" 2>/dev/null || true
      kill "$pid" 2>/dev/null || true
      sleep 0.4
      pkill -9 -P "$pid" 2>/dev/null || true
      kill -9 "$pid" 2>/dev/null || true
      echo -e "${C_GREEN}[OK]${C_RESET} 已停止后台守护进程 (PID=${pid})"
    fi
    rm -f "$PID_FILE"
  fi
  local pids
  pids="$(pgrep -f "python3.*${BRIDGE_PY}" 2>/dev/null || true)"
  if [[ -n "$pids" ]]; then
    kill $pids 2>/dev/null || true
    sleep 0.3
  fi
  return 0
}

build_tunnel_args() {
  local port="$1"
  local with_socks="$2"
  local args=(tunnel --port "$port" --baud "$BAUD" --role cdc --allow "ssh=${SSH_TARGET}")
  if [[ -n "$EXTRA_ALLOW" ]]; then
    local item
    IFS=',' read -r -a extra_arr <<< "$EXTRA_ALLOW"
    for item in "${extra_arr[@]}"; do
      item="${item#"${item%%[![:space:]]*}"}"
      item="${item%"${item##*[![:space:]]}"}"
      [[ -n "$item" ]] && args+=(--allow "$item")
    done
  fi
  if [[ "$with_socks" == "1" ]]; then
    args+=(--socks5-listen "$SOCKS_LISTEN")
  fi
  printf '%s\n' "${args[@]}"
}

run_service_loop() {
  local mode="$1"
  local extra_arg="${2:-}"
  local stop_flag=0
  local interactive="${3:-0}"

  trap 'stop_flag=1' INT TERM

  while [[ "$stop_flag" -eq 0 ]]; do
    local port=""
    if ! port="$(detect_port)"; then
      echo -e "${C_YELLOW}[等待]${C_RESET} 未检测到 /dev/ttyACM*，请插入 SG-DUCK OTG 口（2 秒后重试，Ctrl+C 返回）..."
      sleep 2 || true
      continue
    fi
    if [[ ! -r "$port" || ! -w "$port" ]]; then
      echo -e "${C_RED}[权限不足]${C_RESET} ${port} 当前不可读写：$(ls -l "$port")"
      echo -e "           请配置 udev 规则或加入 dialout 组：${C_CYAN}sudo usermod -aG dialout \$USER && sudo udevadm trigger --subsystem-match=tty${C_RESET}"
      sleep 3 || true
      continue
    fi

    echo -e "${C_GREEN}[就绪]${C_RESET} 串口 ${C_BOLD}${port}${C_RESET} @ ${BAUD} bps  |  模式: ${C_CYAN}${mode}${C_RESET}（Ctrl+C 停止）"
    set +e
    case "$mode" in
      ssh)
        mapfile -t cmd_args < <(build_tunnel_args "$port" 0)
        python3 -u "$BRIDGE_PY" "${cmd_args[@]}"
        ;;
      socks)
        mapfile -t cmd_args < <(build_tunnel_args "$port" 1)
        python3 -u "$BRIDGE_PY" "${cmd_args[@]}"
        ;;
      ping)
        python3 -u "$BRIDGE_PY" ping --port "$port" --baud "$BAUD" --role cdc --mode server
        ;;
      recv)
        local out_dir="${extra_arg:-$INBOX_DIR}"
        mkdir -p "$out_dir"
        echo -e "${C_DIM}文件将保存至：${out_dir}${C_RESET}"
        python3 -u "$BRIDGE_PY" recv --port "$port" --baud "$BAUD" --role cdc --out-dir "$out_dir"
        ;;
      shell)
        local sh_args=(shell --port "$port" --baud "$BAUD" --role cdc --mode server --audit-log "${BASE_DIR}/shell_audit.log")
        if [[ -n "${SG_BRIDGE_SHELL_SECRET:-}" ]]; then
          if [[ "${SG_BRIDGE_ALLOW_EXEC:-0}" == "1" ]]; then
            sh_args+=(--allow-exec)
          fi
          python3 -u "$BRIDGE_PY" "${sh_args[@]}"
        else
          echo -e "${C_RED}[安全拦截]${C_RESET} shell 服务端必须设置 SG_BRIDGE_SHELL_SECRET 端到端密钥后方可启动（请通过菜单 [6] 交互授权）。"
          return 1
        fi
        ;;
    esac
    local rc=$?
    set -e

    if [[ "$stop_flag" -ne 0 || "$rc" -eq 130 ]]; then
      break
    fi
    echo -e "${C_YELLOW}[重连]${C_RESET} 链路中断 (exit=${rc})，1.5 秒后自动重试..."
    sleep 1.5 || true
  done

  trap - INT TERM
  if [[ "$interactive" == "1" ]]; then
    echo -e "\n${C_CYAN}[已停止]${C_RESET} 返回主菜单。"
  fi
}

run_send_interactive() {
  local port=""
  if ! port="$(detect_port)"; then
    echo -e "${C_RED}[ERR]${C_RESET} 未检测到 /dev/ttyACM*，请先插入 SG-DUCK。"
    return 0
  fi
  if [[ ! -r "$port" || ! -w "$port" ]]; then
    echo -e "${C_RED}[ERR]${C_RESET} ${port} 无读写权限。"
    return 0
  fi
  read -r -p "请输入或直接拖入要发送的文件路径（留空取消）: " raw_file
  local fpath
  fpath="$(clean_path "$raw_file")"
  if [[ -z "$fpath" ]]; then
    echo "已取消。"
    return 0
  fi
  if [[ ! -f "$fpath" ]]; then
    echo -e "${C_RED}[ERR]${C_RESET} 文件不存在: ${fpath}"
    return 0
  fi
  stop_existing
  echo -e "${C_CYAN}[发送]${C_RESET} 经 ${port} 发送 $(basename "$fpath")，请确认对端已运行 recv ..."
  set +e
  python3 -u "$BRIDGE_PY" send --port "$port" --baud "$BAUD" --role cdc --file "$fpath"
  set -e
}

start_daemon() {
  local submode="${1:-ssh}"
  if [[ "$submode" == "ssh" ]] && has_systemd_user && [[ -f "$HOME/.config/systemd/user/${SERVICE_NAME}" ]]; then
    stop_existing
    systemctl --user restart "$SERVICE_NAME"
    sleep 1
    if is_service_active; then
      echo -e "${C_GREEN}[OK]${C_RESET} systemd 后台服务已启动 (${SERVICE_NAME})"
      journalctl --user -u "$SERVICE_NAME" -n 8 --no-pager 2>/dev/null || true
      return 0
    fi
  fi
  stop_existing
  SG_BRIDGE_DAEMON_CHILD=1 nohup "$SCRIPT_PATH" "$submode" >"$LOG_FILE" 2>&1 </dev/null &
  echo $! > "$PID_FILE"
  sleep 1
  local pid
  pid="$(cat "$PID_FILE")"
  if kill -0 "$pid" 2>/dev/null; then
    echo -e "${C_GREEN}[OK]${C_RESET} 后台守护已启动 (${submode})，PID=${pid}"
    echo -e "${C_DIM}--- 最近日志 (${LOG_FILE}) ---${C_RESET}"
    tail -n 8 "$LOG_FILE" 2>/dev/null || true
  else
    echo -e "${C_RED}[ERR]${C_RESET} 后台守护启动失败，请查看日志："
    tail -n 20 "$LOG_FILE" 2>/dev/null || true
  fi
}

toggle_autostart() {
  if ! has_systemd_user; then
    echo -e "${C_RED}[ERR]${C_RESET} 当前环境不可用 systemd --user。"
    return 0
  fi
  local unit_file="$HOME/.config/systemd/user/${SERVICE_NAME}"
  if is_service_enabled; then
    systemctl --user disable --now "$SERVICE_NAME"
    echo -e "${C_YELLOW}[OK]${C_RESET} 已关闭开机自启并停止服务 (${SERVICE_NAME})"
  else
    mkdir -p "$HOME/.config/systemd/user"
    cat > "$unit_file" <<UNIT
[Unit]
Description=SG-DUCK Zero-NIC Serial Bridge (SSH Tunnel)
After=network.target

[Service]
Type=simple
WorkingDirectory="${BASE_DIR}"
Environment=SG_BRIDGE_DAEMON_CHILD=1
ExecStart="${SCRIPT_PATH}" ssh
Restart=always
RestartSec=3

[Install]
WantedBy=default.target
UNIT
    systemctl --user daemon-reload
    stop_existing
    systemctl --user enable --now "$SERVICE_NAME"
    echo -e "${C_GREEN}[OK]${C_RESET} 已开启开机自启并立即启动 (${SERVICE_NAME})"
  fi
}

show_logs() {
  if has_systemd_user && [[ -f "$HOME/.config/systemd/user/${SERVICE_NAME}" ]]; then
    echo -e "${C_DIM}--- systemd 服务日志 (${SERVICE_NAME}) ---${C_RESET}"
    journalctl --user -u "$SERVICE_NAME" -n 40 --no-pager 2>/dev/null || true
  elif [[ -f "$LOG_FILE" ]]; then
    tail -n 40 "$LOG_FILE"
  else
    echo "(暂无日志)"
  fi
}

show_status() {
  echo -e "${C_BOLD}=== SG-DUCK Bridge 状态 ===${C_RESET}"
  echo "持久化目录: ${BASE_DIR}"
  echo "配置文件  : ${CONFIG_FILE}"
  echo "串口后端  : $(check_backend_label)"
  if is_service_enabled; then
    echo -e "开机自启  : ${C_GREEN}已启用 (${SERVICE_NAME})${C_RESET}"
  else
    echo "开机自启  : 未启用"
  fi
  echo "串口设备  :"
  ls -l /dev/ttyACM* 2>/dev/null | sed 's/^/  /' || echo "  (未检测到 /dev/ttyACM*)"
  echo "SSHD :22  :"
  ss -tln 2>/dev/null | grep ':22 ' | sed 's/^/  /' || echo "  (未监听 22 端口)"
  echo "运行进程  :"
  if is_service_active; then
    echo -e "  ${C_GREEN}systemd 服务 (${SERVICE_NAME}) 运行中${C_RESET}"
  fi
  local dpid=""
  if dpid="$(is_daemon_running)"; then
    echo -e "  ${C_GREEN}守护进程 PID=${dpid} 运行中${C_RESET}"
  fi
  pgrep -af "sg_serial_bridge.py" 2>/dev/null | sed 's/^/  /' || echo "  (无运行中的桥接进程)"
}

edit_config_menu() {
  echo ""
  echo -e "${C_BOLD}--- 修改持久化配置（直接回车保持不变）---${C_RESET}"
  read -r -p "串口设备 [${PORT}] (auto 自动探测): " in_port
  [[ -n "$in_port" ]] && PORT="$in_port"

  read -r -p "有线波特率 [${BAUD}] (推荐 921600): " in_baud
  [[ -n "$in_baud" ]] && BAUD="$in_baud"

  read -r -p "SSH 目标地址 [${SSH_TARGET}]: " in_ssh
  [[ -n "$in_ssh" ]] && SSH_TARGET="$in_ssh"

  read -r -p "额外放行端口 [${EXTRA_ALLOW:-无}] (逗号分隔如 web=127.0.0.1:8080，输 none 清空): " in_extra
  if [[ "$in_extra" == "none" ]]; then
    EXTRA_ALLOW=""
  elif [[ -n "$in_extra" ]]; then
    EXTRA_ALLOW="$in_extra"
  fi

  read -r -p "SOCKS5 本地监听 [${SOCKS_LISTEN}]: " in_socks
  [[ -n "$in_socks" ]] && SOCKS_LISTEN="$in_socks"

  read -r -p "文件接收目录 [${INBOX_DIR}]: " in_dir
  if [[ -n "$in_dir" ]]; then
    INBOX_DIR="$(clean_path "$in_dir")"
    mkdir -p "$INBOX_DIR"
  fi

  save_config
  echo -e "${C_GREEN}[OK]${C_RESET} 配置已保存至 ${CONFIG_FILE}"
}

pause_return() {
  echo ""
  read -r -p "${C_DIM}按回车返回主菜单...${C_RESET}" _
}

draw_banner() {
  clear 2>/dev/null || true
  local port_str="${C_RED}未检测到 /dev/ttyACM*${C_RESET}"
  local p=""
  if p="$(detect_port)"; then
    if [[ -r "$p" && -w "$p" ]]; then
      port_str="${C_GREEN}${p} (可读写)${C_RESET}"
    else
      port_str="${C_YELLOW}${p} (无权限)${C_RESET}"
    fi
  fi

  local sshd_str="${C_RED}未监听${C_RESET}"
  if ss -tln 2>/dev/null | grep -q ':22 '; then
    sshd_str="${C_GREEN}在线 (:22)${C_RESET}"
  fi

  local proc_str="${C_DIM}未运行${C_RESET}"
  local dpid=""
  if is_service_active; then
    proc_str="${C_GREEN}systemd 常驻运行中 (${SERVICE_NAME})${C_RESET}"
  elif dpid="$(is_daemon_running)"; then
    proc_str="${C_GREEN}后台守护运行中 (PID=${dpid})${C_RESET}"
  elif pgrep -f "python3.*${BRIDGE_PY}" >/dev/null 2>&1; then
    proc_str="${C_YELLOW}存在独立桥接进程${C_RESET}"
  fi

  local auto_str="${C_DIM}未启用${C_RESET}"
  if is_service_enabled; then
    auto_str="${C_GREEN}已启用 (systemd + Linger)${C_RESET}"
  fi

  echo -e "${C_CYAN}${C_BOLD}╔══════════════════════════════════════════════════════════════╗${C_RESET}"
  echo -e "${C_CYAN}${C_BOLD}║           SG-DUCK 免网卡双机桥接交互式控制台                 ║${C_RESET}"
  echo -e "${C_CYAN}${C_BOLD}╚══════════════════════════════════════════════════════════════╝${C_RESET}"
  echo -e "  串口状态 : ${port_str}    ${C_DIM}|${C_RESET}  SSHD: ${sshd_str}"
  echo -e "  运行状态 : ${proc_str}"
  echo -e "  开机自启 : ${auto_str}"
  echo -e "  后端引擎 : ${C_CYAN}$(check_backend_label)${C_RESET}   ${C_DIM}|${C_RESET}  波特率: ${BAUD}"
  echo -e "  持久化池 : ${C_DIM}${BASE_DIR}${C_RESET}"
  echo -e "  放行映射 : ssh=${SSH_TARGET}${EXTRA_ALLOW:+, ${EXTRA_ALLOW}}"
  echo -e "${C_DIM}────────────────────────────────────────────────────────────────${C_RESET}"
  echo -e "  ${C_GREEN}[1]${C_RESET} 前台启动免网卡 SSH 隧道 ${C_DIM}(支持拔插自动重连)${C_RESET}"
  echo -e "  ${C_GREEN}[2]${C_RESET} 后台启动 / 重启守护服务 ${C_DIM}(systemd 托管，关窗不掉线)${C_RESET}"
  echo -e "  ${C_GREEN}[3]${C_RESET} 前台启动 SSH 隧道 + 本地 SOCKS5 出网代理 ${C_DIM}(${SOCKS_LISTEN})${C_RESET}"
  echo -e "  ${C_CYAN}[4]${C_RESET} 免 SSH 接收文件 ${C_DIM}(保存至 ${INBOX_DIR})${C_RESET}"
  echo -e "  ${C_CYAN}[5]${C_RESET} 免 SSH 发送文件 ${C_DIM}(支持直接拖放文件进窗口)${C_RESET}"
  echo -e "  ${C_CYAN}[6]${C_RESET} 免 sshd 远程交互式 PTY Shell 服务端"
  echo -e "  ${C_CYAN}[7]${C_RESET} Ping 链路连通性与延迟测试服务端"
  echo -e "  ${C_YELLOW}[8]${C_RESET} 查看后台服务日志 ${C_DIM}(最近 40 行)${C_RESET}"
  echo -e "  ${C_RED}[9]${C_RESET} 停止后台 / systemd 桥接服务"
  echo -e "  ${C_DIM}[a] 开关开机自启   [c] 修改配置   [t] 自检   [r] 刷新   [0] 退出${C_RESET}"
  echo -e "${C_DIM}────────────────────────────────────────────────────────────────${C_RESET}"
}

interactive_main() {
  while true; do
    draw_banner
    read -r -p "请选择操作 [默认 1]: " choice
    choice="${choice:-1}"
    echo ""
    case "$choice" in
      1)
        stop_existing
        run_service_loop "ssh" "" 1
        pause_return
        ;;
      2)
        start_daemon "ssh"
        pause_return
        ;;
      3)
        stop_existing
        run_service_loop "socks" "" 1
        pause_return
        ;;
      4)
        stop_existing
        run_service_loop "recv" "$INBOX_DIR" 1
        pause_return
        ;;
      5)
        run_send_interactive
        pause_return
        ;;
      6)
        stop_existing
        echo -e "${C_YELLOW}[安全确认]${C_RESET} 即将开放免 sshd 远程 Shell 服务端（会记录审计日志至 ${BASE_DIR}/shell_audit.log）。"
        read -r -p "输入本次会话共享密钥（留空自动生成一次性随机密钥，输入 cancel 取消）: " sh_secret
        if [[ "$sh_secret" == "cancel" ]]; then
          echo "已取消。"
        else
          if [[ -z "$sh_secret" ]]; then
            sh_secret="$(python3 -c 'import secrets; print(secrets.token_urlsafe(18))')"
            echo -e "${C_GREEN}[一次性密钥]${C_RESET} 请在控制机设置 SG_BRIDGE_SHELL_SECRET=${C_BOLD}${sh_secret}${C_RESET}"
          fi
          read -r -p "是否额外允许远程单条 exec 命令执行？[y/N]: " sh_exec
          local allow_ex=0
          [[ "$sh_exec" == "y" || "$sh_exec" == "Y" ]] && allow_ex=1
          SG_BRIDGE_SHELL_SECRET="$sh_secret" SG_BRIDGE_ALLOW_EXEC="$allow_ex" run_service_loop "shell" "" 1
        fi
        pause_return
        ;;
      7)
        stop_existing
        run_service_loop "ping" "" 1
        pause_return
        ;;
      8)
        show_logs
        pause_return
        ;;
      9)
        stop_existing
        echo -e "${C_GREEN}[OK]${C_RESET} 清理完成。"
        pause_return
        ;;
      a|A)
        toggle_autostart
        pause_return
        ;;
      c|C)
        edit_config_menu
        pause_return
        ;;
      t|T)
        set +e
        python3 "$BRIDGE_PY" selftest
        set -e
        pause_return
        ;;
      r|R)
        continue
        ;;
      0|q|Q)
        echo "再见。"
        exit 0
        ;;
      *)
        echo -e "${C_RED}无效选项: ${choice}${C_RESET}"
        sleep 1
        ;;
    esac
  done
}

load_config

if [[ $# -eq 0 ]]; then
  interactive_main
  exit 0
fi

CMD="$1"
case "$CMD" in
  menu|ui)
    interactive_main
    ;;
  status)
    show_status
    ;;
  stop)
    stop_existing
    echo -e "${C_GREEN}[OK]${C_RESET} 已停止。"
    ;;
  logs)
    show_logs
    ;;
  autostart)
    toggle_autostart
    ;;
  bg|daemon)
    start_daemon "${2:-ssh}"
    ;;
  ssh|socks|ping|recv|shell)
    if [[ "${SG_BRIDGE_DAEMON_CHILD:-0}" != "1" ]]; then
      stop_existing
    fi
    run_service_loop "$CMD" "${2:-}" 0
    ;;
  -h|--help|help)
    echo "用法: $0 [无参数进入交互菜单 | ssh | bg [ssh|socks] | socks | recv [dir] | shell | ping | status | logs | stop]"
    ;;
  *)
    echo "未知参数: $CMD（无参数直接运行可进入交互菜单）"
    exit 1
    ;;
esac
