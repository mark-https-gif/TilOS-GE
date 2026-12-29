/* TilOS Gaming Edition - установщик.
 * Показывает блочные устройства >= 3 ГБ, просит подтверждение и запускает
 * /usr/bin/tilos-install <dev> (форматирование ext4 TILOSROOT, копирование
 * rootfs, установка GRUB-загрузчика). В конце - перезагрузка.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_panic_assets.h"
#include "tilos_console.h"

#define MAX_DEV 16

static unsigned char *fb;
static int W, H, STRIDE, BPP, S;
static int devs[MAX_DEV], ndevs;
static volatile sig_atomic_t quit_flag;
static void on_sig(int s) { (void)s; quit_flag = 1; }

struct target {
    char dev[32];
    char name[32];
    long mb;
    int is_part;
};
static struct target targets[MAX_DEV];
static int ntargets, sel;
static int state; /* 0=list, 1=confirm, 2=running, 3=ok, 4=error */
static pid_t child_pid;
static char status_lines[16][100];
static int nstatus;

static void px(int x, int y, unsigned int c)
{
    if (x < 0 || y < 0 || x >= W || y >= H) return;
    if (BPP == 32)
        ((unsigned int *)(fb + (size_t)y * STRIDE + (size_t)x * 4))[0] = c;
    else if (BPP == 16)
        ((unsigned short *)(fb + (size_t)y * STRIDE + (size_t)x * 2))[0] =
            (unsigned short)(((c >> 8) & 0xf800) | ((c >> 5) & 0x07e0) | ((c >> 3) & 0x001f));
}
static void rect(int x, int y, int w, int h, unsigned int c)
{
    int i, j;
    for (j = 0; j < h; j++) for (i = 0; i < w; i++) px(x + i, y + j, c);
}
static void frame(int x, int y, int w, int h, int t, unsigned int c)
{
    rect(x, y, w, t, c); rect(x, y + h - t, w, t, c);
    rect(x, y, t, h, c); rect(x + w - t, y, t, h, c);
}
static void glyph(int x, int y, char ch, unsigned int c)
{
    const unsigned char *g;
    int gx, gy;
    if ((unsigned char)ch < 32 || (unsigned char)ch > 126) ch = '?';
    g = tilos_font8x16[(unsigned char)ch - 32];
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx)))
                rect(x + gx * S, y + gy * S, S, S, c);
}
static int text_w(const char *s) { return (int)strlen(s) * 9 * S; }
static void text(int x, int y, const char *s, unsigned int c)
{
    while (*s) { glyph(x, y, *s, c); x += 9 * S; s++; }
}
static void text_c(int cx, int y, const char *s, unsigned int c)
{
    text(cx - text_w(s) / 2, y, s, c);
}

static unsigned int C_BG = 0x00060a10, C_BAR = 0x000a0e14, C_PANEL = 0x00121820;
static unsigned int C_FG = 0x00f0f4f8, C_MUTED = 0x0090a0b0, C_GREEN = 0x00a8ff50;
static unsigned int C_RED = 0x00ff5050, C_YELLOW = 0x00ffe850;

/* ---------------------------------------------------------- input */
enum { ACT_NONE = 0, ACT_UP, ACT_DOWN, ACT_OK, ACT_BACK, ACT_EXIT };
static int open_devices(void)
{
    DIR *d = opendir("/dev/input");
    struct dirent *de;
    ndevs = 0;
    if (!d) return 0;
    while ((de = readdir(d)) != NULL && ndevs < MAX_DEV) {
        char p[64];
        int fd;
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        snprintf(p, sizeof(p), "/dev/input/%s", de->d_name);
        fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) devs[ndevs++] = fd;
    }
    closedir(d);
    return ndevs;
}
static int poll_action(int timeout_ms)
{
    struct pollfd pfds[MAX_DEV];
    int i, r;
    if (ndevs == 0) { usleep(timeout_ms * 1000); return ACT_NONE; }
    for (i = 0; i < ndevs; i++) { pfds[i].fd = devs[i]; pfds[i].events = POLLIN; }
    r = poll(pfds, ndevs, timeout_ms);
    if (r <= 0) return ACT_NONE;
    for (i = 0; i < ndevs; i++) {
        struct input_event ev;
        if (!(pfds[i].revents & POLLIN)) continue;
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type != EV_KEY || ev.value != 1) continue;
            switch (ev.code) {
            case KEY_UP: case BTN_DPAD_UP: return ACT_UP;
            case KEY_DOWN: case BTN_DPAD_DOWN: return ACT_DOWN;
            case KEY_ENTER: case KEY_SPACE: case BTN_SOUTH: return ACT_OK;
            case KEY_ESC: case BTN_EAST: return ACT_BACK;
            case BTN_START: return ACT_EXIT;
            }
        }
    }
    return ACT_NONE;
}
static void drain_inputs(void)
{
    struct input_event ev;
    int i;
    for (i = 0; i < ndevs; i++)
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) ;
}

