#!/bin/busybox sh
# udhcpc hook script для TilOS
case "$1" in
    bound|renew)
        ifconfig "$interface" "$ip" netmask "${subnet:-255.255.255.0}" up
        [ -n "$router" ] && route add default gw "$router" 2>/dev/null
        mkdir -p /etc
        : > /etc/resolv.conf
        for r in $router; do echo "nameserver $r" >> /etc/resolv.conf; done
        echo "nameserver 1.1.1.1" >> /etc/resolv.conf
        echo "nameserver 8.8.8.8" >> /etc/resolv.conf
        ;;
    deconfig)
        ifconfig "$interface" 0.0.0.0 2>/dev/null
        ;;
esac
