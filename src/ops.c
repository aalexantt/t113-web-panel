#include "cpanel.h"
#include <string.h>
#include <unistd.h>

/* =================== 服务管理 =================== */
static const char *hidden_scripts[] = {"rcS","rc.final","rc.modules","rc.preboot","load_script.conf","rc.common",NULL};
static int is_hidden(const char *n) {
    for (int i=0;hidden_scripts[i];i++) if(!strcmp(n,hidden_scripts[i])) return 1;
    return 0;
}
static int is_oneshot(const char *n) {
    return !strcmp(n,"wifi-auto")||!strcmp(n,"swupdate_autorun")||!strcmp(n,"swupdate-progress");
}
/* running: scan /proc comm fields and cmdline for /etc/init.d/<name> */
static int svc_running(const char *name) {
    DIR *d=opendir("/proc"); if(!d)return 0;
    struct dirent *de;
    char pat[128]; snprintf(pat,sizeof(pat),"/etc/init.d/%s",name);
    int found=0;
    while ((de=readdir(d))) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char p[64],cmd[1024];
        snprintf(p,sizeof(p),"/proc/%s/comm",de->d_name);
        if (read_file_into(p,cmd,sizeof(cmd))>0) { cmd[strcspn(cmd,"\n")]=0; if(!strcmp(cmd,name)){found=1;break;} }
        snprintf(p,sizeof(p),"/proc/%s/cmdline",de->d_name);
        if (read_file_into(p,cmd,sizeof(cmd))>0 && strstr(cmd,pat)) {found=1;break;}
    }
    closedir(d); return found;
}
static int svc_enabled(const char *name) {
    char path[256];
    snprintf(path,sizeof(path),"/etc/init.d/S95%s",name); if(access(path,F_OK)==0)return 1;
    snprintf(path,sizeof(path),"/etc/init.d/S96%s",name); if(access(path,F_OK)==0)return 1;
    snprintf(path,sizeof(path),"/etc/init.d/S97%s",name); if(access(path,F_OK)==0)return 1;
    DIR *d=opendir("/etc/init.d");
    if (!d) return 0;
    struct dirent *de; int found=0;
    while ((de=readdir(d))) {
        if (strlen(de->d_name)>5 && de->d_name[0]=='S' && isdigit((unsigned char)de->d_name[1]) && isdigit((unsigned char)de->d_name[2])) {
            if (!strcmp(de->d_name+3,name)) {found=1;break;}
        }
    }
    closedir(d); return found;
}
void h_services(Req *q, Resp *r) {
    (void)q;
    DIR *d=opendir("/etc/init.d");
    typedef struct { char name[64]; int enabled,running,managed; char note[80]; } S;
    S arr[128]; int n=0;
    if (d) {
        struct dirent *de;
        while ((de=readdir(d)) && n<128) {
            const char *nm=de->d_name;
            if (!strcmp(nm,".")||!strcmp(nm,"..")) continue;
            if (is_hidden(nm)) continue;
            /* 只收可执行文件 */
            char full[256]; snprintf(full,sizeof(full),"/etc/init.d/%s",nm);
            struct stat st; if(stat(full,&st)||!(st.st_mode&0111)) continue;
            char disp[64];
            if (strlen(nm)>3 && nm[0]=='S' && isdigit((unsigned char)nm[1]) && isdigit((unsigned char)nm[2])) snprintf(disp,sizeof(disp),"%s",nm+3);
            else snprintf(disp,sizeof(disp),"%s",nm);
            strncpy(arr[n].name,disp,63); arr[n].name[63]=0;
            arr[n].enabled=svc_enabled(disp);
            arr[n].running=svc_running(disp);
            arr[n].managed=1;
            arr[n].note[0]=0;
            if (is_oneshot(disp)) snprintf(arr[n].note,sizeof(arr[n].note),"一次性脚本，无常驻进程");
            n++;
        }
        closedir(d);
    }
    /* 按 name 排序 */
    for(int i=0;i<n;i++)for(int j=i+1;j<n;j++) if(strcmp(arr[j].name,arr[i].name)<0){S t=arr[i];arr[i]=arr[j];arr[j]=t;}
    /* 去重（S96 链接和原脚本可能同名） */
    Buf b; buf_init(&b,4096);
    buf_add(&b,"{\"ok\":true,\"list\":[");
    int printed=0;
    for (int i=0;i<n;i++) {
        if (i>0 && !strcmp(arr[i].name,arr[i-1].name)) continue;
        if (printed++) buf_add(&b,",");
        buf_addf(&b,"{\"name\":"); buf_jsonstr(&b,arr[i].name);
        buf_addf(&b,",\"enabled\":%d,\"running\":%d,\"managed\":%d",
                 arr[i].enabled,arr[i].running,arr[i].managed);
        if (arr[i].note[0]) { buf_add(&b,",\"note\":"); buf_jsonstr(&b,arr[i].note); }
        buf_add(&b,"}");
    }
    buf_add(&b,"]}");
    resp_json(r,200,b.p); buf_free(&b);
}

