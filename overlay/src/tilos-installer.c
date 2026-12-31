/* TilOS Gaming Edition - установщик (общий fb-движок).
 *
 * Один движок, два «скина»:
 *   tilos-installer        -> графический интерфейс (плитки, панели);
 *   tilos-installer --text -> «рисованный» консольный вариант (терминал-стиль,
 *                             цветная шкала, кириллица на framebuffer).
 *
 * Шаги: язык RU/EN -> часовой пояс -> сеть (DHCP / Wi-Fi / пропустить) ->
 * обновления (проверка связи + статус, UPDATES-FORMAT.md) -> режим ->
 * выбор диска/раздела -> подтверждение (по умолчанию «Отмена», чтобы
 * случайно не стереть диск) -> установка со «цветной шкалой».
 *
 * Рисует всё в /dev/fb0, клавиатура/геймпад читаются из /dev/input/event*.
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

struct target { char dev[32]; char name[32]; long mb; int is_part; };
static struct target targets[MAX_DEV];
static int ntargets, sel;

enum { ST_LANG = 0, ST_TZ, ST_NET, ST_UPDATE, ST_MODE, ST_LIST, ST_CONFIRM,
       ST_RUN, ST_OK, ST_ERR };
static int state = ST_LANG;
static int text_mode = 0;         /* --text: рисованный консольный вариант */
static int lang = 0;              /* 0 = English, 1 = Русский */
static int tz_sel = 0;
static int mode_sel = 0;          /* 0 = alongside, 1 = auto (wipe), 2 = manual */
static int confirm_sel = 0;       /* 0 = Cancel, 1 = Install */

static const char *lang_names[] = { "English", "Русский" };
static const char *tz_zones[] = { "UTC", "Europe/Moscow", "Europe/Berlin",
                                  "Asia/Novosibirsk", "Asia/Vladivostok", "America/New_York" };
static const char *tz_labels[] = { "UTC (UTC+0)", "Moscow (UTC+3)", "Berlin (UTC+1)",
                                   "Novosibirsk (UTC+7)", "Vladivostok (UTC+10)", "New York (UTC-5)" };
#define NTZ 6

static pid_t child_pid;
static char status_lines[16][100];
static int nstatus;
static int prog_num, prog_den;    /* цветная шкала (0/0 = ещё нет) */
static char prog_label[64];

/* --- сеть --- */
static int net_sel = 0;           /* 0 = DHCP, 1 = Wi-Fi, 2 = skip */
static int net_job = 0;           /* 0 = не запущено, 1 = идёт, 2 = готово ok, 3 = провал */
static pid_t bg_pid = -1;
static char net_lines[24][100];
static int nnet_lines;
static char wifi_ssid[64], wifi_pass[64];

/* --- обновления --- */
static int upd_sel = 0;           /* 0 = проверить, 1 = пропустить */
static int upd_job = 0;           /* 0 = не запущено, 1 = идёт, 2 = готово */
static char upd_lines[16][100];
static int nupd_lines;

static const char *T(const char *en, const char *ru) { return lang ? ru : en; }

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

/* UTF-8 + ASCII/Cyrillic font (tilos_font8x16 and tilos_font_cyr) */
static const unsigned char *glyph_for(int cp)
{
    if (cp >= 32 && cp <= 126) return tilos_font8x16[cp - 32];
    if (cp >= 0x410 && cp <= 0x42F) return tilos_font_cyr[cp - 0x410];
    if (cp >= 0x430 && cp <= 0x44F) return tilos_font_cyr[32 + (cp - 0x430)];
    if (cp == 0x401) return tilos_font_cyr[64];
    if (cp == 0x451) return tilos_font_cyr[65];
    return tilos_font8x16['?' - 32];
}
static int utf8_next(const unsigned char **pp)
{
    const unsigned char *p = *pp;
    int cp;
    if (p[0] < 0x80) { *pp = p + 1; return p[0]; }
    if ((p[0] & 0xE0) == 0xC0 && p[1]) {
        cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        *pp = p + 2;
        return cp;
    }
    *pp = p + 1;
    return '?';
}
static void glyph_cp(int x, int y, int cp, unsigned int c)
{
    const unsigned char *g = glyph_for(cp);
    int gx, gy;
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx)))
                rect(x + gx * S, y + gy * S, S, S, c);
}
static int text_w(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) { utf8_next(&p); n++; }
    return n * 9 * S;
}
static void text(int x, int y, const char *s, unsigned int c)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int cp = utf8_next(&p);
        glyph_cp(x, y, cp, c);
        x += 9 * S;
    }
}
static void text_c(int cx, int y, const char *s, unsigned int c)
{
    text(cx - text_w(s) / 2, y, s, c);
}

static unsigned int C_BG = 0x00060a10, C_BAR = 0x000a0e14, C_PANEL = 0x00121820;
static unsigned int C_FG = 0x00f0f4f8, C_MUTED = 0x0090a0b0, C_GREEN = 0x00a8ff50;
static unsigned int C_RED = 0x00ff5050, C_YELLOW = 0x00ffe850, C_CYAN = 0x007fc0ff;

/* ---------------------------------------------------------- input */
enum { ACT_NONE = 0, ACT_LEFT, ACT_RIGHT, ACT_UP, ACT_DOWN, ACT_OK, ACT_BACK, ACT_EXIT };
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
            case KEY_LEFT: case BTN_DPAD_LEFT: return ACT_LEFT;
            case KEY_RIGHT: case BTN_DPAD_RIGHT: return ACT_RIGHT;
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
        mb = sectors / 2048;
        if (mb < 3000) continue;
        snprintf(p, sizeof(p), "/dev/%s", de->d_name);
        if (access(p, F_OK) != 0) continue;
        snprintf(p, sizeof(p), "/sys/class/block/%s/partition", de->d_name);
        {
            int is_part = (access(p, F_OK) == 0);
            if (mode_sel == 1 && is_part) continue;
            snprintf(targets[ntargets].dev, sizeof(targets[ntargets].dev), "%s", "/dev/");
            strncat(targets[ntargets].dev, de->d_name,
                    sizeof(targets[ntargets].dev) - strlen(targets[ntargets].dev) - 1);
            snprintf(targets[ntargets].name, sizeof(targets[ntargets].name), "%s", de->d_name);
            targets[ntargets].mb = mb;
            targets[ntargets].is_part = is_part;
            ntargets++;
        }
    }
    closedir(d);
    if (sel >= ntargets) sel = ntargets ? ntargets - 1 : 0;
}

/* ---------------------------------------------------------- helpers */

