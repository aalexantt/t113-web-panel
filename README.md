# T113 Web Panel

BingPi-M2（全志 R528 / T113-s3，Tina Linux 5.4.61，musl）的单文件 C 语言 Web 管理面板。

用 C 重写自 Go 版 `gopanel`，前端 `index.html` 零改动复用。**RSS 从 Go 版的 4948 kB 降到 456 kB（省 90%）**，二进制从 6.29 MB 降到 121 kB。

---

## 为什么重写

板子只有 110 MB 内存，其中约 55 MB 被 ion 显存占用，可用长期在 20 MB 左右。Go 版 gopanel 即使加了 GC 调参，持续负载下仍占 4948 kB（峰值曾到 9272 kB）。重写为 C 后：

| 指标 | Go 版 gopanel | C 版 webpanel |
|---|---|---|
| RSS（持续负载） | 4948 kB | **456 kB** |
| 二进制 | 6,291,618 B | **123,612 B** |
| 线程数 | 5 | **1** |
| 链接 | 静态（CGO_ENABLED=0） | 静态 musl |

前端页面、API 字段、密码配置全部保持兼容——换语言不改使用习惯。

---

## 功能

单文件前端（HTML+CSS+JS，24 KB，编进二进制）提供五个页面：

| 页面 | 能力 |
|---|---|
| 概览 | CPU 总体/单核、内存、负载、运行时间、网络速率、存储、进程表（按 CPU 排序），3 秒自动刷新 |
| 服务 | 列出 `/etc/init.d` 脚本，启停/重启，开机自启开关 |
| WiFi | 当前连接详情、扫描、连接新网络（`wpa_cli` + wext） |
| 日志 | `dmesg` / 面板事件，按级别着色 |
| 文件 | 只读浏览 `/etc` `/mnt` `/tmp` `/overlay` `/www` |

另外内置 **LED 闪烁**、**mDNS 广播**（`linuxhost.local`），替代了原来独立运行的 `led_flash` 进程。

**刻意不做**：温度监控（板子无 thermal zone）、文件写入（唯一系统盘，写坏要重烧）、HTTPS（板上无 TLS 能力）。

---

## API

12 条路由，`/api/system` 同时用于页面加载时的登录态探测（未登录返回 401）：

| 路径 | 方法 | 认证 | 功能 |
|---|---|---|---|
| `/api/login` | POST | 否 | 登录，下发 cookie |
| `/api/logout` | POST | 否 | 清除 cookie |
| `/api/system` | GET | 是 | 主机名/内核/型号/核数 |
| `/api/metrics` | GET | 是 | CPU/内存/负载/网络/磁盘/进程/uptime |
| `/api/services` | GET | 是 | 列出 `/etc/init.d` 服务 |
| `/api/services/action` | POST | 是 | 启停/重启/自启开关 |
| `/api/wifi/status` | GET | 是 | `wpa_cli status` + `iwinfo` |
| `/api/wifi/scan` | GET | 是 | 扫描并轮询结果（wext 异步） |
| `/api/wifi/connect` | POST | 是 | 连接/忘记网络 |
| `/api/logs` | GET | 是 | `dmesg` 或事件日志末尾 n 行 |
| `/api/files` | GET | 是 | 白名单目录只读浏览 |
| `/api/exec` | GET | 是 | 8 条白名单只读诊断命令 |

### 认证

复用 Go 版 `gopanel` 的密码配置 `/opt/gopanel/data/auth.conf`，不用重设密码：

```
pass_hash = hex(sha256("gopanel:" + password))
secret    = sha256("sesskey:" + pass_hash)
token     = base64url("admin|<expire>") + "." + hex(hmac_sha256(secret, payload))
```

Cookie 名 `gopanel_sess`（与 Go 版一致），`Path=/; HttpOnly; SameSite=Lax; Max-Age=43200`。同 IP 15 分钟内错 5 次锁定。SHA256/HMAC/base64url 均为纯 C 实现，已用 OpenSSL 对照验证。

---

## 快速开始

### 1. 环境

- **编译**：WSL Ubuntu-22.04 + Tina musl 交叉工具链
  `/home/alex/t113/Tina-Linux/prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl/toolchain/bin`
- **推送**：Windows Git Bash + adb（`/d/Linux/adb_fastboot/adb`）
- 板上已部署：二进制 `/opt/webpanel`、启动脚本 `/etc/init.d/S97t113-web-panel`

> 为什么分两个环境：编译必须在 WSL（工具链是 Linux 程序）；adb 是 Windows exe，WSL 无法直接执行（`Exec format error`）。

### 2. 一键编译 + 部署

在 Windows Git Bash 里：

```bash
cd D:/Linux/os/BingPi-M2/.workbuddy/t113-web-panel
./deploy.sh              # 环境检查 → WSL 编译 → adb push → 重启 → 验证 PID/RSS/HTTP
./deploy.sh --no-restart # 只编译 + 推送
./deploy.sh --build-only # 只编译
```

### 3. 手动编译

```bash
# WSL
cd /mnt/d/Linux/os/BingPi-M2/.workbuddy/t113-web-panel
make TC=/home/alex/t113/Tina-Linux/prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl/toolchain/bin
make clean
```

产物：`release/webpanel`（静态链接 ARM ELF，123 KB）。`build/` 放 `.o`/`.d` 和生成的 `index_html_def.c`，增量编译已验证生效。

### 4. 访问

