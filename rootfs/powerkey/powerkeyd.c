// G9209 电源键 / Home 键亮灭屏守护程序 v4
//
// 修复 v3 导致「按电源键唤醒闪一下就回黑屏」的全部 4 个缺陷：
//   1. 动态发现 /sys/class/drm/card*-*/dpms（Linux 7.4 Exynos DRM 为 card0-DPI-1，
//      不再硬编码已废弃的 card0-VGA-1，避免 open ENOENT 恒判为亮屏）。
//   2. 用 poll(fd, 100ms) 取代 usleep(100000)，并持续记录最近一次观察到 DPMS!=On
//      的单调时间戳 last_off_ms：即使 Mutter 先于 powerkeyd 在 2ms 内把 DPMS 拉回 On，
//      只要按键瞬间距 last_off_ms < 800ms，仍可靠判定为「灭屏唤醒」，彻底消除竞态。
//   3. 同步支持物理 Home 键（KEY_HOMEPAGE=172）：仅在灭屏时唤醒，亮屏时忽略。
//   4. 配合 systemd-logind HandlePowerKey=ignore（保留 HandlePowerKeyLongPress=poweroff），
//      避免 logind 与 powerkeyd 抢占电源键在唤醒瞬间再次下发 Lock。
//   5. 灭屏时按 GNOME screensaver lock-enabled 分流：
//      - lock-enabled=false：直接切 Mutter PowerSaveMode=3（~50ms 瞬时亮灭，
//        避免反复切换 unlock-dialog 触发 GNOME 48 calendar.js/dash-to-dock 卡顿）。
//      - lock-enabled=true：调用 ScreenSaver.Lock，若 150ms 后仍未灭屏则兜底 PowerSaveMode=3。
//
// 保留设备自动重连（配合 g9209-keys-rebind.service 重绑 gpio-keys）。
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define KEY_POWER_CODE       116
#define KEY_HOMEPAGE_CODE    172
#define POLL_INTERVAL_MS     100
#define OFF_GRACE_WINDOW_MS  800
#define WAKE_SETTLE_MS       500
#define DEBOUNCE_MS          400
#define MAX_READ_FAIL        5

static char g_input_path[300];
static char g_dpms_path[320];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool read_small_file(const char *path, char *buf, size_t len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';
    return true;
}

/* 自动发现当前已连接的 DRM connector 的 dpms 节点（兼容 DPI-1 / DSI-1 / VGA-1 等） */
static bool find_dpms_path(char *out, size_t outlen)
{
    DIR *d = opendir("/sys/class/drm");
    if (!d)
        return false;

    char fallback[320] = "";
    char connected_any[320] = "";
    struct dirent *de;

    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "card", 4) != 0)
            continue;
        if (!strchr(de->d_name, '-'))
            continue;

        char dpms[320], status_path[320], enabled_path[320];
        char status[32] = "", enabled[32] = "";

        snprintf(dpms, sizeof(dpms), "/sys/class/drm/%.240s/dpms", de->d_name);
        if (access(dpms, R_OK) != 0)
            continue;

        if (!fallback[0])
            snprintf(fallback, sizeof(fallback), "%s", dpms);

        snprintf(status_path, sizeof(status_path), "/sys/class/drm/%.240s/status", de->d_name);
        if (read_small_file(status_path, status, sizeof(status)) &&
            strncmp(status, "connected", 9) == 0) {
            if (!connected_any[0])
                snprintf(connected_any, sizeof(connected_any), "%s", dpms);

            snprintf(enabled_path, sizeof(enabled_path), "/sys/class/drm/%.240s/enabled", de->d_name);
            if (read_small_file(enabled_path, enabled, sizeof(enabled)) &&
                strncmp(enabled, "enabled", 7) == 0) {
                snprintf(out, outlen, "%s", dpms);
                closedir(d);
                return true;
            }
        }
    }
    closedir(d);

    if (connected_any[0]) {
        snprintf(out, outlen, "%s", connected_any);
        return true;
    }
    if (fallback[0]) {
        snprintf(out, outlen, "%s", fallback);
        return true;
    }
    return false;
}

/* 读取硬件 DPMS 状态：返回 1=灭屏, 0=亮屏, -1=无法读取 */
static int read_dpms_off(void)
{
    char buf[32];

    if (!g_dpms_path[0] || !read_small_file(g_dpms_path, buf, sizeof(buf))) {
        if (!find_dpms_path(g_dpms_path, sizeof(g_dpms_path)))
            return -1;
        fprintf(stderr, "powerkeyd: 使用 DPMS 节点 %s\n", g_dpms_path);
        if (!read_small_file(g_dpms_path, buf, sizeof(buf)))
            return -1;
    }
    /* DRM dpms 合法值：On / Standby / Suspend / Off */
    return (strncmp(buf, "On", 2) != 0) ? 1 : 0;
}

