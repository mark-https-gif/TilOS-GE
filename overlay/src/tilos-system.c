/* TilOS System Center:
 *   info  - System Information (CPU/RAM/uptime/sensors/display/storage)
 *   games - Game Manager (games/apps, .lic validation, clear errors, launch)
 *   net   - Network Manager (interfaces, MAC, IP, cable/Wi-Fi, route, internet)
 *   input - Input & Controls (devices, live events, button mapping, conflicts)
 *   logs  - Diagnostics / Logs (Xorg/Unity logs, dmesg, mounts, X11 diag)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <dirent.h>
#include <glob.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <linux/fb.h>
#include <linux/input.h>

#include "tilos_panic_assets.h"
#include "tilos_console.h"

#define MAX_LINES 180
#define LINE_LEN 120
#define MAX_DEV 16
#define MAX_GAMES 40

static unsigned char *fb;
static int W, H, STRIDE, BPP, S;
static char lines[MAX_LINES][LINE_LEN];
static int nlines, scroll;
static int cur_tab;
static int prev_tab = -1;
static int quit_flag;
static void on_sig(int s) { (void)s; quit_flag = 1; }

static const char *tab_names[] = { "SYSINFO", "GAMES", "NETWORK", "INPUT", "LOGS" };
#define NTABS 5

/* ---------------------------------------------------------- fb helpers */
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
static void glyph(int x, int y, char ch, unsigned int c)
{
    const unsigned char *g;
    int gx, gy;
    if ((unsigned char)ch < 32 || (unsigned char)ch > 126) ch = '?';
    g = tilos_font8x16[(unsigned char)ch - 32];
    for (gy = 0; gy < 16; gy++)
        for (gx = 0; gx < 8; gx++)
            if (g[gy] & (1 << (7 - gx)))
                rect(x + gx * S, y + gy * S, S, S, c);
}
static int text_w(const char *s) { return (int)strlen(s) * 9 * S; }
static void text(int x, int y, const char *s, unsigned int c)
{
    while (*s) { glyph(x, y, *s, c); x += 9 * S; s++; }
}
static void text_c(int cx, int y, const char *s, unsigned int c)
{
    text(cx - text_w(s) / 2, y, s, c);
}

static unsigned int C_BG = 0x00060a10, C_BAR = 0x000a0e14, C_PANEL = 0x00121820;
static unsigned int C_FG = 0x00f0f4f8, C_MUTED = 0x0090a0b0, C_GREEN = 0x00a8ff50;
static unsigned int C_RED = 0x00ff5050, C_YELLOW = 0x00ffe850;

static void add_line(const char *fmt, ...)
{
    va_list ap;
    if (nlines >= MAX_LINES) return;
    va_start(ap, fmt);
    vsnprintf(lines[nlines], LINE_LEN, fmt, ap);
    va_end(ap);
    nlines++;
}
static int content_vis(void)
{
    int top = 84 * S, bottom = H - 32 * S;
    int v = (bottom - top) / (18 * S);
    if (v < 1) v = 1;
    return v;
}
static void clamp_scroll(void)
{
    int vis = content_vis();
    if (scroll > nlines - vis) scroll = nlines - vis;
    if (scroll < 0) scroll = 0;
}

/* ---------------------------------------------------------- small file helpers */
static int read_line_file(const char *path, char *buf, int n)
{
    FILE *f = fopen(path, "r");
    int l;
    if (!f) return -1;
    if (!fgets(buf, n, f)) { fclose(f); return -1; }
    fclose(f);
    l = (int)strlen(buf);
    while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = 0;
    return 0;
}
static int read_int_file(const char *path, long *out)
{
    char b[64];
    if (read_line_file(path, b, sizeof(b)) < 0) return -1;
    *out = atol(b);
    return 0;
}
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void fmt_uptime(char *out, int n)
{
    FILE *f = fopen("/proc/uptime", "r");
    double up = 0;
    long t;
    int d, h, m, s;
    if (!f) { snprintf(out, n, "?"); return; }
    if (fscanf(f, "%lf", &up) != 1) up = 0;
    fclose(f);
    t = (long)up;
    d = (int)(t / 86400); h = (int)((t / 3600) % 24);
    m = (int)((t / 60) % 60); s = (int)(t % 60);
    snprintf(out, n, "%dd %02d:%02d:%02d", d, h, m, s);
}
static void mem_summary(char *out, int n)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char key[64], unit[16];
    long val, total = 0, avail = 0, freeb = 0;
    if (f) {
        while (fscanf(f, "%63s %ld %15s", key, &val, unit) == 3) {
            if (!strcmp(key, "MemTotal:")) total = val;
            else if (!strcmp(key, "MemAvailable:")) avail = val;
            else if (!strcmp(key, "MemFree:")) freeb = val;
            if (freeb && total && avail) break;
        }
        fclose(f);
    }
    if (!avail) avail = freeb;
    snprintf(out, n, "total %ld MB, used %ld MB, available %ld MB",
             total / 1024, (total - avail) / 1024, avail / 1024);
}

/* ---------------------------------------------------------- input / events */
enum { ACT_NONE = 0, ACT_LEFT, ACT_RIGHT, ACT_UP, ACT_DOWN, ACT_OK, ACT_BACK, ACT_EXIT };

struct indev {
    int fd;
    char node[24];
    char name[48];
    char last_str[48];
    int last_act;
    long long last_ms;
};
static struct indev idevs[MAX_DEV];
static int nidevs;
static char last_event[LINE_LEN];
static char conflict[LINE_LEN];