void h_service_action(Req *q, Resp *r) {
    if (strcmp(q->method,"POST")) {resp_error(r,405,"需要 POST");return;}
    char name[128]={0},action[32]={0};
    json_getstr(q->body,"name",name,sizeof(name));
    json_getstr(q->body,"action",action,sizeof(action));
    if (!name[0] || strpbrk(name,"/\\.")) {resp_error(r,400,"非法服务名");return;}
    char script[256]={0};
    /* 找 S??name 或 name */
    DIR *d=opendir("/etc/init.d");
    if (d) {
        struct dirent *de;
        while ((de=readdir(d))) {
            if (!strcmp(de->d_name,name)) {snprintf(script,sizeof(script),"/etc/init.d/%s",name);break;}
            if (strlen(de->d_name)>3 && de->d_name[0]=='S' && !strcmp(de->d_name+3,name)) {snprintf(script,sizeof(script),"/etc/init.d/%s",de->d_name);break;}
        }
        closedir(d);
    }
    if (!script[0]) {resp_error(r,400,"服务不存在");return;}
    char msg[512]={0};
    if (!strcmp(action,"enable")||!strcmp(action,"disable")) {
        if (!strcmp(action,"enable")) {
            char lnk[256]; snprintf(lnk,sizeof(lnk),"/etc/init.d/S95%s",name);
            if (symlink(script,lnk)) {
                /* 硬链兜底 */
                if (link(script,lnk)) snprintf(msg,sizeof(msg),"创建自启失败: %s",strerror(errno));
                else snprintf(msg,sizeof(msg),"已启用自启");
            } else snprintf(msg,sizeof(msg),"已启用自启");
        } else {
            DIR *dd=opendir("/etc/init.d");
            if (dd) { struct dirent *de; char p[256];
                while((de=readdir(dd))) if(strlen(de->d_name)>3&&de->d_name[0]=='S'&&!strcmp(de->d_name+3,name)){snprintf(p,sizeof(p),"/etc/init.d/%s",de->d_name);unlink(p);}
                closedir(dd);
            }
            snprintf(msg,sizeof(msg),"已禁用自启");
        }
        Buf b; buf_init(&b,256);
        buf_addf(&b,"{\"ok\":true,\"message\":"); buf_jsonstr(&b,msg); buf_add(&b,"}");
        resp_json(r,200,b.p); buf_free(&b); return;
    }
    if (strcmp(action,"start")&&strcmp(action,"stop")&&strcmp(action,"restart")) {resp_error(r,400,"非法操作");return;}
    const char *av[]={script,action,NULL};
    char out[8192]; int rc=run_cmd(av,out,sizeof(out),30000);
    int ok = (rc==0 && !strstr(out,"Not defined"));
    if (!ok && !out[0]) snprintf(msg,sizeof(msg),"执行失败(rc=%d)",rc);
    else snprintf(msg,sizeof(msg),"%.480s",out);
    char lg[256]; snprintf(lg,sizeof(lg),"service %s %s -> %d",name,action,ok); auth_log(lg);
    Buf b; buf_init(&b,1024);
    buf_addf(&b,"{\"ok\":%d,\"message\":",ok); buf_jsonstr(&b,msg); buf_add(&b,"}");
    resp_json(r,ok?200:400,b.p); buf_free(&b);
}

