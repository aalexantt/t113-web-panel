#include "cpanel.h"
#include <sys/time.h>

typedef void (*Handler)(Req *, Resp *);
typedef struct { const char *path; const char *method; int auth; Handler h; } Route;

static Route routes[] = {
    { "/api/login",              "POST", 0, h_login },
    { "/api/logout",             "POST", 0, h_logout },
    { "/api/system",             "GET",  1, h_system },
    { "/api/metrics",            "GET",  1, h_metrics },
    { "/api/services",           "GET",  1, h_services },
    { "/api/services/action",    "POST", 1, h_service_action },
    { "/api/wifi/status",        "GET",  1, h_wifi_status },
    { "/api/wifi/scan",          "GET",  1, h_wifi_scan },
    { "/api/wifi/connect",       "POST", 1, h_wifi_connect },
    { "/api/logs",               "GET",  1, h_logs },
    { "/api/files",              "GET",  1, h_files },
    { "/api/exec",               "GET",  1, h_exec },
};
#define NROUTE (sizeof(routes)/sizeof(routes[0]))

/* 从请求行/头部解析出 Req；返回值：0 OK, -1 需要断开 */
static int parse_request(int fd, Req *q) {
    char buf[MAX_HEADER + MAX_BODY];
    size_t total = 0;
    int header_done = 0;
    size_t body_need = 0;

    while (total < sizeof(buf) - 1) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, IO_TIMEOUT_MS);
        if (pr <= 0) return -1;
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) return -1;
        total += (size_t)n;
        buf[total] = 0;
        if (!header_done) {
            char *eoh = strstr(buf, "\r\n\r\n");
            if (!eoh) continue;
            header_done = 1;
            /* 请求行 */
            char *sp1 = strchr(buf, ' ');
            if (!sp1) return -1;
            size_t mlen = (size_t)(sp1 - buf);
            if (mlen >= sizeof(q->method)) mlen = sizeof(q->method)-1;
            memcpy(q->method, buf, mlen); q->method[mlen]=0;
            char *sp2 = strchr(sp1 + 1, ' ');
            if (!sp2) sp2 = sp1 + strlen(sp1);
            char *url = sp1 + 1;
            size_t ulen = (size_t)(sp2 - url);
            char rawurl[MAX_QVAL];
            if (ulen >= sizeof(rawurl)) ulen = sizeof(rawurl)-1;
            memcpy(rawurl, url, ulen); rawurl[ulen]=0;
            char *qm = strchr(rawurl, '?');
            if (qm) { *qm=0; strncpy(q->query, qm+1, sizeof(q->query)-1); }
            else q->query[0]=0;
            strncpy(q->path, rawurl, sizeof(q->path)-1);
            /* 逐行解析头部（不修改原 buffer，用长度界定每行） */
            char *ln = strchr(buf, '\n');   /* 跳过请求行 */
            if (ln) ln++;
            while (ln && ln < eoh) {
                char *le = strchr(ln, '\n');
                size_t llen = le ? (size_t)(le - ln) : (size_t)(eoh - ln);
                char hline[1024];
                size_t cp = llen < sizeof(hline)-1 ? llen : sizeof(hline)-1;
                memcpy(hline, ln, cp); hline[cp]=0;
                while (cp && (hline[cp-1]=='\r')) hline[--cp]=0;
                if (!strncasecmp(hline, "Cookie:", 7)) {
                    char *v = hline + 7;
                    while (*v == ' ' || *v == '\t') v++;
                    strncpy(q->cookie, v, sizeof(q->cookie)-1);
                    q->cookie[sizeof(q->cookie)-1]=0;
                } else if (!strncasecmp(hline, "Content-Length:", 15)) {
                    body_need = (size_t)parse_long(hline + 15, 0);
                }
                ln = le ? le + 1 : NULL;
            }
            q->ip[0]=0;
            /* 客户端 IP：从 socket 拿（XFF 在局域网站点无意义，忽略） */
            if (body_need == 0) break;
        }
        if (header_done) {
            char *eoh = strstr(buf, "\r\n\r\n");
            size_t hlen = eoh ? (size_t)(eoh + 4 - buf) : total;
            if (total >= hlen + body_need) break;
        }
    }
    /* body */
    char *eoh = strstr(buf, "\r\n\r\n");
    if (eoh && body_need) {
        size_t hlen = (size_t)(eoh + 4 - buf);
        size_t n = total - hlen;
        if (n > body_need) n = body_need;
        if (n >= sizeof(q->body)) n = sizeof(q->body)-1;
        memcpy(q->body, eoh + 4, n); q->body[n]=0;
        q->body_len = (int)n;
    } else q->body_len = 0;
    return 0;
}

