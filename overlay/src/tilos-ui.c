/* TilOS Gaming Edition - консольный GUI (дашборд на framebuffer).
 *
 * Рисует интерфейс как у настоящей консоли: верхняя панель с часами,
 * плитки игр из /games, подсказки управления. Управление: геймпад
 * (D-Pad/стик, A, Start) и клавиатура (стрелки, Enter, Esc).
 * A — запуск выбранной игры через /usr/bin/tilos-launch.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_panic_assets.h"  /* tilos_font8x16 */
#include "tilos_console.h"

#define MAX_GAMES 64
#define MAX_DEV 16

static unsigned char *fb;
static int W, H, STRIDE, BPP;
static int scale = 1;
static int light_theme = 0;

static char games[MAX_GAMES][256];
static int game_count;

static int devs[MAX_DEV];
static int dev_cnt;

static volatile sig_atomic_t stop_flag;
static void on_sig(int s) { (void)s; stop_flag = 1; }

static void px(int x, int y, unsigned int c)
{
    if (x < 0 || y < 0 || x >= W || y >= H) return;
    if (BPP == 32) {
        unsigned int *p = (unsigned int *)(fb + (size_t)y * STRIDE + (size_t)x * 4);
        *p = c;
    } else if (BPP == 16) {
        unsigned short *p = (unsigned short *)(fb + (size_t)y * STRIDE + (size_t)x * 2);
        *p = (unsigned short)(((c >> 8) & 0xf800) | ((c >> 5) & 0x07e0) | ((c >> 3) & 0x001f));
    }
}

static void rect(int x, int y, int w, int h, unsigned int c)
{
    int i, j;
    for (j = 0; j < h; j++)
        for (i = 0; i < w; i++)
            px(x + i, y + j, c);
}

static void frame(int x, int y, int w, int h, int t, unsigned int c)
{
    rect(x, y, w, t, c);
    rect(x, y + h - t, w, t, c);
    rect(x, y, t, h, c);
    rect(x + w - t, y, t, h, c);
}

static void glyph(int x, int y, char ch, unsigned int c, int sc)
{
    const unsigned char *g;
    int gx, gy;
    if ((unsigned char)ch < 32 || (unsigned char)ch > 127) ch = '?';
    g = tilos_font8x16[(unsigned char)ch - 32];
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx)))
                rect(x + gx * sc, y + gy * sc, sc, sc, c);
}

static int text_w(const char *s, int sc)
{
    return (int)strlen(s) * 9 * sc;
}

static void text(int x, int y, const char *s, unsigned int c, int sc)
{
    while (*s) {
        glyph(x, y, *s, c, sc);
        x += 9 * sc;
        s++;
    }
}

static void text_c(int cx, int y, const char *s, unsigned int c, int sc)
{
    text(cx - text_w(s, sc) / 2, y, s, c, sc);
}

static void copy_trunc(char *dst, const char *src, int maxchars)
{
    int i = 0;
    for (; src[i] && i < maxchars; i++) dst[i] = src[i];
    dst[i] = 0;
}

static void add_dir(const char *dirpath)
{
    DIR *d = opendir(dirpath);
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d)) != NULL && game_count < MAX_GAMES) {
        if (de->d_name[0] == '.') continue;
        if (strncasecmp(de->d_name, "readme", 6) == 0) continue;
        if (strcasecmp(de->d_name, "saves") == 0) continue;
        {
            size_t l = strlen(de->d_name);
            if (l > 4 && strcasecmp(de->d_name + l - 4, ".lic") == 0) continue;
            if (l > 4 && (strcasecmp(de->d_name + l - 4, ".log") == 0 ||
                          strcasecmp(de->d_name + l - 4, ".txt") == 0 ||
                          strcasecmp(de->d_name + l - 3, ".md") == 0 ||
                          strcasecmp(de->d_name + l - 5, ".json") == 0 ||
                          strcasecmp(de->d_name + l - 4, ".ico") == 0)) continue;
        }
        {
            char full[512];
            struct stat st;
            snprintf(full, sizeof(full), "%s/%s", dirpath, de->d_name);
            if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) continue; /* папка с файлами игры, не плитка */
        }
        snprintf(games[game_count], sizeof(games[0]), "%s/%s", dirpath, de->d_name);
        game_count++;
    }
    closedir(d);
}