/* =================== WiFi =================== */
static int wpacli(const char *args[], char *out, size_t cap) {
    const char *av[32];
    av[0]="wpa_cli"; av[1]="-p"; av[2]="/var/lock/wpa_supplicant"; av[3]="-i"; av[4]="wlan0";
    int n=5;
    for (int i=0;args[i]&&n<31;i++) av[n++]=args[i];
    av[n]=NULL;
    return run_cmd(av,out,cap,8000);
}
static char *field_after(const char *hay, const char *key, const char *endmark, char *out, size_t cap) {
    char *p = strstr(hay,key);
    out[0]=0;
    if (!p) return out;
    p += strlen(key);
    while (*p==' '||*p=='\t') p++;
    char *e = endmark ? strstr(p,endmark) : NULL;
    if (!e) e = strchr(p,'\n');
    size_t n = e ? (size_t)(e-p) : strlen(p);
    while (n && (p[n-1]=='\r'||p[n-1]==' '||p[n-1]=='\t')) n--;
    if (n>=cap) n=cap-1;
    memcpy(out,p,n); out[n]=0;
    return out;
}
void h_wifi_status(Req *q, Resp *r) {
    (void)q;
    int available = (access("/sys/class/net/wlan0",F_OK)==0);
    char st[16384]={0}, info[8192]={0};
    char ssid[256]={0},bssid[64]={0},state[64]={0},ip[64]={0},mac[64]={0},kmgmt[64]={0};
    char signal[64]={0},bitrate[64]={0},channel[64]={0};
    if (available) {
        const char *a[]={"status",NULL};
        wpacli(a,st,sizeof(st));
        /* 逐行解析 key=value */
        char *p=st;
        while (p && *p) {
            char *nl=strchr(p,'\n'); if(nl)*nl=0;
            char *eq=strchr(p,'=');
            if (eq) {
                *eq=0; char *v=trim(eq+1);
                if(!strcmp(p,"ssid"))snprintf(ssid,sizeof(ssid),"%s",v);
                else if(!strcmp(p,"bssid"))snprintf(bssid,sizeof(bssid),"%s",v);
                else if(!strcmp(p,"wpa_state"))snprintf(state,sizeof(state),"%s",v);
                else if(!strcmp(p,"ip_address"))snprintf(ip,sizeof(ip),"%s",v);
                else if(!strcmp(p,"address"))snprintf(mac,sizeof(mac),"%s",v);
                else if(!strcmp(p,"key_mgmt"))snprintf(kmgmt,sizeof(kmgmt),"%s",v);
            }
            p=nl?nl+1:NULL;
        }
        const char *a2[]={"iwinfo","wlan0","info",NULL};
        run_cmd(a2,info,sizeof(info),8000);
        field_after(info,"Signal:","Noise:",signal,sizeof(signal));
        field_after(info,"Bit Rate:","\n",bitrate,sizeof(bitrate));
        field_after(info,"Channel:","(",channel,sizeof(channel));
    }
    Buf b; buf_init(&b,512);
    buf_addf(&b,"{\"ok\":true,\"status\":{\"available\":%d,",available);
    buf_add(&b,"\"ssid\":");buf_jsonstr(&b,ssid);
    buf_add(&b,",\"bssid\":");buf_jsonstr(&b,bssid);
    buf_add(&b,",\"state\":");buf_jsonstr(&b,state);
    buf_add(&b,",\"ip\":");buf_jsonstr(&b,ip);
    buf_add(&b,",\"mac\":");buf_jsonstr(&b,mac);
    buf_add(&b,",\"key_mgmt\":");buf_jsonstr(&b,kmgmt);
    buf_add(&b,",\"signal\":");buf_jsonstr(&b,signal);
    buf_add(&b,",\"bitrate\":");buf_jsonstr(&b,bitrate);
    buf_add(&b,",\"channel\":");buf_jsonstr(&b,channel);
    buf_add(&b,"}}");
    resp_json(r,200,b.p); buf_free(&b);
}
void h_wifi_scan(Req *q, Resp *r) {
    (void)q;
    char out[32768]={0};
    const char *a[]={"scan",NULL};
    wpacli(a,out,sizeof(out));
    /* wext 异步：轮询直到条数>=3 或 12 次 */
    char results[32768]={0};
    for (int i=0;i<20;i++) {
        const char *a2[]={"scan_results",NULL};
        wpacli(a2,results,sizeof(results));
        int lines=0; char *p=results;
        while (p&&*p){if(*p=='\n')lines++;p++;}
        if (lines>=5 || (i>=12&&lines>=2)) break;
        usleep(700000);
    }
    /* 解析：bssid \t freq \t signal \t flags \t ssid */
    typedef struct { char bssid[32],freq[16],signal[16],flags[128],ssid[128],security[32]; } AP;
    AP aps[64]; int n=0;
    char *p=results;
    while (p&&*p&&n<64) {
        char *nl=strchr(p,'\n'); if(nl)*nl=0;
        if (strstr(p,"bssid / frequency")) {p=nl?nl+1:NULL;continue;}
        char *f[5]={0}; int k=0; char *tok=p;
        while (tok&&k<5) { f[k++]=tok; char *t=strchr(tok,'\t'); if(t){*t=0;tok=t+1;}else tok=NULL; }
        if (k>=5) {
            snprintf(aps[n].bssid,sizeof(aps[n].bssid),"%s",trim(f[0]));
            snprintf(aps[n].freq,sizeof(aps[n].freq),"%s",trim(f[1]));
            snprintf(aps[n].signal,sizeof(aps[n].signal),"%s",trim(f[2]));
            snprintf(aps[n].flags,sizeof(aps[n].flags),"%s",trim(f[3]));
            snprintf(aps[n].ssid,sizeof(aps[n].ssid),"%s",trim(f[4]));
            const char *fl=aps[n].flags;
            if (strstr(fl,"WPA3")) snprintf(aps[n].security,32,"WPA3");
            else if (strstr(fl,"WPA2")) snprintf(aps[n].security,32,"WPA2");
            else if (strstr(fl,"WPA")) snprintf(aps[n].security,32,"WPA");
            else if (strstr(fl,"WEP")) snprintf(aps[n].security,32,"WEP");
            else snprintf(aps[n].security,32,"开放");
            n++;
        }
        p=nl?nl+1:NULL;
    }
    Buf b; buf_init(&b,8192);
    buf_add(&b,"{\"ok\":true,\"list\":[");
    for (int i=0;i<n;i++) {
        if(i)buf_add(&b,",");
        buf_add(&b,"{\"bssid\":");buf_jsonstr(&b,aps[i].bssid);
        buf_add(&b,",\"freq\":");buf_jsonstr(&b,aps[i].freq);
        buf_add(&b,",\"signal\":");buf_jsonstr(&b,aps[i].signal);
        buf_add(&b,",\"flags\":");buf_jsonstr(&b,aps[i].flags);
        buf_add(&b,",\"ssid\":");buf_jsonstr(&b,aps[i].ssid);
        buf_add(&b,",\"security\":");buf_jsonstr(&b,aps[i].security);
        buf_add(&b,"}");
    }
    buf_add(&b,"]}");
    resp_json(r,200,b.p); buf_free(&b);
}
void h_wifi_connect(Req *q, Resp *r) {
    if (strcmp(q->method,"POST")){resp_error(r,405,"需要 POST");return;}
    char ssid[256]={0},psk[256]={0},action[32]={0};
    json_getstr(q->body,"ssid",ssid,sizeof(ssid));
    json_getstr(q->body,"psk",psk,sizeof(psk));
    json_getstr(q->body,"action",action,sizeof(action));
    char msg[512]={0};
    if (!strcmp(action,"forget")) {
        /* list_networks 找 ssid，remove_network */
        char nets[8192]={0}; const char *a[]={"list_networks",NULL}; wpacli(a,nets,sizeof(nets));
        char *p=strstr(nets,"\n"); int id=-1;
        while (p&&*p) { char *nl=strchr(p,'\n');if(nl)*nl=0;
            char *tab=strchr(p,'\t'); if(tab){*tab=0; char *t2=strchr(tab+1,'\t'); if(t2){*t2=0; if(!strcmp(trim(t2+1),ssid)){id=atoi(p);break;}}}
            p=nl?nl+1:NULL; }
        if (id>=0) {char ib[16];snprintf(ib,sizeof(ib),"%d",id);const char *rm[]={"remove_network",ib,NULL};wpacli(rm,msg,sizeof(msg));snprintf(msg,sizeof(msg),"已删除网络 %s",ssid);}
        else snprintf(msg,sizeof(msg),"未找到网络 %s",ssid);
        Buf b;buf_init(&b,256);buf_addf(&b,"{\"ok\":true,\"message\":");buf_jsonstr(&b,msg);buf_add(&b,"}");
        resp_json(r,200,b.p);buf_free(&b);return;
    }
    if (psk[0] && strlen(psk)<8) {resp_error(r,400,"密码至少 8 位");return;}
    char nets[8192]={0}; const char *la[]={"list_networks",NULL}; wpacli(la,nets,sizeof(nets));
    int id=-1; char *p=strstr(nets,"\n");
    while (p&&*p) {char *nl=strchr(p,'\n');if(nl)*nl=0;char *tab=strchr(p,'\t');if(tab){*tab=0;char*t2=strchr(tab+1,'\t');if(t2){*t2=0;if(!strcmp(trim(t2+1),ssid)){id=atoi(p);break;}}}p=nl?nl+1:NULL;}
    char ib[16];
    if (id<0) {wpacli((const char *[]){"add_network",NULL},ib,sizeof(ib)); id=atoi(ib);}
    snprintf(ib,sizeof(ib),"%d",id);
    char qs[512], qp[512];
    shell_quote(ssid,qs,sizeof(qs)); shell_quote(psk,qp,sizeof(qp));
    int ok=1;
    const char *s1[]={"set_network",ib,"ssid",qs,NULL};
    const char *s2[]={"set_network",ib,"psk",qp,NULL};
    const char *s3[]={"enable_network",ib,NULL};
    const char *s4[]={"select_network",ib,NULL};
    char tmp[1024];
    if (wpacli(s1,tmp,sizeof(tmp)) || startswith(tmp,"FAIL")) ok=0;
    if (ok && (wpacli(s2,tmp,sizeof(tmp)) || startswith(tmp,"FAIL"))) ok=0;
    if (ok && (wpacli(s3,tmp,sizeof(tmp)) || startswith(tmp,"FAIL"))) ok=0;
    if (ok && (wpacli(s4,tmp,sizeof(tmp)) || startswith(tmp,"FAIL"))) ok=0;
    if (ok) { /* 轮询 Completed 最多 20s */
        for(int i=0;i<20;i++){char cs[4096];const char *sa[]={"status",NULL};wpacli(sa,cs,sizeof(cs));if(strstr(cs,"wpa_state=COMPLETED"))break;sleep(1);}
        snprintf(msg,sizeof(msg),"已连接 %s",ssid);
    } else snprintf(msg,sizeof(msg),"连接失败: %.400s",tmp);
    /* 绝不记密码 */
    char lg[256];snprintf(lg,sizeof(lg),"wifi connect %s -> %d",ssid,ok);auth_log(lg);
    Buf b;buf_init(&b,512);buf_addf(&b,"{\"ok\":%d,\"message\":",ok);buf_jsonstr(&b,msg);buf_add(&b,"}");
    resp_json(r,ok?200:400,b.p);buf_free(&b);
}

