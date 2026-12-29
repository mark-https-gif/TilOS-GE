/* TilOS Gaming Edition — показать текстовый лог на framebuffer'е.
 * Используется tilos-x11 при ошибках Xorg/Unity: пишет последние строки
 * файла прямо в /dev/fb0 шрифтом 8x16 и держит на экране N секунд.
 * Использование: tilos-showlog <file> [seconds]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

#include "tilos_panic_assets.h"

static unsigned char *fb;
static int W, H, STRIDE, BPP;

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
    for (j = 0; j < h; j++)
        for (i = 0; i < w; i++)
            px(x + i, y + j, c);
}

static void glyph(int x, int y, unsigned char ch, unsigned int c)
{
    const unsigned char *g;
    int gx, gy;
    if (ch < 32 || ch > 126) ch = '?';
    g = tilos_font8x16[ch - 32];
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx)))
                px(x + gx, y + gy, c);
}

int main(int argc, char **argv)
{
    int fbfd, secs = 8, n, lines = 0, maxlines, i;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    char *buf;
    char *starts[64];
    int lens[64];

    if (argc < 2) return 1;
    if (argc > 2) secs = atoi(argv[2]);
    if (secs < 1) secs = 1;

    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) return 1;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) return 1;
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) return 1;
    W = vi.xres; H = vi.yres; BPP = vi.bits_per_pixel; STRIDE = fi.line_length;
    size_t fbsize = (size_t)STRIDE * H;
    fb = mmap(NULL, fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) return 1;

    rect(0, 0, W, H, 0x00000000);

    buf = malloc(131072);
    if (!buf) return 1;
    n = 0;
    {
        int fd = open(argv[1], O_RDONLY);
        if (fd >= 0) {
            n = (int)read(fd, buf, 131071);
            close(fd);
        }
    }
    if (n < 0) n = 0;
    buf[n] = 0;

    maxlines = (H - 24) / 18;
    if (maxlines > 64) maxlines = 64;
    /* разбиваем на строки, берём последние maxlines */
    starts[0] = buf; lens[0] = 0; lines = 1;
    for (i = 0; i < n && lines < 64; i++) {
        if (buf[i] == '\n') {
            lens[lines - 1] = (int)(&buf[i] - starts[lines - 1]);
            starts[lines] = &buf[i + 1];
            lens[lines] = 0;
            lines++;
        }
    }
    lens[lines - 1] = (int)(&buf[n] - starts[lines - 1]);
    {
        int first = lines > maxlines ? lines - maxlines : 0;
        int y = 12;
        for (i = first; i < lines; i++) {
            int x = 12, j;
            int maxch = (W - 24) / 9;
            int len = lens[i];
            if (len > maxch) len = maxch;
            for (j = 0; j < len; j++) {
                unsigned char ch = (unsigned char)starts[i][j];
                if (ch == '\r' || ch == '\t') ch = ' ';
                glyph(x, y, ch, 0x00f0f4f8);
                x += 9;
            }
            y += 18;
        }
    }

    sleep(secs);
    munmap(fb, fbsize);
    close(fbfd);
    free(buf);
    return 0;
}
