/* TilOS Gaming Edition — минимальный SNTP-клиент.
 *
 * BusyBox в initramfs собран без applet ntpd, поэтому время синхронизируем
 * сами: UDP/123, SNTP-запрос, выставляем системные часы. После этого
 * tilos-timesync делает hwclock -w (запись в RTC).
 *
 * Использование: tilos-ntp [IP ...]
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

#define NTP_TIMESTAMP_DELTA 2208988800ULL
#define NTP_PACKET_SIZE 48

static int query(const char *ip)
{
    int s, n;
    unsigned char pkt[NTP_PACKET_SIZE];
    unsigned char reply[64];
    struct sockaddr_in sa;
    struct timeval tv;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1B; /* LI=0, VN=3, Mode=3 (client) */

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(123);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1)
        return -1;

    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;

    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&sa, sizeof(sa)) != (ssize_t)sizeof(pkt)) {
        close(s);
        return -1;
    }
    n = (int)recv(s, reply, sizeof(reply), 0);
    close(s);
    if (n < NTP_PACKET_SIZE)
        return -1;

    /* transmit timestamp: bytes 40..47 (sec, fraction), big-endian */
    uint32_t secs = ((uint32_t)reply[40] << 24) | ((uint32_t)reply[41] << 16) |
                    ((uint32_t)reply[42] << 8) | (uint32_t)reply[43];
    uint32_t frac = ((uint32_t)reply[44] << 24) | ((uint32_t)reply[45] << 16) |
                    ((uint32_t)reply[46] << 8) | (uint32_t)reply[47];
    if (secs == 0)
        return -1;

    struct timeval now;
    now.tv_sec = (time_t)((uint64_t)secs - NTP_TIMESTAMP_DELTA);
    now.tv_usec = (suseconds_t)(((uint64_t)frac * 1000000ULL) >> 32);
    if (settimeofday(&now, NULL) < 0)
        return -1;
    return 0;
}

int main(int argc, char **argv)
{
    int i;
    if (argc < 2) {
        fprintf(stderr, "usage: tilos-ntp <ip> [ip ...]\n");
        return 1;
    }
    for (i = 1; i < argc; i++) {
        if (query(argv[i]) == 0) {
            printf("tilos-ntp: synced from %s\n", argv[i]);
            return 0;
        }
    }
    return 1;
}
