#include "cpanel.h"
#include <sys/wait.h>
#include <sys/time.h>

/* ---------- Buf：动态字符串 ---------- */
static int buf_ensure(Buf *b, size_t need) {
    if (b->len + need + 1 <= b->cap) return 0;
    size_t nc = b->cap ? b->cap : 4096;
    while (b->len + need + 1 > nc) nc *= 2;
    char *p = realloc(b->p, nc);
    if (!p) return -1;
    b->p = p; b->cap = nc;
    return 0;
}
void buf_init(Buf *b, size_t cap) {
    b->p = malloc(cap ? cap : 4096);
    b->cap = b->p ? (cap ? cap : 4096) : 0;
    b->len = 0;
    if (b->p) b->p[0] = 0;
}
void buf_free(Buf *b) { free(b->p); b->p = NULL; b->len = b->cap = 0; }
void buf_addn(Buf *b, const char *s, size_t n) {
    if (!s || buf_ensure(b, n)) return;
    memcpy(b->p + b->len, s, n);
    b->len += n; b->p[b->len] = 0;
}
void buf_add(Buf *b, const char *s) { if (s) buf_addn(b, s, strlen(s)); }
void buf_addf(Buf *b, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char tmp[2048];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) { buf_addn(b, tmp, (size_t)n); return; }
    char *big = malloc((size_t)n + 1);
    if (!big) return;
    va_start(ap, fmt); vsnprintf(big, (size_t)n + 1, fmt, ap); va_end(ap);
    buf_addn(b, big, (size_t)n); free(big);
}
void buf_jsonstr(Buf *b, const char *s) {
    buf_add(b, "\"");
    if (!s) { buf_add(b, "\""); return; }
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  buf_add(b, "\\\""); break;
        case '\\': buf_add(b, "\\\\"); break;
        case '\n': buf_add(b, "\\n"); break;
        case '\r': buf_add(b, "\\r"); break;
        case '\t': buf_add(b, "\\t"); break;
        default:
            if (*p < 0x20) buf_addf(b, "\\u%04x", *p);
            else buf_addn(b, (const char *)p, 1);
        }
    }
    buf_add(b, "\"");
}
void buf_trimcomma(Buf *b) {
    if (b->len && b->p[b->len-1] == ',') { b->p[--b->len] = 0; }
}

/* ---------- 字符串/文件 ---------- */
char *trim(char *s) {
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}
int startswith(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }
char *strstr_after(const char *hay, const char *needle) {
    if (!hay || !needle) return NULL;
    char *p = strstr(hay, needle);
    return p ? p + strlen(needle) : NULL;
}
long parse_long(const char *s, long def) {
    if (!s) return def;
    char *end; errno = 0;
    long v = strtol(s, &end, 10);
    return (errno || end == s) ? def : v;
}
double parse_double(const char *s, double def) {
    if (!s) return def;
    char *end; errno = 0;
    double v = strtod(s, &end);
    return (errno || end == s) ? def : v;
}
char *read_file(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    size_t cap = 65536, n = 0;
    char *p = malloc(cap + 1);
    if (!p) { close(fd); return NULL; }
    ssize_t got;
    while ((got = read(fd, p + n, cap - n)) > 0) {
        n += (size_t)got;
        if (n == cap) {
            cap *= 2;
            char *q = realloc(p, cap + 1);
            if (!q) { free(p); close(fd); return NULL; }
            p = q;
        }
    }
    close(fd);
    p[n] = 0;
    if (len) *len = n;
    return p;
}
int read_file_into(const char *path, char *dst, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { dst[0] = 0; return -1; }
    ssize_t n = read(fd, dst, cap - 1);
    close(fd);
    if (n < 0) n = 0;
    dst[n] = 0;
    return (int)n;
}

/* 极简 JSON 字符串提取：找 "key" : "value"，只处理无转义的字符串（本项目的输入都满足） */
int json_getstr(const char *json, const char *key, char *out, size_t cap) {
    out[0] = 0;
    if (!json || !key) return 0;
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    char *p = strstr(json, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return 0;
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) { p++; }
        out[n++] = *p++;
    }
    out[n] = 0;
    return 1;
}

/* 单引号 shell 转义（用于拼 wpa_cli set_network 等含空格/特殊字符的值） */
char *shell_quote(const char *s, char *out, size_t cap) {
    size_t n = 0;
    if (!cap) return out;
    out[n++] = '\'';
    for (const char *p = s; *p && n + 4 < cap; p++) {
        if (*p == '\'') { out[n++] = '\''; out[n++] = '\\'; out[n++] = '\''; out[n++] = '\''; }
        else out[n++] = *p;
    }
    if (n + 1 < cap) out[n++] = '\'';
    out[n] = 0;
    return out;
}

/* fork+exec 执行命令，合并 stdout/stderr，带超时（kill 进程组） */
int run_cmd(const char *argv[], char *out, size_t cap, int timeout_ms) {
    out[0] = 0;
    if (!argv || !argv[0]) return -1;
    int pipefd[2];
    if (pipe(pipefd)) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]); close(pipefd[1]);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t n = 0;
    struct pollfd pfd = { pipefd[0], POLLIN, 0 };
    int elapsed = 0;
    for (;;) {
        int pr = poll(&pfd, 1, 200);
        if (pr > 0) {
            ssize_t got = read(pipefd[0], out + n, cap - 1 - n);
            if (got > 0) { n += (size_t)got; if (n >= cap - 1) break; }
            else break;
        } else if (pr == 0) {
            elapsed += 200;
            if (elapsed >= timeout_ms) { kill(-pid, SIGKILL); break; }
        } else if (errno == EINTR) continue;
        else break;
    }
    out[n] = 0;
    close(pipefd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* ---------- 响应助手 ---------- */
void resp_json(Resp *r, int code, const char *json) {
    r->code = code;
    r->reason = (code == 200) ? "OK" : (code == 400) ? "Bad Request" :
                (code == 401) ? "Unauthorized" : (code == 403) ? "Forbidden" :
                (code == 405) ? "Method Not Allowed" : (code == 500) ? "Internal Server Error" : "OK";
    buf_init(&r->body, 512);
    if (json) buf_add(&r->body, json);
}
void resp_error(Resp *r, int code, const char *msg) {
    Buf b; buf_init(&b, 256);
    buf_add(&b, "{\"ok\":false,\"error\":");
    buf_jsonstr(&b, msg);
    buf_add(&b, "}");
    resp_json(r, code, b.p);
    /* resp_json 复制了内容，释放临时 */
    buf_free(&b);
}
void resp_ok(Resp *r) { resp_json(r, 200, "{\"ok\":true}"); }
