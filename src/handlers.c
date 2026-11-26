#include "cpanel.h"
#include <string.h>
#include <sys/statfs.h>
#include <sys/times.h>

/* ======================= 登录 / 登出 ======================= */
void h_login(Req *q, Resp *r) {
    if (strcmp(q->method, "POST")) { resp_error(r, 405, "需要 POST"); return; }
    if (auth_rate_limited(q->ip)) { resp_error(r, 429, "尝试次数过多，请 15 分钟后再试"); return; }
    char user[128], pass[256];
    json_getstr(q->body, "user", user, sizeof(user));
    json_getstr(q->body, "pass", pass, sizeof(pass));
    if (!auth_check(user, pass)) {
        auth_record_fail(q->ip);
        char m[256]; snprintf(m, sizeof(m), "login failed from %s user=%s", q->ip, user);
        auth_log(m);
        resp_error(r, 401, "用户名或密码错误");
        return;
    }
    auth_clear_fail(q->ip);
    auth_new_cookie(r->set_cookie, sizeof(r->set_cookie));
    char m[256]; snprintf(m, sizeof(m), "login ok from %s", q->ip); auth_log(m);
    resp_ok(r);
}
void h_logout(Req *q, Resp *r) {
    if (strcmp(q->method, "POST")) { resp_error(r, 405, "需要 POST"); return; }
    auth_clear_cookie(r->set_cookie, sizeof(r->set_cookie));
    resp_ok(r);
}

/* ======================= /api/system ======================= */
void h_system(Req *q, Resp *r) {
    (void)q;
    char hostname[128]={0}, kernel[512]={0}, model[256]={0}, compat[256]={0}, cpuinfo[8192]={0};
    read_file_into("/proc/sys/kernel/hostname", hostname, sizeof(hostname));
    trim(hostname);
    char ver[1024];
    if (read_file_into("/proc/version", ver, sizeof(ver)) > 0) {
        char *p = strstr(ver, " (root@");
        if (p) *p = 0;
        snprintf(kernel, sizeof(kernel), "%s", trim(ver));
    }
    read_file_into("/proc/device-tree/model", model, sizeof(model));
    read_file_into("/proc/device-tree/compatible", compat, sizeof(compat));
    for (char *p=compat; *p; p++) if (*p==0 || *p=='\n') *p=' ';
    compat[sizeof(compat)-1]=0;
    int cores=0;
    if (read_file_into("/proc/cpuinfo", cpuinfo, sizeof(cpuinfo)) > 0) {
        char *p = cpuinfo;
        while ((p = strstr(p, "processor"))) { cores++; p += 9; }
    }
    Buf b; buf_init(&b, 512);
    buf_add(&b, "{\"ok\":true,\"info\":{");
    buf_add(&b, "\"hostname\":"); buf_jsonstr(&b, hostname);
    buf_add(&b, ",\"kernel\":"); buf_jsonstr(&b, kernel);
    buf_add(&b, ",\"model\":"); buf_jsonstr(&b, model);
    buf_add(&b, ",\"compat\":"); buf_jsonstr(&b, compat);
    buf_addf(&b, ",\"cores\":%d,\"arch\":\"arm\"}}", cores);
    resp_json(r, 200, b.p); buf_free(&b);
}

/* ======================= /api/metrics ======================= */
typedef struct { long total, busy; } CpuSample;
static CpuSample g_cpu_prev[8];
static int g_cpu_inited = 0;

