#!/bin/bash
# t113-web-panel 一键编译 + 部署脚本
#
# 用法（在 Windows Git Bash 里执行）：
#   ./deploy.sh              # 编译 → 推送 → 重启 → 验证
#   ./deploy.sh --no-restart # 只编译 + 推送，不重启服务
#   ./deploy.sh --build-only # 只编译，不碰板子
#
# 为什么是这个结构：
#   编译必须在 WSL（musl 交叉工具链是 Linux 的）；
#   adb 是 Windows 程序，WSL 里无法直接执行（Exec format error）。
#   所以脚本在 Git Bash 里跑：调 wsl 编译，再用 Windows 的 adb 推送。

set -e

# Git Bash 的 MSYS 路径转换会把 /etc/init.d/xxx 变成 D:/Program Files/...，
# 必须在所有 adb 调用之前禁用（本项目多次踩坑）
export MSYS2_ARG_CONV_EXCL="*"

# ---- 路径（固定，按本项目实际布局）----
WIN_ROOT="D:/Linux/os/BingPi-M2/.workbuddy/t113-web-panel"
WSL_ROOT="/mnt/d/Linux/os/BingPi-M2/.workbuddy/t113-web-panel"
TC="/home/alex/t113/Tina-Linux/prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl/toolchain/bin"
ADB="${ADB:-/d/Linux/adb_fastboot/adb}"
WSL_DISTRO="${WSL_DISTRO:-Ubuntu-22.04}"

BOARD_BIN="/opt/webpanel"
INIT_SCRIPT="/etc/init.d/S97t113-web-panel"

# ---- 参数 ----
NO_RESTART=0
BUILD_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --no-restart) NO_RESTART=1 ;;
        --build-only) BUILD_ONLY=1 ;;
        -h|--help)
            echo "用法: ./deploy.sh [--no-restart|--build-only]"
            exit 0 ;;
        *) echo "未知参数: $arg" >&2; exit 2 ;;
    esac
done

# ---- 1. 环境检查 ----
echo "==> [1/4] 检查环境"
command -v wsl >/dev/null || { echo "错误: 找不到 wsl" >&2; exit 1; }
wsl -d "$WSL_DISTRO" -e sh -c "test -x '$TC/arm-openwrt-linux-gcc'" || {
    echo "错误: WSL 里找不到交叉编译器 $TC" >&2; exit 1; }
if [ "$BUILD_ONLY" -eq 0 ]; then
    command -v "$ADB" >/dev/null || { echo "错误: 找不到 adb: $ADB" >&2; exit 1; }
    "$ADB" devices | grep -qE '[[:space:]]device$' || {
        echo "错误: 没有在线的 adb 设备" >&2; exit 1; }
fi
echo "    环境 OK"

# ---- 2. WSL 编译 ----
echo "==> [2/4] 编译（WSL $WSL_DISTRO）"
wsl -d "$WSL_DISTRO" -e sh -c "cd '$WSL_ROOT' && make TC='$TC'"
BIN="$WIN_ROOT/release/webpanel"
[ -f "$BIN" ] || { echo "错误: 编译产物不存在 $BIN" >&2; exit 1; }

if [ "$BUILD_ONLY" -eq 1 ]; then
    echo "==> 完成（--build-only，未触碰板子）"
    ls -lh "$BIN"
    exit 0
fi

# ---- 3. 推送 ----
echo "==> [3/4] 推送到板子 $BOARD_BIN"
export MSYS2_ARG_CONV_EXCL="*"
"$ADB" push "$BIN" "$BOARD_BIN"
"$ADB" shell "chmod +x $BOARD_BIN"

if [ "$NO_RESTART" -eq 1 ]; then
    echo "==> 完成（--no-restart，需手动重启服务）"
    exit 0
fi

# ---- 4. 重启 + 验证 ----
echo "==> [4/4] 重启服务并验证"
# 注意：不能调用 /etc/init.d/S97t113-web-panel start —— rc.common 最后一行是
# `"$action" "$@" &`，start() 在后台执行，adb shell 会话退出时会被 SIGHUP 杀掉，
# 表现为"脚本返回 0 但进程没起来"（本项目已多次踩坑）。
# 直接用 start-stop-daemon -b 启动，和 init 脚本内部做的事一样，但同步可靠。
"$ADB" shell "killall -9 cpanel 2>/dev/null; killall -9 webpanel 2>/dev/null; rm -f /var/run/webpanel.pid /var/run/cpanel.pid" >/dev/null
sleep 1
"$ADB" shell "mkdir -p /var/run; start-stop-daemon -S -b -x $BOARD_BIN -m -p /var/run/webpanel.pid -- -mdns -host linuxhost; echo -500 > /proc/\$(pidof webpanel)/oom_score_adj 2>/dev/null" >/dev/null
sleep 3
PID=$("$ADB" shell 'pidof webpanel' | tr -d '\r')
[ -n "$PID" ] || { echo "错误: webpanel 没起来" >&2; exit 1; }
RSS=$("$ADB" shell "grep VmRSS /proc/$PID/status" | tr -d '\r')
HTTP=$("$ADB" shell 'curl -s -o /dev/null -w "%{http_code}" http://127.0.0.1/' | tr -d '\r')
echo "    PID=$PID  $RSS  HTTP=$HTTP"
[ "$HTTP" = "200" ] || { echo "错误: HTTP 不是 200" >&2; exit 1; }
echo "==> 部署完成"