/* Запустить команду в фоне, stdout/stderr -> log-файл. Возвращает pid. */
static pid_t run_bg(const char *cmd, const char *log)
{
    pid_t p = fork();
    if (p == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    return p;
}

/* Прочитать последние строки файла в массив (не более maxl строк по 99 симв.). */
static void read_lines(const char *path, char arr[][100], int *n, int maxl)
{
    FILE *f = fopen(path, "r");
    static char data[16384];
    size_t got;
    int i, lines = 0, starts[64], lens[64];
    *n = 0;
    if (!f) return;
    got = fread(data, 1, sizeof(data) - 1, f);
    fclose(f);
    data[got] = 0;
    starts[0] = 0; lens[0] = 0; lines = 1;
    for (i = 0; i < (int)got && lines < 64; i++) {
        if (data[i] == '\n') {
            lens[lines - 1] = i - starts[lines - 1];
            starts[lines] = i + 1;
            lens[lines] = 0;
            lines++;
        }
    }
    lens[lines - 1] = (int)got - starts[lines - 1];
    {
        int first = lines > maxl ? lines - maxl : 0;
        for (i = first; i < lines; i++) {
            int len = lens[i];
            if (len < 0) len = 0;
            if (len > 99) len = 99;
            memcpy(arr[*n], data + starts[i], (size_t)len);
            arr[*n][len] = 0;
            (*n)++;
            if (*n >= maxl) break;
        }
    }
}

static void read_net_log(void)  { read_lines("/tmp/tilos-net.log", net_lines, &nnet_lines, 24); }
static void read_upd_log(void)  { read_lines("/tmp/tilos-updates.log", upd_lines, &nupd_lines, 16); }

/* экранирование аргумента одной кавычкой для /bin/sh */
static void shellqs(char *out, size_t n, const char *s)
{
    char *o = out;
    size_t left = n - 1;
    if (left < 3) { out[0] = 0; return; }
    *o++ = '\''; left--;
    for (; *s && left > 3; s++) {
        if (*s == '\'') {
            if (left < 4) break;
            *o++ = '\''; *o++ = '\\'; *o++ = '\''; *o++ = '\'';
            left -= 4;
        } else {
            *o++ = *s;
            left--;
        }
    }
    *o++ = '\''; *o = 0;
}

/* Стартовать сеть: DHCP на всех проводных интерфейсах. */
static void start_dhcp(void)
{
    static const char *cmd =
        "for i in /sys/class/net/*; do n=${i##*/}; "
        "case \"$n\" in lo|wlan*|virbr*|docker*|veth*) continue;; esac; "
        "[ -d \"$i/wireless\" ] && continue; "
        "ip link set \"$n\" up 2>/dev/null; "
        "udhcpc -i \"$n\" -q -n -t 8 -T 3 -s /usr/bin/tilos-udhcpc.sh >/dev/null 2>&1 "
        "&& echo \"DHCP OK: $n\" || echo \"DHCP no reply: $n\"; "
        "done; echo '--- addresses ---'; "
        "ip -4 addr show 2>/dev/null | grep 'inet ' | head -6";
    nnet_lines = 0;
    bg_pid = run_bg(cmd, "/tmp/tilos-net.log");
    net_job = 1;
}

static void start_wifi(void)
{
    char cmd[320];
    char qs[96], qp[96];
    shellqs(qs, sizeof(qs), wifi_ssid);
    shellqs(qp, sizeof(qp), wifi_pass);
    snprintf(cmd, sizeof(cmd), "/usr/bin/tilos-wifi connect %s %s", qs, qp);
    nnet_lines = 0;
    bg_pid = run_bg(cmd, "/tmp/tilos-net.log");
    net_job = 1;
}

static void start_updates(void)
{
    nupd_lines = 0;
    bg_pid = run_bg("/usr/bin/tilos-check-updates", "/tmp/tilos-updates.log");
    upd_job = 1;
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
            if (len >= 9 && strncmp(data + starts[i], "PROGRESS:", 9) == 0) {
                char tmp[128];
                int tl = len;
                if (tl > 95)
                    tl = 95;
                memcpy(tmp, data + starts[i], tl);
                tmp[tl] = 0;
                {
                    int nn = 0, dd = 0;
                    if (sscanf(tmp + 9, "%d/%d", &nn, &dd) == 2 && dd > 0) {
                        prog_num = nn;
                        prog_den = dd;
                        prog_label[0] = 0;
                        {
                            const char *sp = strchr(tmp + 9, ' ');
                            if (sp) {
                                size_t k = 0;
                                sp++;
                                while (*sp && k < (size_t)(sizeof(prog_label) - 1)) {
                                    if (*sp == '\r')
                                        break;
                                    prog_label[k++] = *sp++;
                                }
                                prog_label[k] = 0;
                            }
                        }
                    }
                }
                continue; /* метку прогресса в строки не показываем */
            }
            memcpy(status_lines[nstatus], data + starts[i], len);
            status_lines[nstatus][len] = 0;
            nstatus++;
        }
    }
}

/* ------------------------------------------------------- install */
static void start_install(void)
{
    if (ntargets == 0) return;
    unlink("/tmp/tilos-install.log");
    prog_num = 0; prog_den = 0;
    child_pid = fork();
    if (child_pid == 0) {
        int logfd = open("/tmp/tilos-install.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logfd >= 0) {
            dup2(logfd, 1);
            dup2(logfd, 2);
            if (logfd > 2) close(logfd);
        }
        execl("/bin/sh", "sh", "/usr/bin/tilos-install", targets[sel].dev,
              tz_zones[tz_sel], lang ? "ru" : "en",
              mode_sel == 2 ? "manual" : "auto", (char *)NULL);
        _exit(127);
    }
    state = ST_RUN;
    read_log_tail();
}

/* --------------------------------------------------------- UI: общее */

static void button(int x, int y, int w, const char *label, int active)
{
    rect(x, y, w, 28 * S, active ? 0x001c2a1c : C_PANEL);
    frame(x, y, w, 28 * S, active ? 2 : 1, active ? C_GREEN : C_MUTED);
    text_c(x + w / 2, y + 6 * S, label, active ? C_GREEN : C_MUTED);
}

/* Цветная шкала прогресса: num/den сегментов, прямоугольники. */
static void bar(int x, int y, int w, int h, int num, int den)
{
    int i, seg = den > 0 ? den : 1;
    int bw = (w - (seg - 1) * 2) / seg;
    if (bw < 2) bw = 2;
    for (i = 0; i < seg; i++) {
        int on = num > i;
        rect(x + i * (bw + 2), y, bw, h, on ? C_GREEN : 0x00262a30);
    }
}

/* Экранная клавиатура (общая для обеих кожи): ввод Wi-Fi SSID/пароля.
 * secret рисует '*'. Возврат: 1 = OK, 0 = отмена. */