/* =================== 日志 =================== */
static const char *level_of(const char *line) {
    char lower[512]; strncpy(lower,line,sizeof(lower)-1); lower[sizeof(lower)-1]=0;
    for(char*p=lower;*p;p++) *p=tolower((unsigned char)*p);
    if (strstr(lower,"error")||strstr(lower,"failed")||strstr(lower,"panic")||strstr(lower,"oops")||strstr(lower,"segfault")) return "err";
    if (strstr(lower,"warn")||strstr(lower,"deprecated")) return "warn";
    return "info";
}
void h_logs(Req *q, Resp *r) {
    char src[32]="kernel", ns[16]="300";
    char *ps=strstr(q->query,"src="); if(ps){ps+=4;char*e=strchr(ps,'&');size_t n=e?(size_t)(e-ps):strlen(ps);if(n<31){memcpy(src,ps,n);src[n]=0;}}
    char *pn=strstr(q->query,"n="); if(pn){pn+=2;char*e=strchr(pn,'&');size_t n=e?(size_t)(e-pn):strlen(pn);if(n<15){memcpy(ns,pn,n);ns[n]=0;}}
    int n=(int)parse_long(ns,200); if(n<=0||n>2000)n=200;
    char data[262144]={0};
    if (!strcmp(src,"event")) read_file_into(EVENT_LOG,data,sizeof(data));
    else {const char*av[]={"dmesg",NULL};run_cmd(av,data,sizeof(data),10000);}
    /* 取最后 n 行 */
    char *lines[2048]; int cnt=0; char *p=data;
    while (p&&*p&&cnt<2048) {char*nl=strchr(p,'\n');if(nl)*nl=0;lines[cnt++]=p;p=nl?nl+1:NULL;}
    int start=cnt>n?cnt-n:0;
    Buf b;buf_init(&b,4096);
    buf_addf(&b,"{\"ok\":true,\"src\":");buf_jsonstr(&b,src);buf_add(&b,",\"lines\":[");
    for(int i=start;i<cnt;i++){if(i>start)buf_add(&b,",");buf_add(&b,"{\"level\":");buf_jsonstr(&b,strcmp(src,"event")?"info":level_of(lines[i]));buf_add(&b,",\"text\":");buf_jsonstr(&b,lines[i]);buf_add(&b,"}");}
    buf_add(&b,"]}");
    resp_json(r,200,b.p);buf_free(&b);
}

