/*
 * pca9685_servo.c — PCA9685 (I2C) 五路 SG90 舵机控制（验证 #105 方案）
 *
 * 背景：软 PWM（gpio_soft_pwm）时序波动 ±20~50μs 是稳态抖动根源；
 *       片上硬件 PWM 26pin 仅 3 通道且重编内核有坍缩风险（#89 基线）。
 *       PCA9685 自主生成 16 路 50Hz 精确 PWM，评估板只写脉宽寄存器，
 *       时序抖动物理性消灭，不碰内核。
 *
 * 接线：评估板 26pin Pin3=IIC4_SCL / Pin5=IIC4_SDA → PCA9685 SCL/SDA，
 *       舵机电源接 PCA9685 V+/GND（与评估板共地）。
 * 通道：s1 大拇指=CH1  s2 食指=CH3  s3 中指=CH5  s4 无名指=CH7  s5 小指=CH11
 *
 * 数据流（--pipe）：tdl_gesture_kpt_stream → "G <id>" → pose 表 → 渐进 → I2C 写
 * 模式：--pipe [follow|imitate|rock]（与 gpio_soft_pwm 相同三模式）
 *
 * 交互指令（默认模式）：init <n>|all / deinit / s<n> <角度> / p<n> <脉冲us> / r / q
 *
 * 编译：见 build_pca9685_servo.sh
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <linux/i2c-dev.h>
#include <sys/ioctl.h>

#define NUM_SERVOS 5
#define PCA_ADDR      0x40
#define PCA_BUS       "/dev/i2c-4"
#define REG_MODE1     0x00
#define REG_LED0_ON_L 0x06
#define REG_ALL_LED_ON_L 0xFA
#define REG_PRESCALE  0xFE
#define PRESCALE_50HZ 121   /* 25e6/(4096*50)-1 = 121 */
#define PERIOD_US     20000

/* 通道映射（2026-09-07 逐通道实测定稿，#111）：
 * s1 拇指=CH0  s2 食指=CH1  s3 中指=CH2  s4 无名指=CH3  s5 小指=CH4 */
static const int ch_map[NUM_SERVOS] = {0, 1, 2, 3, 4};

/* 每路脉冲范围（微秒）— 行程 500~1500μs 对应 0~180°（#111 全量复测）。
 * 机械伸直极限折算为脉宽上限（pose 180°=伸直 → 命中极限，渐进过渡连续无停滞）：
 * s1 拇指极限 70° = 500+70*1000/180 = 889μs
 * s5 小指极限 150° = 500+150*1000/180 = 1333μs */
static const int pulse_min_us[NUM_SERVOS] = {500, 500, 500, 500, 500};
static const int pulse_max_us[NUM_SERVOS] = {889, 1500, 1500, 1500, 1333};

/* 每路方向：0=正向（0°=弯曲），1=反向（安装镜像，0°=伸直）
 * 全部正向（#108 曾设 s4 反向，#109 实测改回）。可用 d<n> [0|1] 现场覆盖 */
static int servo_dir[NUM_SERVOS] = {0, 0, 0, 0, 0};

static int i2c_fd = -1;                        /* -1=未打开 */
static volatile int servo_active[NUM_SERVOS];  /* 1=已 init */
static volatile int angles[NUM_SERVOS] = {0,0,0,0,0};
static volatile int pulse_override[NUM_SERVOS] = {0,0,0,0,0};
static volatile int running = 1;

/* 手势 pose 表（s1~s5 = 拇指/食/中/无名/小，0=弯 180=直）
 * G0=拳 G1=食指 G2=剪刀 G3=三 G4=四 G5=手掌 G6=点赞 */
static const int gesture_pose[7][NUM_SERVOS] = {
    {  0,   0,   0,   0,   0},  /* G0 拳(石头) */
    {  0, 180,   0,   0,   0},  /* G1 食指=1 */
    {  0, 180, 180,   0,   0},  /* G2 剪刀=2 */
    {  0, 180, 180, 180,   0},  /* G3 三 */
    {  0, 180, 180, 180, 180},  /* G4 四 */
    {180, 180, 180, 180, 180},  /* G5 手掌=5(布) */
    {180,   0,   0,   0,   0},  /* G6 点赞 */
};

/* pose 目标与渐进过渡：手势切换后每 20ms 各路向目标推进 5°，到位停止 */
static volatile int pose_target[NUM_SERVOS] = {0,0,0,0,0};
static volatile int pose_pending = 0;