static int osk_text(char *line, size_t size, const char *en, const char *ru, int secret)
{
    static const char *rows[4] = {
        "1234567890",
        "qwertyuiop",
        "asdfghjkl",
        "zxcvbnm-_.",
    };
    static const char *acts[4] = { "SPACE", "DEL", "OK", "BACK" };
    const int rn = 4, cell = 36 * S, row_h = 44 * S, arn = rn + 1;
    int r = 0, c = 0, len = 0, done = 0;
    size_t cap = size - 1;

    rect(0, 0, W, H, C_BG);
    rect(0, 0, W, 46 * S, C_BAR);
    rect(0, 46 * S, W, 2, 0x00203030);
    text_c(W / 2, 8 * S, T(en, ru), C_GREEN);

    for (;;) {
        int i, k, act;
        char show[128];
        rect(0, 0, W, 46 * S, C_BAR);
        rect(0, 46 * S, W, 2, 0x00203030);
        text_c(W / 2, 8 * S, T(en, ru), C_GREEN);

        if (secret) {
            for (i = 0; i < len && i < 120; i++) show[i] = '*';
            show[i < 120 ? i : 120] = 0;
        } else {
            size_t l = (size_t)len;
            if (l > 120) l = 120;
            memcpy(show, line, l);
            show[l] = 0;
        }
        frame(W / 2 - 220 * S, 56 * S, 440 * S, 40 * S, 2, C_GREEN);
        text_c(W / 2, 68 * S, show[0] ? show : "_", C_FG);

        for (i = 0; i < rn; i++) {
            int nk = (int)strlen(rows[i]);
            int wrow = nk * (cell + 6 * S) - 6 * S;
            int x = (W - wrow) / 2;
            for (k = 0; k < nk; k++) {
                char b[2] = { rows[i][k], 0 };
                int sel = (r == i) && (c == k);
                rect(x + k * (cell + 6 * S), 116 * S + i * row_h, cell, row_h - 8 * S,
                     sel ? 0x001c3a1c : 0x00262e38);
                frame(x + k * (cell + 6 * S), 116 * S + i * row_h, cell, row_h - 8 * S,
                      sel ? 2 : 1, sel ? C_GREEN : C_MUTED);
                text_c(x + k * (cell + 6 * S) + cell / 2, 116 * S + i * row_h + 10 * S,
                       b, C_FG);
            }
        }
        {
            int aw = 190 * S, n = 4, total = n * aw + (n - 1) * 8 * S;
            int x = (W - total) / 2;
            int ay = 116 * S + rn * row_h + 12 * S;
            for (i = 0; i < n; i++) {
                int sel = (r == rn) && (c == i);
                rect(x + i * (aw + 8 * S), ay, aw, row_h - 8 * S,
                     sel ? 0x001c3a1c : 0x00262e38);
                frame(x + i * (aw + 8 * S), ay, aw, row_h - 8 * S,
                      sel ? 2 : 1, sel ? C_GREEN : C_MUTED);
                text_c(x + i * (aw + 8 * S) + aw / 2, ay + 10 * S, acts[i], C_FG);
            }
            text_c(W / 2, ay + row_h + 8 * S,
                   T("A - key   B - backspace   OK - confirm", "A - символ   B - стереть   OK - готово"), C_MUTED);
        }

        act = poll_action(60);
        if (act == ACT_BACK) {
            if (len > 0) len--;              /* backspace */
            continue;
        }
        if (r < rn) {
            int nk = (int)strlen(rows[r]);
            if (act == ACT_LEFT)  { c = (c + nk - 1) % nk; continue; }
            if (act == ACT_RIGHT) { c = (c + 1) % nk; continue; }
            if (act == ACT_UP)    { r = (r + rn - 1) % arn; continue; }
            if (act == ACT_DOWN)  { r = (r + 1) % arn; continue; }
            if (act == ACT_OK) {
                if ((size_t)len < cap) { line[len++] = rows[r][c]; line[len] = 0; }
                continue;
            }
        } else {
            if (act == ACT_LEFT)  { c = (c + 3) % 4; continue; }
            if (act == ACT_RIGHT) { c = (c + 1) % 4; continue; }
            if (act == ACT_UP)    { r = rn - 1; continue; }
            if (act == ACT_DOWN)  { r = 0; continue; }
            if (act == ACT_OK) {
                if (c == 0) {
                    if ((size_t)len < cap) { line[len++] = ' '; line[len] = 0; }
                } else if (c == 1) {
                    if (len > 0) len--;
                } else if (c == 2) {
                    done = 1;
                } else {
                    return 0;
                }
                continue;
            }
        }
        if (done) break;
        if (quit_flag) break;
    }
    line[len] = 0;
    return 1;
}

