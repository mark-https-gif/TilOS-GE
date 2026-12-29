# TilOS Gaming Edition
# Build: GRUB (UEFI) + Linux 7.4 (TilOS patch) + initramfs -> signed ESP + ISO
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${WORK:-$ROOT/_work}"
OUT="$WORK/out"
NPROC="$(nproc 2>/dev/null || echo 2)"
LINUX_VER="${LINUX_VER:-7.4}"
GRUB_VER="${GRUB_VER:-2.12~rc1}"
LINUX_TAR="${LINUX_TAR:-$ROOT/linux-$LINUX_VER.tar.xz}"
GRUB_TAR="${GRUB_TAR:-$ROOT/grub-$GRUB_VER.tar.gz}"
VMLINUZ_CMDLINE_FILE="$ROOT/overlay/boot/grub/grub.cfg"

mkdir -p "$WORK" "$OUT"

SRC_BASE="${SRC_BASE:-https://github.com/mark-https-gif/TilOS-GE/releases/download/sources}"

dl() {
    local url="$1" out="$2"
    echo "downloading: $url"
    if ! curl -fsSL --retry 2 -o "$out" "$url"; then
        echo "FAILED: $url (http $(curl -sSL -o /dev/null -w '%{http_code}' "$url" || true))"
        return 1
    fi
    echo "ok: $(du -h "$out" | cut -f1)"
}

if [ ! -f "$LINUX_TAR" ]; then
    LINUX_TAR="$WORK/linux-$LINUX_VER.tar.xz"
    if [ ! -f "$LINUX_TAR" ]; then
        dl "$SRC_BASE/linux-$LINUX_VER.tar.xz" "$LINUX_TAR" || \
        dl "https://cdn.kernel.org/pub/linux/kernel/v${LINUX_VER%%.*}.x/linux-$LINUX_VER.tar.xz" "$LINUX_TAR"
    fi
fi
if [ ! -f "$GRUB_TAR" ]; then
    GRUB_TAR="$WORK/grub-$GRUB_VER.tar.gz"
    if [ ! -f "$GRUB_TAR" ]; then
        GRUB_ASSET="grub-$(printf '%s' "$GRUB_VER" | tr '~' '.').tar.gz"
        dl "$SRC_BASE/$GRUB_ASSET" "$GRUB_TAR" || \
        dl "https://ftp.gnu.org/gnu/grub/grub-$GRUB_VER.tar.gz" "$GRUB_TAR"
    fi
fi

# ---------------------------------------------------------------- GRUB (UEFI)
if [ ! -x "$WORK/grub-$GRUB_VER/grub-mkimage" ]; then
    echo "== extract grub =="
    tar -xf "$GRUB_TAR" -C "$WORK"
    cd "$WORK/grub-$GRUB_VER"
    echo "== configure grub =="
    ./configure --with-platform=efi --target=x86_64 --disable-werror --disable-nls
    echo "== build grub =="
    make -j"$NPROC"
fi

# ---------------------------------------------------------------- Linux kernel
if [ ! -d "$WORK/linux-$LINUX_VER" ]; then
    echo "== extract linux =="
    tar -xf "$LINUX_TAR" -C "$WORK"
fi
cd "$WORK/linux-$LINUX_VER"
echo "== patch kernel: TilOS panic BSOD + QR =="
cp "$ROOT/patches/linux/kernel/tilos_panic.c" kernel/
cp "$ROOT/patches/linux/kernel/tilos_panic_assets.h" kernel/
grep -q "tilos_panic.o" kernel/Makefile || printf '\nobj-y += tilos_panic.o\n' >> kernel/Makefile
python3 - <<'PY'
p = 'kernel/panic.c'
s = open(p).read()
if 'tilos_panic_repaint' not in s:
    s = s.replace('#include <linux/panic_notifier.h>',
                  '#include <linux/panic_notifier.h>\nextern void tilos_panic_repaint(void);', 1)
    s = s.replace('nbcon_atomic_flush_unsafe();',
                  'nbcon_atomic_flush_unsafe();\n\ttilos_panic_repaint();', 1)
    open(p, 'w').write(s)
    print('panic.c: repaint hook inserted')