static const char *act_name(int a)
{
    switch (a) {
    case ACT_LEFT: return "LEFT";
    case ACT_RIGHT: return "RIGHT";
    case ACT_UP: return "UP";
    case ACT_DOWN: return "DOWN";
    case ACT_OK: return "A/OK";
    case ACT_BACK: return "B/BACK";
    case ACT_EXIT: return "START";
    }
    return "?";
}
static const char *key_name(int code)
{
    static char b[32];
    switch (code) {
    case KEY_ENTER: return "Enter";
    case KEY_SPACE: return "Space";
    case KEY_ESC: return "Esc";
    case KEY_LEFT: return "Left";
    case KEY_RIGHT: return "Right";
    case KEY_UP: return "Up";
    case KEY_DOWN: return "Down";
    case KEY_A: return "KeyA";
    case KEY_B: return "KeyB";
    case KEY_X: return "KeyX";
    case KEY_Y: return "KeyY";
    case BTN_SOUTH: return "BTN_SOUTH";
    case BTN_EAST: return "BTN_EAST";
    case BTN_NORTH: return "BTN_NORTH";
    case BTN_WEST: return "BTN_WEST";
    case BTN_START: return "BTN_START";
    case BTN_SELECT: return "BTN_SELECT";
    case BTN_DPAD_UP: return "DPAD_UP";
    case BTN_DPAD_DOWN: return "DPAD_DOWN";
    case BTN_DPAD_LEFT: return "DPAD_LEFT";
    case BTN_DPAD_RIGHT: return "DPAD_RIGHT";
    }
    snprintf(b, sizeof(b), "KEY_%d", code);
    return b;
}
static int code_to_action(int code)
{
    switch (code) {
    case KEY_LEFT: case BTN_DPAD_LEFT: return ACT_LEFT;
    case KEY_RIGHT: case BTN_DPAD_RIGHT: return ACT_RIGHT;
    case KEY_UP: case BTN_DPAD_UP: return ACT_UP;
    case KEY_DOWN: case BTN_DPAD_DOWN: return ACT_DOWN;
    case KEY_ENTER: case KEY_SPACE: case BTN_SOUTH: return ACT_OK;
    case KEY_ESC: case BTN_EAST: return ACT_BACK;
    case BTN_START: return ACT_EXIT;
    }
    return ACT_NONE;
}
static void open_inputs(void)
{
    DIR *d = opendir("/dev/input");
    struct dirent *de;
    nidevs = 0;
    if (!d) return;
    while ((de = readdir(d)) != NULL && nidevs < MAX_DEV) {
        char p[64], np[128], nm[64];
        struct indev *v;
        int fd;
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        snprintf(p, sizeof(p), "/dev/input/%s", de->d_name);
        fd = open(p, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        v = &idevs[nidevs];
        memset(v, 0, sizeof(*v));
        v->fd = fd;
        snprintf(v->node, sizeof(v->node), "%s", de->d_name);
        snprintf(np, sizeof(np), "/sys/class/input/%s/device/name", de->d_name);
        if (read_line_file(np, nm, sizeof(nm)) < 0 || !nm[0])
            snprintf(v->name, sizeof(v->name), "unknown");
        else
            snprintf(v->name, sizeof(v->name), "%s", nm);
        nidevs++;
    }
    closedir(d);
}
static void drain_inputs(void)
{
    struct input_event ev;
    int i;
    for (i = 0; i < nidevs; i++)
        while (read(idevs[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
            ;
}
static int poll_events(int timeout_ms)
{
    struct pollfd pfds[MAX_DEV];
    int i, r, action = ACT_NONE;
    if (nidevs == 0) { usleep(timeout_ms * 1000); return ACT_NONE; }
    for (i = 0; i < nidevs; i++) {
        pfds[i].fd = idevs[i].fd;
        pfds[i].events = POLLIN;
    }
    r = poll(pfds, nidevs, timeout_ms);
    if (r <= 0) return ACT_NONE;
    for (i = 0; i < nidevs; i++) {
        struct input_event ev;
        if (!(pfds[i].revents & POLLIN)) continue;
        while (read(idevs[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            int act = ACT_NONE;
            if (ev.type == EV_KEY && ev.value == 1) {
                act = code_to_action(ev.code);
                snprintf(idevs[i].last_str, sizeof(idevs[i].last_str), "%s=1%s%s",
                         key_name(ev.code), act ? " -> " : "", act ? act_name(act) : "");
                snprintf(last_event, sizeof(last_event), "%s [%s] %s",
                         idevs[i].node, idevs[i].name, idevs[i].last_str);
                if (act != ACT_NONE) {
                    long long t = now_ms();
                    int j;
                    for (j = 0; j < nidevs; j++) {
                        if (j == i) continue;
                        if (idevs[j].last_act == act && t - idevs[j].last_ms < 500) {
                            snprintf(conflict, sizeof(conflict),
                                     "CONFLICT: %s + %s both send %s",
                                     idevs[i].node, idevs[j].node, act_name(act));
                            break;
                        }
                    }
                    idevs[i].last_act = act;
                    idevs[i].last_ms = t;
                }
            } else if (ev.type == EV_ABS) {
                if (ev.code == ABS_HAT0X && ev.value != 0)
                    act = ev.value < 0 ? ACT_LEFT : ACT_RIGHT;
                else if (ev.code == ABS_HAT0Y && ev.value != 0)
                    act = ev.value < 0 ? ACT_UP : ACT_DOWN;
                snprintf(idevs[i].last_str, sizeof(idevs[i].last_str), "ABS %d=%d",
                         ev.code, ev.value);
                snprintf(last_event, sizeof(last_event), "%s [%s] %s",
                         idevs[i].node, idevs[i].name, idevs[i].last_str);
            }
            if (act != ACT_NONE) action = act;
        }
    }
    return action;
}

/* ---------------------------------------------------------- tab 0: system info */
static void build_info(void)
{
    struct utsname u;
    char b[128], up[32], mem[128];
    long v;
    int ncpu = 0;
    double mhz = 0;
    FILE *f;

    nlines = 0;
    if (uname(&u) != 0) { strcpy(u.release, "?"); strcpy(u.machine, "?"); }
    add_line("TilOS Gaming Edition - System Information");
    add_line("Kernel    %s %s", u.release, u.machine);
    fmt_uptime(up, sizeof(up));
    add_line("Uptime    %s", up);
    mem_summary(mem, sizeof(mem));
    add_line("Memory    %s", mem);
    {
        double l1 = 0, l5 = 0, l15 = 0;
        f = fopen("/proc/loadavg", "r");
        if (f) { if (fscanf(f, "%lf %lf %lf", &l1, &l5, &l15) != 3) {} fclose(f); }
        add_line("Load avg  %.2f %.2f %.2f", l1, l5, l15);
    }

    /* CPU */
    b[0] = 0;
    f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "processor", 9) == 0) ncpu++;
            else if (!b[0] && strncmp(line, "model name", 10) == 0) {
                char *p = strchr(line, ':');
                if (p) {
                    p++;
                    while (*p == ' ') p++;
                    snprintf(b, sizeof(b), "%s", p);
                    { size_t l = strlen(b); while (l > 0 && (b[l-1]=='\n'||b[l-1]=='\r')) b[--l]=0; }
                }
            } else if (mhz == 0 && strncmp(line, "cpu MHz", 7) == 0) {
                char *p = strchr(line, ':');
                if (p) mhz = atof(p + 1);
            }
        }
        fclose(f);
    }
    if (read_int_file("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &v) == 0 && v > 0)
        mhz = v / 1000.0;
    add_line("CPU       %s", b[0] ? b : "unknown");
    add_line("Cores     %d, current freq %.0f MHz", ncpu ? ncpu : 1, mhz);
    add_line("Display   %dx%d, %d bpp (framebuffer)", W, H, BPP);

    /* storage */
    {
        struct statvfs st;
        if (statvfs("/tmp", &st) == 0 && st.f_blocks > 0) {
            unsigned long long total = (unsigned long long)st.f_blocks * st.f_frsize;
            unsigned long long freeb = (unsigned long long)st.f_bavail * st.f_frsize;
            add_line("RAM disk  %llu MB total, %llu MB free (/tmp)",
                     total / 1048576ULL, freeb / 1048576ULL);
        }
        if (statvfs("/mnt/games", &st) == 0) {
            unsigned long long total = (unsigned long long)st.f_blocks * st.f_frsize;
            unsigned long long freeb = (unsigned long long)st.f_bavail * st.f_frsize;
            add_line("TILOSGAMES %llu MB total, %llu MB free (/mnt/games)",
                     total / 1048576ULL, freeb / 1048576ULL);
        } else {
            add_line("TILOSGAMES not mounted (no disk with FAT label TILOSGAMES)");
        }
    }

    /* sensors: hwmon temps/fans */
    {
        glob_t g;
        int i, sensors = 0;
        if (glob("/sys/class/hwmon/hwmon*", GLOB_ONLYDIR, NULL, &g) == 0) {
            for (i = 0; i < (int)g.gl_pathc && nlines < MAX_LINES - 4; i++) {
                char name[48] = "hwmon", path[220], lab[64];
                glob_t gt;
                int k;
                snprintf(path, sizeof(path), "%s/name", g.gl_pathv[i]);
                read_line_file(path, name, sizeof(name));
                snprintf(path, sizeof(path), "%s/temp*_input", g.gl_pathv[i]);
                if (glob(path, 0, NULL, &gt) == 0) {
                    for (k = 0; k < (int)gt.gl_pathc && nlines < MAX_LINES - 4; k++) {
                        const char *base = strrchr(gt.gl_pathv[k], '/');
                        int t, val;
                        if (!base) continue;
                        base++;
                        t = atoi(base + 4);
                        if (read_int_file(gt.gl_pathv[k], &v) < 0) continue;
                        val = (int)v / 1000;
                        snprintf(path, sizeof(path), "%s/temp%d_label", g.gl_pathv[i], t);
                        if (read_line_file(path, lab, sizeof(lab)) < 0 || !lab[0])
                            snprintf(lab, sizeof(lab), "%s temp%d", name, t);
                        add_line("Temp      %s: %d C", lab, val);
                        sensors++;
                    }
                    globfree(&gt);
                }
                snprintf(path, sizeof(path), "%s/fan*_input", g.gl_pathv[i]);
                if (glob(path, 0, NULL, &gt) == 0) {
                    for (k = 0; k < (int)gt.gl_pathc && nlines < MAX_LINES - 4; k++) {
                        const char *base = strrchr(gt.gl_pathv[k], '/');
                        int t;
                        if (!base) continue;
                        base++;
                        t = atoi(base + 3);
                        if (read_int_file(gt.gl_pathv[k], &v) < 0) continue;
                        snprintf(path, sizeof(path), "%s/fan%d_label", g.gl_pathv[i], t);
                        if (read_line_file(path, lab, sizeof(lab)) < 0 || !lab[0])
                            snprintf(lab, sizeof(lab), "%s fan%d", name, t);
                        add_line("Fan       %s: %ld RPM", lab, v);
                        sensors++;
                    }
                    globfree(&gt);
                }
            }
            globfree(&g);
        }
        if (glob("/sys/class/thermal/thermal_zone*", GLOB_ONLYDIR, NULL, &g) == 0) {
            for (i = 0; i < (int)g.gl_pathc && nlines < MAX_LINES - 4; i++) {
                char type[48] = "thermal", path[220];
                long t = 0;
                snprintf(path, sizeof(path), "%s/temp", g.gl_pathv[i]);
                if (read_int_file(path, &t) < 0) continue;
                snprintf(path, sizeof(path), "%s/type", g.gl_pathv[i]);
                read_line_file(path, type, sizeof(type));
                add_line("Thermal   %s: %ld C", type, t / 1000);
                sensors++;
            }
            globfree(&g);
        }
        if (glob("/sys/class/power_supply/BAT*", GLOB_ONLYDIR, NULL, &g) == 0) {
            for (i = 0; i < (int)g.gl_pathc; i++) {
                char st[32] = "", path[220];
                long cap = -1;
                snprintf(path, sizeof(path), "%s/capacity", g.gl_pathv[i]);
                read_int_file(path, &cap);
                snprintf(path, sizeof(path), "%s/status", g.gl_pathv[i]);
                read_line_file(path, st, sizeof(st));
                if (cap >= 0) { add_line("Battery   %ld%% %s", cap, st); sensors++; }
            }
            globfree(&g);
        }
        if (!sensors) add_line("Sensors   no hardware sensors exposed (VM or no hwmon)");
    }
    add_line("");
    add_line("LEFT/RIGHT - switch tab   UP/DOWN - scroll   B - back");
}

/* ---------------------------------------------------------- tab 1: games */
struct ginfo {
    char title[48];
    char path[256];
    char status[64];
    long size;
    int ok;
};
static struct ginfo ginfos[MAX_GAMES];
static int ngames, gsel, g_sel_line;
static char alert1[48], alert2[80];
static long long alert_until;

static void set_alert(const char *a, const char *b)
{
    snprintf(alert1, sizeof(alert1), "%s", a);
    snprintf(alert2, sizeof(alert2), "%s", b ? b : "");
    alert_until = now_ms() + 5000;
}

static int validate_license(const char *path, char *reason, int rn)
{
    FILE *f = fopen(path, "r");
    int c, cnt = 0, last = 0;
    if (!f) { snprintf(reason, rn, "unreadable file"); return 0; }
    while ((c = fgetc(f)) != EOF) {
        if (isxdigit(c)) { cnt++; last = tolower(c); }
    }
    fclose(f);
    if (cnt != 16) {
        snprintf(reason, rn, "not 16 hex digits (%d) - fake/unsigned", cnt);
        return 0;
    }
    if (last != '0') {
        snprintf(reason, rn, "number is not divisible by 16");
        return 0;
    }
    return 1;
}

static void game_license_status(const char *path, char *status, int sn, int *ok)
{
    char base[300], cand[4][320], reason[80] = "";
    char *slash, *dot;
    int k, found = 0;

    *ok = 0;
    if (strncmp(path, "/apps/", 6) == 0) {
        *ok = 1;
        snprintf(status, sn, "APP (no license needed)");
        return;
    }
    snprintf(base, sizeof(base), "%s", path);
    slash = strrchr(base, '/');
    dot = strrchr(base, '.');
    if (dot && (!slash || dot > slash)) *dot = 0;
    snprintf(cand[0], sizeof(cand[0]), "%s.lic", base);
    snprintf(cand[1], sizeof(cand[1]), "%s.open.lic", base);
    snprintf(cand[2], sizeof(cand[2]), "%s.lic", path);
    snprintf(cand[3], sizeof(cand[3]), "%s.open.lic", path);

    for (k = 0; k < 4; k++) {
        char r[80], bn[64];
        const char *b;
        if (access(cand[k], F_OK) != 0) continue;
        found = 1;
        if (validate_license(cand[k], r, sizeof(r))) {
            b = strrchr(cand[k], '/');
            snprintf(bn, sizeof(bn), "%s", b ? b + 1 : cand[k]);
            *ok = 1;
            snprintf(status, sn, "OK (%s)", bn);
            return;
        }
        snprintf(reason, sizeof(reason), "%s", r);
    }
    if (found) snprintf(status, sn, "INVALID: %s", reason);
    else snprintf(status, sn, "NO LICENSE");
}

static void title_of(const char *path, char *out, int n)
{
    const char *base = strrchr(path, '/');
    char *dot;
    base = base ? base + 1 : path;
    snprintf(out, n, "%s", base);
    dot = strrchr(out, '.');
    if (dot && strlen(out) > 4) *dot = 0;
}

static void scan_games(void)
{
    const char *dirs[5] = { "/games", "/apps", "/mnt/games/Games", "/mnt/games/Apps", "/mnt/games" };
    int d;
    ngames = 0;
    for (d = 0; d < 5 && ngames < MAX_GAMES; d++) {
        DIR *dp = opendir(dirs[d]);
        struct dirent *de;
        if (!dp) continue;
        while ((de = readdir(dp)) != NULL && ngames < MAX_GAMES) {
            char full[256];
            struct stat st;
            size_t l;
            if (de->d_name[0] == '.') continue;
            if (strncasecmp(de->d_name, "readme", 6) == 0) continue;
            if (strcasecmp(de->d_name, "saves") == 0) continue;
            l = strlen(de->d_name);
            if (l > 4 && strcasecmp(de->d_name + l - 4, ".lic") == 0) continue;
            if (l > 4 && (strcasecmp(de->d_name + l - 4, ".log") == 0 ||
                          strcasecmp(de->d_name + l - 4, ".txt") == 0 ||
                          strcasecmp(de->d_name + l - 3, ".md") == 0 ||
                          strcasecmp(de->d_name + l - 5, ".json") == 0 ||
                          strcasecmp(de->d_name + l - 4, ".ico") == 0)) continue;
            snprintf(full, sizeof(full), "%s/%s", dirs[d], de->d_name);
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            snprintf(ginfos[ngames].path, sizeof(ginfos[ngames].path), "%s", full);
            title_of(full, ginfos[ngames].title, sizeof(ginfos[ngames].title));
            ginfos[ngames].size = (long)st.st_size;
            if (access(full, R_OK) != 0) {
                ginfos[ngames].ok = 0;
                snprintf(ginfos[ngames].status, sizeof(ginfos[ngames].status), "BROKEN: unreadable");
            } else {
                game_license_status(full, ginfos[ngames].status,
                                    sizeof(ginfos[ngames].status), &ginfos[ngames].ok);
            }
            ngames++;
        }
        closedir(dp);
    }
    /* sort by path for stable order */
    {
        int i, j;
        for (i = 0; i < ngames; i++)
            for (j = i + 1; j < ngames; j++)
                if (strcmp(ginfos[i].path, ginfos[j].path) > 0) {
                    struct ginfo t = ginfos[i];
                    ginfos[i] = ginfos[j];
                    ginfos[j] = t;
                }
    }
    if (gsel >= ngames) gsel = ngames ? ngames - 1 : 0;
}

static void build_games(void)
{
    int i;
    nlines = 0;
    g_sel_line = 0;
    if (ngames == 0) {
        add_line("No games or apps found in /games, /apps, /mnt/games.");
        add_line("");
        add_line("Put games into /games or onto a TILOSGAMES disk. Put apps into /apps.");
        return;
    }
    for (i = 0; i < ngames; i++) {
        char line[LINE_LEN];
        snprintf(line, sizeof(line), "%c %-18s %6.1f MB  %s",
                 i == gsel ? '>' : ' ', ginfos[i].title,
                 ginfos[i].size / 1048576.0, ginfos[i].status);
        add_line("%s", line);
        if (i == gsel) g_sel_line = nlines - 1;
    }
    add_line("");
    if (ngames) {
        add_line("Path: %s", ginfos[gsel].path);
        add_line("License: %s", ginfos[gsel].status);
    }
    add_line("");
    add_line("A / Enter - launch   UP/DOWN - select   B - back");
    add_line("Games need a valid <name>.lic or <name>.open.lic; /apps need no license.");
    {
        int vis = content_vis();
        if (g_sel_line < scroll) scroll = g_sel_line;
        if (g_sel_line >= scroll + vis) scroll = g_sel_line - vis + 1;
    }
}

static void launch_selected(void)
{
    struct ginfo *g;
    pid_t pid;
    int st = 0, rc;
    if (ngames == 0 || gsel >= ngames) return;
    g = &ginfos[gsel];
    if (!g->ok) {
        if (strstr(g->status, "NO LICENSE")) {
            set_alert("NO LICENSE", "Put .lic or .open.lic next to the game");
        } else if (strstr(g->status, "INVALID")) {
            set_alert("LICENSE INVALID", "Fake/unsigned .lic rejected; use valid .open.lic");
        } else {
            set_alert("FILE BROKEN", g->status);
        }
        return;
    }
    if (strncmp(g->path, "/apps/", 6) != 0)
        set_alert("STARTING...", g->title);
    tilos_tty_graphics(0);
    pid = fork();
    if (pid == 0) {
        int tty = open("/dev/tty1", O_RDWR);
        if (tty >= 0) {
            dup2(tty, 0); dup2(tty, 1); dup2(tty, 2);
            if (tty > 2) close(tty);
        }
        execl("/bin/sh", "sh", "/usr/bin/tilos-launch", g->path, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) ;
    }
    tilos_tty_noecho();
    tilos_tty_graphics(1);
    drain_inputs();
    rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (rc == 10) set_alert("NO LICENSE", "Put .lic or .open.lic next to the game");
    else if (rc == 11) set_alert("LICENSE INVALID", "Fake/unsigned .lic rejected");
    else if (rc == 12) set_alert("LICENSE INVALID", "Number is not divisible by 16");
    else if (rc != 0) set_alert("GAME FAILED", "Open Diagnostics / Logs for details");
    else alert_until = 0;
    scan_games();
    build_games();
}

/* ---------------------------------------------------------- tab 2: network */
static int inet_check(const char *ip, int port, int timeout_ms)
{
    struct sockaddr_in sa;
    struct pollfd pfd;
    int s, flags, err = 0, rc;
    socklen_t el = sizeof(err);

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) { close(s); return -1; }
    flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);
    rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) { close(s); return 0; }
    if (errno != EINPROGRESS) { close(s); return -1; }
    pfd.fd = s; pfd.events = POLLOUT;
    rc = poll(&pfd, 1, timeout_ms);
    if (rc <= 0) { close(s); return -1; }
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) < 0) err = -1;
    close(s);
    return err == 0 ? 0 : -1;
}

