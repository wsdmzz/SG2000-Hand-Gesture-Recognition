/*
 * pca9685_scan.c — PCA9685 16 路通道校准工具
 *
 * 用途：手动逐通道初始化，确定 PCA9685 通道 ↔ 机械手手指的对应关系与方向
 *
 * 指令：
 *   init <ch>   初始化通道 0~15，输出 0°（500μs = 弯曲起始位）
 *   s <deg>     当前通道转角度 0~180（全行程 500~2400μs，180°=伸直）
 *   p <us>      当前通道直接输出脉冲 500~2400μs（诊断用）
 *   off         当前通道拉低
 *   all <deg>   全部 16 通道统一转角度（对照观察）
 *   q           退出（全部拉低）
 *
 * 编译：见 build_pca9685_scan.sh
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>

#define PCA_ADDR         0x40
#define PCA_BUS          "/dev/i2c-4"
#define REG_MODE1        0x00
#define REG_LED0_ON_L    0x06
#define REG_ALL_LED_ON_L 0xFA
#define REG_PRESCALE     0xFE
#define PRESCALE_50HZ    121

static int i2c_fd = -1;
static volatile int running = 1;
static int cur_ch = -1;

static int pca_write_ch(int ch, int off_tick)
{
    unsigned char buf[5];
    buf[0] = (unsigned char)(REG_LED0_ON_L + 4 * ch);
    buf[1] = 0; buf[2] = 0;                      /* ON = 周期起点 */
    buf[3] = (unsigned char)(off_tick & 0xff);
    buf[4] = (unsigned char)((off_tick >> 8) & 0xf);
    return write(i2c_fd, buf, 5) == 5 ? 0 : -1;
}

static int pca_all_off(void)
{
    unsigned char buf[5] = {(unsigned char)REG_ALL_LED_ON_L, 0, 0, 0, 0};
    return write(i2c_fd, buf, 5) == 5 ? 0 : -1;
}

static int pca_read_reg(int reg)
{
    unsigned char r = (unsigned char)reg, v = 0;
    if (write(i2c_fd, &r, 1) != 1) return -1;
    if (read(i2c_fd, &v, 1) != 1) return -1;
    return v;
}

static int pca_init(void)
{
    if (i2c_fd >= 0) return 0;
    i2c_fd = open(PCA_BUS, O_RDWR);
    if (i2c_fd < 0) { printf("打开 %s 失败: %s\n", PCA_BUS, strerror(errno)); return -1; }
    if (ioctl(i2c_fd, I2C_SLAVE, PCA_ADDR) < 0) {
        printf("I2C_SLAVE 失败\n"); close(i2c_fd); i2c_fd = -1; return -1;
    }
    {
        unsigned char m = 0x10;
        write(i2c_fd, &m, 1);                     /* MODE1 = SLEEP */
    }
    {
        unsigned char p = PRESCALE_50HZ;
        write(i2c_fd, &p, 1);                     /* PRESCALE = 121 (50Hz) */
    }
    {
        unsigned char m = 0x20;
        write(i2c_fd, &m, 1);                     /* MODE1 = wake + AI */
    }
    printf("PCA9685 初始化 OK（回读 PRESCALE=%d 应=121, MODE1=0x%02X 应=0x20）\n",
           pca_read_reg(REG_PRESCALE), pca_read_reg(REG_MODE1));
    pca_all_off();
    return 0;
}

static void sig_handler(int sig) { (void)sig; running = 0; }

int main(void)
{
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    printf("=== PCA9685 16 路校准工具 ===\n");
    printf("指令: init <ch> / s <度> / p <us> / off / all <度> / q\n");
    printf("0°=500μs(弯) → 180°=2400μs(直)\n\n");
    fflush(stdout);

    char line[64];
    while (running && fgets(line, sizeof(line), stdin)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;

        if (*p == 'q' || *p == 'Q') break;

        if (strncmp(p, "init", 4) == 0) {
            int ch;
            if (sscanf(p + 4, "%d", &ch) == 1 && ch >= 0 && ch < 16) {
                if (pca_init() == 0) {
                    cur_ch = ch;
                    pca_write_ch(ch, (int)(500LL * 4096 / 20000));  /* 0° 弯 */
                    printf("CH%d 已初始化 → 0°(500μs 弯曲位)。哪根手指动了？\n", ch);
                }
            } else printf("用法: init <通道0~15>\n");
            fflush(stdout);
            continue;
        }

        if (*p == 's') {
            int deg;
            if (cur_ch < 0) { printf("请先 init <ch>\n"); }
            else if (sscanf(p + 1, "%d", &deg) == 1) {
                if (deg < 0) deg = 0;
                if (deg > 180) deg = 180;
                int us = 500 + (int)((long)deg * 1900 / 180);
                pca_write_ch(cur_ch, (int)((long long)us * 4096 / 20000));
                printf("CH%d → %d° (%dμs)\n", cur_ch, deg, us);
            } else printf("用法: s <角度0~180>\n");
            fflush(stdout);
            continue;
        }

        if (*p == 'p') {
            int us;
            if (cur_ch < 0) { printf("请先 init <ch>\n"); }
            else if (sscanf(p + 1, "%d", &us) == 1) {
                if (us < 500) us = 500;
                if (us > 2400) us = 2400;
                pca_write_ch(cur_ch, (int)((long long)us * 4096 / 20000));
                printf("CH%d → %dμs\n", cur_ch, us);
            } else printf("用法: p <脉冲500~2400>\n");
            fflush(stdout);
            continue;
        }

        if (strncmp(p, "all", 3) == 0) {
            int deg = 0;
            sscanf(p + 3, "%d", &deg);
            if (deg < 0) deg = 0;
            if (deg > 180) deg = 180;
            if (pca_init() == 0) {
                int us = 500 + (int)((long)deg * 1900 / 180);
                int off = (int)((long long)us * 4096 / 20000);
                for (int ch = 0; ch < 16; ch++) pca_write_ch(ch, off);
                printf("全部 16 通道 → %d° (%dμs)\n", deg, us);
            }
            fflush(stdout);
            continue;
        }

        if (strncmp(p, "off", 3) == 0) {
            if (cur_ch >= 0) {
                pca_write_ch(cur_ch, 0);
                printf("CH%d 已拉低\n", cur_ch);
            } else printf("请先 init <ch>\n");
            fflush(stdout);
            continue;
        }
    }
    if (i2c_fd >= 0) pca_all_off();
    if (i2c_fd >= 0) close(i2c_fd);
    printf("已退出（全部拉低）\n");
    return 0;
}