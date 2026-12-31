/* TilOS Gaming Edition - анимированный экран загрузки (framebuffer /dev/fb0).
 * Тёмно-сине-чёрный фон с виньеткой, пульсирующее свечение по центру,
 * логотип "TilOS" + молния с лёгким «дыханием» (покачивание и яркость),
 * круговой спиннер-волна из блоков вокруг логотипа, подпись TITEL внизу.
 * Всё рисуется кодом (без картинок). Запускается из /init в фоне на время
 * загрузки и убивается (SIGTERM) перед запуском установщика/UI.
 * Сборка: gcc -O2 -static -I patches/linux/kernel -o tilos-bootanim tilos-bootanim.c -lm
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

#include "tilos_panic_assets.h"

#define PI 3.14159265358979323846

static volatile sig_atomic_t stop_flag;
static void on_sig(int s) { (void)s; stop_flag = 1; }

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int FW, FH, FSTRIDE;
static unsigned char *FB;

static inline void fplot(int x, int y, unsigned int c)
{
    if (x < 0 || y < 0 || x >= FW || y >= FH) return;
    ((unsigned int *)(FB + (size_t)y * FSTRIDE))[x] = c;
}

static void frect(int x, int y, int w, int h, unsigned int c)
{
    int i, j;
    for (j = 0; j < h; j++)
        for (i = 0; i < w; i++)
            fplot(x + i, y + j, c);
}

static inline unsigned int pack(int r, int g, int b)
{
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (r < 0) r = 0;
    if (g < 0) g = 0;
    if (b < 0) b = 0;
    return ((unsigned int)r << 16) | ((unsigned int)g << 8) | (unsigned int)b;
}

/* ------------------------------ спрайт логотипа */
struct sprite { int w, h, ax, ay; unsigned int *px; }; /* 0 = прозрачный */

static void spr_set(struct sprite *s, int x, int y, unsigned int c)
{
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    s->px[(size_t)y * s->w + x] = c & 0x00ffffffu;
}

static int text_len(const char *t, int sc) { return (int)strlen(t) * 9 * sc; }

static void spr_text(struct sprite *s, int x, int y, const char *t, int sc, unsigned int col)
{
    while (*t) {
        unsigned char ch = (unsigned char)*t++;
        const unsigned char *g;
        int gx, gy;
        if (ch < 32 || ch > 126) continue;
        g = tilos_font8x16[ch - 32];
        for (gy = 0; gy < 16; gy++)
            for (gx = 0; gx < 8; gx++)
                if (g[gy] & (1 << (7 - gx))) {
                    int px, py;
                    for (py = 0; py < sc; py++)
                        for (px = 0; px < sc; px++)
                            spr_set(s, x + gx * sc + px, y + gy * sc + py, col);
                }
        x += 9 * sc;
    }
}

/* заливка полигона (тест «луч вправо») */
static void spr_poly(struct sprite *s, const float *pts, int n, int ox, int oy,
                     float sx, float sy, unsigned int col)
{
    int x0 = 1 << 30, x1 = -(1 << 30), y0 = 1 << 30, y1 = -(1 << 30);
    int i, j, x, y;
    for (i = 0; i < n; i++) {
        int px = ox + (int)(pts[2 * i] * sx);
        int py = oy + (int)(pts[2 * i + 1] * sy);
        if (px < x0) x0 = px;
        if (px > x1) x1 = px;
        if (py < y0) y0 = py;
        if (py > y1) y1 = py;
    }
    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            int inside = 0;
            for (i = 0, j = n - 1; i < n; j = i++) {
                float xi = ox + pts[2 * i] * sx, yi = oy + pts[2 * i + 1] * sy;
                float xj = ox + pts[2 * j] * sx, yj = oy + pts[2 * j + 1] * sy;
                if (((yi > y) != (yj > y)) &&
                    (x < (xj - xi) * (y - yi) / (yj - yi) + xi))
                    inside = !inside;
            }
            if (inside) spr_set(s, x, y, col);
        }
    }
}

