/* TilOS Browser — мини-браузер TilOS Gaming Edition.
 *
 * Текстовый браузер на framebuffer: экранная клавиатура (геймпад/клавиатура),
 * HTTP-загрузка по TCP (DNS вручную через UDP 53, HTTPS пока не поддерживается),
 * упрощённый разбор HTML в текст с переносом строк, прокрутка.
 * Управление: D-Pad/стик — выбор, A — нажать, B/Backspace — назад,
 * START (геймпад) или Esc (клавиатура) — выход.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_panic_assets.h"
#include "tilos_console.h"

static unsigned char *fb;
static int W, H, STRIDE, BPP, S;
static int devs[16], dev_cnt;
static volatile sig_atomic_t quit_flag;
static void on_sig(int s) { (void)s; quit_flag = 1; }

/* ---------------------------------------------------------- fb/text */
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
static void text_n(int x, int y, const char *s, int maxch, unsigned int c)
{
    int i;
    for (i = 0; i < maxch && s[i]; i++) { glyph(x, y, s[i], c); x += 9 * S; }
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
                case KEY_BACKSPACE: case BTN_EAST: return K_BACK;
                case KEY_ESC: case BTN_START: return K_EXIT;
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

/* ---------------------------------------------------------- DNS + HTTP */
static int resolve_host(const char *host, unsigned char ip[4])
{
    struct in_addr a;
    if (inet_aton(host, &a)) { memcpy(ip, &a.s_addr, 4); return 0; }

    const char *servers[3] = { "1.1.1.1", "8.8.8.8", "8.8.4.4" };
    int si;
    for (si = 0; si < 3; si++) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) continue;
        unsigned char pkt[512];
        int len = 0, i;
        memset(pkt, 0, sizeof(pkt));
        unsigned short id = 0x1234;
        pkt[0] = id >> 8; pkt[1] = id & 0xff; pkt[2] = 0x01; pkt[5] = 1;
        len = 12;
        const char *dot = host;
        while (*dot) {
            const char *e = strchr(dot, '.');
            int l = e ? (int)(e - dot) : (int)strlen(dot);
            if (l <= 0 || l > 63 || len + l + 2 > 500) break;
            pkt[len++] = (unsigned char)l;
            memcpy(pkt + len, dot, l); len += l;
            dot += l;
            if (*dot == '.') dot++;
        }
        pkt[len++] = 0;
        pkt[len++] = 0; pkt[len++] = 1; /* A */
        pkt[len++] = 0; pkt[len++] = 1; /* IN */

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        inet_pton(AF_INET, servers[si], &sa.sin_addr);
        if (sendto(fd, pkt, len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); continue; }

        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, 1500) <= 0) { close(fd); continue; }
        unsigned char resp[512];
        int rn = recv(fd, resp, sizeof(resp), 0);
        close(fd);
        if (rn < 12) continue;

        /* пропустить вопрос */
        int p = 12;
        while (p < rn && resp[p] != 0) p += resp[p] + 1;
        p += 5;
        int qd = (resp[4] << 8) | resp[5];
        (void)qd;
        int an = (resp[6] << 8) | resp[7];
        for (i = 0; i < an && p + 12 <= rn; i++) {
            if ((resp[p] & 0xc0) == 0xc0) p += 2;
            else { while (p < rn && resp[p]) p += resp[p] + 1; p++; }
            if (p + 10 > rn) break;
            int type = (resp[p] << 8) | resp[p + 1];
            int rdlen = (resp[p + 8] << 8) | resp[p + 9];
            p += 10;
            if (type == 1 && rdlen == 4) {
                memcpy(ip, resp + p, 4);
                return 0;
            }
            p += rdlen;
        }
    }
    return -1;
}

static char page[256 * 1024];
static int page_len;

