#!/usr/bin/env python3
"""Создаёт FAT32-образ диска TILOSGAMES.img для TilOS Gaming Edition.

Структура образа (в TilOS монтируется в /mnt/games):
  Games/EscapeFromEric.tilos      — скрипт запуска игры
  Games/EscapeFromEric.lic        — ФЕЙКОВАЯ неподписанная лицензия (не действует)
  Games/EscapeFromEric.open.lic   — открытая лицензия, подписана нами (действует)
  Games/EscapeFromEric/           — файлы Unity-сборки Linux Mono
  Apps/       — пользовательские приложения (.tilos)
  Settings/   — tilos.conf (тема/яркость/консоль; сохраняется между загрузками)
  Config/     — конфигурация и шаблоны
  Licenses/   — пояснения по лицензиям и MIT-лицензия TilOS
  Updates/    — сюда кладутся будущие пакеты обновлений
  Logs/       — сюда пишутся Xorg/Unity-логи
  Saves/      — сохранения и бэкапы игр
  Docs/       — описание структуры диска

Использование:
  python tools/make_gamedisk.py [game_dir] [out_img] [size_mb]
По умолчанию: C:/Temp/EscapeFromEric_Linux, dist/TILOSGAMES.img, 400 MB
"""

import os
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_GAME = r"C:\Temp\EscapeFromEric_Linux"

SECTOR = 512
CLUSTER = 4096  # 8 секторов
SECTORS_PER_CLUSTER = CLUSTER // SECTOR
RESERVED = 32
NUM_FATS = 2
LABEL = b"TILOSGAMES "

LAUNCH_SCRIPT = b"""#!/bin/busybox sh
# TilOS Gaming Edition - Escape From Eric (Linux Mono, X11 + software OpenGL)
d="$(dirname "$0")/EscapeFromEric"
cd "$d" || exit 1
exec /usr/bin/tilos-x11 ./EscapeFromEric.x86_64 -force-glcore -logFile /tmp/unity.log "$@"
"""
LICENSE = b"1111111111111110\n"
FAKE_LICENSE = b"UNSIGNED-FAKE-LICENSE\n"
README_LICENSES = (
    b"TilOS Gaming Edition - licenses\r\n"
    b"Games/EscapeFromEric.lic      = fake / unsigned license (INVALID, does not launch)\r\n"
    b"Games/EscapeFromEric.open.lic = open license signed by TITEL (VALID, launches game)\r\n"
    b"Apps/ need no license.\r\n"
)
SETTINGS_CONF = b"theme=dark\nbrightness=100\ndevconsole=1\n"
TILOS_ICO = b"TILOS-GAMES-DISK-MARKER\nFORMAT=TILOS.ICO\nVERSION=1\n"
README_APPS = b"TilOS Gaming Edition - Apps\r\nPut user applications (.tilos) here.\r\n"
README_SETTINGS = (
    b"TilOS Gaming Edition - Settings\r\n"
    b"tilos.conf is loaded at boot (restored to /etc/tilos.conf) and saved back\r\n"
    b"by the Settings app: theme=dark|light, brightness=10..100, devconsole=0|1.\r\n"
)
README_CONFIG = (
    b"TilOS Gaming Edition - Config\r\nConfiguration files and templates live here.\r\n"
)
README_UPDATES = (
    b"TilOS Gaming Edition - Updates\r\n"
    b"Put offline update packages (.tpack) here. Update Center (future) will verify\r\n"
    b"checksums/signatures and install them.\r\n"
)
README_LOGS = b"TilOS Gaming Edition - Logs\r\nXorg / Unity logs from game launches are saved here.\r\n"
README_SAVES = b"TilOS Gaming Edition - Saves\r\nGame saves and backups live here.\r\n"
README_DOCS = (
    b"TilOS Gaming Edition - disk layout\r\n"
    b"Games/     - games and their licenses\r\n"
    b"Apps/      - user applications\r\n"
    b"Settings/  - tilos.conf (theme, brightness, dev console)\r\n"
    b"Config/    - configuration files/templates\r\n"
    b"Licenses/  - license rules and MIT license\r\n"
    b"Updates/   - offline update packages\r\n"
    b"Logs/      - Xorg / Unity logs\r\n"
    b"Saves/     - saves and backups\r\n"
    b"Docs/      - this file\r\n"
)


def short_name_for(name, used):
    """Простое короткое имя 8.3 (генерируем ESCA~N при необходимости)."""
    up = name.upper()
    base, dot, ext = up.partition(".")
    ok_chars = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")
    if (
        dot
        and 0 < len(base) <= 8
        and 0 < len(ext) <= 3
        and all(c in ok_chars for c in base + ext)
    ):
        short = base.ljust(8) + ext.ljust(3)
        if short not in used:
            used.add(short)
            return short.encode("ascii")
    # генерируем уникальное ESCA~N
    basepart = "".join(c for c in base if c in ok_chars)[:5] or "FILE"
    for n in range(1, 999):
        tag = "~%d" % n
        b = (basepart + tag).ljust(8)[:8]
        e = "".join(c for c in ext if c in ok_chars)[:3].ljust(3)
        short = b + e
        if short not in used:
            used.add(short)
            return short.encode("ascii")
    raise RuntimeError("no short name")