static void sample_cpu(long *total, long *busy, double *percore, int maxcores) {
    char s[16384];
    if (read_file_into("/proc/stat", s, sizeof(s)) <= 0) { *total=*busy=0; return; }
    char *p = s;
    int idx = -1;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        if (startswith(p, "cpu")) {
            char name[16]; int n=0;
            while (p[n] && p[n]!=' ' && n<15) { name[n]=p[n]; n++; }
            name[n]=0;
            if (strcmp(name, "cpu")==0) idx=-2;
            else if (name[3]>='0' && name[3]<='9') idx = name[3]-'0';
            else idx=-1;
            if (idx >= -2 && idx < maxcores) {
                long v[8]={0}; int k=0;
                char *tok = p + n;
                while (*tok && k<8) { while (*tok==' ') tok++; char *e=strchr(tok,' '); if(!e)e=tok+strlen(tok); v[k++]=parse_long(tok,0); if(!*e)break; tok=e; }
                long t = v[0]+v[1]+v[2]+v[3]+v[4]+v[5]+v[6]+v[7];
                long b = t - v[3] - v[4];  /* idle + iowait */
                int slot = (idx==-2)? 0 : idx+1;
                if (slot < maxcores) {
                    if (g_cpu_inited && g_cpu_prev[slot].total != t) {
                        long dt = t - g_cpu_prev[slot].total, db = b - g_cpu_prev[slot].busy;
                        double pct = dt>0 ? (double)db*100.0/dt : 0;
                        if (pct<0) pct=0;
                        if (pct>100) pct=100;
                        if (slot==0) *busy = (long)(pct*100); else percore[slot-1]=pct;
                    }
                    g_cpu_prev[slot].total = t; g_cpu_prev[slot].busy = b;
                }
            }
        }
        p = nl ? nl+1 : NULL;
    }
    *total = g_cpu_prev[0].total;
    g_cpu_inited = 1;
}

/* 预热采样器：前端第一次请求就能拿到非零值 */
void metrics_warmup(void) {
    long t,b; double pc[8]={0};
    sample_cpu(&t,&b,pc,8);
    usleep(150000);
    sample_cpu(&t,&b,pc,8);
}

static void read_mem(Buf *b) {
    char s[8192];
    long long total=0,free=0,avail=0,bufs=0,cached=0;
    if (read_file_into("/proc/meminfo", s, sizeof(s)) > 0) {
        char *p = s;
        while (p && *p) {
            char *nl = strchr(p,'\n'); if (nl) *nl=0;
            char *colon = strchr(p, ':');
            if (colon) {
                *colon=0;
                long long v = parse_long(trim(colon+1), 0) * 1024;
                if (!strcmp(p,"MemTotal")) total=v;
                else if (!strcmp(p,"MemFree")) free=v;
                else if (!strcmp(p,"MemAvailable")) avail=v;
                else if (!strcmp(p,"Buffers")) bufs=v;
                else if (!strcmp(p,"Cached")) cached=v;
            }
            p = nl?nl+1:NULL;
        }
    }
    if (!avail) avail = free + bufs + cached;
    long long used = total>avail? total-avail : 0;
    double pct = total>0 ? (double)used*100.0/total : 0;
    buf_addf(b, "\"mem\":{\"total\":%lld,\"free\":%lld,\"available\":%lld,"
               "\"buffers\":%lld,\"cached\":%lld,\"used\":%lld,\"used_pct\":%.2f},",
             total,free,avail,bufs,cached,used,pct);
}
static void read_loadavg(Buf *b) {
    char s[512];
    read_file_into("/proc/loadavg", s, sizeof(s));
    double l1=0,l5=0,l15=0; long run=0,tot=0;
    if (sscanf(s, "%lf %lf %lf %ld/%ld", &l1,&l5,&l15,&run,&tot) < 3) {}
    /* 注意：Go 版 LoadAvg 无 json tag，字段是大写 L1/L5/L15/Running/Total */
    buf_addf(b, "\"load\":{\"L1\":%.2f,\"L5\":%.2f,\"L15\":%.2f,\"Running\":%ld,\"Total\":%ld},",
             l1,l5,l15,run,tot);
}
static void read_uptime(Buf *b) {
    char s[256]; read_file_into("/proc/uptime", s, sizeof(s));
    buf_addf(b, "\"uptime\":%.2f,", parse_double(s,0));
}

