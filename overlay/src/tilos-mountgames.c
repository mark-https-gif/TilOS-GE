/* TilOS Gaming Edition — поиск и монтирование раздела/диска TILOSGAMES в /mnt/games.
 *
 * Монтируем в /mnt/games, а не в /games, чтобы не затереть встроенные игры
 * (TilOS Pong) из initramfs. tilos-ui ищет игры в /games, /apps и /mnt/games.
 *
 * BusyBox в initramfs не содержит applet blkid, поэтому метку FAT32 проверяем
 * сами по загрузочному сектору (offset 71 для FAT32, 43 для FAT12/16) и
 * монтируем vfat (fallback exfat) через syscall mount().
 */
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

int main(void)
{
    DIR *d;
    struct dirent *de;

    mkdir("/mnt/games", 0755);
    d = opendir("/sys/class/block");
    if (!d)
        return 1;
    while ((de = readdir(d)) != NULL) {
        char dev[128];
        struct stat st;

        if (de->d_name[0] == '.')
            continue;
        if (strncmp(de->d_name, "loop", 4) == 0 || strncmp(de->d_name, "ram", 3) == 0 ||
            strncmp(de->d_name, "zram", 4) == 0 || strncmp(de->d_name, "sr", 2) == 0 ||
            strncmp(de->d_name, "dm-", 3) == 0)
            continue;
        snprintf(dev, sizeof(dev), "/dev/%s", de->d_name);
        if (stat(dev, &st) < 0 || !S_ISBLK(st.st_mode))
            continue;
        if (!is_tilosgames_fat(dev))
            continue;
        if (mount(dev, "/mnt/games", "vfat", 0, "rw") == 0) {
            closedir(d);
            return 0;
        }
        if (mount(dev, "/mnt/games", "exfat", 0, "rw") == 0) {
            closedir(d);
            return 0;
        }
    }
    closedir(d);
    return 1;
}