/* 角度 → 脉冲宽度（微秒），idx 为路号 */
static int angle_to_pulse_us(int idx, int angle)
{
    if (angle < 0) angle = 0;
    if (angle > 180) angle = 180;
    if (servo_dir[idx]) angle = 180 - angle;   /* 反向舵机：角度镜像 */
    return pulse_min_us[idx] + (int)((long)angle * (pulse_max_us[idx] - pulse_min_us[idx]) / 180);
}

/* PCA9685 底层写 */
static int pca_write_reg(int reg, int val)
{
    unsigned char buf[2];
    buf[0] = (unsigned char)reg;
    buf[1] = (unsigned char)val;
    return write(i2c_fd, buf, 2) == 2 ? 0 : -1;
}

/* 设置某路脉宽：ON=周期起点，OFF=off_tick（AI 自增连写 4 字节） */
static int pca_set_pulse_us(int idx, int us)
{
    if (i2c_fd < 0 || !servo_active[idx]) return -1;
    if (us < pulse_min_us[idx]) us = pulse_min_us[idx];
    if (us > pulse_max_us[idx]) us = pulse_max_us[idx];
    int off = (int)((long long)us * 4096 / PERIOD_US);
    if (off > 4095) off = 4095;
    unsigned char buf[5];
    buf[0] = (unsigned char)(REG_LED0_ON_L + 4 * ch_map[idx]);
    buf[1] = 0;                        /* ON_L = 0 */
    buf[2] = 0;                        /* ON_H = 0 */
    buf[3] = (unsigned char)(off & 0xff);
    buf[4] = (unsigned char)(off >> 8);
    return write(i2c_fd, buf, 5) == 5 ? 0 : -1;
}

/* 应用当前角度/override 到某路 */
static void apply_servo(int idx)
{
    int us = (pulse_override[idx] > 0) ? pulse_override[idx]
                                       : angle_to_pulse_us(idx, angles[idx]);
    if (pca_set_pulse_us(idx, us) != 0)
        printf("舵机%d: I2C 写失败: %s\n", idx + 1, strerror(errno));
}

/* 诊断：回读某通道 OFF 寄存器，验证 I2C 写入真实生效 */
static int pca_read_off_tick(int ch)
{
    unsigned char reg = (unsigned char)(REG_LED0_ON_L + 4 * ch + 2);
    unsigned char rb[2] = {0, 0};
    if (write(i2c_fd, &reg, 1) != 1) return -1;
    if (read(i2c_fd, rb, 2) != 2) return -1;
    return rb[0] | (rb[1] << 8);
}

/* 诊断命令 t：全部 16 通道输出中位脉冲 1500μs（暴露真实接线位置），
 * t 0 = 全部拉低 */
static void diag_all_channels(int on)
{
    if (i2c_fd < 0) { printf("请先 init\n"); return; }
    int off = on ? (int)((long long)1500 * 4096 / PERIOD_US) : 0;
    for (int ch = 0; ch < 16; ch++) {
        unsigned char buf[5];
        buf[0] = (unsigned char)(REG_LED0_ON_L + 4 * ch);
        buf[1] = 0; buf[2] = 0;
        buf[3] = (unsigned char)(off & 0xff);
        buf[4] = (unsigned char)(off >> 8);
        if (write(i2c_fd, buf, 5) != 5)
            printf("CH%d 写失败: %s\n", ch, strerror(errno));
    }
    int rb = pca_read_off_tick(0);
    printf("16 通道已%s（各输出 %dμs 中位脉冲）｜回读 CH0 OFF tick=%d（应=%d）\n",
           on ? "全部输出 1500μs" : "全部拉低", on ? 1500 : 0,
           rb, on ? 307 : 0);
    if (on) printf("现在观察：哪些丝印号的舵机在动？报告丝印号（0~15）\n");
}

/* 单通道诊断：先拉低全部 16 通道，再只让 ch 输出 us 微秒 */
static void diag_single(int ch, int us)
{
    if (i2c_fd < 0) { printf("请先 init\n"); return; }
    for (int i = 0; i < 16; i++) {
        unsigned char z[5];
        z[0] = (unsigned char)(REG_LED0_ON_L + 4 * i);
        z[1] = 0; z[2] = 0; z[3] = 0; z[4] = 0;
        write(i2c_fd, z, 5);
    }
    int off = (int)((long long)us * 4096 / PERIOD_US);
    if (off > 4095) off = 4095;
    unsigned char buf[5];
    buf[0] = (unsigned char)(REG_LED0_ON_L + 4 * ch);
    buf[1] = 0; buf[2] = 0;
    buf[3] = (unsigned char)(off & 0xff);
    buf[4] = (unsigned char)(off >> 8);
    write(i2c_fd, buf, 5);
    int rb = pca_read_off_tick(ch);
    printf("CH%d 已输出 %dμs（其余全部拉低）｜回读 OFF tick=%d（应=%d）。哪只舵机在动？\n",
           ch, us, rb, off);
}

