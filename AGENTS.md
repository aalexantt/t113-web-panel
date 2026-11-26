# AGENTS.md

本文件给后续维护者（人或 agent）看的。改代码前先读这里，能省掉重复踩坑的时间。

项目是 BingPi-M2 板上的单文件 C Web 面板，运行时只有 **1 个线程、RSS < 500 kB**。板子总内存 110 MB，可用长期只有 20 MB 左右——任何"多开个线程/多留个缓冲"的改动都要先想清楚代价。

---

## 不要改这几处（除非明确知道后果）

### 1. 不要用多线程 / usleep / 大缓冲

`http.c` 的 `poll()` 主循环同时处理 HTTP、mDNS、LED 三件事。这是刻意的单线程设计：

- mDNS 后台重试在主循环里做（`http.c` 的 `mdns_retry`），不要改成线程。
- LED 闪烁是状态机 + `poll` 超时驱动（`led.c`），不要改回 `usleep`——会阻塞 HTTP。
- 原 Go 版曾因分配整屏 8.3 MB 缓冲直接 OOM kill。本项目所有缓冲按需分配、及时释放。

### 2. 不要动认证算法

`sha256.c` + `auth.c` 必须与 Go 版 gopanel 逐字节兼容，否则现有 `/opt/gopanel/data/auth.conf` 的密码全部失效：

- `pass_hash = hex(sha256("gopanel:" + pass))`
- `secret = sha256("sesskey:" + pass_hash)`
- `token = b64url("admin|<expire>") + "." + hex(hmac(secret, payload))`
- Cookie 名实际是 **`gopanel_sess`**（`auth.c` 里的字面量）。`cpanel.h:36` 的 `COOKIE_NAME "cpanel_sess"` 是**未使用的死代码**，别被它误导。

改这部分前先用 OpenSSL 对照验证 SHA256/HMAC 输出。

### 3. 不要动前端字段名

`web/index.html` 是从 Go 版零改动复用的，JS 读取的 JSON 字段名必须逐字保持。特别注意：

- `/api/metrics` 的 `load` 输出**大写** `L1/L5/L15/Running/Total`（Go 版无 json tag 的历史遗留）。
- `procs[]` 字段：`pid/ppid/name/state/rss/threads/cpu_pct`。
- `wifi/status` 字段：`available/ssid/bssid/state/ip/mac/key_mgmt/signal/bitrate/channel`。
- 未登录接口必须返回 **HTTP 401 + `{"ok":false,"error":"未登录"}`**，前端靠 401 弹登录框。

### 4. 不要删这些"看起来多余"的代码

- `deploy.sh` 里 kill 行同时写了 `cpanel` 和 `webpanel` 两个名字：为平滑过渡杀掉旧进程，避免 80 端口冲突。
- `mkdir -p /var/run`：开机后该目录不存在，不建 pidfile 就写不出来，`stop()` 会失效。
- mDNS 的 `IP_MULTICAST_LOOP=1`：关了同机测试客户端收不到应答；自应答靠 QR=1 过滤，不是靠源 IP 过滤（按源 IP 过滤会误杀本机测试查询）。
- `cpanel.h` 这个头文件名：虽然项目已改名 webpanel，改它要动所有 `#include`，收益为零。

### 5. 不要手动调 init.d 脚本重启

```bash
adb shell '/etc/init.d/S97t113-web-panel start'   # ✗ 进程起不来
```

Tina 的 `rc.common` 最后一行是 `"$action" "$@" &`，`start()` 在后台执行，adb shell 会话退出时被 SIGHUP 杀掉——表现为"命令返回 0 但进程没起来"。这个脚本只在开机由 `rc.final` 调用时可靠。手动重启用：

```bash
adb shell 'start-stop-daemon -S -b -x /opt/webpanel -m -p /var/run/webpanel.pid -- -mdns -host linuxhost'
```

或直接跑 `./deploy.sh`。

---

## 容易被误改的细节

| 现象 | 真实原因 | 正确做法 |
|---|---|---|
| Cookie 解析出 `Set-Cookie: /1.1` | `strcasestr` 从整个 buffer 找，匹配到了请求行 | 逐行解析头部，每行拷到局部变量再处理 |
| 解析完头部找不到 body | 解析时把 `\r\n` 改成了 `\0`，破坏了 `strstr(buf,"\r\n\r\n")` | 不修改原 buffer |
| 进程 `state` 字段是空的 | 用 `strtoul` 解析字母 `S`/`R` 返回 0 | 先跳过 state 字母，再解析数字字段 |
| 进程名被截断/错乱 | `comm` 含空格或括号，`strchr(')')` 找到第一个就切 | 用 `strrchr(')')` 最后一个 |
| LED 一闪就停 | `write()` 成功返回 0（驱动返回 0 而非字节数），代码用 `!= 1` 判失败 | 用 `< 0` 判错误 |
| mDNS 冷启动没监听 5353 | wlan0 还没拿到 IP，`pick_primary_ip` 失败 | 主循环每 3s 重试，最多 40 次 |
| mDNS 从其他设备查不到 | 当前华为 AP 开客户端隔离 + 组播转单播，跨无线客户端多播不通 | 网络环境问题，板子本地查询 + strace 验证即可 |
| 服务列表出现 `.` / `..` | `opendir` 没跳过目录项 | 显式跳过 `.` 和 `..` |
| 服务启停"假成功" | `rc.common` 缺函数时打印 `Not defined` 但退出码 0 | 输出含 `Not defined` 判失败 |
| WiFi 扫描只扫到 1 个 AP | wext 下扫描是异步的，立即取结果太早 | 先 `scan` 清缓存，轮询到条数稳定或超时 |
| `iwinfo` 字段解析带脏数据 | 输出多段同行且带 `\r`（`Signal: 74 dBm  Noise: unknown`） | 按结束标记切（`Signal`→`Noise:`，`Channel`→`(`） |
| 路径白名单被绕过 | `filepath.Clean("/etc/../../")` 归一到 `/`，放行根目录等于全放行 | 白名单不放 `/` 和 `/root`，匹配用 `clean==a \|\| HasPrefix(clean,a+"/")` |
| adb push 后进程起不来 | 覆盖运行中的二进制会丢执行权限 | push 后 `chmod +x` |
| 编译每步打 `STAGING_DIR not defined` | 工具链 wrapper 需要该环境变量 | Makefile 里已 `export STAGING_DIR`，别删 |
| Git Bash 下 adb 报 `No such file` | MSYS 路径转换把 `/etc/init.d/...` 变成 `D:/Program Files/...` | 脚本开头 `export MSYS2_ARG_CONV_EXCL="*"` |