/* ----------------------------------------------------- GUI-скин */
static void draw(void)
{
    int i, y;
    rect(0, 0, W, H, C_BG);
    rect(0, 0, W, 42 * S, C_BAR);
    rect(0, 42 * S, W, 2, 0x00203030);
    text(16 * S, 11 * S, T("TilOS INSTALLER", "УСТАНОВЩИК TilOS"), C_GREEN);
    {
        const char *st = T("B - BACK", "B - НАЗАД");
        text(W - 16 * S - text_w(st), 11 * S, st, C_MUTED);
    }

    if (state == ST_LANG) {
        text_c(W / 2, 90 * S, T("Choose language", "Выберите язык"), C_FG);
        y = 150 * S;
        for (i = 0; i < 2; i++) {
            int is = (i == lang);
            if (is) {
                rect(60 * S, y - 4 * S, W - 120 * S, 34 * S, 0x001c2a1c);
                frame(60 * S, y - 4 * S, W - 120 * S, 34 * S, 2, C_GREEN);
            }
            text_c(W / 2, y + 4 * S, lang_names[i], is ? C_GREEN : C_FG);
            y += 48 * S;
        }
        text_c(W / 2, H - 26 * S, T("UP/DOWN - select   A - next   B - exit",
                                    "ВВЕРХ/ВНИЗ - выбор   A - далее   B - выход"), C_MUTED);
    } else if (state == ST_TZ) {
        text_c(W / 2, 80 * S, T("Choose timezone", "Выберите часовой пояс"), C_FG);
        y = 120 * S;
        for (i = 0; i < NTZ; i++) {
            int is = (i == tz_sel);
            if (is) {
                rect(60 * S, y - 2 * S, W - 120 * S, 24 * S, 0x001c2a1c);
                frame(60 * S, y - 2 * S, W - 120 * S, 24 * S, 2, C_GREEN);
            }
            text_c(W / 2, y, tz_labels[i], is ? C_GREEN : C_FG);
            y += 30 * S;
        }
        text_c(W / 2, H - 26 * S, T("UP/DOWN - select   A - next   B - back",
                                    "ВВЕРХ/ВНИЗ - выбор   A - далее   B - назад"), C_MUTED);
    } else if (state == ST_NET) {
        static const char *net_labs[4];
        int nitems = (net_job != 0) ? 4 : 3;
        net_labs[0] = T("Auto - Ethernet (DHCP)", "Авто - Ethernet (DHCP)");
        net_labs[1] = T("Wi-Fi - connect", "Wi-Fi - подключить");
        net_labs[2] = T("No network - skip", "Без сети - пропустить");
        if (nitems == 4)
            net_labs[3] = net_job == 1
                ? T("  ... running ...", "  ... идёт ...")
                : T("Continue ->", "Далее ->");
        text_c(W / 2, 70 * S, T("Network setup", "Настройка сети"), C_FG);
        y = 120 * S;
        for (i = 0; i < nitems; i++) {
            int is = (i == net_sel);
            if (is) {
                rect(60 * S, y - 2 * S, W - 120 * S, 24 * S, 0x001c2a1c);
                frame(60 * S, y - 2 * S, W - 120 * S, 24 * S, 2, C_GREEN);
            }
            text_c(W / 2, y, net_labs[i], is ? C_GREEN : C_FG);
            y += 32 * S;
        }
        if (nnet_lines > 0) {
            int maxd = nnet_lines > 6 ? 6 : nnet_lines;
            int yy = y + 4 * S;
            for (i = 0; i < maxd; i++)
                text_c(W / 2, yy, net_lines[i], C_MUTED), yy += 18 * S;
        } else if (net_job == 0) {
            text_c(W / 2, y + 4 * S, T("Connect now or skip - DHCP will be tried on ethernet ports.",
                                      "Подключите сейчас или пропустите - DHCP попробует проводные порты."), C_MUTED);
        }
        text_c(W / 2, H - 26 * S, T("UP/DOWN - select   A - start/skip   B - back",
                                    "ВВЕРХ/ВНИЗ - выбор   A - начать/далее   B - назад"), C_MUTED);
    } else if (state == ST_UPDATE) {
        static const char *upd_labs[3];
        int nitems = (upd_job != 0) ? 3 : 2;
        upd_labs[0] = T("Check for updates", "Проверить обновления");
        upd_labs[1] = T("Skip updates", "Пропустить обновления");
        if (nitems == 3)
            upd_labs[2] = upd_job == 1
                ? T("  ... checking ...", "  ... проверка ...")
                : T("Continue ->", "Далее ->");
        text_c(W / 2, 70 * S, T("Updates", "Обновления"), C_FG);
        text_c(W / 2, 100 * S, T("Connectivity check + update status (no package manager yet).",
                                 "Проверка связи и статус обновлений (пакетный менеджер - после релиза)."), C_MUTED);
        y = 150 * S;
        for (i = 0; i < nitems; i++) {
            int is = (i == upd_sel);
            if (is) {
                rect(60 * S, y - 2 * S, W - 120 * S, 24 * S, 0x001c2a1c);
                frame(60 * S, y - 2 * S, W - 120 * S, 24 * S, 2, C_GREEN);
            }
            text_c(W / 2, y, upd_labs[i], is ? C_GREEN : C_FG);
            y += 32 * S;
        }
        if (nupd_lines > 0) {
            int maxd = nupd_lines > 8 ? 8 : nupd_lines;
            int yy = y + 4 * S;
            for (i = 0; i < maxd; i++)
                text_c(W / 2, yy, upd_lines[i], C_MUTED), yy += 18 * S;
        }
        text_c(W / 2, H - 26 * S, T("UP/DOWN - select   A - check/skip   B - back",
                                    "ВВЕРХ/ВНИЗ - выбор   A - проверить/далее   B - назад"), C_MUTED);
    } else if (state == ST_MODE) {
        static const char *mode_labs[3];
        mode_labs[0] = T("Alongside Windows (5-8 GB partition)", "Рядом с Windows (раздел 5-8 ГБ)");
        mode_labs[1] = T("Auto: wipe whole disk", "Авто: стереть весь диск");
        mode_labs[2] = T("Manual: custom partitioning", "Вручную: ручная разметка");
        text_c(W / 2, 80 * S, T("Choose install mode", "Выберите режим установки"), C_FG);
        y = 130 * S;
        for (i = 0; i < 3; i++) {
            int is = (i == mode_sel);
            if (is) {
                rect(60 * S, y - 2 * S, W - 120 * S, 24 * S, 0x001c2a1c);
                frame(60 * S, y - 2 * S, W - 120 * S, 24 * S, 2, C_GREEN);
            }
            text_c(W / 2, y, mode_labs[i], is ? C_GREEN : C_FG);
            y += 32 * S;
        }
        text_c(W / 2, 230 * S, T("Alongside keeps Windows, creates partition for TilOS.",
                                 "Рядом с Windows: Windows сохраняется, создаётся раздел для TilOS."), C_MUTED);
        text_c(W / 2, 254 * S, T("Auto erases selected disk completely.",
                                 "Авто: стирает выбранный диск полностью."), C_MUTED);
        text_c(W / 2, 278 * S, T("Manual lets you partition first via parted.",
                                 "Вручную: сначала разметка через parted."), C_MUTED);
        text_c(W / 2, H - 52 * S, T("UP/DOWN - select   A - next   B - back",
                                    "ВВЕРХ/ВНИЗ - выбор   A - далее   B - назад"), C_MUTED);
        {
            char info[120];
            snprintf(info, sizeof(info), "%s: %s   %s: %s",
                     T("Language", "Язык"), lang_names[lang],
                     T("Timezone", "Часовой пояс"), tz_zones[tz_sel]);
            text_c(W / 2, H - 26 * S, info, C_MUTED);
        }
    } else if (state == ST_LIST) {
        if (mode_sel == 1) {
            text(24 * S, 62 * S, T("Auto mode - select disk to ERASE (>= 3 GB):",
                                   "Авто - выберите диск для СТИРАНИЯ (>= 3 ГБ):"), C_FG);
            text(24 * S, 84 * S, T("Whole disk: ERASES it, creates ESP 256M + TILOS ext4.",
                                   "Целый диск: СТИРАЕТ его, создаёт ESP 256M + TILOS ext4."), C_MUTED);
        } else if (mode_sel == 2) {
            text(24 * S, 62 * S, T("Manual - select target partition/disk (>= 3 GB):",
                                   "Вручную - выберите раздел/диск для установки (>= 3 ГБ):"), C_FG);
            text(24 * S, 84 * S, T("Partition: formats ext4 TILOSROOT, keeps ESP/Linux.",
                                   "Раздел: формат ext4 TILOSROOT, ESP/Linux сохраняются."), C_MUTED);
            text(24 * S, 102 * S, T("Whole disk: creates ESP 256M + TILOS ext4 (erases it).",
                                    "Целый диск: ESP 256M + TILOS ext4 (стирает его)."), C_MUTED);
        } else {
            text(24 * S, 62 * S, T("Alongside - select Windows disk (>= 3 GB):",
                                   "Рядом с Windows - выберите диск (>= 3 ГБ):"), C_FG);
            text(24 * S, 84 * S, T("Shrinks NTFS, creates 5-8 GB partition for TilOS, keeps Windows.",
                                   "Сожмёт NTFS, создаст раздел 5-8 ГБ для TilOS, Windows сохранится."), C_MUTED);
        }
        y = 140 * S;
        if (ntargets == 0) {
            text(24 * S, y, T("No suitable block devices found.", "Подходящие диски не найдены."), C_RED);
        }
        for (i = 0; i < ntargets && i < 12; i++) {
            char line[100];
            int is = (i == sel);
            snprintf(line, sizeof(line), "%c %-12s %6ld MB  %s", is ? '>' : ' ',
                     targets[i].dev, targets[i].mb,
                     targets[i].is_part
                         ? T("partition", "раздел")
                         : T("WHOLE DISK (erase!)", "ЦЕЛЫЙ ДИСК (стереть!)"));
            if (is) {
                rect(20 * S, y - 2 * S, W - 40 * S, 22 * S, 0x001c2a1c);
                frame(20 * S, y - 2 * S, W - 40 * S, 22 * S, 2, C_GREEN);
            }
            text(32 * S, y, line, is ? C_GREEN : C_FG);
            y += 26 * S;
        }
        text_c(W / 2, H - 52 * S, T("UP/DOWN - select   A - next   B - back",
                                    "ВВЕРХ/ВНИЗ - выбор   A - далее   B - назад"), C_MUTED);
        {
            char info[120];
            snprintf(info, sizeof(info), "%s: %s   %s: %s",
                     T("Language", "Язык"), lang_names[lang],
                     T("Timezone", "Часовой пояс"), tz_zones[tz_sel]);
            text_c(W / 2, H - 26 * S, info, C_MUTED);
        }
    } else if (state == ST_CONFIRM) {
        char l1[120], l2[120];
        text_c(W / 2, 90 * S, T("CONFIRM INSTALLATION", "ПОДТВЕРДИТЕ УСТАНОВКУ"), C_YELLOW);
        snprintf(l1, sizeof(l1), "%s: %s (%ld MB) - %s",
                 T("Target", "Цель"), targets[sel].dev, targets[sel].mb,
                 targets[sel].is_part ? T("existing partition", "существующий раздел") : T("WHOLE DISK", "ЦЕЛЫЙ ДИСК"));
        if (mode_sel == 1) {
            snprintf(l2, sizeof(l2), "%s",
                     T("Will ERASE the whole disk, create ESP + TILOS ext4.",
                         "Весь диск будет СТЁРТ, созданы ESP + TILOS ext4."));
        } else if (mode_sel == 2) {
            snprintf(l2, sizeof(l2), "%s",
                     targets[sel].is_part
                         ? T("Will FORMAT it ext4 (TILOSROOT) and add GRUB/UEFI entry.",
                             "Будет ФОРМАТИРОВАН в ext4 (TILOSROOT), добавлен GRUB/UEFI пункт.")
                         : T("Will ERASE the whole disk, create ESP + TILOS ext4.",
                             "Весь диск будет СТЁРТ, созданы ESP + TILOS ext4."));
        } else {
            snprintf(l2, sizeof(l2), "%s",
                     T("Will shrink Windows NTFS, create 5-8 GB partition, install alongside.",
                         "Будет сжат Windows NTFS, создан раздел 5-8 ГБ, установка рядом."));
        }
        text_c(W / 2, 140 * S, l1, C_FG);
        text_c(W / 2, 166 * S, l2, C_FG);
        {
            char l3[120];
            snprintf(l3, sizeof(l3), "%s: %s   %s: %s",
                     T("Timezone", "Часовой пояс"), tz_zones[tz_sel],
                     T("Language", "Язык"), lang_names[lang]);
            text_c(W / 2, 192 * S, l3, C_MUTED);
        }
        text_c(W / 2, 230 * S, T("ALL DATA ON TARGET WILL BE LOST!",
                                 "ВСЕ ДАННЫЕ НА ЦЕЛИ БУДУТ ПОТЕРЯНЫ!"), C_RED);
        {
            int bw = 190 * S;
            int gap = 30 * S;
            int bx = (W - (bw * 2 + gap)) / 2;
            button(bx, H / 2 - 14 * S, bw, T("CANCEL", "ОТМЕНА"), confirm_sel == 0);
            button(bx + bw + gap, H / 2 - 14 * S, bw, T("INSTALL", "УСТАНОВИТЬ"), confirm_sel == 1);
        }
        text_c(W / 2, H - 52 * S, T("LEFT/RIGHT - select button   A - confirm   B - back",
                                    "ВЛЕВО/ВПРАВО - выбор кнопки   A - подтвердить   B - назад"), C_MUTED);
        text_c(W / 2, H - 28 * S, T("Default is CANCEL. Do not power off during installation.",
                                    "По умолчанию выбрана ОТМЕНА. Не выключайте питание."), C_MUTED);
    } else if (state == ST_RUN) {
        text_c(W / 2, 78 * S, T("INSTALLING... DO NOT POWER OFF",
                                "УСТАНОВКА... НЕ ВЫКЛЮЧАЙТЕ ПИТАНИЕ"), C_YELLOW);
        if (prog_den > 0) {
            int bw = W - 120 * S;
            bar((W - bw) / 2, 104 * S, bw, 14 * S, prog_num, prog_den);
            if (prog_label[0])
                text_c(W / 2, 122 * S, prog_label, C_GREEN);
        }
        y = 150 * S;
        for (i = 0; i < nstatus; i++) {
            text(24 * S, y, status_lines[i], C_FG);
            y += 18 * S;
        }
        text_c(W / 2, H - 30 * S, T("Please wait - formatting, copying files, installing bootloader",
                                    "Подождите - разметка, копирование файлов, установка загрузчика"), C_MUTED);
    } else if (state == ST_OK) {
        char l[120];
        text_c(W / 2, 100 * S, T("INSTALLATION COMPLETE", "УСТАНОВКА ЗАВЕРШЕНА"), C_GREEN);
        snprintf(l, sizeof(l), "%s: %s", T("Installed to", "Установлено на"), targets[sel].dev);
        text_c(W / 2, 150 * S, l, C_FG);
        snprintf(l, sizeof(l), "%s: %s", T("Timezone", "Часовой пояс"), tz_zones[tz_sel]);
        text_c(W / 2, 176 * S, l, C_FG);
        text_c(W / 2, 214 * S, T("Remove installation media and reboot into installed TilOS.",
                                 "Уберите установочный носитель и перезагрузитесь в установленную TilOS."), C_MUTED);
        text_c(W / 2, H - 88 * S, T("A - REBOOT NOW", "A - ПЕРЕЗАГРУЗИТЬ"), C_GREEN);
        text_c(W / 2, H - 58 * S, T("B - EXIT TO DESKTOP", "B - ВЫХОД В МЕНЮ"), C_MUTED);
    } else if (state == ST_ERR) {
        text_c(W / 2, 78 * S, T("INSTALLATION FAILED", "ОШИБКА УСТАНОВКИ"), C_RED);
        y = 118 * S;
        for (i = 0; i < nstatus; i++) {
            text(24 * S, y, status_lines[i], C_FG);
            y += 18 * S;
        }
        text_c(W / 2, H - 50 * S, T("B - BACK TO DEVICE LIST", "B - НАЗАД К ВЫБОРУ ДИСКА"), C_YELLOW);
    }
    rect(0, H - 2 * S, W, 2 * S, C_GREEN);
}