/* =================== 文件浏览（只读） =================== */
static const char *allowed[]={"/etc","/mnt","/tmp","/overlay","/www",NULL};
static int path_allowed(const char *p) {
    for(int i=0;allowed[i];i++) if(!strcmp(p,allowed[i])||(!strncmp(p,allowed[i],strlen(allowed[i]))&&p[strlen(allowed[i])]=='/')) return 1;
    return 0;
}
static void clean_path(char *p) {
    /* 简化版 filepath.Clean：折叠 // 和 ..（仅处理本场景） */
    char out[MAX_QVAL]; int n=0;
    for (char *s=p;*s;s++) {
        if (*s=='/') { if(n&&out[n-1]=='/')continue; out[n++]='/'; }
        else out[n++]=*s;
    }
    out[n]=0;
    /* 处理 /xxx/../ */
    int changed=1;
    while(changed){changed=0;char *d=strstr(out,"/../");if(d){int pos=(int)(d-out);if(pos>0){char *b=out+pos-1;while(b>out&&*b!='/')b--;memmove(b,d+3,strlen(d+3)+1);changed=1;}}}
    if(n>1&&out[n-1]=='/')out[n-1]=0;
    strcpy(p,out);
}
void h_files(Req *q, Resp *r) {
    char raw[MAX_QVAL]="";
    char *ps=strstr(q->query,"path=");
    if(ps) {ps+=5;char*e=strchr(ps,'&');size_t n=e?(size_t)(e-ps):strlen(ps);if(n>=sizeof(raw))n=sizeof(raw)-1;memcpy(raw,ps,n);raw[n]=0;
        /* URL decode (%XX) */
        char dec[MAX_QVAL];int dn=0;
        for(char*p=raw;*p&&dn<(int)sizeof(dec)-1;p++){if(*p=='%'&&p[1]&&p[2]){unsigned int v;if(sscanf(p+1,"%2x",&v)==1){dec[dn++]=(char)v;p+=2;continue;}}dec[dn++]=*p;}
        dec[dn]=0;strcpy(raw,dec);
    }
    if (!raw[0]) strcpy(raw,"/");
    clean_path(raw);
    if (!path_allowed(raw)) {resp_error(r,403,"目录不在允许范围");return;}
    DIR *d=opendir(raw);
    if (!d) {resp_error(r,400,"无法打开目录");return;}
    Buf b;buf_init(&b,8192);
    buf_addf(&b,"{\"ok\":true,\"path\":");buf_jsonstr(&b,raw);buf_add(&b,",\"entries\":[");
    struct dirent *de;int n=0;
    while ((de=readdir(d))) {
        if(!strcmp(de->d_name,".")||!strcmp(de->d_name,".."))continue;
        char full[MAX_QVAL*2];snprintf(full,sizeof(full),"%s/%s",raw,de->d_name);
        struct stat st;if(stat(full,&st))continue;
        if(n++)buf_add(&b,",");
        buf_add(&b,"{\"name\":");buf_jsonstr(&b,de->d_name);
        buf_addf(&b,",\"is_dir\":%d,\"size\":%lld,\"mode\":",S_ISDIR(st.st_mode)?1:0,(long long)st.st_size);
        char mode[16]={0};snprintf(mode,sizeof(mode),"%o",st.st_mode&0777);
        buf_jsonstr(&b,mode);
        char mt[32];struct tm tm;localtime_r(&st.st_mtime,&tm);strftime(mt,sizeof(mt),"%Y-%m-%d %H:%M",&tm);
        buf_add(&b,",\"mtime\":");buf_jsonstr(&b,mt);buf_add(&b,"}");
    }
    closedir(d);
    buf_add(&b,"]}");
    resp_json(r,200,b.p);buf_free(&b);
}