/* ---------------------------------------------------------- targets */
static void scan_targets(void)
{
    DIR *d = opendir("/sys/class/block");
    struct dirent *de;
    ntargets = 0;
    if (!d) return;
    while ((de = readdir(d)) != NULL && ntargets < MAX_DEV) {
        char p[128];
        long sectors = 0, mb;
        FILE *f;
        if (de->d_name[0] == '.') continue;
        if (strncmp(de->d_name, "loop", 4) == 0 || strncmp(de->d_name, "ram", 3) == 0 ||
            strncmp(de->d_name, "zram", 4) == 0 || strncmp(de->d_name, "sr", 2) == 0 ||
            strncmp(de->d_name, "dm-", 3) == 0)
            continue;
        snprintf(p, sizeof(p), "/sys/class/block/%s/size", de->d_name);
        f = fopen(p, "r");
        if (!f) continue;
        if (fscanf(f, "%ld", &sectors) != 1) sectors = 0;
        fclose(f);
        mb = sectors / 2048; /* sectors*512/1048576 */
        if (mb < 3000) continue;
        snprintf(p, sizeof(p), "/dev/%s", de->d_name);
        if (access(p, F_OK) != 0) continue;
        snprintf(targets[ntargets].dev, sizeof(targets[ntargets].dev), "%s", p);
        snprintf(targets[ntargets].name, sizeof(targets[ntargets].name), "%s", de->d_name);
        targets[ntargets].mb = mb;
        snprintf(p, sizeof(p), "/sys/class/block/%s/partition", de->d_name);
        targets[ntargets].is_part = (access(p, F_OK) == 0);
        ntargets++;
    }
    closedir(d);
    if (sel >= ntargets) sel = ntargets ? ntargets - 1 : 0;
}

static void read_log_tail(void)
{
    FILE *f = fopen("/tmp/tilos-install.log", "r");
    static char data[32768];
    size_t n;
    int i, lines = 0, starts[64], lens[64];
    nstatus = 0;
    if (!f) return;
    n = fread(data, 1, sizeof(data) - 1, f);
    fclose(f);
    data[n] = 0;
    starts[0] = 0; lens[0] = 0; lines = 1;
    for (i = 0; i < (int)n && lines < 64; i++) {
        if (data[i] == '\n') {
            lens[lines - 1] = i - starts[lines - 1];
            starts[lines] = i + 1;
            lens[lines] = 0;
            lines++;
        }
    }
    lens[lines - 1] = (int)n - starts[lines - 1];
    {
        int first = lines > 12 ? lines - 12 : 0;
        for (i = first; i < lines && nstatus < 16; i++) {
            int len = lens[i];
            if (len < 0) len = 0;
            if (len > 95) len = 95;
            memcpy(status_lines[nstatus], data + starts[i], len);
            status_lines[nstatus][len] = 0;
            nstatus++;
        }
    }
}

static void start_install(void)
{
    int pfd;
    if (ntargets == 0) return;
    unlink("/tmp/tilos-install.log");
    child_pid = fork();
    if (child_pid == 0) {
        int logfd = open("/tmp/tilos-install.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logfd >= 0) {
            dup2(logfd, 1);
            dup2(logfd, 2);
            if (logfd > 2) close(logfd);
        }
        execl("/bin/sh", "sh", "/usr/bin/tilos-install", targets[sel].dev, (char *)NULL);
        _exit(127);
    }
    (void)pfd;
    state = 2;
    read_log_tail();
}