static void load_games(void)
{
    game_count = 0;
    add_dir("/games");
    add_dir("/apps");
    add_dir("/mnt/games/Games");
    add_dir("/mnt/games/Apps");
    add_dir("/mnt/games");

    /* сортировка по имени */
    int i, j;
    for (i = 0; i < game_count; i++)
        for (j = i + 1; j < game_count; j++)
            if (strcmp(games[i], games[j]) > 0) {
                char tmp[256];
                strcpy(tmp, games[i]);
                strcpy(games[i], games[j]);
                strcpy(games[j], tmp);
            }

    /* виртуальные системные плитки — всегда в конце меню */
    if (game_count < MAX_GAMES) strcpy(games[game_count++], "@@LOGOUT");
    if (game_count < MAX_GAMES) strcpy(games[game_count++], "@@POWER");
}

static void title_of(const char *path, char *out, int maxchars)
{
    if (strcmp(path, "@@LOGOUT") == 0) { copy_trunc(out, "LOG OUT", maxchars); return; }
    if (strcmp(path, "@@POWER") == 0)  { copy_trunc(out, "POWER OFF", maxchars); return; }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    copy_trunc(out, base, 64);
    char *dot = strrchr(out, '.');
    if (dot && strlen(out) > 4) *dot = 0;
    copy_trunc(out, out, maxchars);
}

/* ================= локальные учётные записи и звук системы ================= */

static char current_user[64];
static int sound_enabled = 1;

/* --- кнопки (объявлены здесь: используются экраном входа и клавиатурой) --- */
static int want_left, want_right, want_up, want_down, want_a, want_b, want_start;

/* прототипы для osk_text/login_screen (определения ниже в файле) */
static void draw_background(void);
static void pump_input(int timeout_ms);

/* Воспроизвести звук системы (если звук включён и файл есть). Не блокирует. */
static void play_sound(const char *name)
{
    char path[128];
    pid_t pid;
    if (!sound_enabled) return;
    snprintf(path, sizeof(path), "/usr/share/tilos/sounds/%s.wav", name);
    if (access(path, R_OK) != 0) return;
    pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "/usr/bin/tilos-play", path, (char *)NULL);
        _exit(0);
    }
}

/* Выключение: джингл + poweroff (не возвращается). */
static void do_poweroff(void)
{
    tilos_tty_graphics(0);
    system("/usr/bin/tilos-poweroff");
    system("/bin/busybox poweroff -f");
    for (;;) sleep(60);
}

/* Уборка завершившихся дочерних (звук и т.п.), чтобы не копились зомби. */
static void reap_children(void)
{
    while (waitpid(-1, NULL, WNOHANG) > 0) ;
}

/* Каталог аккаунтов: на игровом диске (переживает перезагрузку), иначе в RAM. */
static const char *account_dir(void)
{
    struct stat st;
    if (stat("/mnt/games/Config", &st) == 0 && S_ISDIR(st.st_mode))
        return "/mnt/games/Config/accounts";
    return "/etc/tilos-accounts";
}

static int read_accounts(char names[][64], int maxn)
{
    const char *dir = account_dir();
    DIR *d = opendir(dir);
    struct dirent *de;
    int n = 0;
    if (!d) return 0;
    while ((de = readdir(d)) != NULL && n < maxn) {
        size_t l = strlen(de->d_name);
        if (l < 5 || strcmp(de->d_name + l - 4, ".acc") != 0) continue;
        if (de->d_name[0] == '.') continue;
        copy_trunc(names[n], de->d_name, 64);
        names[n][l - 4] = 0;
        n++;
    }
    closedir(d);
    return n;
}

static int account_has_password(const char *name)
{
    char path[192], line[192];
    FILE *f;
    snprintf(path, sizeof(path), "%s/%s.acc", account_dir(), name);
    f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "pass=", 5) == 0 && line[5] != 0 && line[5] != '\n') {
            fclose(f);
            return 1;
        }
    }
    fclose(f);
    return 0;
}

/* --- экранная клавиатура (геймпад) ---
 * Ввод строки в line (до size-1 симв.). secret рисует '*'.
 * Возврат: 1 = ОК (START или "OK"), 0 = отмена ("BACK"). */