static void build_net(void)
{
    DIR *d;
    struct dirent *de;
    struct ifaddrs *ifa0 = NULL, *ifa;
    int default_route = 0;
    char gw[32] = "", gwdev[24] = "";

    nlines = 0;
    add_line("TilOS Network Manager (what is visible right now)");
    add_line("");
    if (getifaddrs(&ifa0) != 0) ifa0 = NULL;
    d = opendir("/sys/class/net");
    if (!d) {
        add_line("ERROR: /sys/class/net is not available (sysfs not mounted?)");
        if (ifa0) freeifaddrs(ifa0);
        return;
    }
    while ((de = readdir(d)) != NULL) {
        char path[220], mac[32] = "?", state[32] = "unknown", ip4[128] = "", ip6[192] = "";
        const char *name = de->d_name;
        int carrier = -1, wireless;
        long v;
        if (name[0] == '.') continue;
        snprintf(path, sizeof(path), "/sys/class/net/%s/address", name);
        read_line_file(path, mac, sizeof(mac));
        snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", name);
        read_line_file(path, state, sizeof(state));
        snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", name);
        if (read_int_file(path, &v) == 0) carrier = (int)v;
        snprintf(path, sizeof(path), "/sys/class/net/%s/wireless", name);
        wireless = 0;
        {
            struct stat stt;
            if (stat(path, &stt) == 0) wireless = 1;
        }
        if (ifa0) {
            for (ifa = ifa0; ifa; ifa = ifa->ifa_next) {
                char ab[INET6_ADDRSTRLEN];
                if (!ifa->ifa_addr || strcmp(ifa->ifa_name, name) != 0) continue;
                if (ifa->ifa_addr->sa_family == AF_INET) {
                    struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
                    if (inet_ntop(AF_INET, &sin->sin_addr, ab, sizeof(ab)) && !ip4[0])
                        snprintf(ip4, sizeof(ip4), "%s", ab);
                } else if (ifa->ifa_addr->sa_family == AF_INET6) {
                    struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ifa->ifa_addr;
                    if (inet_ntop(AF_INET6, &sin6->sin6_addr, ab, sizeof(ab)) && !ip6[0])
                        snprintf(ip6, sizeof(ip6), "%s", ab);
                }
            }
        }
        add_line("%s  state=%s  MAC=%s", name, state, mac);
        add_line("  IPv4: %s", ip4[0] ? ip4 : "none");
        if (ip6[0]) add_line("  IPv6: %s", ip6);
        if (wireless) {
            char cmd[128], ln[160];
            FILE *p;
            int connected = 0;
            snprintf(cmd, sizeof(cmd), "/usr/bin/iw dev %s link 2>/dev/null", name);
            p = popen(cmd, "r");
            if (p) {
                while (fgets(ln, sizeof(ln), p)) {
                    size_t l = strlen(ln);
                    while (l > 0 && (ln[l-1] == '\n' || ln[l-1] == '\r')) ln[--l] = 0;
                    if (strstr(ln, "Not connected")) { add_line("  Wi-Fi: not connected"); connected = 1; break; }
                    if (strstr(ln, "Connected to")) { add_line("  Wi-Fi: %s", ln); connected = 1; }
                    else if (strstr(ln, "SSID:") || strstr(ln, "signal:")) add_line("  Wi-Fi: %s", ln);
                }
                pclose(p);
            }
            if (!connected) add_line("  Wi-Fi: no link info (not connected or iw unavailable)");
            add_line("  Cable: n/a (wireless)");
        } else {
            add_line("  Cable (carrier): %s", carrier == 1 ? "yes" : (carrier == 0 ? "no" : "unknown"));
        }
        add_line("");
    }
    closedir(d);
    if (ifa0) freeifaddrs(ifa0);

    /* default route */
    {
        FILE *f = fopen("/proc/net/route", "r");
        char ln[256];
        int first = 1;
        if (f) {
            while (fgets(ln, sizeof(ln), f)) {
                char iface[24], dest[16], gate[16], flags[16];
                unsigned int g;
                if (first) { first = 0; continue; }
                if (sscanf(ln, "%23s %15s %15s %15s", iface, dest, gate, flags) == 4 &&
                    strcmp(dest, "00000000") == 0) {
                    g = (unsigned int)strtoul(gate, NULL, 16);
                    snprintf(gw, sizeof(gw), "%u.%u.%u.%u",
                             g & 0xff, (g >> 8) & 0xff, (g >> 16) & 0xff, (g >> 24) & 0xff);
                    snprintf(gwdev, sizeof(gwdev), "%s", iface);
                    default_route = 1;
                    break;
                }
            }
            fclose(f);
        }
    }
    if (default_route) add_line("Default route: via %s dev %s", gw, gwdev);
    else add_line("Default route: NONE (no gateway in /proc/net/route)");

    /* DNS */
    {
        FILE *f = fopen("/etc/resolv.conf", "r");
        char ln[128];
        int found = 0;
        if (f) {
            while (fgets(ln, sizeof(ln), f)) {
                size_t l = strlen(ln);
                while (l > 0 && (ln[l-1] == '\n' || ln[l-1] == '\r')) ln[--l] = 0;
                if (strncmp(ln, "nameserver", 10) == 0) {
                    add_line("DNS: %s", ln + 10);
                    found++;
                    if (found >= 2) break;
                }
            }
            fclose(f);
        }
        if (!found) add_line("DNS: no nameservers in /etc/resolv.conf");
    }

    /* internet reachability */
    if (!default_route) add_line("Internet (1.1.1.1:53): unknown - no default route");
    else if (inet_check("1.1.1.1", 53, 700) == 0)
        add_line("Internet (1.1.1.1:53): reachable (TCP connect OK)");
    else
        add_line("Internet (1.1.1.1:53): timeout / blocked (route exists, no answer)");

    add_line("");
    add_line("LEFT/RIGHT - switch tab   UP/DOWN - scroll   B - back");
}