PY

echo "== kernel config =="
make x86_64_defconfig >/dev/null
if [ -f scripts/kconfig/merge_config.sh ]; then
    bash scripts/kconfig/merge_config.sh -m .config "$ROOT/configs/kernel.config" >/dev/null || true
fi
make olddefconfig >/dev/null
echo "== build kernel =="
make -j"$NPROC" bzImage
cp arch/x86/boot/bzImage "$OUT/vmlinuz"

# ---------------------------------------------------------------- initramfs
echo "== initramfs =="
INITDIR="$WORK/initramfs"
rm -rf "$INITDIR"
mkdir -p "$INITDIR"/{bin,proc,sys,dev,usr/bin,usr/share/tilos}
cp /bin/busybox "$INITDIR/bin/busybox" 2>/dev/null || cp "$(command -v busybox)" "$INITDIR/bin/busybox"
for a in sh mount sleep echo cat ls mkdir mknod chmod dmesg; do
    ln -sf busybox "$INITDIR/bin/$a"
done
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-pad-daemon" "$ROOT/overlay/src/tilos-pad-daemon.c"
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-splash" "$ROOT/overlay/src/tilos-splash.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-ui" "$ROOT/overlay/src/tilos-ui.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-pong" "$ROOT/overlay/src/tilos-pong.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-video" "$ROOT/overlay/src/tilos-video.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-browser" "$ROOT/overlay/src/tilos-browser.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-settings" "$ROOT/overlay/src/tilos-settings.c"
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-mountgames" "$ROOT/overlay/src/tilos-mountgames.c"
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-ntp" "$ROOT/overlay/src/tilos-ntp.c"
cp "$ROOT/overlay/scripts/tilos-launch" "$INITDIR/usr/bin/tilos-launch"
cp "$ROOT/overlay/scripts/tilos-emu" "$INITDIR/usr/bin/tilos-emu"
cp "$ROOT/overlay/scripts/tilos-wifi" "$INITDIR/usr/bin/tilos-wifi"
cp "$ROOT/overlay/scripts/tilos-udhcpc.sh" "$INITDIR/usr/bin/tilos-udhcpc.sh"
cp "$ROOT/overlay/scripts/tilos-timesync" "$INITDIR/usr/bin/tilos-timesync"
chmod +x "$INITDIR/usr/bin/tilos-launch" "$INITDIR/usr/bin/tilos-emu" "$INITDIR/usr/bin/tilos-wifi" "$INITDIR/usr/bin/tilos-udhcpc.sh" "$INITDIR/usr/bin/tilos-timesync"
mkdir -p "$INITDIR/games" "$INITDIR/apps" "$INITDIR/videos"
cp "$ROOT/overlay/games/"* "$INITDIR/games/"
cp "$ROOT/overlay/apps/"* "$INITDIR/apps/"
cp "$ROOT/overlay/videos/"* "$INITDIR/videos/"

# --- динамические утилиты (wpa_supplicant, iw, ffmpeg) + библиотеки ---
copy_deps() {
    local bin
    for bin in "$@"; do
        [ -x "$bin" ] || continue
        ldd "$bin" 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i ~ /^\//) print $i}' | while read lib; do
            [ -f "$lib" ] || continue
            mkdir -p "$INITDIR$(dirname "$lib")"
            cp -n "$lib" "$INITDIR$lib" 2>/dev/null || true
        done
    done
}
LOADER="$(readlink -f /lib64/ld-linux-x86-64.so.2 2>/dev/null || true)"
if [ -n "$LOADER" ] && [ -f "$LOADER" ]; then
    mkdir -p "$INITDIR/lib64" "$INITDIR$(dirname "$LOADER")"
    cp -f "$LOADER" "$INITDIR/lib64/ld-linux-x86-64.so.2"
    cp -f "$LOADER" "$INITDIR$LOADER"
