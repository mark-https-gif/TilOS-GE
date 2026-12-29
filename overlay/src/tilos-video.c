/* TilOS Video — видеоплеер TilOS Gaming Edition.
 * Декодирует видео через ffmpeg (pipe, rawvideo rgb24) и рисует кадры
 * во фреймбуфер. Звук пока не выводится. Выход: Start / Esc.
 * Использование: tilos-video <файл>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <time.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_console.h"

static unsigned char *fb;
static int W, H, STRIDE, BPP;
static int devs[16], dev_cnt;
static volatile sig_atomic_t quit_flag;
static void on_sig(int s) { (void)s; quit_flag = 1; }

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

static int exit_pressed(void)
{
    int i, hit = 0;
    for (i = 0; i < dev_cnt; i++) {
        struct input_event ev;
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY && ev.value == 1) {
                if (ev.code == KEY_ESC || ev.code == KEY_Q || ev.code == BTN_START || ev.code == BTN_EAST)
                    hit = 1;
            }
        }
    }
    return hit;
}

int main(int argc, char **argv)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    char cmd[1400];
    FILE *pipe;
    unsigned char *frame;
    size_t fsz;
    double fps = 15.0;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    tilos_tty_enter();

    if (argc < 2) { fprintf(stderr, "usage: tilos-video <file>\n"); return 1; }

    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) return 1;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) return 1;
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) return 1;
    W = vi.xres; H = vi.yres; BPP = vi.bits_per_pixel; STRIDE = fi.line_length;
    size_t fbsize = (size_t)STRIDE * H;
    fb = mmap(NULL, fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) return 1;

    open_inputs();

    int vw = W & ~1, vh = H & ~1;
    snprintf(cmd, sizeof(cmd),
             "ffmpeg -v quiet -nostdin -i '%s' -an -vf scale=%d:%d -r 15 -f rawvideo -pix_fmt rgb24 - 2>/dev/null",
             argv[1], vw, vh);
    pipe = popen(cmd, "r");
    if (!pipe) { fprintf(stderr, "tilos-video: cannot start ffmpeg\n"); return 1; }

    fsz = (size_t)vw * vh * 3;
    frame = malloc(fsz);
    if (!frame) return 1;

    struct timespec tf = { 0, (long)(1e9 / fps) };
    for (;;) {
        size_t got = 0;
        while (got < fsz) {
            size_t r = fread(frame + got, 1, fsz - got, pipe);
            if (r == 0) break;
            got += r;
        }
        if (got < fsz || quit_flag) break;

        if (BPP == 32) {
            int y, x;
            for (y = 0; y < vh; y++) {
                unsigned int *dst = (unsigned int *)(fb + (size_t)y * STRIDE);
                const unsigned char *src = frame + (size_t)y * vw * 3;
                for (x = 0; x < vw; x++) {
                    unsigned int r = src[x * 3], g = src[x * 3 + 1], b = src[x * 3 + 2];
                    dst[x] = (r << 16) | (g << 8) | b;
                }
            }
        }

        if (exit_pressed()) break;
        nanosleep(&tf, NULL);
    }

    pclose(pipe);
    free(frame);
    tilos_tty_graphics(0);
    munmap(fb, fbsize);
    close(fbfd);
    return 0;
}