/* ---------------------------------------------------------- tab 3: input */
static void build_input(void)
{
    int i;
    nlines = 0;
    add_line("Input & Controls - devices and live state");
    add_line("Devices: %d", nidevs);
    for (i = 0; i < nidevs; i++)
        add_line("  %s  %-22s  last: %s", idevs[i].node, idevs[i].name,
                 idevs[i].last_str[0] ? idevs[i].last_str : "-");
    add_line("");
    add_line("Last event: %s", last_event[0] ? last_event : "press a key/button/axis...");
    add_line("Conflicts: %s", conflict[0] ? conflict : "none");
    add_line("");
    add_line("Button mapping (what the system handles):");
    add_line("  A / OK    : Enter, Space, BTN_SOUTH");
    add_line("  B / Back  : Esc, BTN_EAST");
    add_line("  Start     : BTN_START (exit)");
    add_line("  D-Pad     : Arrows, ABS_HAT0X / ABS_HAT0Y");
    add_line("");
    if (nidevs == 0)
        add_line("No /dev/input/event* devices (check kernel CONFIG_INPUT_EVDEV).");
    else
        add_line("Press keys/buttons on keyboard/gamepad - state updates live.");
    add_line("");
    add_line("LEFT/RIGHT - switch tab   B - back");
}

