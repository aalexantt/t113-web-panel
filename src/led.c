#include "cpanel.h"
#include <string.h>
#include <unistd.h>

/* usr LED 闪烁 —— 移植自 9_应用开发笔记/led/led.c
 * 原逻辑：open("/dev/led") 后循环 write(0) 亮 50ms，write(1) 灭 800ms。
 * 注意是反逻辑：写 0 = 亮，写 1 = 灭。
 * cpanel 版不用 usleep（会阻塞 HTTP），改为状态机 + poll 超时驱动，
 * 不开线程，内存开销仅一个 fd。 */

static int g_led_fd = -1;
static char g_led_state = 1;      /* 1 = 灭（初始态与原程序一致） */
static long g_led_next_ms = 0;    /* 下次翻转的单调时钟毫秒 */

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int led_init(void) {
    g_led_fd = open("/dev/led", O_RDWR);
    if (g_led_fd < 0) {
        fprintf(stderr, "led: open /dev/led failed: %s\n", strerror(errno));
        return -1;
    }
    g_led_state = 1;
    write(g_led_fd, &g_led_state, 1);   /* 先熄灭，和原程序初始一致 */
    g_led_next_ms = now_ms() + 50;      /* 50ms 后点亮 */
    printf("led: blinking via /dev/led\n");
    fflush(stdout);
    return 0;
}

/* poll 循环里调用：返回距下次翻转的毫秒数（供 poll 超时用） */
int led_tick(void) {
    if (g_led_fd < 0) return -1;
    long now = now_ms();
    if (now >= g_led_next_ms) {
        if (g_led_state == 1) {          /* 当前灭 -> 点亮，保持 50ms */
            g_led_state = 0;
            g_led_next_ms = now + 50;
        } else {                         /* 当前亮 -> 熄灭，保持 800ms */
            g_led_state = 1;
            g_led_next_ms = now + 800;
        }
        /* 注意：这个驱动的 led_write() 返回 0（不是写入字节数），
         * 所以 write() 成功时返回 0 而不是 1。原 led_flash 也不检查返回值。
         * 只有返回 -1 才是真错误。 */
        if (write(g_led_fd, &g_led_state, 1) < 0) {
            fprintf(stderr, "led: write failed: %s\n", strerror(errno));
            close(g_led_fd); g_led_fd = -1;
            return -1;
        }
    }
    long d = g_led_next_ms - now;
    if (d < 1) d = 1;
    return (int)(d > 1000 ? 1000 : d);   /* 上限 1s，避免拖慢其它定时 */
}
