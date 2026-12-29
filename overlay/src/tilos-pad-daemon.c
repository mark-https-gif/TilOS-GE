/* TilOS Gaming Edition - демон секретных комбинаций на геймпаде.
 *
 * Комбинация: Home + A (одновременно), затем три нажатия Home ->
 * открывает отладочную консоль (VT2: root shell). Повторное комбо ->
 * возврат на логотип (VT1).
 *
 * Сборка: gcc -O2 -static -o tilos-pad-daemon tilos-pad-daemon.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <linux/input.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>

#define MAX_DEV 32

static int dev_fds[MAX_DEV];
static int dev_cnt;

static int home_down;   /* BTN_MODE */
static int a_down;      /* BTN_SOUTH */
static int armed;       /* Home+A были нажаты вместе */
static int home_hits;   /* сколько раз нажат Home после взвода */
static time_t arm_time;
static time_t hit_start;
static int in_console;

static int open_tty(int tty)
{
    char path[32];
    int fd;
    snprintf(path, sizeof(path), "/dev/tty%d", tty);
    fd = open(path, O_RDWR);
    return fd;
}

static void spawn_shell(int tty)
{
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int fd = open_tty(tty);
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        execl("/bin/sh", "sh", "-i", (char *)NULL);
        _exit(1);
    }
}

static void toggle_console(void)
{
    static int tty0 = -1;
    int target;

    if (tty0 < 0)
        tty0 = open("/dev/tty0", O_RDWR);

    if (!in_console) {
        spawn_shell(2);
        usleep(150000);
        if (tty0 >= 0) {
            ioctl(tty0, VT_ACTIVATE, 2);
            ioctl(tty0, VT_WAITACTIVE, 2);
        }
        in_console = 1;
        fprintf(stderr, "tilos-pad: debug console ON (VT2)\n");
    } else {
        if (tty0 >= 0) {
            ioctl(tty0, VT_ACTIVATE, 1);
            ioctl(tty0, VT_WAITACTIVE, 1);
        }
        in_console = 0;
        fprintf(stderr, "tilos-pad: back to logo (VT1)\n");
    }
}

static void reset_combo(void)
{
    armed = 0;
    home_hits = 0;
}

/* Консоль разработчика включается/выключается в Настройках (/etc/tilos.conf). */
static int devconsole_enabled(void)
{
    FILE *f = fopen("/etc/tilos.conf", "r");
    char line[128];
    int en = 1;
    if (!f) return 1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "devconsole=0", 12) == 0) en = 0;
        if (strncmp(line, "devconsole=1", 12) == 0) en = 1;
    }
    fclose(f);
    return en;
}

static void on_key(unsigned int code, int value)
{
    time_t now = time(NULL);

    if (code == BTN_MODE) {          /* Home / Guide */
        if (value == 1) {
            home_down = 1;
            if (a_down) {
                armed = 1;
                home_hits = 0;
                arm_time = now;
            } else if (armed) {
                if (now - arm_time > 15)
                    reset_combo();
                else {
                    if (home_hits == 0)
                        hit_start = now;
                    home_hits++;
                    if (home_hits >= 3 && now - hit_start <= 6) {
                        reset_combo();
                        if (devconsole_enabled())
                            toggle_console();
                    }
                }
            }
        } else if (value == 0) {
            home_down = 0;
        }
    } else if (code == BTN_SOUTH) {  /* A (Xbox) / Cross (PS) */
        if (value == 1) {
            a_down = 1;
            if (home_down) {
                armed = 1;
                home_hits = 0;
                arm_time = now;
            }
        } else if (value == 0) {
            a_down = 0;
        }
    }
}

static void scan_devices(void)
{
    DIR *d = opendir("/dev/input");
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d)) != NULL && dev_cnt < MAX_DEV) {
        if (strncmp(de->d_name, "event", 5) != 0)
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            dev_fds[dev_cnt++] = fd;
            fprintf(stderr, "tilos-pad: watching %s\n", path);
        }
    }
    closedir(d);
}

int main(void)
{
    int i;

    scan_devices();
    if (dev_cnt == 0) {
        /* ждём появления устройств */
        for (i = 0; i < 50 && dev_cnt == 0; i++) {
            usleep(200000);
            scan_devices();
        }
    }

    for (;;) {
        fd_set rfds;
        int maxfd = -1;
        FD_ZERO(&rfds);
        for (i = 0; i < dev_cnt; i++) {
            FD_SET(dev_fds[i], &rfds);
            if (dev_fds[i] > maxfd) maxfd = dev_fds[i];
        }
        if (dev_cnt == 0) {
            usleep(500000);
            scan_devices();
            continue;
        }
        if (select(maxfd + 1, &rfds, NULL, NULL, NULL) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (i = 0; i < dev_cnt; i++) {
            if (!FD_ISSET(dev_fds[i], &rfds))
                continue;
            struct input_event ev;
            while (read(dev_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY)
                    on_key(ev.code, ev.value);
            }
        }
        if (armed && home_hits > 0 && time(NULL) - arm_time > 15)
            reset_combo();
    }
    return 0;
}