static int http_get(const char *url)
{
    char host[128] = {0}, path[256] = "/";
    int port = 80;
    const char *p = url;

    if (strncmp(p, "http://", 7) != 0) return -1;
    p += 7;
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    if (colon && (!slash || colon < slash)) {
        int l = (int)(colon - p);
        if (l >= (int)sizeof(host)) l = sizeof(host) - 1;
        memcpy(host, p, l);
        port = atoi(colon + 1);
        if (slash) snprintf(path, sizeof(path), "%s", slash);
    } else if (slash) {
        int l = (int)(slash - p);
        if (l >= (int)sizeof(host)) l = sizeof(host) - 1;
        memcpy(host, p, l);
        snprintf(path, sizeof(path), "%s", slash);
    } else {
        snprintf(host, sizeof(host), "%s", p);
    }
    if (!host[0]) return -1;

    unsigned char ip[4];
    if (resolve_host(host, ip) != 0) return -2;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -3;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    memcpy(&sa.sin_addr, ip, 4);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -3; }

    char req[512];
    int rl = snprintf(req, sizeof(req),
        "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: TilOS-Browser/0.1\r\nConnection: close\r\n\r\n",
        path, host);
    if (write(fd, req, rl) < 0) { close(fd); return -3; }

    page_len = 0;
    for (;;) {
        int r = read(fd, page + page_len, sizeof(page) - 1 - page_len);
        if (r <= 0) break;
        page_len += r;
        if (page_len >= (int)sizeof(page) - 1) break;
    }
    close(fd);
    page[page_len] = 0;
    return 0;
}

/* ---------------------------------------------------------- html -> text */
#define MAX_LINES 220
#define LINE_LEN 150
static char lines[MAX_LINES][LINE_LEN];
static int line_count;
static int max_chars;

static void push_line(char *cur, int *clen)
{
    if (*clen == 0) return;
    if (line_count < MAX_LINES) {
        cur[*clen] = 0;
        snprintf(lines[line_count], LINE_LEN, "%s", cur);
        line_count++;
    }
    *clen = 0;
}

static void wrap_add(char *cur, int *clen, char ch)
{
    if (ch == '\n') { push_line(cur, clen); return; }
    if (*clen == 0 && ch == ' ') return;
    if (*clen == 0 && (ch == ' ' || ch == '\r')) return;
    if (*clen >= max_chars) {
        push_line(cur, clen);
        if (ch == ' ') return;
    }
    cur[(*clen)++] = ch;
}

static void html_to_text(const char *html, int len)
{
    int i = 0;
    char cur[LINE_LEN];
    int clen = 0;
    int in_tag = 0;

    line_count = 0;
    while (i < len) {
        char c = html[i];
        if (c == '<') {
            if (strncasecmp(html + i, "<script", 7) == 0 || strncasecmp(html + i, "<style", 6) == 0) {
                const char *closing = strncasecmp(html + i, "<style", 6) == 0 ? "</style" : "</script";
                const char *e = strcasestr(html + i, closing);
                if (!e) break;
                i = (int)(e - html);
                in_tag = 0;
                continue;
            }
            if (strncasecmp(html + i, "<br", 3) == 0 || strncasecmp(html + i, "<p", 2) == 0 ||
                strncasecmp(html + i, "<div", 4) == 0 || strncasecmp(html + i, "<li", 3) == 0 ||
                strncasecmp(html + i, "<h1", 3) == 0 || strncasecmp(html + i, "<h2", 3) == 0 ||
                strncasecmp(html + i, "<h3", 3) == 0 || strncasecmp(html + i, "<tr", 3) == 0)
                wrap_add(cur, &clen, '\n');
            in_tag = 1;
            i++;
            continue;
        }
        if (in_tag) {
            if (c == '>') in_tag = 0;
            i++;
            continue;
        }
        if (c == '&') {
            if (strncmp(html + i, "&amp;", 5) == 0) { wrap_add(cur, &clen, '&'); i += 5; continue; }
            if (strncmp(html + i, "&lt;", 4) == 0) { wrap_add(cur, &clen, '<'); i += 4; continue; }
            if (strncmp(html + i, "&gt;", 4) == 0) { wrap_add(cur, &clen, '>'); i += 4; continue; }
            if (strncmp(html + i, "&quot;", 6) == 0) { wrap_add(cur, &clen, '"'); i += 6; continue; }
            if (strncmp(html + i, "&#39;", 5) == 0) { wrap_add(cur, &clen, '\''); i += 5; continue; }
            if (strncmp(html + i, "&nbsp;", 6) == 0) { wrap_add(cur, &clen, ' '); i += 6; continue; }
            i++;
            continue;
        }
        if (c == '\r') { i++; continue; }
        if (c == '\t') c = ' ';
        wrap_add(cur, &clen, c);
        i++;
    }
    push_line(cur, &clen);
}

