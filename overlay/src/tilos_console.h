/* TilOS Gaming Edition - управление консолью (tty1/fbcon).
 *
 * GUI рисует напрямую в /dev/fb0 и читает клавиатуру через /dev/input/event*.
 * При этом системная консоль tty1 остаётся активной: если у неё включён ECHO,
 * нажатия стрелок печатают поверх интерфейса ANSI-последовательности
 * ^[[A / ^[[B / ^[[C / ^[[D (серым цветом fbcon). А в графическом режиме
 * (KD_GRAPHICS) fbcon ещё и не рисует курсор/сообщения ядра поверх GUI.
 */
#ifndef TILOS_CONSOLE_H
#define TILOS_CONSOLE_H

#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <linux/kd.h>

static inline int tilos_tty_fd(void)
{
    int fd = open("/dev/tty1", O_RDWR | O_NOCTTY);
    if (fd < 0)
        fd = open("/dev/console", O_RDWR | O_NOCTTY);
    return fd;
}

/* Выключить эхо/канонический режим у консоли: клавиши не печатаются в fbcon. */
static inline void tilos_tty_noecho(void)
{
    int fd = tilos_tty_fd();
    struct termios t;
    if (fd < 0)
        return;
    if (tcgetattr(fd, &t) == 0) {
        t.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON);
        tcsetattr(fd, TCSANOW, &t);
    }
    close(fd);
}

/* Переключить VT в графический (on=1, KD_GRAPHICS) или текстовый режим. */
static inline void tilos_tty_graphics(int on)
{
    int fd = tilos_tty_fd();
    if (fd < 0)
        return;
    if (isatty(fd))
        ioctl(fd, KDSETMODE, on ? KD_GRAPHICS : KD_TEXT);
    close(fd);
}

/* Вызывается GUI-приложениями на старте. */
static inline void tilos_tty_enter(void)
{
    tilos_tty_noecho();
    tilos_tty_graphics(1);
}

#endif
