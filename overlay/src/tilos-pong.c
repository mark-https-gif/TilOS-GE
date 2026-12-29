/* TilOS Pong — встроенная игра-демо для TilOS Gaming Edition.
 * Framebuffer 32/16bpp, управление: геймпад (D-Pad/стик) или клавиатура
 * (W/S, стрелки вверх/вниз). Выход: Start / Esc. Первый до 7 очков.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <poll.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_panic_assets.h"
#include "tilos_console.h"

static unsigned char *fb;
static int W, H, STRIDE, BPP;
static int devs[16], dev_cnt;
static volatile sig_atomic_t quit_flag;
static void on_sig(int s) { (void)s; quit_flag = 1; }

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
static void glyph(int x, int y, char ch, unsigned int c, int sc)
{
    const unsigned char *g;
    int gx, gy;
    if ((unsigned char)ch < 32 || (unsigned char)ch > 127) return;
    g = tilos_font8x16[(unsigned char)ch - 32];
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx))) rect(x + gx * sc, y + gy * sc, sc, sc, c);
}
static void text(int x, int y, const char *s, unsigned int c, int sc)
{
    while (*s) { glyph(x, y, *s, c, sc); x += 9 * sc; s++; }
}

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

static int up, down, exit_req;
static void handle_key(unsigned int code, int value)
{
    if (value == 0) return;
    switch (code) {
    case KEY_W: case KEY_UP: case BTN_DPAD_UP: up = 1; break;
    case KEY_S: case KEY_DOWN: case BTN_DPAD_DOWN: down = 1; break;
    case KEY_ESC: case BTN_START: case BTN_EAST: exit_req = 1; break;
    default: break;
    }
}

static void pump(int wait_ms)
{
    struct pollfd p[16];
    int i;
    for (i = 0; i < dev_cnt; i++) { p[i].fd = devs[i]; p[i].events = POLLIN; }
    int r = poll(p, dev_cnt, wait_ms);
    if (r <= 0) return;
    for (i = 0; i < dev_cnt; i++) {
        if (!(p[i].revents & POLLIN)) continue;
        struct input_event ev;
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY) handle_key(ev.code, ev.value);
            else if (ev.type == EV_ABS) {
                if (ev.code == ABS_Y || ev.code == ABS_HAT0Y) {
                    if (ev.value < -12000) up = 1;
                    if (ev.value > 12000) down = 1;
                }
            }
        }
    }
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    int S;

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

    S = W >= 1600 ? 2 : 1;
    open_inputs();

    int pad = 40 * S;
    int field_top = 80 * S;
    int field_h = H - field_top - pad;
    int pw = 16 * S;             /* ширина ракетки */
    int ph = 110 * S;            /* высота ракетки */
    int px1 = pad, px2 = W - pad - pw;
    double py1 = H / 2.0, py2 = H / 2.0;
    double bx = W / 2.0, by = H / 2.0, bvx = 420 * S, bvy = 260 * S;
    int bs = 14 * S;
    int score1 = 0, score2 = 0;

    double last = now_s();
    unsigned int green = 0x00a8ff50, white = 0x00f0f4f8, muted = 0x00405060;

    while (!quit_flag && !exit_req) {
        double t = now_s();
        double dt = t - last;
        if (dt > 0.05) dt = 0.05;
        last = t;

        pump(16);

        /* управление ракеткой игрока */
        double pspd = 900.0 * S * dt;
        if (up) { py1 -= pspd; }
        if (down) { py1 += pspd; }
        up = down = 0;
        if (py1 < field_top) py1 = field_top;
        if (py1 > field_top + field_h - ph) py1 = field_top + field_h - ph;

        /* ИИ правой ракетки: следит за мячом с ограничением скорости */
        double ai_spd = 520.0 * S * dt;
        double target = by - ph / 2.0;
        if (py2 < target - ai_spd) py2 += ai_spd;
        else if (py2 > target + ai_spd) py2 -= ai_spd;
        if (py2 < field_top) py2 = field_top;
        if (py2 > field_top + field_h - ph) py2 = field_top + field_h - ph;

        /* мяч */
        bx += bvx * dt;
        by += bvy * dt;
        if (by < field_top) { by = field_top; bvy = -bvy; }
        if (by > field_top + field_h - bs) { by = field_top + field_h - bs; bvy = -bvy; }

        /* отбитие ракетками */
        if (bx < px1 + pw && bx + bs > px1 && by + bs > py1 && by < py1 + ph && bvx < 0) {
            bvx = -bvx * 1.04;
            bvy += ((by + bs / 2.0) - (py1 + ph / 2.0)) * 6.0;
            bx = px1 + pw + 1;
        }
        if (bx + bs > px2 && bx < px2 + pw && by + bs > py2 && by < py2 + ph && bvx > 0) {
            bvx = -bvx * 1.04;
            bvy += ((by + bs / 2.0) - (py2 + ph / 2.0)) * 6.0;
            bx = px2 - bs - 1;
        }

        /* голы */
        if (bx < -bs) {
            score2++;
            bx = W / 2.0; by = H / 2.0; bvx = 420 * S; bvy = (rand() % 2 ? 260 : -260) * S;
        }
        if (bx > W + bs) {
            score1++;
            bx = W / 2.0; by = H / 2.0; bvx = -420 * S; bvy = (rand() % 2 ? 260 : -260) * S;
        }
        if (score1 >= 7 || score2 >= 7) break;

        /* отрисовка */
        rect(0, 0, W, H, 0x00060a10);
        rect(W / 2 - 1, field_top, 2, field_h, 0x00304050);
        rect(0, field_top - 2, W, 2, 0x00202c34);
        rect(0, field_top + field_h, W, 2, 0x00202c34);

        char sc1[16], sc2[16];
        snprintf(sc1, sizeof(sc1), "%d", score1);
        snprintf(sc2, sizeof(sc2), "%d", score2);
        text(W / 2 - 70 * S, 18 * S, sc1, white, 3 * S);
        text(W / 2 + 40 * S, 18 * S, sc2, white, 3 * S);
        text(W - 18 * 9 * S, H - 30 * S, "START=EXIT", muted, S);

        rect(px1, (int)py1, pw, ph, green);
        rect(px2, (int)py2, pw, ph, white);
        rect((int)bx, (int)by, bs, bs, white);
    }

    tilos_tty_graphics(0);
    munmap(fb, fbsize);
    close(fbfd);
    return 0;
}
