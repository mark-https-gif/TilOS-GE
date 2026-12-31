/* TilOS Gaming Edition - установщик.
 * Шаги: язык -> часовой пояс -> выбор диска/раздела -> подтверждение
 * (по умолчанию выбрано "Отмена", чтобы случайно не стереть диск) -> установка.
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

enum { ST_LANG = 0, ST_TZ, ST_MODE, ST_LIST, ST_CONFIRM, ST_RUN, ST_OK, ST_ERR };
static int state = ST_LANG;
static int lang = 0;             /* 0 = English, 1 = Русский */
static int tz_sel = 0;
static int mode_sel = 0;         /* 0 = alongside, 1 = auto (wipe), 2 = manual */
static int confirm_sel = 0;      /* 0 = Cancel, 1 = Install */

static const char *lang_names[] = { "English", "Русский" };
static const char *tz_zones[] = { "UTC", "Europe/Moscow", "Europe/Berlin",
                                  "Asia/Novosibirsk", "Asia/Vladivostok", "America/New_York" };
static const char *tz_labels[] = { "UTC (UTC+0)", "Moscow (UTC+3)", "Berlin (UTC+1)",
                                   "Novosibirsk (UTC+7)", "Vladivostok (UTC+10)", "New York (UTC-5)" };
#define NTZ 6

static pid_t child_pid;
static char status_lines[16][100];
static int nstatus;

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
static unsigned int C_RED = 0x00ff5050, C_YELLOW = 0x00ffe850;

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
            /* в режиме авто показываем ТОЛЬКО целые диски */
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
        execl("/bin/sh", "sh", "/usr/bin/tilos-install", targets[sel].dev,
              tz_zones[tz_sel], lang ? "ru" : "en",
              mode_sel == 2 ? "manual" : "auto", (char *)NULL);
        _exit(127);
    }
    state = ST_RUN;
    read_log_tail();
}

static void button(int x, int y, int w, const char *label, int active)
{
    rect(x, y, w, 28 * S, active ? 0x001c2a1c : C_PANEL);
    frame(x, y, w, 28 * S, active ? 2 : 1, active ? C_GREEN : C_MUTED);
    text_c(x + w / 2, y + 6 * S, label, active ? C_GREEN : C_MUTED);
}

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
        y = 126 * S;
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
    state = ST_LANG;
    draw();

    while (!quit_flag) {
        int act = poll_action(100);
        if (state == ST_RUN) {
            int st = 0;
            pid_t r = waitpid(child_pid, &st, WNOHANG);
            if (r == child_pid) {
                read_log_tail();
                state = (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? ST_OK : ST_ERR;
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
        if (state == ST_LANG) {
            if (act == ACT_BACK || act == ACT_EXIT) break;
            if (act == ACT_UP || act == ACT_DOWN) { lang = !lang; draw(); }
            else if (act == ACT_OK) { state = ST_TZ; draw(); }
        } else if (state == ST_TZ) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_LANG; draw(); }
            else if (act == ACT_UP) { tz_sel = (tz_sel + NTZ - 1) % NTZ; draw(); }
            else if (act == ACT_DOWN) { tz_sel = (tz_sel + 1) % NTZ; draw(); }
            else if (act == ACT_OK) { state = ST_MODE; draw(); }
        } else if (state == ST_MODE) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_TZ; draw(); }
            else if (act == ACT_UP) { mode_sel = (mode_sel + 2) % 3; draw(); }
            else if (act == ACT_DOWN) { mode_sel = (mode_sel + 1) % 3; draw(); }
            else if (act == ACT_OK) { state = ST_LIST; scan_targets(); draw(); }
        } else if (state == ST_LIST) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_TZ; draw(); }
            else if (act == ACT_UP && ntargets) { sel = (sel + ntargets - 1) % ntargets; draw(); }
            else if (act == ACT_DOWN && ntargets) { sel = (sel + 1) % ntargets; draw(); }
            else if (act == ACT_OK && ntargets) { confirm_sel = 0; state = ST_CONFIRM; draw(); }
        } else if (state == ST_CONFIRM) {
            if (act == ACT_BACK || act == ACT_EXIT) { state = ST_LIST; draw(); }
            else if (act == ACT_LEFT) { confirm_sel = 0; draw(); }
            else if (act == ACT_RIGHT) { confirm_sel = 1; draw(); }
            else if (act == ACT_UP) { confirm_sel = 0; draw(); }
            else if (act == ACT_DOWN) { confirm_sel = 1; draw(); }
            else if (act == ACT_OK) {
                if (confirm_sel == 1) {
                    drain_inputs();
                    start_install();
                    draw();
                } else {
                    state = ST_LIST;
                    draw();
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
                draw();
            }
        }
    }
    tilos_tty_graphics(0);
    munmap(fb, (size_t)STRIDE * H);
    close(fbfd);
    return 0;
}