static int osk_text(char *line, size_t size, const char *prompt, int secret)
{
    static const char *rows[4] = {
        "1234567890",
        "qwertyuiop",
        "asdfghjkl",
        "zxcvbnm-_.",
    };
    static const char *acts[4] = { "SPACE", "DEL", "OK", "BACK" };
    const int S = scale;
    const int rn = 4;
    const int cell = 36 * S;
    const int row_h = 44 * S;
    const int arn = rn + 1;
    unsigned int white = light_theme ? 0x00101818 : 0x00f0f4f8;
    unsigned int muted = light_theme ? 0x00505a60 : 0x0090a0b0;
    unsigned int green = light_theme ? 0x001e9a3c : 0x00a8ff50;
    unsigned int panel = light_theme ? 0x00dfece4 : 0x00262e38;
    unsigned int panel_sel = light_theme ? 0x00a8d4a8 : 0x001c3a1c;
    int r = 0, c = 0, len = 0, done = 0;
    size_t cap = size - 1;

    for (;;) {
        int i, k;
        char show[128];
        draw_background();
        text_c(W / 2, 30 * S, prompt, white, 2 * S);

        if (secret) {
            for (i = 0; i < len && i < 120; i++) show[i] = '*';
            show[i < 120 ? i : 120] = 0;
        } else {
            copy_trunc(show, line, 120);
        }
        frame(W / 2 - 220 * S, 76 * S, 440 * S, 40 * S, 2, green);
        text_c(W / 2, 88 * S, show[0] ? show : "_", white, 2 * S);

        for (i = 0; i < rn; i++) {
            int nk = (int)strlen(rows[i]);
            int wrow = nk * (cell + 6 * S) - 6 * S;
            int x = (W - wrow) / 2;
            for (k = 0; k < nk; k++) {
                char b[2] = { rows[i][k], 0 };
                int sel = (r == i) && (c == k);
                rect(x + k * (cell + 6 * S), 150 * S + i * row_h, cell, row_h - 8 * S,
                     sel ? panel_sel : panel);
                frame(x + k * (cell + 6 * S), 150 * S + i * row_h, cell, row_h - 8 * S,
                      sel ? 2 : 1, sel ? green : muted);
                text_c(x + k * (cell + 6 * S) + cell / 2, 150 * S + i * row_h + 10 * S, b, white, S);
            }
        }
        {
            int aw = 190 * S, n = 4, total = n * aw + (n - 1) * 8 * S;
            int x = (W - total) / 2;
            int ay = 150 * S + rn * row_h + 12 * S;
            for (i = 0; i < n; i++) {
                int sel = (r == rn) && (c == i);
                rect(x + i * (aw + 8 * S), ay, aw, row_h - 8 * S, sel ? panel_sel : panel);
                frame(x + i * (aw + 8 * S), ay, aw, row_h - 8 * S, sel ? 2 : 1, sel ? green : muted);
                text_c(x + i * (aw + 8 * S) + aw / 2, ay + 10 * S, acts[i], white, S);
            }
            text_c(W / 2, ay + row_h + 8 * S, "A - press key   B - backspace   START - OK", muted, S);
        }

        pump_input(60);
        if (want_b) { want_b = 0; if (len > 0) line[--len] = 0; }

        if (r < rn) {
            int nk = (int)strlen(rows[r]);
            if (want_left)  { want_left  = 0; c = (c + nk - 1) % nk; }
            if (want_right) { want_right = 0; c = (c + 1) % nk; }
            if (want_up)    { want_up    = 0; r = (r + rn - 1) % arn; }
            if (want_down)  { want_down  = 0; r = (r + 1) % arn; }
            if (r == rn && c > 3) c = 3;
            if (want_a) {
                want_a = 0;
                if (len < (int)cap) { line[len++] = rows[r][c]; line[len] = 0; play_sound("tilos-key"); }
            }
        } else {
            if (want_left)  { want_left  = 0; c = (c + 3) % 4; }
            if (want_right) { want_right = 0; c = (c + 1) % 4; }
            if (want_up)    { want_up    = 0; r = rn - 1; }
            if (want_down)  { want_down  = 0; r = 0; }
            if (want_a) {
                want_a = 0;
                if (c == 0) {
                    if (len < (int)cap) { line[len++] = ' '; line[len] = 0; play_sound("tilos-key"); }
                } else if (c == 1) {
                    if (len > 0) line[--len] = 0;
                } else if (c == 2) {
                    done = 1;
                } else {
                    return 0;
                }
            }
        }
        if (want_start) { want_start = 0; if (len > 0) done = 1; }
        if (done) return 1;
        if (stop_flag) return 0;
    }
}

/* Экран входа: выбор аккаунта / создание нового / выключение.
 * Возврат: 1 = вход (current_user заполнен), 0 = остановка. */