static void draw(void)
{
    int i, y;
    rect(0, 0, W, H, C_BG);
    rect(0, 0, W, 42 * S, C_BAR);
    rect(0, 42 * S, W, 2, 0x00203030);
    text(16 * S, 11 * S, "TilOS INSTALLER", C_GREEN);
    text(W - 16 * S - text_w("B - BACK"), 11 * S, "B - BACK", C_MUTED);

    if (state == 0) {
        text(24 * S, 64 * S, "Select target disk/partition (>= 3 GB):", C_FG);
        text(24 * S, 88 * S, "Existing partition: formats ext4 TILOSROOT, keeps ESP/Linux.", C_MUTED);
        text(24 * S, 106 * S, "Whole disk: ERASES it, creates ESP 256M + TILOS ext4.", C_MUTED);
        y = 140 * S;
        if (ntargets == 0) {
            text(24 * S, y, "No suitable block devices found.", C_RED);
        }
        for (i = 0; i < ntargets && i < 12; i++) {
            char line[100];
            int is = (i == sel);
            snprintf(line, sizeof(line), "%c %-12s %6ld MB  %s", is ? '>' : ' ',
                     targets[i].dev, targets[i].mb,
                     targets[i].is_part ? "partition" : "WHOLE DISK (erase!)");
            if (is) {
                rect(20 * S, y - 2 * S, W - 40 * S, 22 * S, 0x001c2a1c);
                frame(20 * S, y - 2 * S, W - 40 * S, 22 * S, 2, C_GREEN);
            }
            text(32 * S, y, line, is ? C_GREEN : C_FG);
            y += 26 * S;
        }
        text_c(W / 2, H - 26 * S, "UP/DOWN - SELECT   A - NEXT   B - EXIT", C_MUTED);
    } else if (state == 1) {
        text_c(W / 2, 100 * S, "CONFIRM INSTALLATION", C_YELLOW);
        {
            char l1[120], l2[120];
            snprintf(l1, sizeof(l1), "Target: %s (%ld MB) - %s",
                     targets[sel].dev, targets[sel].mb,
                     targets[sel].is_part ? "existing partition" : "WHOLE DISK");
            snprintf(l2, sizeof(l2), "%s",
                     targets[sel].is_part
                         ? "Will FORMAT it ext4 (TILOSROOT) and add GRUB/UEFI entry."
                         : "Will ERASE the whole disk, create ESP + TILOS ext4.");
            text_c(W / 2, 160 * S, l1, C_FG);
            text_c(W / 2, 190 * S, l2, C_FG);
        }
        text_c(W / 2, 240 * S, "ALL DATA ON TARGET WILL BE LOST!", C_RED);
        text_c(W / 2, H - 80 * S, "A - INSTALL    B - CANCEL", C_GREEN);
        text_c(W / 2, H - 50 * S, "Do not power off during installation.", C_MUTED);
    } else if (state == 2) {
        text_c(W / 2, 80 * S, "INSTALLING... DO NOT POWER OFF", C_YELLOW);
        y = 130 * S;
        for (i = 0; i < nstatus; i++) {
            text(24 * S, y, status_lines[i], C_FG);
            y += 18 * S;
        }
        text_c(W / 2, H - 30 * S, "Please wait - formatting, copying files, installing bootloader", C_MUTED);
    } else if (state == 3) {
        text_c(W / 2, 110 * S, "INSTALLATION COMPLETE", C_GREEN);
        {
            char l[120];
            snprintf(l, sizeof(l), "TilOS installed to %s", targets[sel].dev);
            text_c(W / 2, 160 * S, l, C_FG);
        }
        text_c(W / 2, 200 * S, "Remove installation media and reboot into installed TilOS.", C_MUTED);
        text_c(W / 2, H - 80 * S, "A - REBOOT NOW    B - EXIT TO DESKTOP", C_GREEN);
    } else if (state == 4) {
        text_c(W / 2, 80 * S, "INSTALLATION FAILED", C_RED);
        y = 120 * S;
        for (i = 0; i < nstatus; i++) {
            text(24 * S, y, status_lines[i], C_FG);
            y += 18 * S;
        }
        text_c(W / 2, H - 50 * S, "See log above. B - BACK TO DEVICE LIST", C_YELLOW);
    }
    rect(0, H - 2 * S, W, 2 * S, C_GREEN);
}

int main(void)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    long long last_log = 0;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    tilos_tty_enter();
    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) return 1;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) return 1;
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) return 1;
    W = vi.xres; H = vi.yres; BPP = vi.bits_per_pixel; STRIDE = fi.line_length;
    {
        size_t fbsize = (size_t)STRIDE * H;
        fb = mmap(NULL, fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
        if (fb == MAP_FAILED) return 1;
    }
    S = (W >= 1600) ? 2 : 1;
    if (W >= 3400) S = 3;

    open_devices();
    scan_targets();
    state = 0;
    draw();

    while (!quit_flag) {
        int act = poll_action(100);
        if (state == 2) {
            int st = 0;
            pid_t r = waitpid(child_pid, &st, WNOHANG);
            if (r == child_pid) {
                read_log_tail();
                state = (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 3 : 4;
                draw();
            } else {
                long long now = (long long)time(NULL);
                if (now != last_log) {
                    last_log = now;
                    read_log_tail();
                    draw();
                }
            }
            continue;
        }
        if (act == ACT_NONE) continue;
        if (state == 0) {
            if (act == ACT_BACK || act == ACT_EXIT) break;
            if (act == ACT_UP && ntargets) { sel = (sel + ntargets - 1) % ntargets; draw(); }
            else if (act == ACT_DOWN && ntargets) { sel = (sel + 1) % ntargets; draw(); }
            else if (act == ACT_OK && ntargets) { state = 1; draw(); }
        } else if (state == 1) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = 0; draw(); }
            else if (act == ACT_OK) {
                drain_inputs();
                start_install();
                draw();
            }
        } else if (state == 3) {
            if (act == ACT_OK) {
                sync();
                reboot(RB_AUTOBOOT);
                system("/bin/busybox reboot -f 2>/dev/null");
            } else if (act == ACT_BACK || act == ACT_EXIT) {
                break;
            }
        } else if (state == 4) {
            if (act == ACT_BACK || act == ACT_EXIT) {
                state = 0;
                scan_targets();
                draw();
            }
        }
    }
    tilos_tty_graphics(0);
    munmap(fb, (size_t)STRIDE * H);
    close(fbfd);
    return 0;
}
