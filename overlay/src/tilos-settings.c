/* TilOS Settings — настройки TilOS Gaming Edition.
 *
 * Экран/тема (тёмная/светлая), яркость, секретная консоль разработчика,
 * Wi-Fi (сканирование сетей). Конфиг: /etc/tilos.conf
 * Управление: UP/DOWN — выбор, LEFT/RIGHT/A — изменить, START/ESC — выход.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <glob.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_panic_assets.h"
#include "tilos_console.h"

static unsigned char *fb;
static int W, H, STRIDE, BPP, S;
static int devs[16], dev_cnt;
static volatile sig_atomic_t quit_flag;
static void on_sig(int s) { (void)s; quit_flag = 1; }

/* ---------------------------------------------------------- fb */
static void px(int x, int y, unsigned int c)
{
    if (x < 0 || y < 0 || x >= W || y >= H) return;
    if (BPP == 32) ((unsigned int *)(fb + (size_t)y * STRIDE + (size_t)x * 4))[0] = c;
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
    if ((unsigned char)ch < 32 || (unsigned char)ch > 127) ch = '?';
    g = tilos_font8x16[(unsigned char)ch - 32];
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx)))
                rect(x + gx * S, y + gy * S, S, S, c);
}
static void text(int x, int y, const char *s, unsigned int c)
{
    while (*s) { glyph(x, y, *s, c); x += 9 * S; s++; }
}

/* ---------------------------------------------------------- input */
static void open_inputs(void)
{
    DIR *d = opendir("/dev/input");
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d)) != NULL && dev_cnt < 16) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char p[64];
        snprintf(p, sizeof(p), "/dev/input/%s", de->d_name);
        int fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) devs[dev_cnt++] = fd;
    }
    closedir(d);
}
enum { K_NONE, K_LEFT, K_RIGHT, K_UP, K_DOWN, K_OK, K_BACK, K_EXIT };
static int next_key(void)
{
    struct pollfd p[16];
    int i;
    if (dev_cnt == 0) { usleep(100000); return K_NONE; }
    for (i = 0; i < dev_cnt; i++) { p[i].fd = devs[i]; p[i].events = POLLIN; }
    if (poll(p, dev_cnt, 200) <= 0) return quit_flag ? K_EXIT : K_NONE;
    for (i = 0; i < dev_cnt; i++) {
        if (!(p[i].revents & POLLIN)) continue;
        struct input_event ev;
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY && ev.value == 1) {
                switch (ev.code) {
                case KEY_LEFT: case BTN_DPAD_LEFT: return K_LEFT;
                case KEY_RIGHT: case BTN_DPAD_RIGHT: return K_RIGHT;
                case KEY_UP: case BTN_DPAD_UP: return K_UP;
                case KEY_DOWN: case BTN_DPAD_DOWN: return K_DOWN;
                case KEY_ENTER: case KEY_SPACE: case BTN_SOUTH: return K_OK;
                case KEY_ESC: case BTN_EAST: return K_BACK;
                case BTN_START: return K_EXIT;
                default: break;
                }
            } else if (ev.type == EV_ABS) {
                if (ev.code == ABS_HAT0X) {
                    if (ev.value < 0) return K_LEFT;
                    if (ev.value > 0) return K_RIGHT;
                } else if (ev.code == ABS_HAT0Y) {
                    if (ev.value < 0) return K_UP;
                    if (ev.value > 0) return K_DOWN;
                }
            }
        }
    }
    return K_NONE;
}

/* ---------------------------------------------------------- conf */
static int theme_light;
static int brightness = 100;
static int devconsole = 1;

static void load_conf(void)
{
    FILE *f = fopen("/etc/tilos.conf", "r");
    char line[128];
    theme_light = 0;
    brightness = 100;
    devconsole = 1;
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "theme=light", 11) == 0) theme_light = 1;
        else if (strncmp(line, "theme=dark", 10) == 0) theme_light = 0;
        else if (strncmp(line, "brightness=", 11) == 0) brightness = atoi(line + 11);
        else if (strncmp(line, "devconsole=", 11) == 0) devconsole = atoi(line + 11);
    }
    fclose(f);
    if (brightness < 10) brightness = 10;
    if (brightness > 100) brightness = 100;
}

static void save_conf(void)
{
    FILE *f = fopen("/etc/tilos.conf", "w");
    if (!f) return;
    fprintf(f, "theme=%s\nbrightness=%d\ndevconsole=%d\n",
            theme_light ? "light" : "dark", brightness, devconsole);
    fclose(f);
}

static void apply_brightness(void)
{
    glob_t g;
    if (glob("/sys/class/backlight/*", GLOB_ONLYDIR, NULL, &g) == 0) {
        int i;
        for (i = 0; i < (int)g.gl_pathc; i++) {
            char p[256];
            int maxv = 0;
            snprintf(p, sizeof(p), "%s/max_brightness", g.gl_pathv[i]);
            FILE *f = fopen(p, "r");
            if (f) { if (fscanf(f, "%d", &maxv) != 1) maxv = 0; fclose(f); }
            if (maxv > 0) {
                int v = maxv * brightness / 100;
                if (v < 1) v = 1;
                snprintf(p, sizeof(p), "%s/brightness", g.gl_pathv[i]);
                f = fopen(p, "w");
                if (f) { fprintf(f, "%d\n", v); fclose(f); }
            }
        }
        globfree(&g);
    }
}

/* ---------------------------------------------------------- UI */
static const char *items[] = {
    "Theme",
    "Brightness",
    "Dev console",
    "Wi-Fi (scan)",
    "Save & Exit"
};
#define NITEMS 5
static int sel;
static char scan_lines[64][64];
static int scan_count;
static int view_scan;