/* ---------------------------------------------------------- tab 4: logs */
static void add_file_tail(const char *path, const char *title, int maxlines)
{
    static char data[65536];
    FILE *f = fopen(path, "r");
    size_t n;
    int i, start, lines_total = 0;
    int offs[512], lens[512];
    add_line("--- %s (%s) ---", title, path);
    if (!f) { add_line("  (file not found)"); return; }
    n = fread(data, 1, sizeof(data) - 1, f);
    fclose(f);
    data[n] = 0;
    offs[0] = 0; lens[0] = 0; lines_total = 1;
    for (i = 0; i < (int)n && lines_total < 512; i++) {
        if (data[i] == '\n') {
            lens[lines_total - 1] = i - offs[lines_total - 1];
            offs[lines_total] = i + 1;
            lens[lines_total] = 0;
            lines_total++;
        }
    }
    lens[lines_total - 1] = (int)n - offs[lines_total - 1];
    start = lines_total > maxlines ? lines_total - maxlines : 0;
    for (i = start; i < lines_total; i++) {
        int len = lens[i];
        char tmp[LINE_LEN];
        if (len < 0) len = 0;
        if (len > LINE_LEN - 1) len = LINE_LEN - 1;
        if (len && data[offs[i] + len - 1] == '\r') len--;
        memcpy(tmp, data + offs[i], len);
        tmp[len] = 0;
        add_line("  %s", tmp);
    }
}