/* ----------------------------------------------------- текстовый скин */
/* Текстовый вариант на fb-движке в собственном стиле TilOS:
 * тёмный фон, шапка с красной точкой и зелёной линией, крупный заголовок,
 * выбранный пункт в зелёной рамке, внизу подсказки и цветная шкала. */

static void tl_text_sc(int x, int y, const char *s, unsigned int c, int sc)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int cp = utf8_next(&p);
        const unsigned char *g = glyph_for(cp);
        int gx, gy;
        for (gy = 0; gy < 16; gy++)
            for (gx = 0; gx < 8; gx++)
                if (g[gy] & (1 << (7 - gx)))
                    rect(x + gx * sc, y + gy * sc, sc, sc, c);
        x += 9 * sc;
    }
}

static int tl_w_sc(const char *s, int sc)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) {
        utf8_next(&p);
        n++;
    }
    return n * 9 * sc;
}

static void tl_center_sc(int y, const char *s, unsigned int c, int sc)
{
    tl_text_sc((W - tl_w_sc(s, sc)) / 2, y, s, c, sc);
}

static void tl_header(const char *step)
{
    rect(0, 0, W, 56 * S, 0x000a0e16);
    rect(18 * S, 20 * S, 14 * S, 14 * S, C_RED);
    text(42 * S, 18 * S, "TILOS", C_FG);
    text(42 * S + text_w("TILOS") + 12 * S, 18 * S, "GAMING EDITION", C_MUTED);
    text(W - 18 * S - text_w(step), 18 * S, step, C_GREEN);
    rect(0, 56 * S, W, 2, C_GREEN);
}