---

## 改完怎么验

### 编译

```bash
cd /mnt/d/Linux/os/BingPi-M2/.workbuddy/t113-web-panel
make clean
make TC=/home/alex/t113/Tina-Linux/prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl/toolchain/bin
```

要求：**零警告**。第二次 `make` 应无任何输出（增量编译生效，`.SECONDARY` 防 `.o` 被删）。

### 一键部署 + 基础验证

```bash
# Windows Git Bash
./deploy.sh
```

脚本会自动检查编译、推送、重启、PID/RSS/HTTP 200。手动补验：

```bash
adb shell 'ps | grep webpanel'                         # 进程名和参数
adb shell 'grep -E "VmRSS|Threads" /proc/$(pidof webpanel)/status'
adb shell 'curl -s -o /dev/null -w "%{http_code}" http://127.0.0.1/'              # 200
adb shell 'curl -s -o /dev/null -w "%{http_code}" http://127.0.0.1/api/system'    # 401（未登录）
adb shell 'cat /proc/net/udp | grep -ci 14e9'          # mDNS 5353 监听
adb shell 'ls -l /proc/$(pidof webpanel)/fd | grep dev/led'                       # LED fd
adb shell 'cat /var/run/webpanel.pid'                  # 应等于 pidof webpanel
```

### 冷启动（重要）

很多问题只在开机路径暴露（mDNS 拿不到 IP、`/var/run` 不存在、自启脚本没执行）：

```bash
adb shell reboot
sleep 40
adb shell 'echo "uptime=$(cat /proc/uptime)"; pidof webpanel; curl -s -o /dev/null -w "%{http_code}\n" http://127.0.0.1/'
```

期望：33~40 秒后 webpanel 自动起来，HTTP 200，mDNS 监听，LED fd 存在，pidfile 正确。

### mDNS 应答内容

在板子上跑查询客户端（绑 5353 + 加入多播组 + 过滤自己发的 QR=0 包），应收到 4 条记录：

```
A    linuxhost.local ttl=120 -> 192.168.3.250
PTR  _http._tcp.local ttl=4500 -> linuxhost._http._tcp.local
SRV  linuxhost._http._tcp.local ttl=120 -> linuxhost.local:80 pri=0 w=0
TXT  linuxhost._http._tcp.local ttl=120 -> path=/
```

定位收发包问题用 `strace -e recvfrom,sendto`。**冷启动单次采样 RSS 不可靠**（同一二进制 3.2~7.3 MB 波动），要比对就得持续负载下的对照测试。

---

## 环境

| 项 | 值 |
|---|---|
| 板子 | BingPi-M2，全志 R528 / T113-s3，双核 Cortex-A7，armv7l |
| 系统 | Tina Linux 5.4.61，musl libc，无 systemd/uci/opkg |
| 内存 | 110 MB 总量，约 55 MB 被 ion 占用，可用约 20 MB |
| 交叉工具链 | WSL Ubuntu-22.04 的 `arm-openwrt-linux-`（musl），必须 `export STAGING_DIR` |
| adb | Windows 侧 `D:\Linux\adb_fastboot\adb.exe`，WSL 内无法直接执行 |
| 板上二进制 | `/opt/webpanel` |
| 启动脚本 | `/etc/init.d/S97t113-web-panel` |
| 密码配置 | `/opt/gopanel/data/auth.conf`（历史路径，与 Go 版共用） |
| GitHub | `git@github.com:aalexantt/t113-web-panel.git`（SSH） |

---

## 扩展

加新 API 的步骤：

1. `src/ops.c`（或 `handlers.c`）里写 handler，签名 `void h_xxx(Req*, Resp*)`。
2. `src/cpanel.h` 加原型。
3. `src/http.c` 的 `routes[]` 加一行，指定 path / method / 是否需要认证。
4. 输出 JSON 的字段名必须与 `web/index.html` 的 JS 读取路径一致。
5. 跑 `./deploy.sh` + 冷启动验证。

加进二进制的静态资源用 `xxd -i` 生成 C 数组（Makefile 里已有 `index.html` 的范例），不要运行时读文件——板上唯一系统盘，且资源不该依赖外部文件。

---

## 提交

```bash
git add -A
git commit -m "..."
git push origin main
```

SSH 直连 22 端口可用，不需要代理。`build/`、`release/` 已进 `.gitignore`，不要提交编译产物。