static void build_logs(void)
{
    struct utsname u;
    char buf[160], up[32];
    struct statvfs st;

    nlines = 0;
    if (uname(&u) != 0) { strcpy(u.release, "?"); strcpy(u.machine, "?"); }
    add_line("TilOS Diagnostics / Logs");
    add_line("Kernel: %s %s", u.release, u.machine);
    fmt_uptime(up, sizeof(up));
    add_line("Uptime: %s", up);
    add_line("TILOSGAMES: %s", statvfs("/mnt/games", &st) == 0 ? "mounted at /mnt/games" : "NOT mounted");
    if (read_line_file("/mnt/games/Logs/x11-diag.txt", buf, sizeof(buf)) == 0 ||
        read_line_file("/mnt/games/.tilos/logs/x11-diag.txt", buf, sizeof(buf)) == 0 ||
        read_line_file("/mnt/games/tilos-x11-diag.txt", buf, sizeof(buf)) == 0)
        add_line("X11 status: %s", buf);
    else
        add_line("X11 status: no x11-diag.txt (X11 not started?)");
    add_line("");
    if (access("/mnt/games/Logs/unity.log", F_OK) == 0) {
        add_file_tail("/mnt/games/Logs/unity.log", "Unity log", 10);
        add_line("");
        add_file_tail("/mnt/games/Logs/xorg.log", "Xorg log", 10);
    } else if (access("/mnt/games/.tilos/logs/unity.log", F_OK) == 0) {
        add_file_tail("/mnt/games/.tilos/logs/unity.log", "Unity log", 10);
        add_line("");
        add_file_tail("/mnt/games/.tilos/logs/xorg.log", "Xorg log", 10);
    } else {
        add_file_tail("/mnt/games/tilos-unity.log", "Unity log", 10);
        add_line("");
        add_file_tail("/mnt/games/tilos-xorg.log", "Xorg log", 10);
    }
    add_line("");
    add_line("--- kernel dmesg (last 10 lines) ---");
    {
        FILE *p = popen("/bin/busybox dmesg 2>/dev/null | /bin/busybox tail -n 10", "r");
        char ln[LINE_LEN];
        int got = 0;
        if (p) {
            while (fgets(ln, sizeof(ln), p)) {
                size_t l = strlen(ln);
                while (l > 0 && (ln[l-1] == '\n' || ln[l-1] == '\r')) ln[--l] = 0;
                add_line("  %s", ln);
                got++;
            }
            pclose(p);
        }
        if (!got) add_line("  (dmesg empty)");
    }
    add_line("");
    add_line("LEFT/RIGHT - switch tab   UP/DOWN - scroll   B - back");
}