/* PCA9685 初始化（整机一次）：sleep → prescale → wake+AI → 全通道拉低 */
static int pca_init(void)
{
    if (i2c_fd >= 0) return 0;
    i2c_fd = open(PCA_BUS, O_RDWR);
    if (i2c_fd < 0) { printf("打开 %s 失败: %s\n", PCA_BUS, strerror(errno)); return -1; }
    if (ioctl(i2c_fd, I2C_SLAVE, PCA_ADDR) < 0) {
        printf("I2C_SLAVE 失败: %s\n", strerror(errno));
        close(i2c_fd); i2c_fd = -1; return -1;
    }
    /* 复位到已知状态：sleep */
    if (pca_write_reg(REG_MODE1, 0x10) != 0) {  /* SLEEP=1 */
        printf("PCA9685 无响应（SLEEP 写失败）\n");
        close(i2c_fd); i2c_fd = -1; return -1;
    }
    pca_write_reg(REG_PRESCALE, PRESCALE_50HZ);
    {
        unsigned char reg = REG_PRESCALE, rb = 0;
        write(i2c_fd, &reg, 1);
        if (read(i2c_fd, &rb, 1) == 1)
            printf("回读 PRESCALE=%d（应=121）\n", rb);
    }
    pca_write_reg(REG_MODE1, 0x20);             /* SLEEP=0, AI=1 */
    {
        unsigned char reg = REG_MODE1, rb = 0;
        write(i2c_fd, &reg, 1);
        if (read(i2c_fd, &rb, 1) == 1)
            printf("回读 MODE1=0x%02X（应=0x20）\n", rb);
    }
    /* 全通道 OFF=0 → 输出恒低（舵机不动力） */
    unsigned char buf[5] = {(unsigned char)REG_ALL_LED_ON_L, 0, 0, 0, 0};
    write(i2c_fd, buf, 5);
    printf("PCA9685 初始化 OK (0x40@%s, 50Hz, prescale=%d)\n", PCA_BUS, PRESCALE_50HZ);
    return 0;
}

/* 全通道输出关闭（退出用） */
static void pca_all_off(void)
{
    if (i2c_fd < 0) return;
    unsigned char buf[5] = {(unsigned char)REG_ALL_LED_ON_L, 0, 0, 0, 0};
    write(i2c_fd, buf, 5);
}

static void pca_deinit(void)
{
    if (i2c_fd < 0) return;
    pca_all_off();
    close(i2c_fd);
    i2c_fd = -1;
}

static void sig_handler(int sig)
{
    (void)sig;
    running = 0;
}

/* 下发机械手 pose（模式线程用） */
static void set_pose(int id)
{
    if (id < 0 || id >= 7) return;
    for (int i = 0; i < NUM_SERVOS; i++) {
        pose_target[i] = gesture_pose[id][i];
        pulse_override[i] = 0;
    }
    pose_pending = 1;
}

static const char *gid_name(int id)
{
    static const char *names[7] = {"拳", "食指", "剪刀", "三", "四", "手掌", "点赞"};
    return (id >= 0 && id < 7) ? names[id] : "?";
}

/* 渐进线程：pose 切换后每 20ms 各路向目标推进 5°，每步写 I2C */
static void *pose_thread(void *arg)
{
    (void)arg;
    while (running) {
        if (pose_pending) {
            int done = 1;
            for (int i = 0; i < NUM_SERVOS; i++) {
                int d = pose_target[i] - angles[i];
                if (d == 0) continue;
                done = 0;
                if (d > 5) d = 5;
                if (d < -5) d = -5;
                angles[i] += d;
                apply_servo(i);
            }
            if (done) pose_pending = 0;
        }
        usleep(20000);
    }
    return NULL;
}

/* 用户手势快照（pipe 线程写，模式线程读） */
static volatile int last_user_gid = -1;

/* 模式定义 */
typedef enum { MODE_FOLLOW = 0, MODE_IMITATE = 1, MODE_ROCK = 2 } pipe_mode_t;
static volatile pipe_mode_t g_mode = MODE_FOLLOW;