static int login_screen(void)
{
    char names[16][64] = {{0}};
    int n = 0, sel = 0, try_shown = 0;
    const int S = scale;
    unsigned int white = light_theme ? 0x00101818 : 0x00f0f4f8;
    unsigned int muted = light_theme ? 0x00505a60 : 0x0090a0b0;
    unsigned int green = light_theme ? 0x001e9a3c : 0x00a8ff50;
    unsigned int red = 0x00ff5050;

    n = read_accounts(names, 16);
    if (n == 0) {
        /* первый запуск: создаём администратора (без пароля, потом поставит) */
        system("/usr/bin/tilos-accounts add admin");
        n = read_accounts(names, 16);
    }

    for (;;) {
        int i;
        const int per = 3;
        const int cw = 200 * S, ch2 = 100 * S, gap = 18 * S;
        int can_add = (n < 16);
        int count = can_add ? n + 2 : n + 1;
        int percol = (count + per - 1) / per;
        int totalw = per * cw + (per - 1) * gap;
        int x0 = (W - totalw) / 2;
        int y0 = 150 * S;

        draw_background();
        text_c(W / 2, 40 * S, "TilOS", green, 4 * S);
        text_c(W / 2, 92 * S, "SELECT ACCOUNT", white, 2 * S);

        for (i = 0; i < count; i++) {
            int x = x0 + (i % per) * (cw + gap);
            int y = y0 + (i / per) * (ch2 + gap);
            int selc = (i == sel);
            rect(x, y, cw, ch2, selc ? (light_theme ? 0x00a8d4a8 : 0x001c3a1c)
                                     : (light_theme ? 0x00dfece4 : 0x00262e38));
            frame(x, y, cw, ch2, selc ? 3 : 1, selc ? green : muted);
            if (i < n) {
                text_c(x + cw / 2, y + 22 * S, names[i], white, 2 * S);
                text_c(x + cw / 2, y + 56 * S,
                       account_has_password(names[i]) ? "PASSWORD" : "NO PASSWORD", muted, S);
            } else if (can_add && i == n) {
                text_c(x + cw / 2, y + 42 * S, "+ NEW ACCOUNT", white, 2 * S);
            } else {
                text_c(x + cw / 2, y + 42 * S, "POWER OFF", white, 2 * S);
            }
        }
        text_c(W / 2, y0 + percol * (ch2 + gap) + 12 * S,
               "A - ENTER   D-PAD - MOVE", muted, S);
        if (try_shown)
            text_c(W / 2, H - 44 * S, "WRONG PASSWORD", red, 2 * S);

        pump_input(60);
        reap_children();
        if (want_left)  { want_left  = 0; sel = (sel + count - 1) % count; }
        if (want_right) { want_right = 0; sel = (sel + 1) % count; }
        if (want_up)    { want_up    = 0; sel = (sel + per - 1) % count; }
        if (want_down)  { want_down  = 0; if (sel + per < count) sel += per; }
        if (want_b)     { want_b = 0; }
        if (want_a) {
            want_a = 0;
            if (sel < n) {
                const char *name = names[sel];
                if (account_has_password(name)) {
                    char pw[64] = {0};
                    if (osk_text(pw, sizeof(pw), "ENTER PASSWORD", 1) == 1) {
                        char cmd[200];
                        snprintf(cmd, sizeof(cmd),
                                 "/usr/bin/tilos-accounts check '%s' '%s'", name, pw);
                        if (system(cmd) == 0) {
                            try_shown = 0;
                            copy_trunc(current_user, name, 64);
                            snprintf(cmd, sizeof(cmd),
                                     "/usr/bin/tilos-accounts setcurrent '%s'", name);
                            system(cmd);
                            play_sound("tilos-login");
                            return 1;
                        }
                        try_shown = 1;
                    }
                } else {
                    copy_trunc(current_user, name, 64);
                    play_sound("tilos-login");
                    return 1;
                }
            } else if (can_add && sel == n) {
                char nm[64] = {0}, pw[64] = {0}, cmd[240];
                if (osk_text(nm, sizeof(nm), "NEW ACCOUNT: NAME", 0) == 1 && nm[0]) {
                    if (osk_text(pw, sizeof(pw), "NEW ACCOUNT: PASSWORD (VIP = none)", 1) == 1) {
                        snprintf(cmd, sizeof(cmd), "/usr/bin/tilos-accounts add '%s' '%s'", nm, pw);
                        system(cmd);
                        n = read_accounts(names, 16);
                        copy_trunc(current_user, nm, 64);
                        snprintf(cmd, sizeof(cmd), "/usr/bin/tilos-accounts setcurrent '%s'", nm);
                        system(cmd);
                        play_sound("tilos-login");
                        return 1;
                    }
                }
            } else {
                do_poweroff();
            }
        }
        if (stop_flag) break;
    }
    return 0;
}