/* ---------------------------------------------------------- draw / update */
static void build_tab(void)
{
    switch (cur_tab) {
    case 0: build_info(); break;
    case 1: build_games(); break;
    case 2: build_net(); break;
    case 3: build_input(); break;
    case 4: build_logs(); break;
    }
    clamp_scroll();
}

static void draw_alert(void)
{
    int w, h, x, y;
    if (!alert_until || now_ms() >= alert_until) return;
    w = 560 * S; h = 96 * S;
    x = (W - w) / 2; y = H / 2 - h / 2;
    rect(x, y, w, h, 0x00101820);
    frame(x, y, w, h, 2, C_RED);
    text_c(W / 2, y + 16 * S, alert1, C_RED);
    if (alert2[0]) text_c(W / 2, y + 50 * S, alert2, C_FG);
}

static void draw(void)
{
    int i, y, vis;
    rect(0, 0, W, H, C_BG);
    rect(0, 0, W, 42 * S, C_BAR);
    rect(0, 42 * S, W, 2, 0x00203030);
    text(16 * S, 11 * S, "TilOS SYSTEM", C_GREEN);
    {
        const char *right = "B - BACK";
        text(W - 16 * S - text_w(right), 11 * S, right, C_MUTED);
    }
    /* tab strip */
    rect(0, 44 * S, W, 30 * S, C_PANEL);
    rect(0, 74 * S, W, 2, 0x00203030);
    {
        int x = 12 * S;
        for (i = 0; i < NTABS; i++) {
            char label[40];
            snprintf(label, sizeof(label), "%s%s%s", i == cur_tab ? "[ " : "  ",
                     tab_names[i], i == cur_tab ? " ]" : "  ");
            text(x, 51 * S, label, i == cur_tab ? C_GREEN : C_MUTED);
            x += text_w(label) + 6 * S;
        }
    }
    vis = content_vis();
    y = 86 * S;
    for (i = 0; i < vis; i++) {
        int idx = scroll + i;
        unsigned int col = C_FG;
        if (idx >= nlines) break;
        if (cur_tab == 1 && idx == g_sel_line) col = C_GREEN;
        if (!(cur_tab == 1 && idx == g_sel_line)) {
            if (lines[idx][0] == '!' || strstr(lines[idx], "INVALID") ||
                strstr(lines[idx], "NO LICENSE") || strstr(lines[idx], "ERROR:"))
                col = C_RED;
            else if (strstr(lines[idx], "CONFLICT")) col = C_YELLOW;
        }
        text(16 * S, y, lines[idx], col);
        y += 18 * S;
    }
    /* scroll indicator */
    if (nlines > vis) {
        int track_h = H - 86 * S - 36 * S;
        int bar_h = track_h * vis / nlines;
        int bar_y = 86 * S + track_h * scroll / nlines;
        if (bar_h < 8) bar_h = 8;
        rect(W - 8 * S, 86 * S, 4 * S, track_h, 0x00182028);
        rect(W - 8 * S, bar_y, 4 * S, bar_h, C_GREEN);
    }
    rect(0, H - 30 * S, W, 30 * S, C_BAR);
    rect(0, H - 32 * S, W, 2, 0x00203030);
    {
        const char *hint;
        if (cur_tab == 1) hint = "UP/DOWN - SELECT   A - LAUNCH   B - BACK   LEFT/RIGHT - TAB";
        else if (cur_tab == 3) hint = "PRESS BUTTONS TO TEST   B - BACK";
        else hint = "LEFT/RIGHT - SWITCH TAB   UP/DOWN - SCROLL   B - BACK";
        text_c(W / 2, H - 23 * S, hint, C_MUTED);
    }
    draw_alert();
}