```
http://192.168.3.250/      或   http://bingpi.local/
用户名 admin，密码见 /opt/gopanel/data/auth.conf（忘记密码就删掉该文件重启，新密码打印到 stdout）
```

---

## 实现要点（都是实测踩过的坑）

### 单线程 poll，不开线程

板子内存紧张。`http.c` 用一个 `poll()` 同时监听 TCP:80、mDNS UDP:5353，并把 LED 翻转定时器也并入超时计算。mDNS 后台重试同样在主循环里做，不启 goroutine/线程。整个进程只有 1 个线程。

### HTTP 请求解析

- Cookie 头必须**逐行解析**，不能用 `strcasestr` 从整个 buffer 找——会匹配到请求行里的字符串，产生 `Set-Cookie: /1.1` 这种错值。
- 解析头部时**不能修改原 buffer**，否则破坏后续 `strstr(buf, "\r\n\r\n")` 找 body 起点。做法：每行拷到局部数组再处理。

### /proc/stat 解析

- 进程名 `comm` 可能含空格/括号，必须用**最后一个 `)`** 切分。
- `state` 是字母（`S`/`R`），不能用 `strtoul`；跳过它之后字段索引才是 ppid=0, utime=10, stime=11, threads=16, rss=20。
- `LoadAvg` 输出大写字段 `L1/L5/L15/Running/Total`（Go 版无 json tag），前端依赖这个大小写。

### LED 反逻辑 + write 返回值

- `/dev/led` 写 **0 = 亮（50ms），写 1 = 灭（800ms）**。
- 内核 `led_write()` 返回 0 而非写入字节数，所以 `write()` 成功返回 **0 不是 1**。判断错误要用 `< 0`。
- 闪烁用状态机由 `poll` 超时驱动，不用 `usleep`（会阻塞 HTTP）。原 `led_flash` 进程已从 `/etc/init.d/rc.modules` 移除。

### mDNS

- 开机时 wlan0 还没 IP，`pick_primary_ip` 会失败 → 主循环每 3 秒重试，最多 40 次（120 秒）。实测冷启动 38 秒后 5353 可用。
- `IP_MULTICAST_LOOP` **必须开**，否则同机测试客户端收不到应答；自应答循环靠 QR=1 在 `should_answer` 里过滤，**不要按源 IP 过滤**（会误杀本机测试查询）。
- 查询后固定延迟 40ms 应答（RFC 6762 建议 20~120ms 随机值）。
- 应答 4 条记录：A / PTR / SRV / TXT(`path=/`)。

### 启动与部署

- **不能手动调 `/etc/init.d/S97t113-web-panel start`**：Tina 的 `rc.common` 最后一行是 `"$action" "$@" &`，`start()` 在后台执行，adb shell 会话退出时被 SIGHUP 杀掉——表现为"返回 0 但进程没起来"。手动重启必须直接 `start-stop-daemon -S -b ...`（`deploy.sh` 已这么做）。启动脚本只在开机由 `rc.final` 调用时可靠。
- `/var/run` 开机后不存在，会导致 `start-stop-daemon -m -p` 建不出 pidfile。启动前先 `mkdir -p /var/run`。
- Git Bash 下必须 `export MSYS2_ARG_CONV_EXCL="*"`，否则 `/etc/init.d/...` 被转成 `D:/Program Files/...`。
- `adb push` 覆盖正在运行的二进制后**会丢执行权限**，需重新 `chmod +x`。

---

## 文件结构

```
t113-web-panel/
├── src/
│   ├── main.c        入口，解析 -mdns/-host
│   ├── cpanel.h      公共头（保留的历史文件名）
│   ├── http.c        HTTP 服务 + poll 主循环 + 路由
│   ├── util.c        Buf/JSON 转义/文件读取/run_cmd
│   ├── sha256.c      SHA256/HMAC/base64url/hex
│   ├── auth.c        认证/会话/限流
│   ├── handlers.c    登录/system/metrics
│   ├── ops.c         服务/WiFi/日志/文件/exec
│   ├── mdns.c        mDNS responder
│   └── led.c         LED 状态机
├── web/index.html    单文件前端（编进二进制）
├── build/            中间产物（.o/.d/生成的 C 数组）
├── release/webpanel  最终二进制
├── Makefile
├── deploy.sh         一键编译+部署
├── S97t113-web-panel 开机启动脚本
└── .gitignore
```

板上运行配置：

| 项 | 值 |
|---|---|
| 二进制 | `/opt/webpanel` |
| 启动脚本 | `/etc/init.d/S97t113-web-panel`（`START=97 STOP=16`） |
| pidfile | `/var/run/webpanel.pid` |
| 进程名 | `webpanel` |
| 端口 | 80 |
| OOM | `oom_score_adj = -500` |
| mDNS | `-mdns -host linuxhost` → `linuxhost.local` |

---

## 环境限制

当前网络（华为企业 AP，`192.168.3.1`）开了客户端隔离 + 组播转单播，宿主机→板子的多播不通，所以从 WiFi 侧查不到 mDNS 记录。这是网络环境问题，不是代码问题——板子本地查询能收到完整 4 条应答，strace 也确认 sendto 成功。换到允许客户端间多播的网络（家用路由器 / 关掉客户端隔离）即可发现 `linuxhost.local`。

宿主机 hosts 已写入 `bingpi.local` / `bingpi` → `192.168.3.250`（在 Tailscale 自动维护段之外），不依赖 mDNS。

---

## 许可

个人项目，随项目源码提供。