def lfn_checksum(short11):
    s = 0
    for b in short11:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def make_dir_entry(name, short11, attr, cluster, size):
    """Возвращает список 32-байтных записей: LFN (если нужно) + короткая."""
    entries = []
    need_lfn = False
    try:
        # если имя не равно короткому 8.3 (в нижнем регистре/длинное/с точками) — LFN
        s = short11.decode("ascii")
        base = s[:8].rstrip()
        ext = s[8:].rstrip()
        cand = (base + "." + ext) if ext else base
        if cand != name:
            need_lfn = True
    except Exception:
        need_lfn = True
    if len(name) > 12 or name.count(".") > 1 or name != name.upper():
        need_lfn = True

    if need_lfn:
        u = name.encode("utf-16-le") + b"\x00\x00"
        nchars = len(u) // 2
        chunks = []
        for i in range(0, nchars, 13):
            chunks.append(u[i * 2 : (i + 13) * 2])
        csum = lfn_checksum(short11)
        total = len(chunks)
        for idx in range(total - 1, -1, -1):
            c = chunks[idx].ljust(26, b"\xff")
            seq = idx + 1
            if idx == total - 1:
                seq |= 0x40
            e = bytearray(32)
            e[0] = seq
            e[1:11] = c[0:10]
            e[11] = 0x0F
            e[12] = 0
            e[13] = csum
            e[14:26] = c[10:22]
            e[26:28] = b"\x00\x00"
            e[28:32] = c[22:26]
            entries.append(bytes(e))

    e = bytearray(32)
    e[0:11] = short11
    e[11] = attr
    e[12] = 0
    e[13] = 0
    e[14:16] = struct.pack("<H", 0)  # create time
    e[16:18] = struct.pack("<H", 0x5021)  # create date (1980 + ...)
    e[18:20] = struct.pack("<H", 0)  # access date
    e[20:22] = struct.pack("<H", (cluster >> 16) & 0xFFFF)  # FstClusHI
    e[22:24] = struct.pack("<H", 0)  # write time
    e[24:26] = struct.pack("<H", 0)  # write date
    e[26:28] = struct.pack("<H", cluster & 0xFFFF)  # FstClusLO
    e[28:32] = struct.pack("<I", size)
    entries.append(bytes(e))
    return entries


def make_dot_entry(dotname, cluster):
    """Специальная короткая запись "." или ".." (без LFN)."""
    e = bytearray(32)
    e[0:11] = dotname.encode("ascii").ljust(11, b" ")
    e[11] = 0x10
    e[16:18] = struct.pack("<H", 0x5021)
    e[20:22] = struct.pack("<H", (cluster >> 16) & 0xFFFF)
    e[26:28] = struct.pack("<H", cluster & 0xFFFF)
    return bytes(e)