/* ---------------------------------------------------------- main */
int main(int argc, char **argv)
{
    int fbfd;
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    long long last_refresh;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    cur_tab = 0;
    if (argc > 1) {
        if (!strcmp(argv[1], "games")) cur_tab = 1;
        else if (!strcmp(argv[1], "net")) cur_tab = 2;
        else if (!strcmp(argv[1], "input")) cur_tab = 3;
        else if (!strcmp(argv[1], "logs")) cur_tab = 4;
    }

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

    open_inputs();
    if (cur_tab == 1) { gsel = 0; scan_games(); }
    build_tab();
    draw();
    last_refresh = now_ms();

    while (!quit_flag) {
        int act;
        long long now;
        int timeout = (cur_tab == 3) ? 100 : 150;
        act = poll_events(timeout);
        if (act == ACT_BACK) {
            if (cur_tab == 3 && prev_tab >= 0 && prev_tab != 3) {
                cur_tab = prev_tab;
                scroll = 0;
                build_tab();
                draw();
                last_refresh = now_ms();
                continue;
            }
            break;
        }
        if (act == ACT_EXIT) break;
        if (cur_tab == 3 && act != ACT_NONE) {
            /* на экране Input не переключаем вкладки кнопками - тестируем их */
            build_tab();
            draw();
            last_refresh = now_ms();
            continue;
        }
        if (act == ACT_LEFT) {
            prev_tab = cur_tab;
            cur_tab = (cur_tab + NTABS - 1) % NTABS;
            scroll = 0;
            if (cur_tab == 1) scan_games();
            build_tab();
            draw();
            last_refresh = now_ms();
            continue;
        }
        if (act == ACT_RIGHT) {
            prev_tab = cur_tab;
            cur_tab = (cur_tab + 1) % NTABS;
            scroll = 0;
            if (cur_tab == 1) scan_games();
            build_tab();
            draw();
            last_refresh = now_ms();
            continue;
        }
        if (act == ACT_UP) {
            if (cur_tab == 1) {
                if (ngames) gsel = (gsel + ngames - 1) % ngames;
            } else if (scroll > 0) scroll--;
            build_tab();
            clamp_scroll();
            draw();
            last_refresh = now_ms();
            continue;
        }
        if (act == ACT_DOWN) {
            if (cur_tab == 1) {
                if (ngames) gsel = (gsel + 1) % ngames;
            } else {
                scroll++;
            }
            build_tab();
            clamp_scroll();
            draw();
            last_refresh = now_ms();
            continue;
        }
        if (act == ACT_OK && cur_tab == 1) {
            launch_selected();
            draw();
            last_refresh = now_ms();
            continue;
        }
        now = now_ms();
        if (cur_tab == 3) {
            if (now - last_refresh >= 150) {
                build_tab();
                draw();
                last_refresh = now;
            }
        } else if (now - last_refresh >= 1000) {
            build_tab();
            draw();
            last_refresh = now;
        } else if (alert_until && now < alert_until) {
            draw();
        } else if (alert_until && now >= alert_until) {
            alert_until = 0;
            draw();
        }
    }

    tilos_tty_graphics(0);
    munmap(fb, (size_t)STRIDE * H);
    close(fbfd);
    return 0;
}