/* 管道控制线程：解析 "G <id>"
 * follow：直接 pose；imitate/rock：记录用户手势由模式线程判定 */
static void *pipe_control_thread(void *arg)
{
    (void)arg;
    char line[256];
    while (running && fgets(line, sizeof(line), stdin)) {
        if (line[0] != 'G') continue;
        int id;
        if (sscanf(line + 1, "%d", &id) == 1 && id >= 0 && id < 7) {
            if (g_mode == MODE_FOLLOW) {
                set_pose(id);
            } else {
                last_user_gid = id;
            }
        }
    }
    running = 0;
    return NULL;
}

/* 模仿模式：随机 pose → 8s 模仿窗口 → 最后用户手势比对 */
static void imitate_loop(void)
{
    printf("\n=== 模仿模式：机械手出手势，你模仿，8 秒内对齐 ===\n");
    fflush(stdout);
    sleep(2);
    while (running) {
        int target = rand() % 6;   /* G0~G5 */
        printf("\n[模仿] 模仿这个手势: G%d(%s)\n", target, gid_name(target));
        fflush(stdout);
        set_pose(target);
        sleep(1);
        last_user_gid = -1;
        printf("[模仿] 开始 (8 秒)...\n"); fflush(stdout);
        for (int t = 0; t < 8 && running; t++) sleep(1);
        if (!running) break;
        if (last_user_gid == target)
            printf("[模仿] ✔ 正确！你出了 G%d(%s)\n", last_user_gid, gid_name(last_user_gid));
        else if (last_user_gid < 0)
            printf("[模仿] ✘ 未识别到稳定手势，请手对准镜头\n");
        else
            printf("[模仿] ✘ 不对。你出了 G%d(%s)，目标是 G%d(%s)\n",
                   last_user_gid, gid_name(last_user_gid), target, gid_name(target));
        fflush(stdout);
        sleep(2);
    }
}

/* 猜拳模式：3-2-1 → 同时出 → 1.5s 内最后用户手势判胜负（G0石 G2剪 G5布） */
static const int rock_id[3] = {0, 2, 5};

static void rock_loop(void)
{
    printf("\n=== 猜拳模式：倒计时 3-2-1 同时出拳（G0石头 G2剪刀 G5布）===\n");
    fflush(stdout);
    sleep(2);
    while (running) {
        printf("\n[猜拳] 3...\n"); fflush(stdout);
        sleep(1);
        if (!running) break;
        printf("[猜拳] 2...\n"); fflush(stdout);
        sleep(1);
        if (!running) break;
        printf("[猜拳] 1...\n"); fflush(stdout);
        sleep(1);
        if (!running) break;
        printf("[猜拳] 出！\n"); fflush(stdout);
        int me = rock_id[rand() % 3];
        set_pose(me);
        last_user_gid = -1;
        for (int t = 0; t < 15 && running; t++) usleep(100000);
        if (!running) break;
        int u = last_user_gid;
        if (u != 0 && u != 2 && u != 5) {
            printf("[猜拳] 你的手势无效(%s)，本局作废。机械手出了 G%d(%s)\n",
                   gid_name(u), me, gid_name(me));
        } else {
            const char *res;
            if (u == me) res = "平局";
            else if ((me == 0 && u == 2) || (me == 2 && u == 5) || (me == 5 && u == 0))
                res = "机械手胜";
            else res = "你胜";
            printf("[猜拳] 机械手=%s 你=%s → %s\n", gid_name(me), gid_name(u), res);
        }
        fflush(stdout);
        sleep(3);
    }
}

static void *mode_thread(void *arg)
{
    (void)arg;
    if (g_mode == MODE_IMITATE) imitate_loop();
    else if (g_mode == MODE_ROCK) rock_loop();
    return NULL;
}

