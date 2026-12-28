/* TilOS Gaming Edition - вывод логотипа в фреймбуфер (/dev/fb0).
 * Аргумент: сырой RGBX-файл (1920x1080, 4 байта на пиксель).
 * Масштабирует методом ближайшего соседа под текущее разрешение.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>

#define SRC_W 1920
#define SRC_H 1080

int main(int argc, char **argv)
{
    int fd, fbfd;
    struct fb_var_screeninfo vi;
    size_t src_size = (size_t)SRC_W * SRC_H * 4;
    unsigned char *src;
    ssize_t got;

    if (argc < 2)
        return 1;

    src = malloc(src_size);
    if (!src)
        return 1;
    fd = open(argv[1], O_RDONLY);
    if (fd < 0) { free(src); return 1; }
    got = read(fd, src, src_size);
    close(fd);
    if (got <= 0) { free(src); return 1; }

    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) { free(src); return 1; }
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) { close(fbfd); free(src); return 1; }

    if (vi.bits_per_pixel == 32) {
        size_t fb_size = (size_t)vi.xres * vi.yres * 4;
        unsigned char *fb = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
        if (fb != MAP_FAILED) {
            unsigned int x, y;
            for (y = 0; y < vi.yres; y++) {
                unsigned int sy = (unsigned int)((unsigned long long)y * SRC_H / vi.yres);
                unsigned int *dst = (unsigned int *)(fb + (size_t)y * vi.xres * 4);
                const unsigned int *srow = (const unsigned int *)(src + (size_t)sy * SRC_W * 4);
                for (x = 0; x < vi.xres; x++) {
                    unsigned int sx = (unsigned int)((unsigned long long)x * SRC_W / vi.xres);
                    unsigned int p = srow[sx];
                    /* RGBX -> XRGB (B,G,R,X в памяти little-endian) */
                    dst[x] = (p & 0x00FFFFFFu);
                }
            }
            munmap(fb, fb_size);
        }
    }
    close(fbfd);
    free(src);
    return 0;
}
