#ifndef CPANEL_H
#define CPANEL_H

/* cpanel - BingPi-M2 单文件 C 管理面板
 * 目标：替代 Go 版 gopanel，前端 index.html 零改动，RAM < 1MB。
 * 约束（实测）：110MB 总内存，musl libc，无 systemd/uci/opkg，
 *   busybox 缺 head/tail/sort/wc，板上无 gcc。 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/statfs.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <poll.h>

#define PORT 80            /* 正式端口，同 Go 版；http://bingpi.local/ 直连 */
#define BACKLOG 8
#define IO_TIMEOUT_MS 15000
#define MAX_HEADER 8192
#define MAX_BODY 16384
#define MAX_QVAL 1024
#define SESSION_TTL 43200L  /* 12h, 同 Go 版 */
#define COOKIE_NAME "cpanel_sess"
#define EVENT_LOG "/tmp/gopanel/events.log"
#define AUTH_FILE "/opt/gopanel/data/auth.conf"

/* 动态字符串缓冲（JSON 输出） */
typedef struct {
    char *p;
    size_t len, cap;
} Buf;

void buf_init(Buf *b, size_t cap);
void buf_free(Buf *b);
void buf_add(Buf *b, const char *s);
void buf_addn(Buf *b, const char *s, size_t n);
void buf_addf(Buf *b, const char *fmt, ...);
void buf_jsonstr(Buf *b, const char *s);   /* 带引号 + 转义 */
void buf_trimcomma(Buf *b);

/* HTTP 请求/响应 */
typedef struct {
    char method[16];
    char path[MAX_QVAL];
    char query[MAX_QVAL];
    char body[MAX_BODY];
    char cookie[MAX_HEADER];
    char ip[64];
    int  body_len;
} Req;

typedef struct {
    int code;                 /* 200/400/401/403/405/500 */
    const char *reason;
    Buf body;
    char set_cookie[256];
} Resp;

/* 工具 */
char *read_file(const char *path, size_t *len);       /* malloc, 调用者 free */
int read_file_into(const char *path, char *dst, size_t cap);
char *trim(char *s);
int startswith(const char *s, const char *p);
char *strstr_after(const char *hay, const char *needle); /* needle 之后，NULL 若不存在 */
long parse_long(const char *s, long def);
double parse_double(const char *s, double def);
int json_getstr(const char *json, const char *key, char *out, size_t cap); /* 简单 JSON 字符串提取 */
char *shell_quote(const char *s, char *out, size_t cap); /* 单引号包裹，防注入 */
int run_cmd(const char *argv[], char *out, size_t cap, int timeout_ms); /* fork+exec, 合并 stdout/stderr */

/* 认证 */
int  auth_init(void);                       /* 读/生成 pass_hash，失败 -1 */
int  auth_check(const char *user, const char *pass);
int  auth_valid_token(const char *cookie_header);
void auth_new_cookie(char *buf, size_t cap);
void auth_clear_cookie(char *buf, size_t cap);
void auth_log(const char *msg);             /* 写事件日志 */
int  auth_rate_limited(const char *ip);
void auth_record_fail(const char *ip);
void auth_clear_fail(const char *ip);

/* 采样器（全局状态，main 预热） */
void metrics_warmup(void);

/* handler */
void h_index(Req *q, Resp *r);
void h_login(Req *q, Resp *r);
void h_logout(Req *q, Resp *r);
void h_system(Req *q, Resp *r);
void h_metrics(Req *q, Resp *r);
void h_services(Req *q, Resp *r);
void h_service_action(Req *q, Resp *r);
void h_wifi_status(Req *q, Resp *r);
void h_wifi_scan(Req *q, Resp *r);
void h_wifi_connect(Req *q, Resp *r);
void h_logs(Req *q, Resp *r);
void h_files(Req *q, Resp *r);
void h_exec(Req *q, Resp *r);

/* 响应助手 */
void resp_json(Resp *r, int code, const char *json);
void resp_error(Resp *r, int code, const char *msg);
void resp_ok(Resp *r);

/* SHA256 / HMAC / base64url / hex（sha256.c） */
void sha256(const void *data, size_t n, unsigned char out[32]);
void hmac_sha256(const unsigned char *key, size_t klen, const char *msg, size_t mlen, unsigned char out[32]);
void b64url_encode(const unsigned char *in, size_t n, char *out, size_t cap);
int  b64url_decode(const char *in, unsigned char *out, size_t cap);
void hex_encode(const unsigned char *in, size_t n, char *out);
int  hex_decode(const char *in, unsigned char *out, size_t cap);

/* HTTP 主循环（http.c） */
int http_main(void);

/* mDNS（mdns.c） */
int  mdns_init(const char *host, int port);   /* 返回 fd 供 poll，失败 -1 */
int  mdns_on_readable(void);                  /* 有查询 -> 返回 1 需应答 */
void mdns_reply(void);                        /* 发送应答 */
int  mdns_tick(void);                         /* 返回距下次宣告的 ms，到期则宣告 */
int  mdns_fd(void);

/* LED 闪烁（led.c） */
int  led_init(void);
int  led_tick(void);   /* 返回距下次翻转的 ms，到期会翻转 */

/* 全局启动参数（main.c 解析，http.c 使用） */
extern int  g_mdns_enabled;
extern char g_mdns_host[64];

/* 嵌入的 index.html（由 xxd 生成） */
extern const unsigned char index_html[];
extern const unsigned int index_html_len;

#endif