/* 交互控制线程：init/s/p/r/q（单路校准用） */
static void *control_thread(void *arg)
{
    (void)arg;
    char line[256];
    while (running && fgets(line, sizeof(line), stdin)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;

        if (*p == 'q' || *p == 'Q') { running = 0; break; }

        if (strncmp(p, "init", 4) == 0 && (p[4] == ' ' || p[4] == '\t')) {
            char *args = p + 4;
            while (*args == ' ' || *args == '\t') args++;
            if (strncmp(args, "all", 3) == 0) {
                if (pca_init() == 0) {
                    for (int i = 0; i < NUM_SERVOS; i++) {
                        servo_active[i] = 1;
                        apply_servo(i);
                        printf("舵机%d: CH%d OK (范围 %d~%dμs)\n",
                               i + 1, ch_map[i], pulse_min_us[i], pulse_max_us[i]);
                    }
                }
            } else {
                int n = atoi(args);
                if (n >= 1 && n <= NUM_SERVOS) {
                    if (pca_init() == 0) {
                        servo_active[n - 1] = 1;
                        apply_servo(n - 1);
                        printf("舵机%d: CH%d OK (范围 %d~%dμs)\n",
                               n, ch_map[n - 1], pulse_min_us[n - 1], pulse_max_us[n - 1]);
                    }
                } else printf("用法: init <n>|init all\n");
            }
            fflush(stdout);
            continue;
        }

        if (strncmp(p, "deinit", 6) == 0) {
            char *args = p + 6;
            while (*args == ' ' || *args == '\t') args++;
            if (strncmp(args, "all", 3) == 0) {
                for (int i = 0; i < NUM_SERVOS; i++) servo_active[i] = 0;
                pca_all_off();
                printf("已全部停止输出\n");
            } else {
                int n = atoi(args);
                if (n >= 1 && n <= NUM_SERVOS) {
                    servo_active[n - 1] = 0;
                    unsigned char buf[5] = {(unsigned char)(REG_LED0_ON_L + 4 * ch_map[n - 1]), 0, 0, 0, 0};
                    write(i2c_fd, buf, 5);
                    printf("舵机%d 输出已关\n", n);
                }
            }
            fflush(stdout);
            continue;
        }

        if (*p == 'r' || *p == 'R') {
            for (int i = 0; i < NUM_SERVOS; i++)
                printf("舵机%d: %s CH%d 角度=%d° 脉冲=%dμs\n", i + 1,
                       servo_active[i] ? "[活跃]" : "[未init]", ch_map[i], angles[i],
                       (pulse_override[i] > 0) ? pulse_override[i] : angle_to_pulse_us(i, angles[i]));
            fflush(stdout);
            continue;
        }

        if ((*p == 's' || *p == 'S') && p[1] >= '1' && p[1] <= '5') {
            int n, a;
            if (sscanf(p + 1, "%d %d", &n, &a) == 2 && n >= 1 && n <= NUM_SERVOS) {
                if (!servo_active[n - 1]) printf("舵机%d 未init，请先: init %d\n", n, n);
                else {
                    angles[n - 1] = (a < 0) ? 0 : (a > 180) ? 180 : a;
                    pulse_override[n - 1] = 0;
                    apply_servo(n - 1);
                    printf("舵机%d: %d° (脉冲 %dμs)\n", n, angles[n - 1],
                           angle_to_pulse_us(n - 1, angles[n - 1]));
                }
            } else printf("格式: s<n> <角度>\n");
            fflush(stdout);
            continue;
        }

        if ((*p == 'p' || *p == 'P') && p[1] >= '1' && p[1] <= '5') {
            int n, us;
            if (sscanf(p + 1, "%d %d", &n, &us) == 2 && n >= 1 && n <= NUM_SERVOS) {
                if (!servo_active[n - 1]) printf("舵机%d 未init\n", n);
                else {
                    if (us < 500) us = 500;
                    if (us > 2400) us = 2400;
                    pulse_override[n - 1] = us;
                    apply_servo(n - 1);
                    printf("舵机%d: 脉冲 %dμs\n", n, us);
                }
            } else printf("格式: p<n> <脉冲us>\n");
            fflush(stdout);
            continue;
        }

        /* t = 全 16 通道 1500μs；t 0 = 全拉低；t <ch> [us] = 单通道诊断 */
        if (*p == 't' || *p == 'T') {
            int c = -1, us = 1500;
            int n = sscanf(p + 1, "%d %d", &c, &us);
            if (n <= 0)
                diag_all_channels(1);
            else if (n == 1 && c == 0)
                diag_all_channels(0);
            else if (c >= 0 && c < 16 && us >= 500 && us <= 2400)
                diag_single(c, us);
            else
                printf("用法: t（全开）| t 0（全关）| t <通道0~15> [脉冲500~2400]\n");
            fflush(stdout);
            continue;
        }

        /* d<n> [0|1]：查询/设置舵机 n 方向（0=正向 1=反向，应对安装镜像） */
        if ((*p == 'd' || *p == 'D') && p[1] >= '1' && p[1] <= '5') {
            int n, v = -1;
            int cnt = sscanf(p + 1, "%d %d", &n, &v);
            if (cnt >= 1 && n >= 1 && n <= NUM_SERVOS) {
                if (cnt == 2) {
                    servo_dir[n - 1] = v ? 1 : 0;
                    if (servo_active[n - 1]) apply_servo(n - 1);
                }
                printf("舵机%d 方向=%s（0=正向 1=反向）\n", n,
                       servo_dir[n - 1] ? "反向" : "正向");
            } else printf("格式: d<n> [0|1]\n");
            fflush(stdout);
            continue;
        }

        /* 5 个角度全量设置：恰好 5 个数字（如 180 180 180 180 180），
         * 6 个数字为格式错误提示（防呆，避免误把首角当路号） */
        {
            int a[NUM_SERVOS], a6;
            int cnt = sscanf(p, "%d %d %d %d %d %d",
                             &a[0], &a[1], &a[2], &a[3], &a[4], &a6);
            if (cnt == NUM_SERVOS) {
                for (int i = 0; i < NUM_SERVOS; i++) {
                    if (!servo_active[i]) {
                        printf("舵机%d 未init\n", i + 1);
                        continue;
                    }
                    angles[i] = (a[i] < 0) ? 0 : (a[i] > 180) ? 180 : a[i];
                    pulse_override[i] = 0;
                    apply_servo(i);
                }
                printf("角度: %d %d %d %d %d\n",
                       angles[0], angles[1], angles[2], angles[3], angles[4]);
            } else if (cnt == NUM_SERVOS + 1) {
                printf("需要恰好 5 个角度值（不带路号前缀），如: 180 180 180 180 180\n");
            }
            fflush(stdout);
        }
    }
    running = 0;
    return NULL;
}