/* ---------------------------------------------------------- UI */
static const char *kb_rows[5] = {
    "1234567890",
    "qwertyuiop",
    "asdfghjkl:",
    "zxcvbnm._/",
    "[SPACE][DEL][GO]"
};
static const int kb_len[5] = { 10, 10, 10, 10, 3 };

static const char *kb_special[3] = { "SPACE", "DEL", "GO" };

static char url[128] = "http://example.com/";
static int kb_row = 4, kb_col = 2;      /* по умолчанию выбран GO */
static int text_scroll = 0;
static int view_page = 0;
static char status_msg[64];

static unsigned int C_BG = 0x00060a10;
static unsigned int C_BAR = 0x000a0e14;
static unsigned int C_GREEN = 0x00a8ff50;
static unsigned int C_WHITE = 0x00f0f4f8;
static unsigned int C_MUTED = 0x0090a0b0;
static unsigned int C_PANEL = 0x00121820;

static void draw_kb(void)
{
    int y, i, x;
    rect(0, 0, W, H, C_BG);
    rect(0, 0, W, 40 * S, C_BAR);
    text(12 * S, 12 * S, "TilOS BROWSER", C_GREEN);
    text(W - 12 * S - 14 * 9 * S, 12 * S, "ESC/START=EXIT", C_MUTED);

    /* строка URL */
    rect(12 * S, 52 * S, W - 24 * S, 34 * S, C_PANEL);
    frame(12 * S, 52 * S, W - 24 * S, 34 * S, S, C_GREEN);
    int maxc = (W - 40 * S) / (9 * S);
    int ulen = (int)strlen(url);
    if (ulen > maxc) maxc = ulen > maxc ? maxc : maxc;
    text(20 * S, 60 * S, ulen > maxc ? url + (ulen - maxc) : url, C_WHITE);

    /* клавиатура */
    int kw = 42 * S, kh = 40 * S, gap = 4 * S;
    int total_h = 5 * (kh + gap);
    int y0 = H - total_h - 46 * S;
    for (y = 0; y < 5; y++) {
        int rowlen = kb_len[y];
        int total_w = rowlen * kw + (rowlen - 1) * gap;
        int x0 = (W - total_w) / 2;
        for (i = 0; i < rowlen; i++) {
            int sel = (y == kb_row && i == kb_col);
            int kx = x0 + i * (kw + gap), ky = y0 + y * (kh + gap);
            rect(kx, ky, kw, kh, sel ? C_GREEN : C_PANEL);
            frame(kx, ky, kw, kh, S, sel ? C_WHITE : 0x00262e38);
            if (y < 4) {
                char ch = kb_rows[y][i];
                char s2[2] = { ch, 0 };
                text(kx + (kw - 9 * S) / 2, ky + (kh - 16 * S) / 2, s2, sel ? 0x00060a10 : C_WHITE);
            } else {
                const char *lab = kb_special[i];
                int lw = (int)strlen(lab) * 9 * S;
                text(kx + (kw - lw) / 2, ky + (kh - 16 * S) / 2, lab, sel ? 0x00060a10 : C_WHITE);
            }
        }
    }
    if (status_msg[0]) text(12 * S, H - 30 * S, status_msg, C_MUTED);
}