static void open_inputs(void)
{
    DIR *d = opendir("/dev/input");
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d)) != NULL && dev_cnt < MAX_DEV) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char p[64];
        snprintf(p, sizeof(p), "/dev/input/%s", de->d_name);
        int fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) devs[dev_cnt++] = fd;
    }
    closedir(d);
}

static void rescan_inputs(void)
{
    int i;
    for (i = 0; i < dev_cnt; i++) close(devs[i]);
    dev_cnt = 0;
    open_inputs();
}

/* --- кнопки --- */
static void handle_key(unsigned int code, int value)
{
    if (value == 0) return;
    switch (code) {
    case KEY_LEFT: case BTN_DPAD_LEFT:
        want_left = 1; break;
    case KEY_RIGHT: case BTN_DPAD_RIGHT:
        want_right = 1; break;
    case KEY_UP: case BTN_DPAD_UP:
        want_up = 1; break;
    case KEY_DOWN: case BTN_DPAD_DOWN:
        want_down = 1; break;
    case KEY_ENTER: case KEY_SPACE: case BTN_SOUTH:
        want_a = 1; break;
    case KEY_ESC: case BTN_START:
        want_start = 1; break;
    case BTN_EAST:
        want_b = 1; break; /* B = back / стереть */
    default: break;
    }
}

static void pump_input(int timeout_ms)
{
    struct pollfd pfds[MAX_DEV];
    int i;

    for (i = 0; i < dev_cnt; i++) {
        pfds[i].fd = devs[i];
        pfds[i].events = POLLIN;
    }
    int r = poll(pfds, dev_cnt, timeout_ms);
    if (r <= 0) return;
    for (i = 0; i < dev_cnt; i++) {
        if (!(pfds[i].revents & POLLIN)) continue;
        struct input_event ev;
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY)
                handle_key(ev.code, ev.value);
            else if (ev.type == EV_ABS) {
                if (ev.code == ABS_X || ev.code == ABS_HAT0X) {
                    if (ev.value < -2000) want_left = 1;
                    if (ev.value > 2000) want_right = 1;
                }
                if (ev.code == ABS_Y || ev.code == ABS_HAT0Y) {
                    if (ev.value < -2000) want_up = 1;
                    if (ev.value > 2000) want_down = 1;
                }
            }
        }
    }
}

/* Сбросить накопившиеся в evdev события: пока работало дочернее приложение
 * (Settings, Browser...), его клавиши (например ESC/START) остались в очереди
 * родителя и не должны потом закрывать/двигать главное меню. */
static void drain_inputs(void)
{
    struct input_event ev;
    int i;
    for (i = 0; i < dev_cnt; i++)
        while (read(devs[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
            ;
}

static int last_min = -1;

static void load_theme(void)
{
    FILE *f = fopen("/etc/tilos.conf", "r");
    char line[128];
    light_theme = 0;
    sound_enabled = 1;
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "theme=light", 11) == 0) light_theme = 1;
            if (strncmp(line, "sound=0", 7) == 0) sound_enabled = 0;
        }
        fclose(f);
    }
    /* персональные настройки пользователя (из его .acc на игровом диске) */
    if (current_user[0]) {
        char path[192];
        snprintf(path, sizeof(path), "%s/%s.acc", account_dir(), current_user);
        f = fopen(path, "r");
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "theme=light", 11) == 0) light_theme = 1;
                if (strncmp(line, "sound=0", 7) == 0) sound_enabled = 0;
            }
            fclose(f);
        }
    }
}

static void draw_background(void)
{
    /* градиент + зелёное свечение (тёмная или светлая тема) */
    int y, x;
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            int dx = (x - W / 2), dy = (y - H / 2);
            int d2 = (int)(((long long)dx * dx + (long long)dy * dy) / ((long long)W * W / 3 + 1));
            int glow = d2 < 100 ? (100 - d2) : 0;
            unsigned int r, g, b;
            if (light_theme) {
                r = 238 - glow * 10 / 100;
                g = 244 - glow * 6 / 100;
                b = 240 - glow * 10 / 100;
            } else {
                r = 4 + glow * 2 / 50;
                g = 7 + glow * 14 / 100;
                b = 11 + glow * 2 / 50;
            }
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            px(x, y, (r << 16) | (g << 8) | b);
        }
    }
}