/* 网络速率：静态缓存上一次的 rx/tx 与时间 */
typedef struct { char name[32]; unsigned long long rx, tx; struct timespec at; } NetPrev;
static NetPrev g_net_prev[16];
static int g_net_n=0;
static void read_net(Buf *b) {
    char s[32768];
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    buf_add(b, "\"net\":[");
    if (read_file_into("/proc/net/dev", s, sizeof(s)) > 0) {
        char *p = strstr(s, "\n");
        if (p) p++;
        int n=0;
        while (p && *p && n<16) {
            char *nl=strchr(p,'\n'); if(nl)*nl=0;
            char *colon=strchr(p,':');
            if (colon) {
                *colon=0;
                char *name=trim(p);
                if (strcmp(name,"lo")) {
                    unsigned long long rx=0,tx=0;
                    unsigned long rxraw=0,txraw=0;
                    char *v=colon+1;
                    unsigned long f[16]={0}; int k=0;
                    while (*v && k<16) { while(*v==' ')v++; char *e=strchr(v,' '); if(!e)e=v+strlen(v); f[k++]=strtoul(v,NULL,10); if(!*e)break; v=e; }
                    rxraw=f[0]; txraw=f[8];
                    rx=(unsigned long long)rxraw; tx=(unsigned long long)txraw;
                    double rate_rx=0, rate_tx=0;
                    int si=-1;
                    for (int i=0;i<g_net_n;i++) if(!strcmp(g_net_prev[i].name,name)) si=i;
                    if (si>=0) {
                        double dt = (now.tv_sec-g_net_prev[si].at.tv_sec)+(now.tv_nsec-g_net_prev[si].at.tv_nsec)/1e9;
                        if (dt>0) { rate_rx=(double)(rx-g_net_prev[si].rx)/dt; rate_tx=(double)(tx-g_net_prev[si].tx)/dt; }
                    }
                    if (si<0 && g_net_n<16) { si=g_net_n++; strncpy(g_net_prev[si].name,name,31); }
                    if (si>=0) { g_net_prev[si].rx=rx; g_net_prev[si].tx=tx; g_net_prev[si].at=now; }
                    if (n++) buf_add(b,",");
                    buf_addf(b, "{\"name\":"); buf_jsonstr(b, name);
                    buf_addf(b, ",\"rx_bytes\":%llu,\"tx_bytes\":%llu,\"rx_rate\":%.2f,\"tx_rate\":%.2f}",
                             rx,tx,rate_rx,rate_tx);
                }
            }
            p = nl?nl+1:NULL;
        }
    }
    buf_add(b, "],");
}