/* =================== exec 白名单 =================== */
void h_exec(Req *q, Resp *r) {
    char key[64]="";
    char *pk=strstr(q->query,"cmd=");if(pk){pk+=4;char*e=strchr(pk,'&');size_t n=e?(size_t)(e-pk):strlen(pk);if(n<63){memcpy(key,pk,n);key[n]=0;}}
    const char *av[8]={NULL};
    if(!strcmp(key,"iwinfo")){av[0]="iwinfo";av[1]="wlan0";av[2]="info";}
    else if(!strcmp(key,"iwinfo_s")){av[0]="iwinfo";av[1]="wlan0";av[2]="scan";}
    else if(!strcmp(key,"lsusb")){av[0]="lsusb";}
    else if(!strcmp(key,"date")){av[0]="date";}
    else if(!strcmp(key,"df")){av[0]="df";av[1]="-h";}
    else if(!strcmp(key,"free")){av[0]="free";}
    else if(!strcmp(key,"uname")){av[0]="uname";av[1]="-a";}
    else if(!strcmp(key,"net_route")){av[0]="ip";av[1]="route";}
    else {resp_error(r,400,"命令不在白名单");return;}
    char out[16384]={0};run_cmd(av,out,sizeof(out),20000);
    Buf b;buf_init(&b,1024);buf_add(&b,"{\"ok\":true,\"output\":");buf_jsonstr(&b,out);buf_add(&b,"}");
    resp_json(r,200,b.p);buf_free(&b);
}