int main(int argc, char *argv[])
{
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    srand((unsigned)time(NULL));

    if (argc > 1 && strcmp(argv[1], "--pipe") == 0) {
        if (argc > 2) {
            if (strcmp(argv[2], "imitate") == 0) g_mode = MODE_IMITATE;
            else if (strcmp(argv[2], "rock") == 0) g_mode = MODE_ROCK;
        }
        printf("=== PCA9685 五路舵机 管道模式(%s) ===\n",
               g_mode == MODE_FOLLOW ? "跟随" :
               g_mode == MODE_IMITATE ? "模仿" : "猜拳");
        if (pca_init() != 0) return 1;
        for (int i = 0; i < NUM_SERVOS; i++) {
            servo_active[i] = 1;
            apply_servo(i);   /* 输出初始角度（全 0°=握拳位） */
            printf("舵机%d: CH%d OK (范围 %d~%dμs)\n",
                   i + 1, ch_map[i], pulse_min_us[i], pulse_max_us[i]);
        }
        printf("等待管道输入: G <id>\n");
        fflush(stdout);

        pthread_t pose_tid, pipe_tid, mode_tid;
        pthread_create(&pose_tid, NULL, pose_thread, NULL);
        pthread_create(&pipe_tid, NULL, pipe_control_thread, NULL);
        if (g_mode != MODE_FOLLOW)
            pthread_create(&mode_tid, NULL, mode_thread, NULL);
        while (running) sleep(1);
        pthread_cancel(pose_tid); pthread_join(pose_tid, NULL);
        pthread_cancel(pipe_tid); pthread_join(pipe_tid, NULL);
        if (g_mode != MODE_FOLLOW) {
            pthread_cancel(mode_tid); pthread_join(mode_tid, NULL);
        }
        for (int i = 0; i < NUM_SERVOS; i++) servo_active[i] = 0;
        pca_deinit();
        printf("已退出\n");
        return 0;
    }

    printf("=== PCA9685 五路 SG90 舵机控制（交互模式）===\n");
    printf("通道映射:\n");
    for (int i = 0; i < NUM_SERVOS; i++)
        printf("  舵机%d → CH%d (范围 %d~%dμs)\n", i + 1, ch_map[i],
               pulse_min_us[i], pulse_max_us[i]);
    printf("指令: init <n>|all / deinit <n>|all / s<n> <角度> / p<n> <us> / r / q\n\n");
    fflush(stdout);

    pthread_t ctrl_tid;
    pthread_create(&ctrl_tid, NULL, control_thread, NULL);
    while (running) sleep(1);
    pthread_cancel(ctrl_tid); pthread_join(ctrl_tid, NULL);
    pca_deinit();
    printf("已退出\n");
    return 0;
}