/* 磁盘：读 /proc/mounts + statfs，过滤伪文件系统，按 (total,used) 去重 */
static void read_disks(Buf *b) {
    char s[32768];
    static const char *skip[] = {"proc","sysfs","devtmpfs","devpts","tmpfs","cgroup","cgroup2","mqueue","debugfs","securityfs","pstore","bpf","tracefs","overlayfs","fusectl","none",NULL};
    buf_add(b, "\"disks\":[");
    if (read_file_into("/proc/mounts", s, sizeof(s)) > 0) {
        char *p=s; int n=0;
        unsigned long long seen_t[16], seen_u[16]; int nseen=0;
        while (p && *p) {
            char *nl=strchr(p,'\n'); if(nl)*nl=0;
            char *sp1=strchr(p,' '); if(!sp1){p=nl?nl+1:NULL;continue;}
            char *sp2=strchr(sp1+1,' '); if(!sp2){p=nl?nl+1:NULL;continue;}
            *sp1=0; *sp2=0;
            char *dev=p, *mnt=sp1+1;
            char *sp3=strchr(sp2+1,' ');
            char fstype[32]="";
            if (sp3) { *sp3=0; snprintf(fstype,sizeof(fstype),"%s",sp2+1); }
            int skipit=0;
            for (int i=0;skip[i];i++) if(!strcmp(dev,skip[i])) {skipit=1;break;}
            if (!skipit && startswith(dev,"/dev/")==0 && strcmp(dev,"rootfs") && strcmp(dev,"ubi0:rootfs")==0) skipit=0;
            if (!skipit && mnt[0]=='/') {
                struct statfs st;
                if (statfs(mnt,&st)==0 && st.f_blocks>0) {
                    unsigned long long total=(unsigned long long)st.f_blocks*st.f_bsize;
                    unsigned long long free=(unsigned long long)st.f_bavail*st.f_bsize;
                    unsigned long long used=total>free?total-free:0;
                    int dup=0;
                    for(int i=0;i<nseen;i++) if(seen_t[i]==total&&seen_u[i]==used){dup=1;break;}
                    if(!dup && nseen<16) {
                        seen_t[nseen]=total; seen_u[nseen]=used; nseen++;
                        if (n++) buf_add(b,",");
                        buf_addf(b,"{\"mount\":"); buf_jsonstr(b,mnt);
                        buf_addf(b,",\"fs\":"); buf_jsonstr(b,fstype);
                        buf_addf(b,",\"total\":%llu,\"used\":%llu,\"free\":%llu,\"used_pct\":%.2f}",
                                 total,used,free,total>0?(double)used*100.0/total:0);
                    }
                }
            }
            p=nl?nl+1:NULL;
        }
    }
    buf_add(b, "],");
}

typedef struct { int pid; unsigned long jiffies; struct timespec at; } ProcPrev;
#define MAXP 128
static ProcPrev g_proc_prev[MAXP];
static int g_proc_n=0;

static void read_procs(Buf *b, int limit) {
    DIR *d = opendir("/proc");
    struct timespec now; clock_gettime(CLOCK_MONOTONIC,&now);
    typedef struct { int pid; unsigned long rss; int threads; double cpu; char state; char name[64]; int ppid; } P;
    P arr[MAXP]; int n=0;
    if (d) {
        struct dirent *de;
        while ((de=readdir(d)) && n<MAXP) {
            if (!isdigit((unsigned char)de->d_name[0])) continue;
            int pid=atoi(de->d_name);
            char path[64], stat[4096];
            snprintf(path,sizeof(path),"/proc/%d/stat",pid);
            if (read_file_into(path,stat,sizeof(stat))<=0) continue;
            char *rp=strrchr(stat,')');
            if (!rp) continue;
            char *rest=rp+2;
            while (*rest==' ') rest++;
            char state='?'; int ppid=0; unsigned long utime=0,stime=0; long rss_pages=0; int threads=0;
            /* rest 以 state 字母开头，后面才是数字字段 */
            state = *rest ? *rest : '?';
            char *tok=rest; int idx=0; unsigned long f[64]={0};
            /* 跳过 state 字段，从 ppid 开始 */
            while (*tok && !isspace((unsigned char)*tok)) tok++;
            while (*tok && idx<40) { while(*tok==' ')tok++; char *e=strchr(tok,' '); if(!e)e=tok+strlen(tok); f[idx++]=strtoul(tok,NULL,10); if(!*e)break; tok=e; }
            if (idx>0) ppid=(int)f[0];
            /* 跳过 state 后：ppid=0, ..., utime=10, stime=11, threads=16, rss=20 */
            if (idx>11) { utime=f[10]; stime=f[11]; }
            if (idx>16) threads=(int)f[16];
            if (idx>20) rss_pages=(long)f[20];
            unsigned long jiff=utime+stime;
            int si=-1;
            for(int i=0;i<g_proc_n;i++) if(g_proc_prev[i].pid==pid){si=i;break;}
            if (si<0 && g_proc_n<MAXP) { si=g_proc_n++; g_proc_prev[si].pid=pid; g_proc_prev[si].jiffies=jiff; g_proc_prev[si].at=now; }
            double cpu=0;
            if (si>=0) {
                double dt=(now.tv_sec-g_proc_prev[si].at.tv_sec)+(now.tv_nsec-g_proc_prev[si].at.tv_nsec)/1e9;
                if (dt>0 && jiff>=g_proc_prev[si].jiffies) cpu=(double)(jiff-g_proc_prev[si].jiffies)/100.0/dt*100.0;
                g_proc_prev[si].jiffies=jiff; g_proc_prev[si].at=now;
            }
            /* comm：第一个 '(' 到最后一个 ')' 之间 */
            char *lb=strchr(stat,'(');
            int namelen=0;
            if (lb && rp>lb) { namelen=(int)(rp-lb-1); if(namelen>63)namelen=63; memcpy(arr[n].name,lb+1,namelen); }
            arr[n].name[namelen]=0;
            arr[n].pid=pid; arr[n].ppid=ppid; arr[n].state=state;
            arr[n].rss=(unsigned long)rss_pages*getpagesize();
            arr[n].threads=threads; arr[n].cpu=cpu;
            n++;
        }
        closedir(d);
    }
    /* 按 CPU 降序，RSS 次降序（简单冒泡，n<=128） */
    for (int i=0;i<n;i++) for (int j=i+1;j<n;j++) {
        if (arr[j].cpu>arr[i].cpu || (arr[j].cpu==arr[i].cpu && arr[j].rss>arr[i].rss)) {
            P t=arr[i]; arr[i]=arr[j]; arr[j]=t;
        }
    }
    if (limit>n) limit=n;
    buf_add(b,"\"procs\":[");
    for (int i=0;i<limit;i++) {
        if (i) buf_add(b,",");
        buf_addf(b,"{\"pid\":%d,\"ppid\":%d,\"name\":",arr[i].pid,arr[i].ppid);
        buf_jsonstr(b,arr[i].name);
        char st[2]={arr[i].state,0};
        buf_addf(b,",\"state\":"); buf_jsonstr(b,st);
        buf_addf(b,",\"rss\":%lu,\"threads\":%d,\"cpu_pct\":%.2f}",arr[i].rss,arr[i].threads,arr[i].cpu);
    }
    buf_add(b,"],");
}

