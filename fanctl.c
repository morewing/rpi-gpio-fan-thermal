/*
 * fanctl.c - 树莓派 GPIO18(物理12脚) 三极管驱动风扇控制 / 温控常驻
 * 直接 mmap /dev/gpiomem 操作 BCM2711 GPIO 寄存器，无外部依赖。
 * 实测低电平导通，ACTIVE_LOW = 1。
 *
 * 编译: gcc -O2 -Wall -Wextra -o fanctl fanctl.c
 * 用法: fanctl on | off | status | temp | pwm <0-100> | auto
 *   auto = 常驻温控，静默运行（设 FANCTL_DEBUG=1 才向 stderr 打印曲线）
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PIN        18
#define ACTIVE_LOW 1

/* ---- 温控参数 ---- */
#define PWM_HZ     25      /* 软件 PWM 频率，照顾风扇惯量 */
#define T_ON_DEF   80.0    /* 默认：高于此温度全速开 */
#define T_OFF_DEF  70.0    /* 默认：低于此温度关 */
#define SAMPLE_MS  1000    /* 采样周期 */

#define PAGE_SIZE_ 4096
#define GPFSEL_OFF 0x00
#define GPSET_OFF  0x1C
#define GPCLR_OFF  0x28
#define GPLEV_OFF  0x34

static volatile uint32_t *gpio;
static volatile sig_atomic_t stop_flag = 0;

#define REG(off)  (gpio[(off) / 4])
#define GPSET(n)  REG(GPSET_OFF + ((n) / 32) * 4)
#define GPCLR(n)  REG(GPCLR_OFF + ((n) / 32) * 4)
#define GPLEV(n)  REG(GPLEV_OFF + ((n) / 32) * 4)
#define FSELREG(n) REG(GPFSEL_OFF + ((n) / 10) * 4)

static void on_signal(int sig) { (void)sig; stop_flag = 1; }

static int gpio_init(void)
{
    int fd = open("/dev/gpiomem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/gpiomem (需要 gpio 组权限)");
        return -1;
    }
    gpio = (volatile uint32_t *)mmap(NULL, PAGE_SIZE_, PROT_READ | PROT_WRITE,
                                     MAP_SHARED, fd, 0);
    close(fd);
    if (gpio == MAP_FAILED) {
        perror("mmap");
        gpio = NULL;
        return -1;
    }
    return 0;
}

static void set_output(void)
{
    uint32_t v = FSELREG(PIN);
    v &= ~(7u << ((PIN % 10) * 3));
    FSELREG(PIN) = v;                 /* 先置输入，避免切换毛刺 */
    v |= (1u << ((PIN % 10) * 3));    /* 001 = 输出 */
    FSELREG(PIN) = v;
}

static void write_active(int active)
{
    int level = ACTIVE_LOW ? !active : active;
    if (level)
        GPSET(PIN) = 1u << (PIN % 32);
    else
        GPCLR(PIN) = 1u << (PIN % 32);
}

static int read_level(void)
{
    return (GPLEV(PIN) >> (PIN % 32)) & 1u;
}

static double read_temp(void)
{
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (!f)
        return -1;
    long milli = 0;
    int ok = fscanf(f, "%ld", &milli);
    fclose(f);
    if (ok != 1)
        return -1;
    return milli / 1000.0;
}

static long period_ns(void)
{
    return 1000000000L / PWM_HZ;
}

/* 单个 PWM 周期：active 时长由 duty 决定 */
static void pwm_cycle(double duty)
{
    long period = period_ns();
    long active = (long)(period * duty / 100.0 + 0.5);
    struct timespec t;

    if (duty <= 0) {
        write_active(0);
    } else if (duty >= 100) {
        write_active(1);
    } else {
        write_active(1);
        t.tv_sec = active / 1000000000L;
        t.tv_nsec = active % 1000000000L;
        clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL);
        write_active(0);
        long idle = period - active;
        t.tv_sec = idle / 1000000000L;
        t.tv_nsec = idle % 1000000000L;
        clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL);
        return; /* 已自行等待，下面只推进 deadline */
    }
    /* 全开/全关也要按周期推进，避免空转 */
    t.tv_sec = period / 1000000000L;
    t.tv_nsec = period % 1000000000L;
    clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL);
}

static int auto_loop(double t_on, double t_off)
{
    int debug = getenv("FANCTL_DEBUG") != NULL;
    int lockfd = open("/tmp/fanctl-auto.lock", O_CREAT | O_RDWR, 0644);
    if (lockfd >= 0 && flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "另一个 auto 实例已在运行\n");
        return 1;
    }

    double ema = -1.0;
    int running = 0;

    while (!stop_flag) {
        double t = read_temp();
        if (t > 0) {
            ema = (ema < 0) ? t : ema * 0.7 + t * 0.3; /* 平滑，抑制抖噪 */
            if (running) {
                if (ema < t_off) running = 0;  /* 关：用平滑值，避免刚降下来又被噪声拉回 */
            } else {
                if (t > t_on) running = 1;     /* 开：用瞬时值，到点立刻吹 */
            }
            write_active(running); /* 全开 / 全关，不做 PWM */
            if (debug)
                fprintf(stderr, "temp=%.1f ema=%.1f fan=%s\n",
                        t, ema, running ? "ON" : "OFF");
        }
        struct timespec ts = { SAMPLE_MS / 1000, (SAMPLE_MS % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }

    write_active(0); /* 退出时关风扇 */
    if (lockfd >= 0)
        close(lockfd);
    return 0;
}

static void usage(void)
{
    puts("用法: fanctl on | off | status | temp | pwm <0-100> | auto");
    puts("  auto [开阈值 关阈值] = 常驻温控（静默），默认 80C 开 / 70C 关，全速无 PWM");
}

int main(int argc, char **argv)
{
    const char *cmd = (argc > 1) ? argv[1] : "status";

    if (gpio_init() != 0)
        return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    set_output();

    if (!strcmp(cmd, "on")) {
        write_active(1);
        if (isatty(STDOUT_FILENO)) printf("风扇 ON  (GPIO18=%s)\n", ACTIVE_LOW ? "LOW" : "HIGH");
    } else if (!strcmp(cmd, "off")) {
        write_active(0);
        if (isatty(STDOUT_FILENO)) printf("风扇 OFF (GPIO18=%s)\n", ACTIVE_LOW ? "HIGH" : "LOW");
    } else if (!strcmp(cmd, "status")) {
        int lvl = read_level();
        int active = ACTIVE_LOW ? !lvl : lvl;
        double t = read_temp();
        printf("GPIO18=%s -> 风扇 %s   温度 %.1fC\n",
               lvl ? "HIGH" : "LOW", active ? "开(转)" : "关(停)", t);
    } else if (!strcmp(cmd, "temp")) {
        double t = read_temp();
        printf("%.1f\n", t);
    } else if (!strcmp(cmd, "pwm")) {
        if (argc < 3) { usage(); return 1; }
        double pct = atof(argv[2]);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        while (!stop_flag)
            pwm_cycle(pct);
        write_active(0);
    } else if (!strcmp(cmd, "auto")) {
        double t_on = T_ON_DEF, t_off = T_OFF_DEF;
        if (argc > 2) t_on = atof(argv[2]);
        if (argc > 3) t_off = atof(argv[3]);
        if (t_off >= t_on) {
            fprintf(stderr, "关阈值必须低于开阈值\n");
            return 1;
        }
        return auto_loop(t_on, t_off);
    } else {
        usage();
        return 1;
    }

    munmap((void *)gpio, PAGE_SIZE_);
    return 0;
}