fi
IW="$(command -v iw || ls /usr/sbin/iw /sbin/iw 2>/dev/null | head -1)"
WPA="$(command -v wpa_supplicant || ls /sbin/wpa_supplicant /usr/sbin/wpa_supplicant 2>/dev/null | head -1)"
FFMPEG="$(command -v ffmpeg || ls /usr/bin/ffmpeg 2>/dev/null | head -1)"
echo "tools: iw=$IW wpa=$WPA ffmpeg=$FFMPEG"
[ -n "$IW" ] && cp -f "$IW" "$INITDIR/usr/bin/iw"
[ -n "$WPA" ] && cp -f "$WPA" "$INITDIR/usr/bin/wpa_supplicant"
[ -n "$FFMPEG" ] && cp -f "$FFMPEG" "$INITDIR/usr/bin/ffmpeg"
copy_deps "$IW" "$WPA" "$FFMPEG" 2>/dev/null || true
mkdir -p "$INITDIR/etc/ssl/certs"
cp -n /etc/ssl/certs/ca-certificates.crt "$INITDIR/etc/ssl/certs/" 2>/dev/null || true

# --- прошивки Wi-Fi ---
if [ -d /lib/firmware ]; then
    DST="$INITDIR/lib/firmware"
    mkdir -p "$DST/mediatek"
    cp -n /lib/firmware/regulatory.db* "$DST"/ 2>/dev/null || true
    # Intel Wi-Fi: AX200/AX210/AX211/BE200 и т.п.
    for pat in iwlwifi-cc-a0 iwlwifi-so-a0 iwlwifi-ty-a0 iwlwifi-gl iwlwifi-bz iwlwifi-sc; do
        cp -n /lib/firmware/"$pat"*.ucode "$DST"/ 2>/dev/null || true
    done
    # Realtek / Atheros USB и PCI
    for p in rtw88 rtw89 rtlwifi rtl_nic rtl_bt ath9k_htc; do
        if [ -e "/lib/firmware/$p" ]; then
            cp -rn "/lib/firmware/$p" "$DST/" 2>/dev/null || true
        fi
    done
    # MediaTek MT76xx/MT79xx
    cp -n /lib/firmware/mediatek/mt76* "$DST"/mediatek/ 2>/dev/null || true
    cp -n /lib/firmware/mediatek/mt79* "$DST"/mediatek/ 2>/dev/null || true
    cp -n /lib/firmware/mediatek/WIFI_RAM_CODE* "$DST"/mediatek/ 2>/dev/null || true
    cp -n /lib/firmware/mediatek/WIFI_MT* "$DST"/mediatek/ 2>/dev/null || true
    du -sh "$DST" 2>/dev/null || true
else
    echo "WARN: /lib/firmware not found on runner"
fi

cp "$ROOT/overlay/initramfs/init" "$INITDIR/init"
chmod +x "$INITDIR/init"

python3 - "$ROOT/branding/background.png" "$INITDIR/usr/share/tilos/logo.rgb" <<'PY'
import sys
from PIL import Image
img = Image.open(sys.argv[1]).convert("RGB").resize((1920, 1080))
raw = bytearray()
for r, g, b in img.getdata():
    raw += bytes((r, g, b, 0))
open(sys.argv[2], "wb").write(raw)
print("logo.rgb:", len(raw), "bytes")
PY