static void tl_footer(const char *hint)
{
    rect(0, H - 44 * S, W, 2, 0x00203040);
    if (hint)
        text(18 * S, H - 32 * S, hint, C_MUTED);
    text(W - 18 * S - text_w("TITEL"), H - 32 * S, "TITEL", C_MUTED);
}

static void tl_row(int y, const char *label, int sel)
{
    if (sel) {
        rect(130 * S, y - 5 * S, W - 260 * S, 30 * S, 0x001c2a1c);
        frame(130 * S, y - 5 * S, W - 260 * S, 30 * S, 2, C_GREEN);
        text(150 * S, y, ">", C_GREEN);
        text(172 * S, y, label, C_GREEN);
    } else {
        text(150 * S, y, " ", C_MUTED);
        text(172 * S, y, label, C_FG);
    }
}

static void tl_btn(int cx, int y, const char *label, int active)
{
    int tw = text_w(label);
    int x = cx - tw / 2;
    if (active) {
        rect(x - 18 * S, y - 5 * S, tw + 36 * S, 30 * S, 0x001c2a1c);
        frame(x - 18 * S, y - 5 * S, tw + 36 * S, 30 * S, 2, C_GREEN);
        text(x, y, label, C_GREEN);
    } else {
        text(x, y, label, C_FG);
    }
}

static void tl_scale(int x, int y, int w, int h, int num, int den)
{
    int i, seg = den > 0 ? den : 1;
    int bw = (w - (seg - 1) * 2) / seg;
    if (bw < 2)
        bw = 2;
    for (i = 0; i < seg; i++) {
        unsigned int col;
        if (num > i) {
            int n1 = seg > 1 ? seg - 1 : 1;
            int r = 0x40 + (0xbf * i) / n1;
            int g = 0xff - (0x17 * i) / n1;
            int b = 0xe0 - (0xa0 * i) / n1;
            col = ((unsigned int)r << 16) | ((unsigned int)g << 8) | (unsigned int)b;
        } else {
            col = 0x00262a30;
        }
        rect(x + i * (bw + 2), y, bw, h, col);
    }
}