void h_metrics(Req *q, Resp *r) {
    char s[64];
    int limit=60;
    char *pv = strstr(q->query, "procs=");
    if (pv) { int v=atoi(pv+6); if (v>0&&v<=500) limit=v; }
    long total=0,busy=0; double pc[8]={0};
    sample_cpu(&total,&busy,pc,8);
    double cpu_pct = g_cpu_prev[0].total>0 ? (double)busy/100.0 : 0;
    /* 实际核数：/proc/cpuinfo 里 processor 行数 */
    int ncore=1; char ci[4096];
    if (read_file_into("/proc/cpuinfo",ci,sizeof(ci))>0) {
        ncore=0; char *p=ci;
        while ((p=strstr(p,"processor"))) { ncore++; p+=9; }
        if (ncore<1) ncore=1;
        if (ncore>8) ncore=8;
    }

    Buf b; buf_init(&b, 8192);
    buf_add(&b,"{\"ok\":true,");
    buf_addf(&b,"\"cpu_pct\":%.2f,\"cores\":[", cpu_pct);
    for (int i=0;i<ncore;i++) { if(i)buf_add(&b,","); buf_addf(&b,"%.2f",pc[i]); }
    buf_add(&b,"],");
    read_mem(&b);
    read_loadavg(&b);
    read_net(&b);
    read_disks(&b);
    read_procs(&b, limit);
    read_uptime(&b);
    time_t t=time(NULL); struct tm tm; localtime_r(&t,&tm);
    strftime(s,sizeof(s),"%Y-%m-%d %H:%M:%S",&tm);
    buf_add(&b,"\"time\":"); buf_jsonstr(&b,s);
    buf_addf(&b,",\"unixtime\":%ld}", (long)t);
    resp_json(r,200,b.p);
    buf_free(&b);
}