/* 兜底查询 Mutter PowerSaveMode：非 0 即灭屏 */
static int query_powersave_off(void)
{
    FILE *fp = popen(
        "gdbus call --session --dest org.gnome.Mutter.DisplayConfig "
        "--object-path /org/gnome/Mutter/DisplayConfig "
        "--method org.freedesktop.DBus.Properties.Get "
        "org.gnome.Mutter.DisplayConfig PowerSaveMode 2>/dev/null",
        "r");
    if (!fp)
        return 0;
    char buf[64] = "";
    if (!fgets(buf, sizeof(buf), fp)) {
        pclose(fp);
        return 0;
    }
    pclose(fp);
    /* 正常返回 "(<0>,)" 表示亮屏；(<1..3>,) 表示省电/灭屏 */
    return (strstr(buf, "<0>") == NULL && strstr(buf, "<") != NULL) ? 1 : 0;
}

/* 检查用户是否启用了锁屏界面 */
static bool is_lock_enabled(void)
{
    FILE *fp = popen("gsettings get org.gnome.desktop.screensaver lock-enabled 2>/dev/null", "r");
    if (!fp)
        return false;
    char buf[32] = "";
    bool enabled = false;
    if (fgets(buf, sizeof(buf), fp))
        enabled = (strncmp(buf, "true", 4) == 0);
    pclose(fp);
    return enabled;
}

static int find_gpio_keys(char *path, size_t pathlen)
{
    DIR *d = opendir("/dev/input");
    struct dirent *de;
    int found = -1;
    if (!d)
        return -1;

    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "event", 5) != 0)
            continue;
        char p[300], name[64] = "";
        int f;
        snprintf(p, sizeof(p), "/dev/input/%.240s", de->d_name);
        f = open(p, O_RDONLY | O_NONBLOCK);
        if (f < 0)
            continue;
        if (ioctl(f, EVIOCGNAME(sizeof(name)), name) < 0) {
            close(f);
            continue;
        }
        if (strcmp(name, "gpio-keys") == 0) {
            snprintf(path, pathlen, "%s", p);
            found = f;
            break;
        }
        close(f);
    }
    closedir(d);
    return found;
}

static int open_device(void)
{
    int fd = find_gpio_keys(g_input_path, sizeof(g_input_path));
    if (fd < 0) {
        fprintf(stderr, "powerkeyd: 找不到 gpio-keys\n");
        g_input_path[0] = '\0';
        return -1;
    }
    fprintf(stderr, "powerkeyd: 已打开 %s\n", g_input_path);
    return fd;
}

static void set_powersave_mode(int mode)
{
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "gdbus call --session --dest org.gnome.Mutter.DisplayConfig "
             "--object-path /org/gnome/Mutter/DisplayConfig "
             "--method org.freedesktop.DBus.Properties.Set "
             "org.gnome.Mutter.DisplayConfig PowerSaveMode '<int32 %d>' >/dev/null 2>&1",
             mode);
    (void)system(cmd);
}

static void do_lock(void)
{
    if (is_lock_enabled()) {
        fprintf(stderr, "powerkeyd: 锁屏+灭屏\n");
        (void)system(
            "gdbus call --session --dest org.gnome.ScreenSaver "
            "--object-path /org/gnome/ScreenSaver "
            "--method org.gnome.ScreenSaver.Lock >/dev/null 2>&1");

        /* 等待 GNOME 触发 DPMS Off；若 disable-lock-screen 阻止了 Lock，则直接写 PowerSaveMode=3 */
        usleep(150000);
        if (read_dpms_off() == 0) {
            fprintf(stderr, "powerkeyd: Lock 后仍为 DPMS=On，兜底设置 PowerSaveMode=3\n");
            set_powersave_mode(3);
        }
    } else {
        fprintf(stderr, "powerkeyd: 灭屏 (lock-enabled=false, PowerSaveMode=3)\n");
        set_powersave_mode(3);
    }
}