static void draw_text(void)
{
    int i, y;
    rect(0, 0, W, H, 0x00080c14);

    if (state == ST_LANG) {
        tl_header(T("1/9 - LANGUAGE", "1/9 - ЯЗЫК"));
        tl_center_sc(120 * S, T("Choose the language", "Выберите язык установки"), C_FG, 2 * S);
        tl_row(236 * S, "English", lang == 0);
        tl_row(278 * S, "Русский", lang == 1);
        tl_footer(T("UP/DOWN - select   ENTER - next   ESC - exit",
                    "ВВЕРХ/ВНИЗ - выбор   ENTER - далее   ESC - выход"));
    } else if (state == ST_TZ) {
        tl_header(T("2/9 - TIMEZONE", "2/9 - ЧАСОВОЙ ПОЯС"));
        tl_center_sc(100 * S, T("Choose timezone", "Выберите часовой пояс"), C_FG, 2 * S);
        y = 190 * S;
        for (i = 0; i < NTZ; i++) {
            tl_row(y, tz_labels[i], i == tz_sel);
            y += 36 * S;
        }
        tl_footer(T("UP/DOWN - select   ENTER - next   ESC - back",
                    "ВВЕРХ/ВНИЗ - выбор   ENTER - далее   ESC - назад"));
    } else if (state == ST_NET) {
        int nitems = (net_job != 0) ? 4 : 3;
        tl_header(T("3/9 - NETWORK", "3/9 - СЕТЬ"));
        tl_center_sc(100 * S, T("Network setup", "Настройка сети"), C_FG, 2 * S);
        y = 186 * S;
        tl_row(y, T("Auto - Ethernet (DHCP)", "Авто - Ethernet (DHCP)"), net_sel == 0); y += 42 * S;
        tl_row(y, T("Wi-Fi - connect", "Wi-Fi - подключить"), net_sel == 1); y += 42 * S;
        tl_row(y, T("No network - skip", "Без сети - пропустить"), net_sel == 2); y += 42 * S;
        if (nitems == 4)
            tl_row(y, net_job == 1 ? T("... running ...", "... идёт ...")
                                   : T("Continue ->", "Далее ->"), net_sel == 3);
        y += 40 * S;
        if (nnet_lines > 0) {
            int maxd = nnet_lines > 8 ? 8 : nnet_lines;
            for (i = 0; i < maxd; i++) {
                text(172 * S, y, net_lines[i], C_MUTED);
                y += 20 * S;
            }
        }
        tl_footer(T("UP/DOWN - select   ENTER - start/skip   ESC - back",
                    "ВВЕРХ/ВНИЗ - выбор   ENTER - начать/далее   ESC - назад"));
    } else if (state == ST_UPDATE) {
        int nitems = (upd_job != 0) ? 3 : 2;
        tl_header(T("4/9 - UPDATES", "4/9 - ОБНОВЛЕНИЯ"));
        tl_center_sc(100 * S, T("Updates", "Обновления"), C_FG, 2 * S);
        y = 186 * S;
        tl_row(y, T("Check for updates", "Проверить обновления"), upd_sel == 0); y += 42 * S;
        tl_row(y, T("Skip updates", "Пропустить обновления"), upd_sel == 1); y += 42 * S;
        if (nitems == 3)
            tl_row(y, upd_job == 1 ? T("... checking ...", "... проверка ...")
                                   : T("Continue ->", "Далее ->"), upd_sel == 2);
        y += 40 * S;
        if (nupd_lines > 0) {
            int maxd = nupd_lines > 8 ? 8 : nupd_lines;
            for (i = 0; i < maxd; i++) {
                text(172 * S, y, upd_lines[i], C_MUTED);
                y += 20 * S;
            }
        } else {
            text(172 * S, y, T("Connectivity check + status only (no package manager yet).",
                               "Только проверка связи и статус (менеджера пакетов ещё нет)."), C_MUTED);
        }
        tl_footer(T("UP/DOWN - select   ENTER - check/skip   ESC - back",
                    "ВВЕРХ/ВНИЗ - выбор   ENTER - проверить/далее   ESC - назад"));
    } else if (state == ST_MODE) {
        tl_header(T("5/9 - INSTALL MODE", "5/9 - РЕЖИМ УСТАНОВКИ"));
        tl_center_sc(100 * S, T("Choose install mode", "Выберите режим установки"), C_FG, 2 * S);
        y = 176 * S;
        tl_row(y, T("Alongside Windows (5-8 GB partition)", "Рядом с Windows (раздел 5-8 ГБ)"), mode_sel == 0); y += 40 * S;
        tl_row(y, T("Auto: wipe whole disk", "Авто: стереть весь диск"), mode_sel == 1); y += 40 * S;
        tl_row(y, T("Manual: custom partitioning", "Вручную: ручная разметка"), mode_sel == 2); y += 48 * S;
        text(172 * S, y, T("Alongside: Windows stays, partition for TilOS created.",
                           "Рядом: Windows сохранится, создастся раздел для TilOS."), C_MUTED); y += 22 * S;
        text(172 * S, y, T("Auto: whole disk erased.", "Авто: весь диск стирается."), C_MUTED); y += 22 * S;
        text(172 * S, y, T("Manual: partition first via parted, then pick a partition.",
                           "Вручную: сначала parted, затем выбрать раздел."), C_MUTED);
        tl_footer(T("UP/DOWN - select   ENTER - next   ESC - back",
                    "ВВЕРХ/ВНИЗ - выбор   ENTER - далее   ESC - назад"));
    } else if (state == ST_LIST) {
        tl_header(T("6/9 - TARGET DISK", "6/9 - ВЫБОР ДИСКА"));
        tl_center_sc(96 * S, T("Select target disk", "Выберите диск"), C_FG, 2 * S);
        y = 164 * S;
        if (mode_sel == 1)
            text(172 * S, y, T("Auto mode - disk to ERASE (>= 3 GB):", "Авто - диск для СТИРАНИЯ (>= 3 ГБ):"), C_RED), y += 26 * S;
        else if (mode_sel == 2)
            text(172 * S, y, T("Manual - partition/disk (>= 3 GB):", "Вручную - раздел/диск (>= 3 ГБ):"), C_FG), y += 26 * S;
        else
            text(172 * S, y, T("Alongside - Windows disk (>= 3 GB):", "Рядом - диск Windows (>= 3 ГБ):"), C_FG), y += 26 * S;
        if (ntargets == 0)
            text(172 * S, y, T("No suitable block devices found.", "Подходящие диски не найдены."), C_RED), y += 26 * S;
        for (i = 0; i < ntargets && i < 11; i++) {
            char line[110];
            snprintf(line, sizeof(line), "%-12s %6ld MB  %s",
                     targets[i].dev, targets[i].mb,
                     targets[i].is_part
                         ? T("partition", "раздел")
                         : T("WHOLE DISK (erase!)", "ЦЕЛЫЙ ДИСК (стереть!)"));
            tl_row(y, line, i == sel);
            y += 30 * S;
        }
        tl_footer(T("UP/DOWN - select   ENTER - next   ESC - back",
                    "ВВЕРХ/ВНИЗ - выбор   ENTER - далее   ESC - назад"));
    } else if (state == ST_CONFIRM) {
        char l1[140], l2[140], l3[140];
        tl_header(T("7/9 - CONFIRM", "7/9 - ПОДТВЕРЖДЕНИЕ"));
        tl_center_sc(96 * S, T("Confirm installation", "Подтвердите установку"), C_FG, 2 * S);
        snprintf(l1, sizeof(l1), "%s: %s (%ld MB) - %s",
                 T("Target", "Цель"), targets[sel].dev, targets[sel].mb,
                 targets[sel].is_part ? T("existing partition", "существующий раздел") : T("WHOLE DISK", "ЦЕЛЫЙ ДИСК"));
        text(172 * S, 174 * S, l1, C_FG);
        if (mode_sel == 1)
            snprintf(l2, sizeof(l2), "%s",
                     T("Will ERASE the whole disk, create ESP + TILOS ext4.",
                         "Весь диск будет СТЁРТ, созданы ESP + TILOS ext4."));
        else if (mode_sel == 2)
            snprintf(l2, sizeof(l2), "%s",
                     targets[sel].is_part
                         ? T("Will FORMAT it ext4 (TILOSROOT) and add GRUB/UEFI entry.",
                             "Будет ФОРМАТИРОВАН в ext4 (TILOSROOT), добавлен GRUB/UEFI пункт.")
                         : T("Will ERASE the whole disk, create ESP + TILOS ext4.",
                             "Весь диск будет СТЁРТ, созданы ESP + TILOS ext4."));
        else
            snprintf(l2, sizeof(l2), "%s",
                     T("Will shrink Windows NTFS, create 5-8 GB partition, install alongside.",
                         "Будет сжат Windows NTFS, создан раздел 5-8 ГБ, установка рядом."));
        text(172 * S, 202 * S, l2, C_FG);
        snprintf(l3, sizeof(l3), "%s: %s   %s: %s",
                 T("Timezone", "Часовой пояс"), tz_zones[tz_sel],
                 T("Language", "Язык"), lang_names[lang]);
        text(172 * S, 230 * S, l3, C_MUTED);
        text(172 * S, 272 * S, T("ALL DATA ON TARGET WILL BE LOST!",
                                 "ВСЕ ДАННЫЕ НА ЦЕЛИ БУДУТ ПОТЕРЯНЫ!"), C_RED);
        {
            int by = H - 130 * S;
            tl_btn(W / 2 - 170 * S, by, T("[ Cancel ]", "[ Отмена ]"), confirm_sel == 0);
            tl_btn(W / 2 + 170 * S, by, T("[ Install ]", "[ Установить ]"), confirm_sel == 1);
        }
        tl_footer(T("LEFT/RIGHT - select button   ENTER - confirm   ESC - back",
                    "ВЛЕВО/ВПРАВО - выбор кнопки   ENTER - подтвердить   ESC - назад"));
    } else if (state == ST_RUN) {
        char h[160];
        int pct;
        char b[16];
        tl_header(T("8/9 - INSTALLING", "8/9 - УСТАНОВКА"));
        tl_center_sc(110 * S, T("Installing TilOS...", "Установка TilOS..."), C_FG, 2 * S);
        snprintf(h, sizeof(h), "%s: %s   %s: %s",
                 T("Target", "Цель"), targets[sel].dev,
                 T("Timezone", "Часовой пояс"), tz_zones[tz_sel]);
        tl_center_sc(170 * S, h, C_MUTED, S);
        pct = (prog_den > 0) ? (int)((long)prog_num * 100 / prog_den) : 0;
        if (pct > 100)
            pct = 100;
        if (prog_label[0])
            text(172 * S, 226 * S, prog_label, C_FG);
        snprintf(b, sizeof(b), "%d%%", pct);
        text(W - 172 * S - text_w(b), 226 * S, b, C_GREEN);
        tl_scale(172 * S, 254 * S, W - 344 * S, 20 * S, prog_num, prog_den > 0 ? prog_den : 1);
        y = 310 * S;
        for (i = 0; i < nstatus; i++) {
            text(172 * S, y, status_lines[i], C_MUTED);
            y += 20 * S;
            if (y > H - 90 * S)
                break;
        }
        tl_footer(T("Installing TilOS - do not power off", "Установка TilOS - не выключайте питание"));
    } else if (state == ST_OK) {
        char l[130];
        tl_header(T("9/9 - COMPLETE", "9/9 - ГОТОВО"));
        tl_center_sc(120 * S, T("Setup complete", "Установка завершена"), C_GREEN, 2 * S);
        snprintf(l, sizeof(l), "%s: %s", T("Installed to", "Установлено на"), targets[sel].dev);
        text(172 * S, 210 * S, l, C_FG);
        snprintf(l, sizeof(l), "%s: %s", T("Timezone", "Часовой пояс"), tz_zones[tz_sel]);
        text(172 * S, 238 * S, l, C_FG);
        text(172 * S, 280 * S, T("Remove installation media and reboot.",
                                 "Уберите установочный носитель и перезагрузитесь."), C_MUTED);
        tl_btn(W / 2, H - 130 * S, T("[ Reboot ]", "[ Перезагрузить ]"), 1);
        tl_footer(T("ENTER - reboot now   ESC - exit to menu",
                    "ENTER - перезагрузить   ESC - выход в меню"));
    } else if (state == ST_ERR) {
        tl_header(T("! ERROR", "! ОШИБКА"));
        tl_center_sc(110 * S, T("Installation failed", "Ошибка установки"), C_RED, 2 * S);
        y = 180 * S;
        for (i = 0; i < nstatus; i++) {
            text(172 * S, y, status_lines[i], C_FG);
            y += 20 * S;
        }
        tl_footer(T("ESC - back to device list", "ESC - назад к выбору диска"));
    }
}