class Fat32Image:
    def __init__(self, f, total_sectors):
        self.f = f
        self.total = total_sectors
        # расчёт размера FAT
        data_sectors = total_sectors - RESERVED - 2 * 1
        clusters = data_sectors // SECTORS_PER_CLUSTER
        while True:
            fat_sectors = ((clusters + 2) * 4 + SECTOR - 1) // SECTOR
            new_data = total_sectors - RESERVED - NUM_FATS * fat_sectors
            new_clusters = new_data // SECTORS_PER_CLUSTER
            if new_clusters == clusters:
                break
            clusters = new_clusters
        self.fat_sectors = fat_sectors
        self.num_clusters = clusters
        self.data_start = (RESERVED + NUM_FATS * fat_sectors) * SECTOR
        self.fat = [0] * (clusters + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF
        self.fat[2] = 0x0FFFFFFF  # корневой каталог
        self.next_free = 3

    def cluster_off(self, c):
        return self.data_start + (c - 2) * CLUSTER

    def reserve(self, n=1):
        """Выделяет n кластеров (нули) цепочкой, возвращает первый."""
        if n <= 0:
            return 0
        first = self.next_free
        for i in range(n):
            c = self.next_free
            self.next_free += 1
            self.fat[c] = (c + 1) if i < n - 1 else 0x0FFFFFFF
            self.f.write_at(self.cluster_off(c), b"\x00" * CLUSTER)
        return first

    def write_chain(self, first, data):
        """Пишет data в существующую цепочку first (при необходимости продлевает)."""
        chain = [first]
        while self.fat[chain[-1]] < 0x0FFFFFF8 and chain[-1] >= 2:
            chain.append(self.fat[chain[-1]])
        ncl = max(1, (len(data) + CLUSTER - 1) // CLUSTER)
        while len(chain) < ncl:
            c = self.next_free
            self.next_free += 1
            self.fat[c] = 0x0FFFFFFF
            self.fat[chain[-1]] = c
            chain.append(c)
        for i in range(ncl):
            chunk = data[i * CLUSTER : (i + 1) * CLUSTER].ljust(CLUSTER, b"\x00")
            self.f.write_at(self.cluster_off(chain[i]), chunk)

    def alloc(self, data, prev=None):
        """Пишет data в цепочку кластеров, возвращает первый кластер."""
        if len(data) == 0:
            return 0
        ncl = (len(data) + CLUSTER - 1) // CLUSTER
        first = self.next_free
        prev_c = None
        c = first
        for i in range(ncl):
            self.next_free += 1
            if prev_c is not None:
                self.fat[prev_c] = c
            chunk = data[i * CLUSTER : (i + 1) * CLUSTER]
            self.f.write_at(self.cluster_off(c), chunk)
            prev_c = c
            c += 1
        self.fat[prev_c] = 0x0FFFFFFF
        return first

    def free(self, cluster):
        while cluster and cluster < 0x0FFFFFF8:
            nxt = self.fat[cluster]
            self.fat[cluster] = 0
            cluster = nxt

    def write_file(self, data):
        return self.alloc(data)

    def write_dir(self, entries_bytes, first_cluster=None):
        """Пишет содержимое каталога, возвращает первый кластер."""
        if first_cluster is None:
            first_cluster = self.alloc(entries_bytes)
        else:
            self.alloc(entries_bytes)  # уже выделен? не используется
        return first_cluster

    def finalize(self, root_entries):
        # корневой каталог (кластер 2)
        self.write_chain(2, b"".join(root_entries))
        # boot sector
        bs = bytearray(SECTOR)
        bs[0:3] = b"\xeb\x58\x90"
        bs[3:11] = b"MSWIN4.1"
        struct.pack_into("<H", bs, 11, SECTOR)
        bs[13] = SECTORS_PER_CLUSTER
        struct.pack_into("<H", bs, 14, RESERVED)
        bs[16] = NUM_FATS
        struct.pack_into("<H", bs, 17, 0)
        struct.pack_into("<H", bs, 19, 0)
        bs[21] = 0xF8
        struct.pack_into("<H", bs, 22, 0)
        struct.pack_into("<H", bs, 24, 63)
        struct.pack_into("<H", bs, 26, 255)
        struct.pack_into("<I", bs, 28, 0)
        struct.pack_into("<I", bs, 32, self.total if self.total < 0x100000000 else 0)
        struct.pack_into("<I", bs, 36, self.fat_sectors)
        struct.pack_into("<H", bs, 40, 0)
        struct.pack_into("<H", bs, 42, 0)
        struct.pack_into("<I", bs, 44, 2)  # root cluster
        struct.pack_into("<H", bs, 48, 1)  # fsinfo
        struct.pack_into("<H", bs, 50, 6)  # backup boot
        bs[64] = 0x80
        bs[66] = 0x29
        struct.pack_into("<I", bs, 67, 0x54494C4F)  # volume id
        bs[71:82] = LABEL
        bs[82:90] = b"FAT32   "
        bs[510:512] = b"\x55\xaa"
        self.f.write_at(0, bytes(bs))
        self.f.write_at(6 * SECTOR, bytes(bs))  # backup boot
        # fsinfo
        fs = bytearray(SECTOR)
        struct.pack_into("<I", fs, 0, 0x41615252)
        struct.pack_into("<I", fs, 484, 0x61417272)
        free_cnt = max(0, (self.num_clusters + 2) - self.next_free)
        struct.pack_into("<I", fs, 488, free_cnt)
        struct.pack_into("<I", fs, 492, self.next_free)
        struct.pack_into("<I", fs, 508, 0xAA550000)
        self.f.write_at(SECTOR, bytes(fs))
        # FAT
        fat_bytes = bytearray(self.fat_sectors * SECTOR)
        for i in range(min(len(self.fat), self.num_clusters + 2)):
            struct.pack_into("<I", fat_bytes, i * 4, self.fat[i] & 0x0FFFFFFF)
        for k in range(NUM_FATS):
            self.f.write_at(
                (RESERVED + k * self.fat_sectors) * SECTOR, bytes(fat_bytes)
            )


class FileWriter:
    def __init__(self, path, size):
        self.f = open(path, "wb")
        self.f.truncate(size)

    def write_at(self, off, data):
        self.f.seek(off)
        self.f.write(data)

    def close(self):
        self.f.close()


def add_tree(img, path, name, used_names, parent_cluster):
    """Добавляет файл/каталог, возвращает список 32-байтных записей."""
    short = short_name_for(name, used_names)
    if os.path.isdir(path):
        # свой кластер резервируем сразу, чтобы дочерние ".." знали адрес родителя
        c = img.reserve(1)
        entries = [make_dot_entry(".", c), make_dot_entry("..", parent_cluster)]
        sub_used = set()
        for child in sorted(os.listdir(path)):
            if "BackUpThisFolder" in child or child.lower().endswith(".lic"):
                continue
            cp = os.path.join(path, child)
            entries.extend(add_tree(img, cp, child, sub_used, c))
        img.write_chain(c, b"".join(entries))
        return make_dir_entry(name, short, 0x10, c, 0)
    else:
        with open(path, "rb") as f:
            data = f.read()
        c = img.alloc(data)
        return make_dir_entry(name, short, 0x20, c, len(data))


def add_virtual_dir(img, name, used_names, parent_cluster, build_children):
    """Каталог с содержимым, собираемым build_children(cluster)."""
    c = img.reserve(1)
    entries = [make_dot_entry(".", c), make_dot_entry("..", parent_cluster)]
    entries.extend(build_children(c))
    img.write_chain(c, b"".join(entries))
    return make_dir_entry(name, short_name_for(name, used_names), 0x10, c, 0)


def add_simple_dir(img, name, used_names, files):
    def build(_cluster):
        out = []
        sub_used = set()
        for fname, data in files:
            out += make_dir_entry(
                fname,
                short_name_for(fname, sub_used),
                0x20,
                img.alloc(data),
                len(data),
            )
        return out

    return add_virtual_dir(img, name, used_names, 0, build)


def main():
    game_dir = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_GAME
    out = (
        sys.argv[2]
        if len(sys.argv) > 2
        else os.path.join(ROOT, "dist", "TILOSGAMES.img")
    )
    size_mb = int(sys.argv[3]) if len(sys.argv) > 3 else 400

    total_sectors = size_mb * 1024 * 1024 // SECTOR
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fw = FileWriter(out, total_sectors * SECTOR)
    img = Fat32Image(fw, total_sectors)

    game = os.path.join(ROOT, "game_files")
    if not os.path.isdir(game):
        game = game_dir

    root_names = set()
    root_entries = []

    # Games/ — игра, лицензии и её файлы
    def build_games(cluster):
        used = set()
        ents = []
        for fname, data in (
            ("EscapeFromEric.tilos", LAUNCH_SCRIPT),
            ("EscapeFromEric.lic", FAKE_LICENSE),
            ("EscapeFromEric.open.lic", LICENSE),
        ):
            ents += make_dir_entry(
                fname,
                short_name_for(fname, used),
                0x20,
                img.alloc(data),
                len(data),
            )
        ents += add_tree(img, game, "EscapeFromEric", used, cluster)
        return ents

    root_entries += add_virtual_dir(img, "Games", root_names, 0, build_games)

    root_entries += add_simple_dir(
        img, "Apps", root_names, [("README.txt", README_APPS)]
    )
    root_entries += add_simple_dir(
        img,
        "Settings",
        root_names,
        [
            ("tilos.conf", SETTINGS_CONF),
            ("README.txt", README_SETTINGS),
        ],
    )
    root_entries += add_simple_dir(
        img, "Config", root_names, [("README.txt", README_CONFIG)]
    )
    lic_files = [("README-licenses.txt", README_LICENSES)]
    try:
        with open(os.path.join(ROOT, "LICENSE"), "rb") as lf:
            lic_files.append(("TilOS-LICENSE-MIT.txt", lf.read()))
    except OSError:
        pass
    root_entries += add_simple_dir(img, "Licenses", root_names, lic_files)
    root_entries += add_simple_dir(
        img, "Updates", root_names, [("README.txt", README_UPDATES)]
    )
    root_entries += add_simple_dir(
        img, "Logs", root_names, [("README.txt", README_LOGS)]
    )
    root_entries += add_simple_dir(
        img, "Saves", root_names, [("README.txt", README_SAVES)]
    )
    root_entries += add_simple_dir(
        img, "Docs", root_names, [("README.txt", README_DOCS)]
    )
    # маркер совместимого формата диска TILOS.ICO (в корне)
    root_entries += make_dir_entry(
        "TILOS.ICO",
        short_name_for("TILOS.ICO", root_names),
        0x20,
        img.alloc(TILOS_ICO),
        len(TILOS_ICO),
    )

    img.finalize(root_entries)
    fw.close()
    print(
        "image:",
        out,
        os.path.getsize(out),
        "bytes; used clusters:",
        img.next_free - 3,
        "/",
        img.num_clusters,
    )


if __name__ == "__main__":
    main()