static unsigned int c_bg(void) { return theme_light ? 0x00eef4f0 : 0x00060a10; }
static unsigned int c_bar(void) { return theme_light ? 0x00d8e0dc : 0x000a0e14; }
static unsigned int c_fg(void) { return theme_light ? 0x00101818 : 0x00f0f4f8; }
static unsigned int c_muted(void) { return theme_light ? 0x00505a60 : 0x0090a0b0; }
static unsigned int c_green(void) { return theme_light ? 0x001e9a3c : 0x00a8ff50; }
static unsigned int c_panel(void) { return theme_light ? 0x00ffffff : 0x00121820; }
static unsigned int c_sel(void) { return theme_light ? 0x00d8f2d8 : 0x001c2a1c; }

static void draw_menu(void)
{
    int i;
    rect(0, 0, W, H, c_bg());
    rect(0, 0, W, 46 * S, c_bar());
    rect(0, 46 * S, W, 2, c_muted());
    text(16 * S, 12 * S, "SETTINGS", c_green());
    text(W - 16 * S - 10 * 9 * S, 12 * S, "START=EXIT", c_muted());

    int y = 90 * S;
    for (i = 0; i < NITEMS; i++) {
        int is = (i == sel);
        rect(40 * S, y, W - 80 * S, 60 * S, is ? c_sel() : c_panel());
        frame(40 * S, y, W - 80 * S, 60 * S, is ? 2 : 1, is ? c_green() : c_muted());
        text(60 * S, y + 20 * S, items[i], is ? c_fg() : c_muted());
        char val[64] = "";
        if (i == 0) snprintf(val, sizeof(val), "< %s >", theme_light ? "LIGHT" : "DARK");
        else if (i == 1) snprintf(val, sizeof(val), "< %d%% >", brightness);
        else if (i == 2) snprintf(val, sizeof(val), "< %s >", devconsole ? "ON" : "OFF");
        else if (i == 3) snprintf(val, sizeof(val), "[ PRESS A ]");
        else snprintf(val, sizeof(val), "[ SAVE & EXIT ]");
        if (val[0]) {
            int vw = (int)strlen(val) * 9 * S;
            text(W - 60 * S - vw, y + 20 * S, val, is ? c_green() : c_muted());
        }
        y += 72 * S;
    }
    text(40 * S, H - 34 * S, "TilOS Gaming Edition  /etc/tilos.conf", c_muted());
}

static void draw_scan(void)
{
    int i, rows;
    rect(0, 0, W, H, c_bg());
    rect(0, 0, W, 46 * S, c_bar());
    text(16 * S, 12 * S, "WI-FI NETWORKS", c_green());
    text(W - 16 * S - 14 * 9 * S, 12 * S, "B=BACK", c_muted());
    rows = (H - 110 * S) / (22 * S);
    if (scan_count == 0) text(40 * S, 70 * S, "no networks found", c_muted());
    for (i = 0; i < scan_count && i < rows; i++)
        text(40 * S, 70 * S + i * 22 * S, scan_lines[i], c_fg());
}

static void do_scan(void)
{
    FILE *p;
    char line[256];
    scan_count = 0;
    p = popen("/usr/bin/tilos-wifi scan 2>/dev/null", "r");
    if (p) {
        while (fgets(line, sizeof(line), p) && scan_count < 64) {
            size_t l = strlen(line);
            while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
            if (strlen(line) == 0) continue;
            if (strncasecmp(line, "SSID:", 5) == 0 || strncasecmp(line, "signal:", 7) == 0 || strncasecmp(line, "freq:", 5) == 0) {
                snprintf(scan_lines[scan_count], sizeof(scan_lines[0]), "%s", line);
                scan_count++;
            }
        }
        pclose(p);
    }
    view_scan = 1;
    draw_scan();
}

int main(void)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    tilos_tty_enter();
    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) return 1;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) return 1;
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) return 1;
    W = vi.xres; H = vi.yres; BPP = vi.bits_per_pixel; STRIDE = fi.line_length;
    size_t fbsize = (size_t)STRIDE * H;
    fb = mmap(NULL, fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) return 1;
    S = (W >= 1600) ? 2 : 1;

    open_inputs();
    load_conf();
    apply_brightness();
    draw_menu();

    while (!quit_flag) {
        int k = next_key();
        if (k == K_NONE) continue;
        if (view_scan) {
            if (k == K_BACK || k == K_OK || k == K_EXIT) { view_scan = 0; draw_menu(); }
            continue;
        }
        if (k == K_EXIT || k == K_BACK) { save_conf(); break; }
        if (k == K_UP) { sel = (sel + NITEMS - 1) % NITEMS; draw_menu(); continue; }
        if (k == K_DOWN) { sel = (sel + 1) % NITEMS; draw_menu(); continue; }
        if (k == K_LEFT || k == K_RIGHT || k == K_OK) {
            int dir = (k == K_LEFT) ? -1 : 1;
            if (sel == 0) { theme_light = !theme_light; }
            else if (sel == 1) {
                brightness += dir * 10;
                if (brightness > 100) brightness = 100;
                if (brightness < 10) brightness = 10;
                apply_brightness();
            } else if (sel == 2) { devconsole = !devconsole; }
            else if (sel == 3) { do_scan(); continue; }
            else if (sel == 4) { save_conf(); break; }
            save_conf();
            draw_menu();
        }
    }

    tilos_tty_graphics(0);
    munmap(fb, fbsize);
    close(fbfd);
    return 0;
}
