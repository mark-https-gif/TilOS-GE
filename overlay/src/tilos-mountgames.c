/* TilOS Gaming Edition - поиск и монтирование диска TILOSGAMES в /mnt/games.
 *
 * Совместимый формат: FAT/exFAT с меткой TILOSGAMES ИЛИ с файлом-маркером
 * TILOS.ICO в корне. Если вставлен другой FAT/exFAT-диск (например, пиратский
 * диск с другим форматом), пишем предупреждение в /tmp/tilos-media-warning,
 * и tilos-ui показывает: "Please insert TILOS.ICO format game/disk".
 *
 * BusyBox не содержит blkid, поэтому метку FAT читаем из загрузочного сектора.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mount.h>

static int is_tilosgames_fat(const char *dev)
{
    unsigned char bs[512];
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    const unsigned char *lab = NULL;

    if (fd < 0)
        return 0;
    n = read(fd, bs, sizeof(bs));
    close(fd);
    if (n < (ssize_t)sizeof(bs))
        return 0;

    if (memcmp(bs + 82, "FAT32   ", 8) == 0)
        lab = bs + 71;
    else if (memcmp(bs + 54, "FAT12   ", 8) == 0 || memcmp(bs + 54, "FAT16   ", 8) == 0)
        lab = bs + 43;
    if (!lab)
        return 0;
    return memcmp(lab, "TILOSGAMES", 10) == 0;
}

static int is_mounted(const char *mp)
{
    FILE *f = fopen("/proc/mounts", "r");
    char src[256], dst[256], rest[256];
    int found = 0;
    if (!f) return 0;
    while (fgets(src, sizeof(src), f)) {
        if (sscanf(src, "%255s %255s %255s", src, dst, rest) == 3 && strcmp(dst, mp) == 0) {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static int try_mount_rw(const char *dev)
{
    if (mount(dev, "/mnt/games", "vfat", 0, "rw") == 0) return 0;
    if (mount(dev, "/mnt/games", "exfat", 0, "rw") == 0) return 0;
    return -1;
}

static void already_warned(const char *dev, int *warned)
{
    FILE *f = fopen("/tmp/tilos-media-warning", "r");
    char line[128] = "";
    *warned = 0;
    if (!f) return;
    if (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = 0;
        if (strncmp(line, "ID ", 3) == 0 && strcmp(line + 3, dev) == 0)
            *warned = 1;
    }
    fclose(f);
}

static void write_warning(const char *dev)
{
    int warned = 0;
    already_warned(dev, &warned);
    if (warned) return;
    {
        FILE *f = fopen("/tmp/tilos-media-warning", "w");
        if (!f) return;
        fprintf(f, "ID %s\nPlease insert TILOS.ICO format game/disk\n", dev);
        fclose(f);
    }
}

static void probe_unknown(const char *dev, int games_mounted)
{
    int m = -1;
    if (!games_mounted) {
        if (mount(dev, "/mnt/probe", "vfat", MS_RDONLY, NULL) == 0) m = 0;
        else if (mount(dev, "/mnt/probe", "exfat", MS_RDONLY, NULL) == 0) m = 1;
    } else {
        /* даже если игры уже смонтированы, проверяем другой вставленный диск */
        if (mount(dev, "/mnt/probe", "vfat", MS_RDONLY, NULL) == 0) m = 0;
        else if (mount(dev, "/mnt/probe", "exfat", MS_RDONLY, NULL) == 0) m = 1;
    }
    if (m < 0)
        return;

    if (access("/mnt/probe/TILOS.ICO", F_OK) == 0) {
        umount2("/mnt/probe", MNT_DETACH);
        if (!games_mounted) {
            if (m == 0) mount(dev, "/mnt/games", "vfat", 0, "rw");
            else mount(dev, "/mnt/games", "exfat", 0, "rw");
        }
        return;
    }
    /* EFI System Partition — не игровой диск, не ругаемся */
    if (access("/mnt/probe/EFI", F_OK) == 0) {
        umount2("/mnt/probe", MNT_DETACH);
        return;
    }
    umount2("/mnt/probe", MNT_DETACH);
    write_warning(dev);
}

int main(void)
{
    DIR *d;
    struct dirent *de;
    int games_mounted;

    /* во время установки не трогаем диск, который сейчас форматируется */
    if (access("/tmp/tilos-install.lock", F_OK) == 0)
        return 0;
    mkdir("/mnt/games", 0755);
    mkdir("/mnt/probe", 0755);
    games_mounted = is_mounted("/mnt/games");
    d = opendir("/sys/class/block");
    if (!d)
        return 1;
    while ((de = readdir(d)) != NULL) {
        char dev[128];
        struct stat st;
        int warned = 0;

        if (de->d_name[0] == '.')
            continue;
        if (strncmp(de->d_name, "loop", 4) == 0 || strncmp(de->d_name, "ram", 3) == 0 ||
            strncmp(de->d_name, "zram", 4) == 0 || strncmp(de->d_name, "sr", 2) == 0 ||
            strncmp(de->d_name, "dm-", 3) == 0)
            continue;
        snprintf(dev, sizeof(dev), "/dev/%s", de->d_name);
        if (stat(dev, &st) < 0 || !S_ISBLK(st.st_mode))
            continue;

        if (is_tilosgames_fat(dev)) {
            if (!games_mounted && try_mount_rw(dev) == 0)
                games_mounted = 1;
            continue;
        }
        already_warned(dev, &warned);
        if (warned)
            continue;
        probe_unknown(dev, games_mounted);
        if (is_mounted("/mnt/games"))
            games_mounted = 1;
    }
    closedir(d);
    return games_mounted ? 0 : 1;
}