static void build_sprite(struct sprite *sp, int W, int H)
{
    const char *t = "TilOS";
    const char *sub = "GAMING EDITION";
    static const float bolt[] = {
        0.66f, 0.00f,  0.08f, 0.58f,  0.40f, 0.58f,  0.18f, 1.00f,
        0.92f, 0.40f,  0.56f, 0.40f,  0.84f, 0.00f
    };
    int sc = (W + 110) / 220;          /* масштаб букв TilOS: 1280 -> 6 */
    int sc2, tw, th, bw, bh, gap, subw, subh, gap2;
    (void)H;
    if (sc < 3) sc = 3;
    sc2 = (sc + 1) / 3;
    if (sc2 < 1) sc2 = 1;

    tw = text_len(t, sc);
    th = 16 * sc;
    bh = (int)(th * 1.10f);
    bw = (int)(bh * 0.62f);
    gap = (int)(th * 0.16f);
    subw = text_len(sub, sc2);
    subh = 16 * sc2;
    gap2 = (int)(th * 0.20f);

    sp->w = tw + gap + bw;
    sp->h = th + gap2 + subh;
    sp->px = calloc((size_t)sp->w * sp->h, sizeof(unsigned int));
    sp->ax = tw / 2;       /* якорь по центру текста TilOS */
    sp->ay = th / 2;
    if (!sp->px) return;

    spr_text(sp, 0, 0, t, sc, 0x00cdf6c8u);
    /* молния справа от текста */
    spr_poly(sp, bolt, 7, tw + gap, (th - bh) / 2, (float)bw, (float)bh, 0x00a8ff50u);
    /* подпись GAMING EDITION по центру */
    spr_text(sp, (sp->w - subw) / 2, th + gap2, sub, sc2, 0x008fb5a8u);
}

/* ------------------------------ фон и маска свечения */
static unsigned int *BG;          /* фон (XRGB) */
static unsigned char *GLOW;       /* маска свечения (0..255 на пиксель) */
static int GX0, GY0, GX1, GY1;

static void build_bg(int W, int H, int cx, int cy)
{
    int x, y;
    BG = malloc((size_t)W * H * sizeof(unsigned int));
    GLOW = calloc((size_t)W * H, 1);
    if (!BG || !GLOW) return;
    for (y = 0; y < H; y++) {
        float fy = (float)y / (H > 1 ? H - 1 : 1);
        for (x = 0; x < W; x++) {
            float dx = (float)(x - W / 2) / (W / 2 + 1);
            float dy = (float)(y - H / 2) / (H / 2 + 1);
            float d = sqrtf(dx * dx + dy * dy * 0.6f);
            float vig = 1.0f - 0.38f * (d > 1.0f ? 1.0f : d);
            /* тёмно-синий градиент: сверху почти чёрный -> внизу глубже синий */
            int r = (int)((4.0f + 6.0f * fy) * vig);
            int g = (int)((7.0f + 9.0f * fy) * vig);
            int b = (int)((14.0f + 18.0f * fy) * vig);
            BG[y * W + x] = pack(r, g, b);
        }
    }
    /* маска свечения вокруг логотипа (гаусс) */
    {
        float sg = H * 0.30f;
        float sg2 = 2.0f * sg * sg;
        GX0 = W; GY0 = H; GX1 = 0; GY1 = 0;
        for (y = 0; y < H; y++) {
            for (x = 0; x < W; x++) {
                float ddx = (float)(x - cx), ddy = (float)(y - cy);
                float q = (ddx * ddx + ddy * ddy) / sg2;
                if (q < 3.0f) {
                    float v = expf(-q);
                    int iv = (int)(v * 255.0f);
                    if (iv > 255) iv = 255;
                    if (iv < 0) iv = 0;
                    GLOW[y * W + x] = (unsigned char)iv;
                    if (x < GX0) GX0 = x;
                    if (x > GX1) GX1 = x;
                    if (y < GY0) GY0 = y;
                    if (y > GY1) GY1 = y;
                }
            }
        }
    }
}