static void do_wake(const char *trigger)
{
    fprintf(stderr, "powerkeyd: 唤醒 (trigger=%s)\n", trigger);
    /* 1. 先强制解除 Mutter DisplayConfig PowerSaveMode，立刻点亮 DECON 面板 */
    set_powersave_mode(0);
    /* 2. 关闭 ScreenSaver 幕布（免锁时直接回桌面，启用锁屏时停在解锁页） */
    (void)system(
        "gdbus call --session --dest org.gnome.ScreenSaver "
        "--object-path /org/gnome/ScreenSaver "
        "--method org.gnome.ScreenSaver.SetActive false >/dev/null 2>&1");
}

int main(void)
{
    setvbuf(stderr, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);

    if (find_dpms_path(g_dpms_path, sizeof(g_dpms_path)))
        fprintf(stderr, "powerkeyd: 发现 DPMS 节点 %s\n", g_dpms_path);
    else
        fprintf(stderr, "powerkeyd: 暂未找到 DRM DPMS 节点，将在按键时重试并回退 PowerSaveMode\n");

    int fd = -1;
    while (fd < 0) {
        fd = open_device();
        if (fd < 0)
            sleep(2);
    }

    uint64_t last_off_ms = 0;
    uint64_t last_wake_ms = 0;
    uint64_t last_action_ms = 0;
    int fails = 0;

    /* 启动时初始化一次灭屏状态 */
    if (read_dpms_off() == 1)
        last_off_ms = now_ms();

    for (;;) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, POLL_INTERVAL_MS);
        uint64_t now = now_ms();

        if (pr < 0) {
            if (errno == EINTR)
                continue;
            fails++;
        } else if (pr == 0) {
            /* 空闲轮询：每 100ms 采样一次硬件 DPMS，避免按键瞬间与 Mutter 抢先亮屏产生竞态 */
            fails = 0;
            int off = read_dpms_off();
            if (off == 1) {
                if (last_wake_ms == 0 || now - last_wake_ms >= WAKE_SETTLE_MS)
                    last_off_ms = now;
            } else if (off == 0) {
                if (last_off_ms != 0 && now - last_off_ms >= OFF_GRACE_WINDOW_MS)
                    last_off_ms = 0;
            }
            continue;
        } else if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fails = MAX_READ_FAIL;
        } else if (pfd.revents & POLLIN) {
            struct input_event ev;
            for (;;) {
                ssize_t n = read(fd, &ev, sizeof(ev));
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        fails = 0;
                        break;
                    }
                    if (errno == EINTR)
                        continue;
                    fails++;
                    break;
                }
                if (n == 0) {
                    fails++;
                    break;
                }
                if (n != (ssize_t)sizeof(ev))
                    continue;

                fails = 0;
                if (ev.type != EV_KEY || ev.value != 1)
                    continue;
                if (ev.code != KEY_POWER_CODE && ev.code != KEY_HOMEPAGE_CODE)
                    continue;

                now = now_ms();
                if (last_action_ms != 0 && now - last_action_ms < DEBOUNCE_MS) {
                    fprintf(stderr, "powerkeyd: 防抖忽略 code=%u (%llu ms)\n",
                            ev.code, (unsigned long long)(now - last_action_ms));
                    continue;
                }

                int dpms_off = read_dpms_off();
                bool recent_off = (last_off_ms != 0 && (now - last_off_ms) < OFF_GRACE_WINDOW_MS);
                bool is_off;
                if (dpms_off >= 0) {
                    is_off = (dpms_off == 1) || recent_off;
                } else {
                    is_off = (query_powersave_off() == 1) || recent_off;
                }

                if (ev.code == KEY_HOMEPAGE_CODE) {
                    if (is_off) {
                        do_wake("KEY_HOMEPAGE");
                        last_off_ms = 0;
                        last_wake_ms = now_ms();
                        last_action_ms = last_wake_ms;
                    }
                    continue;
                }

                /* KEY_POWER_CODE */
                if (is_off) {
                    do_wake("KEY_POWER");
                    last_off_ms = 0;
                    last_wake_ms = now_ms();
                    last_action_ms = last_wake_ms;
                } else {
                    do_lock();
                    last_action_ms = now_ms();
                    if (read_dpms_off() == 1)
                        last_off_ms = last_action_ms;
                }
            }
        }

        if (fails >= MAX_READ_FAIL) {
            fprintf(stderr, "powerkeyd: 设备异常 (%d 次)，重新扫描 gpio-keys\n", fails);
            close(fd);
            fd = -1;
            sleep(1);
            while (fd < 0) {
                fd = open_device();
                if (fd < 0)
                    sleep(2);
            }
            fails = 0;
        }
    }
    return 0;
}