static void draw_ui(int sel)
{
    char buf[64], tbuf[32];
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    int i;

    draw_background();

    int S = scale;  /* масштаб шрифтов/плиток */
    unsigned int green = light_theme ? 0x001e9a3c : 0x00a8ff50;
    unsigned int white = light_theme ? 0x00101818 : 0x00f0f4f8;
    unsigned int muted = light_theme ? 0x00505a60 : 0x0090a0b0;
    unsigned int panel = light_theme ? 0x00ffffff : 0x00121820;
    unsigned int panel_sel = light_theme ? 0x00e4f6e4 : 0x001c2a1c;
    unsigned int bar = light_theme ? 0x00d8e0dc : 0x000a0e14;
    unsigned int line = light_theme ? 0x00aab8b0 : 0x00203030;
    unsigned int cartb = light_theme ? 0x00dfece4 : 0x00262e38;
    unsigned int cart = light_theme ? 0x00cfe0d4 : 0x00161e16;
    unsigned int dotoff = light_theme ? 0x00b8c6be : 0x00303a44;

    /* верхняя панель */
    rect(0, 0, W, 48 * S, bar);
    rect(0, 48 * S, W, 2, line);
    text(24 * S, 12 * S, "TilOS", green, 2 * S);
    text(24 * S + 5 * 9 * 2 * S + 16, 16 * S, "GAMING EDITION", muted, S);
    if (tm) {
        strftime(tbuf, sizeof(tbuf), "%H:%M", tm);
        text(W - 24 * S - text_w(tbuf, 2 * S), 12 * S, tbuf, white, 2 * S);
        last_min = tm->tm_min;
    }
    if (current_user[0]) {
        char ubuf[80];
        snprintf(ubuf, sizeof(ubuf), "USER %s", current_user);
        text(W - 24 * S - text_w(ubuf, S), 30 * S, ubuf, muted, S);
    }

    /* заголовок */
    text_c(W / 2, 70 * S, "GAME LIBRARY", white, 2 * S);
    rect(W / 2 - 60 * S, 70 * S + 16 * 2 * S + 8, 120 * S, 2, green);

    if (game_count == 0) {
        text_c(W / 2, H / 2 - 20 * S, "NO GAMES FOUND", muted, 2 * S);
        text_c(W / 2, H / 2 + 20 * S, "put games (.tilos .sh .iso .bin .cue) to /games or TILOSGAMES partition", muted, S);
    } else {
        int tw = 220 * S, th = 250 * S, gap = 24 * S;
        int per_page = (W - 80 * S) / (tw + gap);
        if (per_page < 1) per_page = 1;
        int page = sel / per_page;
        int first = page * per_page;

        int total = per_page * tw + (per_page - 1) * gap;
        int x0 = (W - total) / 2;
        int y0 = 160 * S;

        for (i = 0; i < per_page; i++) {
            int idx = first + i;
            if (idx >= game_count) break;
            int x = x0 + i * (tw + gap);
            int issel = (idx == sel);
            rect(x, y0, tw, th, issel ? panel_sel : panel);
            frame(x, y0, tw, th, issel ? 3 : 1, issel ? green : cartb);

            /* «картридж»/обложка */
            int icx = x + tw / 2, icy = y0 + 78 * S;
            rect(icx - 60 * S, icy - 40 * S, 120 * S, 80 * S, cart);
            frame(icx - 60 * S, icy - 40 * S, 120 * S, 80 * S, 2, issel ? green : muted);
            rect(icx - 34 * S, icy - 18 * S, 68 * S, 36 * S, issel ? green : cartb);

            char name[64];
            title_of(games[idx], name, 18);
            text_c(icx, y0 + 150 * S, name, issel ? white : muted, S);
            if (issel)
                text_c(icx, y0 + 150 * S + 22 * S, "PRESS A", green, S);
        }

        /* индикатор страниц */
        int pages = (game_count + per_page - 1) / per_page;
        if (pages > 1) {
            int dots = pages * 18 * S;
            int dx = (W - dots) / 2;
            int dy = y0 + th + 26 * S;
            for (i = 0; i < pages; i++) {
                int on = (i == page);
                rect(dx + i * 18 * S, dy, 10 * S, 10 * S, on ? green : dotoff);
            }
        }
    }

    /* нижняя подсказка */
    rect(0, H - 44 * S, W, 44 * S, bar);
    rect(0, H - 44 * S - 2, W, 2, line);
    snprintf(buf, sizeof(buf), "A - PLAY   LEFT/RIGHT - SELECT   START - LOG OUT   %d/%d",
             game_count ? sel + 1 : 0, game_count);
    text_c(W / 2, H - 30 * S, buf, muted, S);
}

