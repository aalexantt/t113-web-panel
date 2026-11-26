#include "cpanel.h"
#include <string.h>
#include <sys/time.h>

/* 与 Go 版 auth.go 完全一致：
 * pass_hash = sha256_hex("gopanel:" + pass)
 * secret    = sha256("sesskey:" + pass_hash)     (32 字节原始)
 * token     = b64url("admin|<expire>") + "." + hmac_hex(secret, b64_payload)
 * cookie gopanel_sess, Path=/, HttpOnly, SameSite=Lax, MaxAge=43200
 */
#define COOKIE_GO "gopanel_sess"

static char g_passhash[65];       /* hex, 64 字符 */
static unsigned char g_secret[32];
static int g_ready = 0;

/* 限流：同 IP 15 分钟错 5 次锁住。简单数组，足够单用户场景 */
#define MAX_FAIL 32
static struct { char ip[64]; int count; time_t first; } fails[MAX_FAIL];

static void log_line(const char *msg) {
    FILE *f = fopen(EVENT_LOG, "a");
    if (!f) return;
    time_t t = time(NULL);
    struct tm tm; localtime_r(&t, &tm);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s\n",
            tm.tm_year+1900, tm.tm_mon+1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, msg);
    fclose(f);
}
void auth_log(const char *msg) { log_line(msg); }

int auth_init(void) {
    /* 读 <dataDir>/auth.conf 的 pass_hash=... */
    char line[512] = {0};
    int found = read_file_into(AUTH_FILE, line, sizeof(line));
    char *ph = NULL;
    if (found > 0) {
        char *p = strstr(line, "pass_hash");
        if (p) { p = strchr(p, '='); if (p) ph = trim(++p); }
    }
    if (!ph || strlen(ph) < 64) {
        /* 生成随机密码（首次启动），打印到 stdout 并记日志 */
        unsigned char rnd[9];
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) { read(fd, rnd, sizeof(rnd)); close(fd); }
        else { for (size_t i=0;i<sizeof(rnd);i++) rnd[i]=(unsigned char)(rand()&0xff); }
        char plain[16]; b64url_encode(rnd, sizeof(rnd), plain, sizeof(plain));
        unsigned char digest[32];
        char src[64]; snprintf(src, sizeof(src), "gopanel:%s", plain);
        sha256(src, strlen(src), digest); hex_encode(digest, 32, g_passhash);

        FILE *f = fopen(AUTH_FILE, "w");
        if (f) { fprintf(f, "pass_hash=%s\n", g_passhash); fclose(f); }
        printf("\n==================================================\n"
               "  webpanel 首次启动，已生成管理员密码\n"
               "  用户名: admin\n"
               "  密码  : %s\n"
               "  配置  : %s\n"
               "==================================================\n\n", plain, AUTH_FILE);
        fflush(stdout);
        char m[128]; snprintf(m, sizeof(m), "first boot: generated admin password"); log_line(m);
    } else {
        strncpy(g_passhash, ph, sizeof(g_passhash)-1);
        g_passhash[sizeof(g_passhash)-1] = 0;
    }
    char sk[128]; snprintf(sk, sizeof(sk), "sesskey:%s", g_passhash);
    sha256(sk, strlen(sk), g_secret);
    g_ready = 1;
    return 0;
}

int auth_check(const char *user, const char *pass) {
    if (!g_ready || !user || !pass || strcmp(user, "admin")) return 0;
    char src[512]; snprintf(src, sizeof(src), "gopanel:%s", pass);
    unsigned char d[32]; sha256(src, strlen(src), d);
    char hex[65]; hex_encode(d, 32, hex);
    return strcmp(hex, g_passhash) == 0;
}

void auth_new_cookie(char *buf, size_t cap) {
    time_t exp = time(NULL) + SESSION_TTL;
    char payload[128]; snprintf(payload, sizeof(payload), "admin|%ld", (long)exp);
    char b64[256]; b64url_encode((const unsigned char *)payload, strlen(payload), b64, sizeof(b64));
    unsigned char mac[32];
    hmac_sha256(g_secret, 32, b64, strlen(b64), mac);
    char hex[65]; hex_encode(mac, 32, hex);
    snprintf(buf, cap, COOKIE_GO "=%s.%s; Path=/; HttpOnly; SameSite=Lax; Max-Age=%ld",
             b64, hex, SESSION_TTL);
}
void auth_clear_cookie(char *buf, size_t cap) {
    snprintf(buf, cap, COOKIE_GO "=; Path=/; HttpOnly; SameSite=Lax; Max-Age=-1");
}

static int constant_eq(const char *a, const char *b) {
    size_t la=strlen(a), lb=strlen(b);
    if (la!=lb) return 0;
    volatile unsigned char diff=0;
    for (size_t i=0;i<la;i++) diff |= (unsigned char)a[i]^(unsigned char)b[i];
    return diff==0;
}

int auth_valid_token(const char *cookie_header) {
    if (!g_ready || !cookie_header) return 0;
    const char *p = strstr(cookie_header, COOKIE_GO "=");
    if (!p) return 0;
    p += strlen(COOKIE_GO "=");
    char val[512] = {0};
    size_t n=0;
    while (*p && *p!=';' && *p!=' ' && n<sizeof(val)-1) val[n++]=*p++;
    val[n]=0;
    char *dot = strrchr(val, '.');
    if (!dot) return 0;
    *dot = 0;
    char b64[256]; strncpy(b64, val, sizeof(b64)-1); b64[sizeof(b64)-1]=0;
    unsigned char raw[128];
    int rn = b64url_decode(b64, raw, sizeof(raw)-1);
    if (rn <= 0) return 0;
    raw[rn] = 0;
    /* payload = "admin|<expire>" */
    char *bar = strchr((char *)raw, '|');
    if (!bar || strncmp((char *)raw, "admin", 5)) return 0;
    long exp = parse_long(bar+1, 0);
    if (exp <= (long)time(NULL)) return 0;
    unsigned char mac[32];
    hmac_sha256(g_secret, 32, b64, strlen(b64), mac);
    char hex[65]; hex_encode(mac, 32, hex);
    return constant_eq(hex, dot+1);
}

int auth_rate_limited(const char *ip) {
    time_t now = time(NULL);
    for (int i=0;i<MAX_FAIL;i++) {
        if (fails[i].count && !strcmp(fails[i].ip, ip)) {
            if (now - fails[i].first > 900) { fails[i].count = 0; return 0; }
            return fails[i].count >= 5;
        }
    }
    return 0;
}
void auth_record_fail(const char *ip) {
    time_t now = time(NULL);
    for (int i=0;i<MAX_FAIL;i++) {
        if (fails[i].count && !strcmp(fails[i].ip, ip)) {
            if (now - fails[i].first > 900) { fails[i].count=1; fails[i].first=now; }
            else fails[i].count++;
            return;
        }
    }
    for (int i=0;i<MAX_FAIL;i++) {
        if (!fails[i].count) { strncpy(fails[i].ip, ip, sizeof(fails[i].ip)-1); fails[i].count=1; fails[i].first=now; return; }
    }
}
void auth_clear_fail(const char *ip) {
    for (int i=0;i<MAX_FAIL;i++) if (fails[i].count && !strcmp(fails[i].ip, ip)) fails[i].count=0;
}
