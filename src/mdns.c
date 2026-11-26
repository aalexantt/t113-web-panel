#include "cpanel.h"
#include <string.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <arpa/inet.h>

/* mDNS responder —— 移植自 Go 版 mdns.go（RFC 6762/6763 最小集）
 * 监听 224.0.0.251:5353，应答 A / PTR / SRV / TXT，主动宣告 + 120s 周期。
 * 单进程 poll 集成，不开线程（内存约束）。 */

#define MDNS_MCAST "224.0.0.251"
#define MDNS_PORT 5353
#define T_A 1
#define T_PTR 12
#define T_TXT 16
#define T_SRV 33
#define T_ANY 255
#define CLASS_IN 1
#define TTL_HOST 120
#define TTL_SVC 4500

static char g_host[64] = "linuxhost";   /* 不含 .local */
static int g_port = 80;
static unsigned char g_ip[4] = {0};
static int g_sock = -1;
static struct in_addr g_mcast;
static time_t g_next_announce = 0;

static void put16(unsigned char *p, unsigned short v) { p[0]=v>>8; p[1]=v&0xff; }
static void put32(unsigned char *p, unsigned int v) {
    p[0]=v>>24; p[1]=(v>>16)&0xff; p[2]=(v>>8)&0xff; p[3]=v&0xff;
}
static unsigned short get16(const unsigned char *p) { return (unsigned short)((p[0]<<8)|p[1]); }

/* 主 IPv4：UDP connect 到外部地址取本地出口 IP（不真发包），失败退回扫接口 */
static int pick_primary_ip(unsigned char out[4]) {
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        memset(&sa,0,sizeof(sa));
        sa.sin_family=AF_INET; sa.sin_port=htons(80);
        sa.sin_addr.s_addr=inet_addr("8.8.8.8");
        if (connect(fd,(struct sockaddr*)&sa,sizeof(sa))==0) {
            socklen_t len=sizeof(sa);
            if (getsockname(fd,(struct sockaddr*)&sa,&len)==0) {
                unsigned char *b=(unsigned char*)&sa.sin_addr;
                if (b[0] && b[0]!=127) { memcpy(out,b,4); close(fd); return 0; }
            }
        }
        close(fd);
    }
    /* 退回：扫 /proc/net/route 找 default 行，再 ioctl 取 IP */
    char line[512];
    FILE *f=fopen("/proc/net/route","r");
    if (f) {
        char iface[32]={0};
        while (fgets(line,sizeof(line),f)) {
            unsigned int dest;
            if (sscanf(line,"%31s %x",iface,&dest)==2 && dest==0) {
                int s=socket(AF_INET,SOCK_DGRAM,0);
                struct ifreq ifr; memset(&ifr,0,sizeof(ifr));
                strncpy(ifr.ifr_name,iface,IFNAMSIZ-1);
                if (s>=0 && ioctl(s,SIOCGIFADDR,&ifr)==0) {
                    memcpy(out,(unsigned char*)&((struct sockaddr_in*)&ifr.ifr_addr)->sin_addr,4);
                    close(s); fclose(f); return out[0]?0:-1;
                }
                if (s>=0) close(s);
            }
        }
        fclose(f);
    }
    return -1;
}