/* Обновление только часов в верхней панели (раз в минуту). */
static void draw_clock_patch(void)
{
    char tbuf[32];
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    int S = scale;
    if (!tm) return;
    if (tm->tm_min == last_min) return;
    last_min = tm->tm_min;
    strftime(tbuf, sizeof(tbuf), "%H:%M", tm);
    int tw = text_w(tbuf, 2 * S);
    int x = W - 24 * S - tw;
    unsigned int bar = light_theme ? 0x00d8e0dc : 0x000a0e14;
    unsigned int white = light_theme ? 0x00101818 : 0x00f0f4f8;
    rect(x - 10, 0, tw + 10 + 24 * S, 48 * S, bar);
    text(x, 12 * S, tbuf, white, 2 * S);
}

static void draw_message(const char *line1, const char *line2)
{
    int S = scale;
    draw_background();
    text_c(W / 2, H / 2 - 30 * S, line1, 0x00a8ff50, 2 * S);
    if (line2) text_c(W / 2, H / 2 + 10 * S, line2, 0x00f0f4f8, S);
}

static int launch_game(const char *path)
{
    pid_t pid;
    int st = 0;

    /* вернуть консоли текстовый режим: сообщения tilos-launch/скриптов видны */
    tilos_tty_graphics(0);
    pid = fork();
    if (pid == 0) {
        int tty = open("/dev/tty1", O_RDWR);
        if (tty >= 0) {
            dup2(tty, 0); dup2(tty, 1); dup2(tty, 2);
            if (tty > 2) close(tty);
        }
        execl("/bin/sh", "sh", "/usr/bin/tilos-launch", path, (char *)NULL);
        _exit(127);
    }
    /* Ждём ИМЕННО приложение (waitpid по pid). wait() без pid мог вернуться
     * на завершившемся дочернем процессе звука (tilos-play), и меню
     * перерисовывалось бы поверх ещё работающего браузера/игры. */
    if (pid > 0) {
        while (waitpid(pid, &st, 0) < 0) {
            if (errno != EINTR) { st = -1; break; }
        }
    } else {
        st = -1;
    }
    /* после выхода приложения снова прячем fbcon за GUI */
    tilos_tty_noecho();
    tilos_tty_graphics(1);
    drain_inputs();
    want_left = want_right = want_a = want_start = 0;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void draw_boot_logo(void)
{
    int S = scale;
    draw_background();
    text_c(W / 2, H / 2 - 80 * S, "TilOS", 0x00a8ff50, 7 * S);
    text_c(W / 2, H / 2 + 40 * S, "GAMING EDITION", 0x00c8d4e8, 2 * S);
    if (current_user[0]) {
        char w[96];
        snprintf(w, sizeof(w), "WELCOME, %s", current_user);
        text_c(W / 2, H / 2 + 92 * S, w, 0x00f0f4f8, 2 * S);
    }
}

/* Предупреждение о неподходящем формате вставленного диска.
 * tilos-mountgames пишет /tmp/tilos-media-warning: строка "ID <dev>",
 * вторая строка - текст сообщения. Показываем один раз на устройство. */
static char last_media_warn[128];
static char media_warn_msg[128];

static void draw_disk_warning(void)
{
    int S = scale;
    int pw = 680 * S, ph = 140 * S;
    int x = (W - pw) / 2, y = (H - ph) / 2;
    draw_background();
    rect(x, y, pw, ph, 0x00101820);
    frame(x, y, pw, ph, 2, 0x00ff5050);
    text_c(W / 2, y + 28 * S, "UNSUPPORTED DISK FORMAT", 0x00ff5050, S);
    text_c(W / 2, y + 68 * S, media_warn_msg, 0x00f0f4f8, S);
    text_c(W / 2, y + 98 * S, "Insert a TILOSGAMES disk with TILOS.ICO marker", 0x0090a0b0, S);
}

static int check_media_warning(void)
{
    FILE *f = fopen("/tmp/tilos-media-warning", "r");
    char id[128], msg[128];
    size_t l;
    if (!f) return 0;
    if (!fgets(id, sizeof(id), f) || !fgets(msg, sizeof(msg), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    l = strlen(id); while (l > 0 && (id[l-1] == '\n' || id[l-1] == '\r')) id[--l] = 0;
    l = strlen(msg); while (l > 0 && (msg[l-1] == '\n' || msg[l-1] == '\r')) msg[--l] = 0;
    if (strcmp(id, last_media_warn) == 0) return 0;
    snprintf(last_media_warn, sizeof(last_media_warn), "%s", id);
    snprintf(media_warn_msg, sizeof(media_warn_msg), "%s", msg);
    return 1;
}

/* Главное меню игр. Возврат: 0 = выход в экран входа; 1 = остановка/выключено. */
static int menu_loop(void)
{
    int sel = 0, show_logo = 1;
    time_t logo_start = time(NULL);
    load_games();
    draw_boot_logo();

    while (!stop_flag) {
        if (show_logo) {
            if (time(NULL) - logo_start >= 2) {
                show_logo = 0;
                last_min = -1;
                play_sound("tilos-welcome");
                draw_ui(sel);
            }
            pump_input(100);
            continue;
        }

        draw_clock_patch();

        /* ленивая перезагрузка списка игр (если подключили флешку) */
        static int scan_tick = 0;
        if (++scan_tick >= 40) {
            scan_tick = 0;
            int old = game_count;
            load_theme();
            load_games();
            if (game_count != old) {
                if (sel >= game_count) sel = game_count ? game_count - 1 : 0;
                draw_ui(sel);
            }
        }

        pump_input(60);
        reap_children();
        {
            static int media_tick = 0;
            if (++media_tick >= 10) {
                media_tick = 0;
                if (check_media_warning()) {
                    draw_disk_warning();
                    sleep(4);
                    draw_ui(sel);
                }
            }
        }

        /* кнопки, не используемые в меню, просто гасим */
        want_up = want_down = want_b = 0;

        if (want_start) { want_start = 0; play_sound("tilos-logout"); return 0; }
        if (want_left) {
            want_left = 0;
            if (game_count) {
                int os = sel;
                sel = (sel + game_count - 1) % game_count;
                if (sel != os) play_sound("tilos-move");
                draw_ui(sel);
            }
        }
        if (want_right) {
            want_right = 0;
            if (game_count) {
                int os = sel;
                sel = (sel + 1) % game_count;
                if (sel != os) play_sound("tilos-move");
                draw_ui(sel);
            }
        }
        if (want_a) {
            want_a = 0;
            if (game_count) {
                if (strcmp(games[sel], "@@POWER") == 0) {
                    play_sound("tilos-select");
                    do_poweroff();
                }
                if (strcmp(games[sel], "@@LOGOUT") == 0) {
                    play_sound("tilos-logout");
                    return 0;
                }
                int rc;
                play_sound("tilos-select");
                draw_message("STARTING...", games[sel]);
                usleep(300000);
                rc = launch_game(games[sel]);
                load_theme();
                load_games();
                if (sel >= game_count) sel = game_count ? game_count - 1 : 0;
                if (rc == 10) {
                    play_sound("tilos-error");
                    draw_message("NO LICENSE", "put .lic or .open.lic next to the game");
                    sleep(3);
                } else if (rc == 11) {
                    play_sound("tilos-error");
                    draw_message("LICENSE INVALID", "fake/unsigned .lic rejected - use valid .open.lic");
                    sleep(3);
                } else if (rc == 12) {
                    play_sound("tilos-error");
                    draw_message("LICENSE INVALID", "license number is not divisible by 16");
                    sleep(3);
                } else if (rc != 0) {
                    play_sound("tilos-error");
                    draw_message("GAME FAILED", "open Diagnostics / Logs for details");
                    sleep(3);
                }
                draw_ui(sel);
            }
        }
    }
    return 1;
}

int main(void)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGCHLD, SIG_DFL);

    /* клавиатура читается из /dev/input, поэтому эхо tty1 отключаем,
     * а fbcon переводим в KD_GRAPHICS, чтобы не печатал поверх GUI */
    tilos_tty_enter();

    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) { fprintf(stderr, "tilos-ui: no /dev/fb0\n"); return 1; }
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0) return 1;
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0) return 1;
    W = vi.xres; H = vi.yres; BPP = vi.bits_per_pixel;
    STRIDE = fi.line_length;
    size_t fbsize = (size_t)STRIDE * H;
    fb = mmap(NULL, fbsize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) { fprintf(stderr, "tilos-ui: mmap failed\n"); return 1; }

    scale = (W >= 1600) ? 2 : 1;
    if (W >= 3400) scale = 3;

    open_inputs();
    load_theme();

    /* джингл включения (фоном, не блокируя GUI) */
    play_sound("tilos-boot");

    for (;;) {
        int r = login_screen();
        if (r != 1 || stop_flag) break;      /* выключение/стоп */

        /* вход выполнен: current_user задан */
        last_min = -1;
        load_theme();
        menu_loop();
        if (stop_flag) break;                /* сигнал биоса/выключения */

        /* выход из меню = разлогин: возвращаемся к экрану входа */
        drain_inputs();
        want_left = want_right = want_up = want_down = want_a = want_b = want_start = 0;
    }

    munmap(fb, fbsize);
    close(fbfd);
    return 0;
}