int main(int argc, char **argv)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    struct sprite sp;
    int cx, cy, ring_r, i;
    double t0, t;
    const int N = 44;
    int bsz;

    (void)argc; (void)argv;
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) return 1;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) { close(fbfd); return 1; }
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) { close(fbfd); return 1; }
    if (vi.bits_per_pixel != 32) { close(fbfd); return 1; }
    FW = vi.xres; FH = vi.yres; FSTRIDE = fi.line_length;
    {
        size_t sz = (size_t)FSTRIDE * FH;
        FB = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
        if (FB == MAP_FAILED) { close(fbfd); return 1; }
    }

    cx = FW / 2;
    cy = (int)(FH * 0.45f);
    ring_r = (int)(FH * 0.34f);
    if (ring_r > (int)(FW * 0.36f)) ring_r = (int)(FW * 0.36f);
    bsz = FH / 110;
    if (bsz < 5) bsz = 5;
    if (bsz > 14) bsz = 14;

    build_bg(FW, FH, cx, cy);
    build_sprite(&sp, FW, FH);
    if (!BG || !GLOW || !sp.px) {
        munmap(FB, (size_t)FSTRIDE * FH);
        close(fbfd);
        return 1;
    }

    t0 = now_s();
    while (!stop_flag) {
        double c1;
        int bob, x, y;
        t = now_s() - t0;

        /* 1) фон + пульсирующее свечение */
        {
            int amp = (int)(255.0 * (0.35 + 0.65 * (0.5 + 0.5 * sin(t * 1.9))));
            int gx, gy;
            for (y = 0; y < FH; y++)
                memcpy(FB + (size_t)y * FSTRIDE, BG + (size_t)y * FW, (size_t)FW * 4);
            for (gy = GY0; gy <= GY1; gy++) {
                unsigned int *row = (unsigned int *)(FB + (size_t)gy * FSTRIDE);
                const unsigned char *grow = GLOW + (size_t)gy * FW;
                for (gx = GX0; gx <= GX1; gx++) {
                    int gm = grow[gx];
                    int a, p;
                    if (!gm) continue;
                    a = (gm * amp) >> 8;          /* 0..255 */
                    p = row[gx];
                    row[gx] = pack(
                        ((p >> 16) & 255) + ((a * 16) >> 8),
                        ((p >> 8) & 255) + ((a * 78) >> 8),
                        (p & 255) + ((a * 62) >> 8));
                }
            }
        }

        /* 2) круговой спиннер-волна из блоков вокруг логотипа */
        {
            double phase = t * 0.30;
            for (i = 0; i < N; i++) {
                double a = 2.0 * PI * i / N;
                double px = cx + ring_r * cos(a);
                double py = cy + ring_r * sin(a);
                double d = (double)i / N - phase;
                int bx, by, sz;
                double b;
                unsigned int col;
                while (d < 0) d += 1.0;
                while (d >= 1.0) d -= 1.0;
                b = pow(1.0 - d, 3.2);   /* яркий «хвост» за головой волны */
                col = pack(20 + (int)((168 - 20) * b),
                           28 + (int)((255 - 28) * b),
                           46 + (int)((80 - 46) * b));
                sz = bsz - (b > 0.6 ? 0 : 1);
                bx = (int)(px + 0.5) - sz / 2;
                by = (int)(py + 0.5) - sz / 2;
                frect(bx, by, sz, sz, col);
            }
        }

        /* 3) логотип: лёгкое «дыхание» (покачивание + яркость) */
        bob = (int)lround(sin(t * 1.35) * 3.0);
        c1 = 0.84 + 0.16 * (0.5 + 0.5 * sin(t * 2.2));
        {
            int ox = cx - sp.ax, oy = cy - sp.ay + bob;
            for (y = 0; y < sp.h; y++) {
                const unsigned int *srow = sp.px + (size_t)y * sp.w;
                unsigned int *drow;
                int dy = oy + y;
                if (dy < 0 || dy >= FH) continue;
                drow = (unsigned int *)(FB + (size_t)dy * FSTRIDE);
                for (x = 0; x < sp.w; x++) {
                    unsigned int p = srow[x];
                    int dx = ox + x;
                    if (!p || dx < 0 || dx >= FW) continue;
                    drow[dx] = pack((int)(((p >> 16) & 255) * c1),
                                    (int)(((p >> 8) & 255) * c1),
                                    (int)((p & 255) * c1));
                }
            }
        }

        /* 4) маленькая подпись TITEL внизу */
        {
            const char *tl = "TITEL";
            int sc = (FH >= 1000) ? 3 : 2;
            int tw = text_len(tl, sc);
            int tx = (FW - tw) / 2, ty = FH - 16 * sc - 14 * sc;
            while (*tl) {
                unsigned char ch = (unsigned char)*tl++;
                const unsigned char *g;
                int gx, gy;
                if (ch < 32 || ch > 126) continue;
                g = tilos_font8x16[ch - 32];
                for (gy = 0; gy < 16; gy++)
                    for (gx = 0; gx < 8; gx++)
                        if (g[gy] & (1 << (7 - gx)))
                            frect(tx + gx * sc, ty + gy * sc, sc, sc, 0x00506278u);
                tx += 9 * sc;
            }
        }

        usleep(33000); /* ~30 fps */
    }

    munmap(FB, (size_t)FSTRIDE * FH);
    close(fbfd);
    free(sp.px);
    free(BG);
    free(GLOW);
    return 0;
}