(cd "$INITDIR" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$OUT/initrd.img")

# ---------------------------------------------------------------- Secure Boot keys
KEYDIR="${MOK_DIR:-$ROOT/keys}"
mkdir -p "$KEYDIR"
if [ ! -f "$KEYDIR/MOK.key" ] || [ ! -f "$KEYDIR/MOK.crt" ]; then
    echo "== generate MOK keypair =="
    openssl req -new -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 \
        -keyout "$KEYDIR/MOK.key" -out "$KEYDIR/MOK.crt" \
        -subj "/CN=TilOS Gaming Edition Secure Boot/" \
        -addext "basicConstraints=critical,CA:FALSE" \
        -addext "keyUsage=critical,digitalSignature" \
        -addext "extendedKeyUsage=codeSigning" >/dev/null 2>&1
fi
openssl x509 -in "$KEYDIR/MOK.crt" -outform DER -out "$OUT/MOK.cer"

# подпись ядра (EFI stub)
SIGNED_VMLINUZ="$OUT/vmlinuz.signed"
sbsign --key "$KEYDIR/MOK.key" --cert "$KEYDIR/MOK.crt" --output "$SIGNED_VMLINUZ" "$OUT/vmlinuz"
mv "$SIGNED_VMLINUZ" "$OUT/vmlinuz"

# ---------------------------------------------------------------- GRUB EFI (memdisk)
echo "== grub standalone image =="
cd "$WORK/grub-$GRUB_VER"
MEM="$WORK/memdisk"
rm -rf "$MEM"
mkdir -p "$MEM/boot/grub/themes/tilos-ge" "$MEM/boot/grub/fonts" "$MEM/boot"
cp "$ROOT/overlay/boot/grub/grub.cfg" "$MEM/boot/grub/grub.cfg"
cp "$ROOT/overlay/boot/grub/themes/tilos-ge/"* "$MEM/boot/grub/themes/tilos-ge/"
cp /usr/share/grub/unicode.pf2 "$MEM/boot/grub/fonts/unicode.pf2" 2>/dev/null || \
    find /usr/share/grub -name 'unicode.pf2' -exec cp {} "$MEM/boot/grub/fonts/unicode.pf2" \; -quit
cp "$OUT/vmlinuz" "$MEM/boot/vmlinuz"
cp "$OUT/initrd.img" "$MEM/boot/initrd.img"
tar --format=ustar -cf "$WORK/memdisk.tar" -C "$MEM" boot

MODS="${GRUB_MODULES:-all_video gfxterm gfxmenu png part_gpt part_msdos fat ext2 gzio normal configfile search search_fs_file test true font minicmd echo memdisk tar linux}"
./grub-mkimage -O x86_64-efi -o "$OUT/grubx64.efi" \
    -p "(memdisk)/boot/grub" -m "$WORK/memdisk.tar" -d "$PWD/grub-core" $MODS

sbsign --key "$KEYDIR/MOK.key" --cert "$KEYDIR/MOK.crt" --output "$OUT/grubx64.signed.efi" "$OUT/grubx64.efi"

# ---------------------------------------------------------------- ESP + ISO
echo "== ESP image =="
echo "sizes: initrd=$(du -h "$OUT/initrd.img" | cut -f1) grubx64=$(du -h "$OUT/grubx64.signed.efi" | cut -f1)"
ESP="$OUT/esp.img"
rm -f "$ESP"
truncate -s 512M "$ESP"
mkfs.vfat -F 32 -n TILOS_ESP "$ESP" >/dev/null
mmd -i "$ESP" ::/EFI ::/EFI/BOOT
SHIM="$(ls /usr/lib/shim/shimx64.efi.signed /usr/lib/shim/shimx64.efi.signed.latest /usr/lib/shim/shimx64.efi 2>/dev/null | head -1 || true)"
MMX="$(ls /usr/lib/shim/mmx64.efi.signed /usr/lib/shim/mmx64.efi 2>/dev/null | head -1 || true)"
if [ -n "$SHIM" ]; then
    mcopy -i "$ESP" "$SHIM" ::/EFI/BOOT/BOOTX64.EFI
    if [ -n "$MMX" ]; then mcopy -i "$ESP" "$MMX" ::/EFI/BOOT/mmx64.efi; fi
    mcopy -i "$ESP" "$OUT/grubx64.signed.efi" ::/EFI/BOOT/grubx64.efi
else
    mcopy -i "$ESP" "$OUT/grubx64.signed.efi" ::/EFI/BOOT/BOOTX64.EFI
fi
# ключ для MOK-регистрации кладём на ESP
mcopy -i "$ESP" "$OUT/MOK.cer" ::/MOK.cer

echo "== ISO =="
ISODIR="$WORK/iso"
rm -rf "$ISODIR"
mkdir -p "$ISODIR"
cp "$ESP" "$ISODIR/efi.img"
cp "$OUT/MOK.cer" "$ISODIR/MOK.cer"
xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -R -J -V "TILOS_GE" \
    -e efi.img -no-emul-boot -o "$OUT/TilOS-GE.iso" "$ISODIR" >/dev/null

echo "== DONE =="
ls -l "$OUT"