static void send_response(int fd, Resp *r) {
    Buf out; buf_init(&out, 512);
    buf_addf(&out, "HTTP/1.1 %d %s\r\n", r->code, r->reason ? r->reason : "OK");
    buf_add(&out, "Content-Type: application/json; charset=utf-8\r\n");
    buf_add(&out, "Cache-Control: no-store\r\n");
    buf_addf(&out, "Content-Length: %u\r\n", (unsigned)r->body.len);
    if (r->set_cookie[0]) buf_addf(&out, "Set-Cookie: %s\r\n", r->set_cookie);
    buf_add(&out, "Connection: close\r\n\r\n");
    buf_addn(&out, r->body.p, r->body.len);
    size_t sent = 0;
    while (sent < out.len) {
        ssize_t n = send(fd, out.p + sent, out.len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    buf_free(&out);
}

static void send_html(int fd) {
    Buf out; buf_init(&out, index_html_len + 256);
    buf_addf(&out, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                   "Cache-Control: no-cache\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
             index_html_len);
    buf_addn(&out, (const char *)index_html, index_html_len);
    size_t sent=0;
    while (sent < out.len) {
        ssize_t n = send(fd, out.p + sent, out.len - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    buf_free(&out);
}

static void handle_conn(int fd, struct sockaddr_in *peer) {
    Req q; memset(&q, 0, sizeof(q));
    snprintf(q.ip, sizeof(q.ip), "%s", inet_ntoa(peer->sin_addr));
    if (parse_request(fd, &q)) { close(fd); return; }

    Route *hit = NULL;
    for (size_t i=0;i<NROUTE;i++) {
        if (!strcmp(routes[i].path, q.path)) { hit = &routes[i]; break; }
    }
    if (!hit) {
        /* 根路径（及未知路径）返回首页 HTML，和 Go 版一致（前端靠 /api/system 判登录态） */
        if (!strcmp(q.path, "/") && !strcmp(q.method, "GET")) { send_html(fd); close(fd); return; }
        Resp r; resp_error(&r, 404, "Not Found"); send_response(fd, &r); buf_free(&r.body);
        close(fd); return;
    }
    if (strcmp(q.method, hit->method)) {
        Resp r; resp_error(&r, 405, "Method Not Allowed"); send_response(fd, &r); buf_free(&r.body);
        close(fd); return;
    }
    if (hit->auth && !auth_valid_token(q.cookie)) {
        Resp r; resp_error(&r, 401, "未登录"); send_response(fd, &r); buf_free(&r.body);
        close(fd); return;
    }
    Resp r; memset(&r, 0, sizeof(r));
    hit->h(&q, &r);
    if (!r.code) { r.code=200; r.reason="OK"; }
    if (!r.reason) r.reason="OK";
    if (r.body.p) send_response(fd, &r);
    buf_free(&r.body);
    close(fd);
}

int http_main(void) {
    /* 忽略 SIGPIPE，避免 send 到已断开的连接时进程退出 */
    signal(SIGPIPE, SIG_IGN);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr; memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr))) { perror("bind"); close(fd); return 1; }
    if (listen(fd, BACKLOG)) { perror("listen"); close(fd); return 1; }
    printf("webpanel listening on :%d\n", PORT);
    fflush(stdout);

    int mfd = -1;
    if (g_mdns_enabled) {
        mfd = mdns_init(g_mdns_host, PORT);
        if (mfd < 0) fprintf(stderr, "mDNS disabled (init failed)\n");
    }
    led_init();   /* usr LED 闪烁，失败只记日志，不影响 HTTP */

    struct sockaddr_in peer;
    socklen_t plen;
    struct pollfd fds[2];
    fds[0].fd = fd; fds[0].events = POLLIN; fds[0].revents = 0;
    if (mfd >= 0) { fds[1].fd = mfd; fds[1].events = POLLIN; fds[1].revents = 0; }
    int nfds = mfd >= 0 ? 2 : 1;
    /* 开机时 wlan0 可能还没拿到 IP，mDNS 初始化会失败；每 3 秒重试，最多 2 分钟 */
    int mdns_retry = (g_mdns_enabled && mfd < 0) ? 40 : 0;  /* 40 × 3s = 120s */

    long reply_at = 0;   /* 延迟应答 deadline (ms, CLOCK_MONOTONIC) */
    for (;;) {
        /* 计算 poll 超时：取 mDNS 宣告、延迟应答中的最小值 */
        int timeout = 1000;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        long nowms = ts.tv_sec*1000 + ts.tv_nsec/1000000;
        int led_ms = led_tick();                  /* 到期会翻转 LED */
        if (led_ms > 0 && led_ms < timeout) timeout = led_ms;
        if (mfd >= 0) {
            int mt = mdns_tick();                 /* 到期会主动宣告 */
            if (mt > 0 && mt < timeout) timeout = mt;
            if (reply_at) {
                long d = reply_at - nowms;
                if (d <= 0) { mdns_reply(); reply_at = 0; }
                else if (d < timeout) timeout = (int)d;
            }
        }
        int pr = poll(fds, nfds, timeout);
        if (pr < 0) { if (errno == EINTR) continue; break; }

        /* mDNS 延迟初始化（等网络就绪） */
        if (mdns_retry > 0) {
            struct timespec rts; clock_gettime(CLOCK_MONOTONIC, &rts);
            static long next_retry_ms = 0;
            long rnow = rts.tv_sec*1000 + rts.tv_nsec/1000000;
            if (rnow >= next_retry_ms) {
                int rfd = mdns_init(g_mdns_host, PORT);
                if (rfd >= 0) {
                    mfd = rfd;
                    fds[1].fd = mfd; fds[1].events = POLLIN; fds[1].revents = 0;
                    nfds = 2;
                    mdns_retry = 0;
                } else {
                    mdns_retry--;
                    if (mdns_retry == 0) fprintf(stderr, "mDNS gave up after retries\n");
                }
                next_retry_ms = rnow + 3000;
            }
        }

        if (fds[0].revents & POLLIN) {
            int cfd = accept(fd, (struct sockaddr *)&peer, &plen);
            if (cfd >= 0) {
                struct timeval tv = { 15, 0 };
                setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                handle_conn(cfd, &peer);
            }
        }
        if (mfd >= 0 && fds[1].revents & POLLIN) {
            if (mdns_on_readable()) {
                /* RFC 6762: 20~120ms 随机延迟，取固定 40ms（避免 rand 依赖） */
                clock_gettime(CLOCK_MONOTONIC, &ts);
                reply_at = ts.tv_sec*1000 + ts.tv_nsec/1000000 + 40;
            }
        }
    }
    close(fd);
    return 0;
}