static void draw_page(void)
{
    int i, rows;
    rect(0, 0, W, H, C_BG);
    rect(0, 0, W, 40 * S, C_BAR);
    text(12 * S, 12 * S, "TilOS BROWSER", C_GREEN);
    text(12 * S + 18 * 9 * S, 12 * S, url, C_MUTED);
    rect(0, 40 * S, W, 2, 0x00203030);

    rows = (H - 90 * S) / (18 * S);
    if (rows < 1) rows = 1;
    int maxc = (W - 24 * S) / (9 * S);
    for (i = 0; i < rows && text_scroll + i < line_count; i++) {
        const char *l = lines[text_scroll + i];
        int ll = (int)strlen(l);
        text(12 * S, 50 * S + i * 18 * S, ll > maxc ? l : l, C_WHITE);
    }
    rect(0, H - 34 * S, W, 34 * S, C_BAR);
    char foot[96];
    snprintf(foot, sizeof(foot), "UP/DOWN SCROLL   B - NEW URL   ESC/START - EXIT   %d/%d",
             text_scroll + 1, line_count);
    text(12 * S, H - 26 * S, foot, C_MUTED);
}

static void do_load(void)
{
    if (strncmp(url, "https://", 8) == 0) {
        snprintf(status_msg, sizeof(status_msg), "HTTPS not supported, use http://");
        return;
    }
    snprintf(status_msg, sizeof(status_msg), "loading...");
    draw_kb();
    int r = http_get(url);
    if (r == -1) { snprintf(status_msg, sizeof(status_msg), "bad URL (need http://...)"); return; }
    if (r == -2) { snprintf(status_msg, sizeof(status_msg), "DNS error (no network / Wi-Fi?)"); return; }
    if (r == -3) { snprintf(status_msg, sizeof(status_msg), "connect error (no network?)"); return; }

    int hdr = 0;
    while (hdr + 4 < page_len && !(page[hdr] == '\r' && page[hdr+1] == '\n' && page[hdr+2] == '\r' && page[hdr+3] == '\n'))
        hdr++;
    hdr += 4;
    if (hdr > page_len) hdr = page_len;
    max_chars = (W - 24 * S) / (9 * S);
    if (max_chars > LINE_LEN - 2) max_chars = LINE_LEN - 2;
    html_to_text(page + hdr, page_len - hdr);
    text_scroll = 0;
    view_page = 1;
    status_msg[0] = 0;
    draw_page();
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
    draw_kb();

    while (!quit_flag) {
        int k = next_key();
        if (k == K_NONE) continue;
        if (k == K_EXIT) break;

        if (!view_page) {
            if (k == K_LEFT) { if (kb_col > 0) kb_col--; }
            else if (k == K_RIGHT) { if (kb_col < kb_len[kb_row] - 1) kb_col++; }
            else if (k == K_UP) { if (kb_row > 0) { kb_row--; if (kb_col > kb_len[kb_row] - 1) kb_col = kb_len[kb_row] - 1; } }
            else if (k == K_DOWN) { if (kb_row < 4) { kb_row++; if (kb_col > kb_len[kb_row] - 1) kb_col = kb_len[kb_row] - 1; } }
            else if (k == K_OK) {
                if (kb_row == 4) {
                    if (kb_col == 0) { if (strlen(url) < sizeof(url) - 2) strcat(url, " "); }
                    else if (kb_col == 1) { size_t l = strlen(url); if (l > 0) url[l - 1] = 0; }
                    else if (kb_col == 2) { do_load(); continue; }
                } else {
                    size_t l = strlen(url);
                    if (l < sizeof(url) - 2) { url[l] = kb_rows[kb_row][kb_col]; url[l + 1] = 0; }
                }
            } else if (k == K_BACK) {
                size_t l = strlen(url);
                if (l > 0) url[l - 1] = 0;
            }
            draw_kb();
        } else {
            int rows = (H - 90 * S) / (18 * S);
            if (k == K_UP) text_scroll = text_scroll > 0 ? text_scroll - 1 : 0;
            else if (k == K_DOWN) text_scroll = (text_scroll + 1 < line_count - rows) ? text_scroll + 1 : (line_count > rows ? line_count - rows : 0);
            else if (k == K_BACK) { view_page = 0; status_msg[0] = 0; draw_kb(); continue; }
            draw_page();
        }
    }

    tilos_tty_graphics(0);
    munmap(fb, fbsize);
    close(fbfd);
    return 0;
}