static void sanitize_host(const char *in, char *out, size_t cap) {
    size_t n=0;
    for (const char *p=in; *p && n+1<cap; p++) {
        unsigned char c=(unsigned char)*p;
        if (c>='A'&&c<='Z') c+=32;
        if ((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-') out[n++]=c;
    }
    while (n && out[n-1]=='-') n--;
    size_t start=0; while (start<n && out[start]=='-') start++;
    if (start) { memmove(out,out+start,n-start); n-=start; }
    out[n]=0;
    if (!n) strcpy(out,"tinaboard");
    if (n>63) out[63]=0;
}

/* DNS 名字编码：a.b.local -> [3]a[1]b[5]local[0] */
static size_t encode_name(const char *name, unsigned char *out, size_t cap) {
    size_t o=0;
    char tmp[256]; strncpy(tmp,name,sizeof(tmp)-1); tmp[sizeof(tmp)-1]=0;
    char *p=tmp;
    while (*p && o+1<cap) {
        char *dot=strchr(p,'.');
        size_t len=dot?(size_t)(dot-p):strlen(p);
        if (len>63) len=63;
        out[o++]=(unsigned char)len;
        if (o+len>=cap) len=cap-o-1;
        memcpy(out+o,p,len); o+=len;
        if (!dot) break;
        p=dot+1;
    }
    if (o<cap) out[o++]=0;
    return o;
}

/* 解析查询段，返回是否需要应答。支持压缩指针 */
static int should_answer(const unsigned char *pkt, int len, const char *host_local, const char *svc_inst) {
    if (len<12) return 0;
    if (pkt[2]&0x80) return 0;                /* QR=1 响应，忽略 */
    int qd=get16(pkt+4);
    if (!qd) return 0;
    int off=12;
    for (int i=0;i<qd;i++) {
        /* readName：展开压缩指针，得到点分小写名；next 指向本条 query 的 qtype */
        char name[256]; int n=0;
        int cur=off, guard=0, jumped=0, next=off;
        while (cur<len && guard++<128) {
            int l=pkt[cur];
            if (l==0) { cur++; if(!jumped)next=cur; break; }
            if ((l&0xC0)==0xC0) {
                if (cur+1>=len) return 0;
                int ptr=get16(pkt+cur)&0x3FFF;
                if (!jumped) next=cur+2;
                jumped=1; cur=ptr; continue;
            }
            cur++;
            if (cur+l>len) return 0;
            if (n+l>=(int)sizeof(name)-1) return 0;
            for (int k=0;k<l;k++) {
                unsigned char c=pkt[cur+k];
                name[n++]=(c>='A'&&c<='Z')?c+32:c;
            }
            name[n++]='.';
            cur+=l;
        }
        if (n>0 && name[n-1]=='.') name[--n]=0;
        name[n]=0;
        off=next;
        if (off+4>len) return 0;
        int qtype=get16(pkt+off);
        off+=4;
        if (!strcmp(name,host_local) && (qtype==T_A||qtype==T_ANY)) return 1;
        if (!strcmp(name,"_http._tcp.local")||!strcmp(name,svc_inst)||
            !strcmp(name,"_services._dns-sd._udp.local")) return 1;
    }
    return 0;
}

/* 构造应答并发多播 */
static void send_response(void) {
    if (g_sock<0) return;
    unsigned char ans[1024]; size_t n=0;
    char host_local[128], svc_inst[160];
    snprintf(host_local,sizeof(host_local),"%s.local",g_host);
    snprintf(svc_inst,sizeof(svc_inst),"%s._http._tcp.local",g_host);
    unsigned char nb[128]; size_t m;

    /* A: host.local -> IP（cache-flush 位 0x8001） */
    m=encode_name(host_local,nb,sizeof(nb)); memcpy(ans+n,nb,m); n+=m;
    ans[n++]=0; ans[n++]=T_A; ans[n++]=0x80; ans[n++]=CLASS_IN;
    put32(ans+n,TTL_HOST); n+=4;
    ans[n++]=0; ans[n++]=4; memcpy(ans+n,g_ip,4); n+=4;

    /* PTR: _http._tcp.local -> 实例 */
    m=encode_name("_http._tcp.local",nb,sizeof(nb)); memcpy(ans+n,nb,m); n+=m;
    ans[n++]=0; ans[n++]=T_PTR; ans[n++]=0; ans[n++]=CLASS_IN;
    put32(ans+n,TTL_SVC); n+=4;
    m=encode_name(svc_inst,nb,sizeof(nb));
    ans[n++]=(m>>8)&0xff; ans[n++]=m&0xff; memcpy(ans+n,nb,m); n+=m;

    /* SRV: 实例 -> host.local:port */
    m=encode_name(svc_inst,nb,sizeof(nb)); memcpy(ans+n,nb,m); n+=m;
    ans[n++]=0; ans[n++]=T_SRV; ans[n++]=0x80; ans[n++]=CLASS_IN;
    put32(ans+n,TTL_HOST); n+=4;
    size_t target_len=encode_name(host_local,nb,sizeof(nb));
    size_t srv_len=6+target_len;
    ans[n++]=(srv_len>>8)&0xff; ans[n++]=srv_len&0xff;
    ans[n++]=0; ans[n++]=0;   /* priority */
    ans[n++]=0; ans[n++]=0;   /* weight */
    ans[n++]=(g_port>>8)&0xff; ans[n++]=g_port&0xff;
    memcpy(ans+n,nb,target_len); n+=target_len;

    /* TXT: path=/ + 一个短字段 */
    m=encode_name(svc_inst,nb,sizeof(nb)); memcpy(ans+n,nb,m); n+=m;
    ans[n++]=0; ans[n++]=T_TXT; ans[n++]=0x80; ans[n++]=CLASS_IN;
    put32(ans+n,TTL_HOST); n+=4;
    unsigned char txt[]={0x09,'p','a','t','h','=','/',0x01,'v'};
    ans[n++]=(sizeof(txt)>>8)&0xff; ans[n++]=sizeof(txt)&0xff;
    memcpy(ans+n,txt,sizeof(txt)); n+=sizeof(txt);

    unsigned char pkt[12+sizeof(ans)];
    memset(pkt,0,12);
    pkt[2]=0x84; pkt[3]=0x00;         /* QR=1, AA=1 */
    put16(pkt+6,4);                    /* ANCOUNT=4 */
    memcpy(pkt+12,ans,n);
    struct sockaddr_in dst; memset(&dst,0,sizeof(dst));
    dst.sin_family=AF_INET; dst.sin_port=htons(MDNS_PORT);
    dst.sin_addr=g_mcast;
    sendto(g_sock,pkt,12+n,0,(struct sockaddr*)&dst,sizeof(dst));
}

/* 初始化：返回 fd 供 poll，失败 -1 */
int mdns_init(const char *host, int port) {
    if (g_sock>=0) return g_sock;
    if (pick_primary_ip(g_ip)) {
        fprintf(stderr,"mdns: no IPv4 address yet (will retry)\n");
        return -1;
    }
    sanitize_host(host?host:"linuxhost",g_host,sizeof(g_host));
    g_port=port;
    g_mcast.s_addr=inet_addr(MDNS_MCAST);

    int fd=socket(AF_INET,SOCK_DGRAM,0);
    if (fd<0) return -1;
    int one=1;
    setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    struct sockaddr_in addr; memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET; addr.sin_port=htons(MDNS_PORT);
    addr.sin_addr.s_addr=htonl(INADDR_ANY);
    if (bind(fd,(struct sockaddr*)&addr,sizeof(addr))) {
        fprintf(stderr,"mdns: bind 5353 failed: %s\n",strerror(errno));
        close(fd); return -1;
    }
    /* 加入多播组，绑定持有主 IP 的接口 */
    struct ip_mreq mreq;
    mreq.imr_multiaddr=g_mcast;
    memcpy(&mreq.imr_interface,g_ip,4);
    if (setsockopt(fd,IPPROTO_IP,IP_ADD_MEMBERSHIP,&mreq,sizeof(mreq))) {
        fprintf(stderr,"mdns: IP_ADD_MEMBERSHIP failed: %s\n",strerror(errno));
        close(fd); return -1;
    }
    /* 指定多播出口接口，否则可能从默认路由接口（非 wlan0）发出 */
    struct in_addr iface; memcpy(&iface,g_ip,4);
    setsockopt(fd,IPPROTO_IP,IP_MULTICAST_IF,&iface,sizeof(iface));
    /* 保留多播环回（默认开），让同机客户端/测试工具能收到应答。
     * 自发的宣告包通过「QR=1 是响应」在 should_answer 里过滤，不会自应答循环。 */
    unsigned char loop=1;
    setsockopt(fd,IPPROTO_IP,IP_MULTICAST_LOOP,&loop,sizeof(loop));
    int rcvbuf=4096;
    setsockopt(fd,SOL_SOCKET,SO_RCVBUF,&rcvbuf,sizeof(rcvbuf));

    g_sock=fd;
    char ips[32];
    inet_ntop(AF_INET,&iface,ips,sizeof(ips));
    printf("mDNS: http://%s.local:%d (%s)\n",g_host,g_port,ips);
    fflush(stdout);
    send_response();                       /* 上线立即宣告 */
    g_next_announce=time(NULL)+120;
    return fd;
}

/* poll 循环里调用：fd 有数据则解析，返回 1 表示需要延迟应答 */
int mdns_on_readable(void) {
    unsigned char buf[4096];
    struct sockaddr_in src; socklen_t sl=sizeof(src);
    ssize_t n=recvfrom(g_sock,buf,sizeof(buf),0,(struct sockaddr*)&src,&sl);
    if (n<12) return 0;
    /* IP_MULTICAST_LOOP 已关闭，内核不会把自己发的包环回来，无需按源 IP 过滤。
     * 注意：不能过滤源 IP == g_ip —— 本机测试客户端（同 IP）发的查询也会被误杀。 */
    char host_local[128],svc_inst[160];
    snprintf(host_local,sizeof(host_local),"%s.local",g_host);
    snprintf(svc_inst,sizeof(svc_inst),"%s._http._tcp.local",g_host);
    if (!should_answer(buf,(int)n,host_local,svc_inst)) return 0;
    return 1;                              /* 由调用方延迟 40ms 后应答 */
}
void mdns_reply(void) { send_response(); }

/* 返回距离下次宣告的毫秒数；到期则宣告并重置 */
int mdns_tick(void) {
    if (g_sock<0) return -1;
    time_t now=time(NULL);
    if (now>=g_next_announce) {
        send_response();
        g_next_announce=now+120;
    }
    long ms=(g_next_announce-now)*1000;
    if (ms<100) ms=100;
    if (ms>120000) ms=120000;
    return (int)ms;
}

int mdns_fd(void) { return g_sock; }
