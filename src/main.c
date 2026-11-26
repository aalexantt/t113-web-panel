#include "cpanel.h"
#include <string.h>

int g_mdns_enabled = 0;
char g_mdns_host[64] = "linuxhost";

int main(int argc, char **argv) {
    /* 参数兼容 Go 版：-mdns / -host <name> / -addr :port（port 忽略，固定 PORT） */
    for (int i=1;i<argc;i++) {
        if (!strcmp(argv[i],"-mdns")) g_mdns_enabled = 1;
        else if (!strcmp(argv[i],"-host") && i+1<argc) {
            strncpy(g_mdns_host,argv[++i],sizeof(g_mdns_host)-1);
            g_mdns_host[sizeof(g_mdns_host)-1]=0;
        }
    }
    printf("webpanel starting...%s\n", g_mdns_enabled ? " (mdns on)" : "");
    if (auth_init()) { fprintf(stderr, "auth_init failed\n"); return 1; }
    metrics_warmup();
    return http_main();
}