static void redraw(void)
{
    if (text_mode) draw_text(); else draw();
}

int main(int argc, char **argv)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    long long last_log = 0, last_net = 0, last_upd = 0;

    if (argc > 1 && strcmp(argv[1], "--text") == 0)
        text_mode = 1;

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
    state = ST_LANG;
    redraw();

    while (!quit_flag) {
        int act = poll_action(100);
        if (state == ST_RUN) {
            int st = 0;
            pid_t r = waitpid(child_pid, &st, WNOHANG);
            if (r == child_pid) {
                read_log_tail();
                state = (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? ST_OK : ST_ERR;
                redraw();
            } else {
                long long now = (long long)time(NULL);
                if (now != last_log) {
                    last_log = now;
                    read_log_tail();
                    redraw();
                }
            }
            continue;
        }
        if (state == ST_NET && net_job == 1) {
            int st = 0;
            pid_t r = waitpid(bg_pid, &st, WNOHANG);
            long long now = (long long)time(NULL);
            if (r == bg_pid) {
                net_job = (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 2 : 3;
                bg_pid = -1;
                read_net_log();
                redraw();
            } else if (now != last_net) {
                last_net = now;
                read_net_log();
                redraw();
            }
        }
        if (state == ST_UPDATE && upd_job == 1) {
            int st = 0;
            pid_t r = waitpid(bg_pid, &st, WNOHANG);
            long long now = (long long)time(NULL);
            if (r == bg_pid) {
                upd_job = 2;
                bg_pid = -1;
                read_upd_log();
                redraw();
            } else if (now != last_upd) {
                last_upd = now;
                read_upd_log();
                redraw();
            }
        }
        if (act == ACT_NONE) continue;
        if (state == ST_LANG) {
            if (act == ACT_BACK || act == ACT_EXIT) break;
            if (act == ACT_UP || act == ACT_DOWN) { lang = !lang; redraw(); }
            else if (act == ACT_OK) { state = ST_TZ; redraw(); }
        } else if (state == ST_TZ) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_LANG; redraw(); }
            else if (act == ACT_UP) { tz_sel = (tz_sel + NTZ - 1) % NTZ; redraw(); }
            else if (act == ACT_DOWN) { tz_sel = (tz_sel + 1) % NTZ; redraw(); }
            else if (act == ACT_OK) { state = ST_NET; redraw(); }
        } else if (state == ST_NET) {
            int nitems = (net_job != 0) ? 4 : 3;
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_TZ; redraw(); }
            else if (act == ACT_UP) { net_sel = (net_sel + nitems - 1) % nitems; redraw(); }
            else if (act == ACT_DOWN) { net_sel = (net_sel + 1) % nitems; redraw(); }
            else if (act == ACT_OK) {
                if (net_sel == 0) {
                    start_dhcp();
                    redraw();
                } else if (net_sel == 1) {
                    int got = 0;
                    if (osk_text(wifi_ssid, sizeof(wifi_ssid),
                                 "WI-FI: NETWORK NAME (SSID)", "WI-FI: ИМЯ СЕТИ (SSID)", 0) == 1 &&
                        wifi_ssid[0]) {
                        if (osk_text(wifi_pass, sizeof(wifi_pass),
                                     "WI-FI: PASSWORD (empty = open)", "WI-FI: ПАРОЛЬ (пусто = открытая)", 1) == 1)
                            got = 1;
                    }
                    if (got) {
                        start_wifi();
                    }
                    redraw();
                } else if (net_sel == 2) {
                    net_job = 2;   /* пропустить */
                    redraw();
                } else if (net_sel == 3 && nitems == 4 && net_job != 1) {
                    state = ST_UPDATE;
                    upd_sel = 0;
                    redraw();
                }
            }
        } else if (state == ST_UPDATE) {
            int nitems = (upd_job != 0) ? 3 : 2;
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_NET; redraw(); }
            else if (act == ACT_UP) { upd_sel = (upd_sel + nitems - 1) % nitems; redraw(); }
            else if (act == ACT_DOWN) { upd_sel = (upd_sel + 1) % nitems; redraw(); }
            else if (act == ACT_OK) {
                if (upd_sel == 0 && upd_job == 0) {
                    start_updates();
                    redraw();
                } else if (upd_sel == 1) {
                    state = ST_MODE;
                    redraw();
                } else if (upd_sel == 2 && nitems == 3 && upd_job != 1) {
                    state = ST_MODE;
                    redraw();
                }
            }
        } else if (state == ST_MODE) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_UPDATE; redraw(); }
            else if (act == ACT_UP) { mode_sel = (mode_sel + 2) % 3; redraw(); }
            else if (act == ACT_DOWN) { mode_sel = (mode_sel + 1) % 3; redraw(); }
            else if (act == ACT_OK) { state = ST_LIST; scan_targets(); redraw(); }
        } else if (state == ST_LIST) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_MODE; redraw(); }
            else if (act == ACT_UP && ntargets) { sel = (sel + ntargets - 1) % ntargets; redraw(); }
            else if (act == ACT_DOWN && ntargets) { sel = (sel + 1) % ntargets; redraw(); }
            else if (act == ACT_OK && ntargets) { confirm_sel = 0; state = ST_CONFIRM; redraw(); }
        } else if (state == ST_CONFIRM) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_LIST; redraw(); }
            else if (act == ACT_LEFT) { confirm_sel = 0; redraw(); }
            else if (act == ACT_RIGHT) { confirm_sel = 1; redraw(); }
            else if (act == ACT_UP) { confirm_sel = 0; redraw(); }
            else if (act == ACT_DOWN) { confirm_sel = 1; redraw(); }
            else if (act == ACT_OK) {
                if (confirm_sel == 1) {
                    drain_inputs();
                    start_install();
                    redraw();
                } else {
                    state = ST_LIST;
                    redraw();
                }
            }
        } else if (state == ST_OK) {
            if (act == ACT_OK) {
                sync();
                reboot(RB_AUTOBOOT);
                system("/bin/busybox reboot -f 2>/dev/null");
            } else if (act == ACT_BACK || act == ACT_EXIT) {
                break;
            }
        } else if (state == ST_ERR) {
            if (act == ACT_BACK || act == ACT_EXIT) {
                state = ST_LIST;
                scan_targets();
                redraw();
            }
        }
    }
    tilos_tty_graphics(0);
    munmap(fb, (size_t)STRIDE * H);
    close(fbfd);
    return 0;
}
