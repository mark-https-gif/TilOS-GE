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

echo "== kernel boot logo =="
python3 "$ROOT/tools/make_bootlogo.py" \
    "$WORK/linux-$LINUX_VER/drivers/video/logo/logo_linux_clut224.ppm"

echo "== kernel config =="
make x86_64_defconfig >/dev/null
if [ -f scripts/kconfig/merge_config.sh ]; then
    bash scripts/kconfig/merge_config.sh -m .config "$ROOT/configs/kernel.config" >/dev/null || true
fi
make olddefconfig >/dev/null
echo "== build kernel =="
make -j"$NPROC" bzImage
cp arch/x86/boot/bzImage "$OUT/vmlinuz"

# ---------------------------------------------------------------- Secure Boot keys + kernel sign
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

# ---------------------------------------------------------------- GRUB install EFI (для установленной системы)
echo "== grub install image =="
cd "$WORK/grub-$GRUB_VER"
INSTALL_MODS="${GRUB_INSTALL_MODULES:-all_video part_gpt part_msdos fat ext2 gzio normal configfile search search_label search_fs_file test true echo linux}"
./grub-mkimage -O x86_64-efi -o "$OUT/grub-install.efi" \
    -p "/EFI/TILOS" -c "$ROOT/overlay/boot/grub/install.cfg" -d "$PWD/grub-core" $INSTALL_MODS
sbsign --key "$KEYDIR/MOK.key" --cert "$KEYDIR/MOK.crt" --output "$OUT/grub-install.signed.efi" "$OUT/grub-install.efi"

# ---------------------------------------------------------------- initramfs
echo "== initramfs =="
INITDIR="$WORK/initramfs"
rm -rf "$INITDIR"
mkdir -p "$INITDIR"/{bin,proc,sys,dev,usr/bin,usr/share/tilos}
cp /bin/busybox "$INITDIR/bin/busybox" 2>/dev/null || cp "$(command -v busybox)" "$INITDIR/bin/busybox"
for a in sh mount sleep echo cat ls mkdir mknod chmod dmesg setfont stty; do
    ln -sf busybox "$INITDIR/bin/$a"
done
# кириллический консольный шрифт для текстового (VT) режима установщика:
# системная консоль по умолчанию не имеет глифов кириллицы -> русский "протухает".
if [ -d /usr/share/consolefonts ]; then
    for cf in /usr/share/consolefonts/unifont.psf.gz \
              /usr/share/consolefonts/Cyr_a8x16.psf.gz \
              /usr/share/consolefonts/Lat2-Terminus16.psf.gz \
              /usr/share/consolefonts/t850b.psf.gz; do
        if [ -f "$cf" ]; then
            cp "$cf" "$INITDIR/usr/share/tilos/consolefont.psf.gz" 2>/dev/null || true
            echo "console font: $cf"
            break
        fi
    done
fi
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-pad-daemon" "$ROOT/overlay/src/tilos-pad-daemon.c"
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-splash" "$ROOT/overlay/src/tilos-splash.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-bootanim" "$ROOT/overlay/src/tilos-bootanim.c" -lm
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-ui" "$ROOT/overlay/src/tilos-ui.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-pong" "$ROOT/overlay/src/tilos-pong.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-video" "$ROOT/overlay/src/tilos-video.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-browser" "$ROOT/overlay/src/tilos-browser.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-settings" "$ROOT/overlay/src/tilos-settings.c"
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-mountgames" "$ROOT/overlay/src/tilos-mountgames.c"
gcc -O2 -static -o "$INITDIR/usr/bin/tilos-ntp" "$ROOT/overlay/src/tilos-ntp.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-showlog" "$ROOT/overlay/src/tilos-showlog.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-system" "$ROOT/overlay/src/tilos-system.c"
gcc -O2 -static -I "$ROOT/patches/linux/kernel" -o "$INITDIR/usr/bin/tilos-installer" "$ROOT/overlay/src/tilos-installer.c"
cp "$ROOT/overlay/scripts/tilos-launch" "$INITDIR/usr/bin/tilos-launch"
cp "$ROOT/overlay/scripts/tilos-emu" "$INITDIR/usr/bin/tilos-emu"
cp "$ROOT/overlay/scripts/tilos-wifi" "$INITDIR/usr/bin/tilos-wifi"
cp "$ROOT/overlay/scripts/tilos-udhcpc.sh" "$INITDIR/usr/bin/tilos-udhcpc.sh"
cp "$ROOT/overlay/scripts/tilos-timesync" "$INITDIR/usr/bin/tilos-timesync"
cp "$ROOT/overlay/scripts/tilos-x11" "$INITDIR/usr/bin/tilos-x11"
cp "$ROOT/overlay/scripts/tilos-install" "$INITDIR/usr/bin/tilos-install"
cp "$ROOT/overlay/scripts/tilos-install-tui" "$INITDIR/usr/bin/tilos-install-tui"
cp "$ROOT/overlay/scripts/tilos-check-updates" "$INITDIR/usr/bin/tilos-check-updates"
cp "$ROOT/overlay/scripts/tilos-play" "$INITDIR/usr/bin/tilos-play"
cp "$ROOT/overlay/scripts/tilos-poweroff" "$INITDIR/usr/bin/tilos-poweroff"
cp "$ROOT/overlay/scripts/tilos-accounts" "$INITDIR/usr/bin/tilos-accounts"
chmod +x "$INITDIR/usr/bin/tilos-launch" "$INITDIR/usr/bin/tilos-emu" "$INITDIR/usr/bin/tilos-wifi" "$INITDIR/usr/bin/tilos-udhcpc.sh" "$INITDIR/usr/bin/tilos-timesync" "$INITDIR/usr/bin/tilos-x11" "$INITDIR/usr/bin/tilos-install" "$INITDIR/usr/bin/tilos-install-tui" "$INITDIR/usr/bin/tilos-check-updates" "$INITDIR/usr/bin/tilos-play" "$INITDIR/usr/bin/tilos-poweroff" "$INITDIR/usr/bin/tilos-accounts"
mkdir -p "$INITDIR/games" "$INITDIR/apps" "$INITDIR/videos"

cp "$ROOT/overlay/games/"* "$INITDIR/games/"
cp "$ROOT/overlay/apps/"* "$INITDIR/apps/"
cp "$ROOT/overlay/videos/"* "$INITDIR/videos/"
mkdir -p "$INITDIR/usr/share/tilos/sounds"
[ -d "$ROOT/overlay/usr/share/tilos/sounds" ] && \
    cp -n "$ROOT/overlay/usr/share/tilos/sounds/"* "$INITDIR/usr/share/tilos/sounds/" 2>/dev/null || true

# --- динамические утилиты (wpa_supplicant, iw, ffmpeg) + библиотеки ---
copy_deps() {
    local bin
    for bin in "$@"; do
        [ -x "$bin" ] || continue
        ldd "$bin" 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i ~ /^\//) print $i}' | while read lib; do
            [ -f "$lib" ] || continue
            # usrmerge: не дублируем библиотеки в /lib и /usr/lib
            case "$lib" in
                /lib/*) dst="/usr$lib" ;;
                *) dst="$lib" ;;
            esac
            mkdir -p "$INITDIR$(dirname "$dst")"
            cp -Lf -n "$lib" "$INITDIR$dst" 2>/dev/null || true
        done
    done
}
# Явно докопировать прямые NEEDED-зависимости (ldd иногда не видит libLLVM и т.п.)
copy_needed() {
    local bin="$1" dep cand
    [ -e "$bin" ] || return 0
    objdump -p "$bin" 2>/dev/null | awk '/NEEDED/{print $2}' | while read -r dep; do
        [ -n "$dep" ] || continue
        [ -e "$INITDIR/usr/lib/x86_64-linux-gnu/$dep" ] && continue
        [ -e "$INITDIR/lib/x86_64-linux-gnu/$dep" ] && continue
        for cand in "/usr/lib/x86_64-linux-gnu/$dep" "/lib/x86_64-linux-gnu/$dep" "/usr/lib/$dep" "/lib/$dep"; do
            if [ -e "$cand" ]; then
                mkdir -p "$INITDIR/usr/lib/x86_64-linux-gnu"
                cp -Lf "$cand" "$INITDIR/usr/lib/x86_64-linux-gnu/$dep" 2>/dev/null || true
                copy_deps "$cand" 2>/dev/null || true
                break
            fi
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

# --- X11 + программный OpenGL (Xorg fbdev + Mesa swrast/llvmpipe) ---
# /usr/bin/Xorg на Ubuntu может быть обёрткой-скриптом, настоящий бинарник — /usr/lib/xorg/Xorg
if [ -x /usr/lib/xorg/Xorg ]; then
    XORG=/usr/lib/xorg/Xorg
else
    XORG="$(readlink -f "$(command -v Xorg 2>/dev/null || true)" 2>/dev/null || true)"
fi
if [ -n "$XORG" ] && [ -f "$XORG" ]; then
    echo "xorg: $XORG ($(stat -c%s "$XORG" 2>/dev/null || echo '?') bytes)"
    mkdir -p "$INITDIR/usr/lib/xorg" "$INITDIR/usr/lib/xorg/modules" \
             "$INITDIR/usr/share/X11" "$INITDIR/var/lib/xkb" "$INITDIR/etc/X11"
    cp -Lf "$XORG" "$INITDIR/usr/lib/xorg/Xorg"
    if [ -d /usr/lib/xorg/modules ]; then
        cp -a /usr/lib/xorg/modules/. "$INITDIR/usr/lib/xorg/modules/" 2>/dev/null || true
    fi
    if [ -d /usr/share/X11/xkb ]; then
        cp -a /usr/share/X11/xkb "$INITDIR/usr/share/X11/" 2>/dev/null || true
    fi
    # GLVND vendor configs (без 50_mesa.json libEGL/libGLX не находят Mesa -> glamor падает)
    if [ -d /usr/share/glvnd ]; then
        mkdir -p "$INITDIR/usr/share/glvnd"
        cp -a /usr/share/glvnd/. "$INITDIR/usr/share/glvnd/" 2>/dev/null || true
    fi
    XKBCOMP="$(command -v xkbcomp || true)"
    if [ -n "$XKBCOMP" ] && [ -x "$XKBCOMP" ]; then
        cp -Lf "$XKBCOMP" "$INITDIR/usr/bin/xkbcomp"
        copy_deps "$XKBCOMP" 2>/dev/null || true
    fi
    # зависимости самого Xorg и всех его модулей (драйверы, glx, fb/exa/shadow...)
    copy_deps "$XORG" 2>/dev/null || true
    if [ -d /usr/lib/xorg/modules ]; then
        find /usr/lib/xorg/modules -name '*.so' -print0 2>/dev/null | while IFS= read -r -d '' so; do
            copy_deps "$so" 2>/dev/null || true
        done
    fi
    # Mesa: GL/GLX/EGL/GLES + программный растеризатор swrast/llvmpipe
    for lib in \
        /usr/lib/x86_64-linux-gnu/libGL.so.1 \
        /usr/lib/x86_64-linux-gnu/libGLX.so.0 \
        /usr/lib/x86_64-linux-gnu/libGLdispatch.so.0 \
        /usr/lib/x86_64-linux-gnu/libOpenGL.so.0 \
        /usr/lib/x86_64-linux-gnu/libGLX_mesa.so.0 \
        /usr/lib/x86_64-linux-gnu/libEGL.so.1 \
        /usr/lib/x86_64-linux-gnu/libEGL_mesa.so.0 \
        /usr/lib/x86_64-linux-gnu/libGLESv2.so.2 \
        /usr/lib/x86_64-linux-gnu/libgbm.so.1 \
        /usr/lib/x86_64-linux-gnu/libglapi.so.0 \
        /usr/lib/x86_64-linux-gnu/libGLU.so.1 \
        /usr/lib/x86_64-linux-gnu/dri/swrast_dri.so \
        /usr/lib/x86_64-linux-gnu/dri/kms_swrast_dri.so; do
        [ -e "$lib" ] || continue
        mkdir -p "$INITDIR$(dirname "$lib")"
        cp -Lf "$lib" "$INITDIR$lib"
        copy_deps "$lib" 2>/dev/null || true
    done
    # Все DRI-драйверы Mesa (это маленькие обёртки над libgallium): GBM/glamor
    # выбирает драйвер по имени устройства (vmwgfx_dri.so, virtio_gpu_dri.so, ...).
    if [ -d /usr/lib/x86_64-linux-gnu/dri ]; then
        mkdir -p "$INITDIR/usr/lib/x86_64-linux-gnu/dri"
        cp -a /usr/lib/x86_64-linux-gnu/dri/. "$INITDIR/usr/lib/x86_64-linux-gnu/dri/" 2>/dev/null || true
        for so in /usr/lib/x86_64-linux-gnu/dri/*.so; do
            [ -e "$so" ] || continue
            copy_deps "$so" 2>/dev/null || true
            copy_needed "$so"
        done
    fi
    if [ -d /usr/lib/x86_64-linux-gnu/gbm ]; then
        mkdir -p "$INITDIR/usr/lib/x86_64-linux-gnu/gbm"
        cp -a /usr/lib/x86_64-linux-gnu/gbm/. "$INITDIR/usr/lib/x86_64-linux-gnu/gbm/" 2>/dev/null || true
    fi
    # gallium — могут подгружаться Mesa динамически (dlopen), поэтому копируем явно.
    # libLLVM НЕ копируем глобом (на runner'е их несколько версий по 100+ МБ):
    # нужную версию подтянет copy_deps из ldd самого libgallium.
    for lib in $(find /usr/lib/x86_64-linux-gnu -maxdepth 1 -type f \
                 -name 'libgallium*.so*' 2>/dev/null); do
        [ -e "$lib" ] || continue
        mkdir -p "$INITDIR$(dirname "$lib")"
        cp -Lf "$lib" "$INITDIR$lib"
        copy_deps "$lib" 2>/dev/null || true
        copy_needed "$lib"
    done
    # symlink-алиасы (libLLVM.so.18 -> libLLVM.so.18.1 и т.п.) — маленькие ссылки
    for l in /usr/lib/x86_64-linux-gnu/libgallium* /usr/lib/x86_64-linux-gnu/libLLVM*; do
        [ -L "$l" ] || continue
        real="$(basename "$(readlink -f "$l")")"
        if [ -f "$INITDIR/usr/lib/x86_64-linux-gnu/$real" ]; then
            ln -sf "$real" "$INITDIR/usr/lib/x86_64-linux-gnu/$(basename "$l")"
        fi
    done
    # libdrm нужен по soname libdrm.so.2 (обычно symlink) — копируем содержимое под этим именем
    for lib in /usr/lib/x86_64-linux-gnu/libdrm.so.2 /usr/lib/x86_64-linux-gnu/libgbm.so.1; do
        [ -e "$lib" ] || continue
        mkdir -p "$INITDIR$(dirname "$lib")"
        cp -Lf "$lib" "$INITDIR$lib"
        copy_deps "$lib" 2>/dev/null || true
        copy_needed "$lib"
    done
    # библиотеки, которые Unity/Steam-подобные бинарники подгружают через dlopen
    for lib in \
        /usr/lib/x86_64-linux-gnu/libX11.so.6 \
        /usr/lib/x86_64-linux-gnu/libXext.so.6 \
        /usr/lib/x86_64-linux-gnu/libXfixes.so.3 \
        /usr/lib/x86_64-linux-gnu/libXcursor.so.1 \
        /usr/lib/x86_64-linux-gnu/libXrandr.so.2 \
        /usr/lib/x86_64-linux-gnu/libXi.so.6 \
        /usr/lib/x86_64-linux-gnu/libXinerama.so.1 \
        /usr/lib/x86_64-linux-gnu/libXrender.so.1 \
        /usr/lib/x86_64-linux-gnu/libXss.so.1 \
        /usr/lib/x86_64-linux-gnu/libXtst.so.6 \
        /usr/lib/x86_64-linux-gnu/libXxf86vm.so.1 \
        /usr/lib/x86_64-linux-gnu/libxkbcommon.so.0 \
        /usr/lib/x86_64-linux-gnu/libxkbcommon-x11.so.0 \
        /usr/lib/x86_64-linux-gnu/libmtdev.so.1 \
        /usr/lib/x86_64-linux-gnu/libevdev.so.2 \
        /usr/lib/x86_64-linux-gnu/libepoxy.so.0 \
        /usr/lib/x86_64-linux-gnu/libinput.so.10 \
        /usr/lib/x86_64-linux-gnu/libwacom.so.9 \
        /usr/lib/x86_64-linux-gnu/libudev.so.1 \
        /usr/lib/x86_64-linux-gnu/libcurl.so.4 \
        /usr/lib/x86_64-linux-gnu/libsasl2.so.2 \
        /usr/lib/x86_64-linux-gnu/libasound.so.2 \
        /usr/lib/x86_64-linux-gnu/libstdc++.so.6 \
        /usr/lib/x86_64-linux-gnu/libanl.so.1 \
        /usr/lib/x86_64-linux-gnu/libresolv.so.2 \
        /usr/lib/x86_64-linux-gnu/libnss_files.so.2 \
        /usr/lib/x86_64-linux-gnu/libnss_dns.so.2 \
        /usr/lib/x86_64-linux-gnu/libdl.so.2 \
        /usr/lib/x86_64-linux-gnu/librt.so.1 \
        /usr/lib/x86_64-linux-gnu/libpthread.so.0 \
        /usr/lib/x86_64-linux-gnu/libutil.so.1 \
        /usr/lib/x86_64-linux-gnu/libnsl.so.1 \
        /usr/lib/x86_64-linux-gnu/libcrypt.so.1; do
        [ -e "$lib" ] || continue
        mkdir -p "$INITDIR$(dirname "$lib")"
        cp -Lf "$lib" "$INITDIR$lib"
        copy_deps "$lib" 2>/dev/null || true
        copy_needed "$lib"
    done
    du -sh "$INITDIR/usr/lib/x86_64-linux-gnu" "$INITDIR/usr/lib/xorg" "$INITDIR/usr/share/X11" 2>/dev/null || true
else
    echo "WARN: Xorg not found on runner — X11/GL stack skipped"
fi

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

# --- установщик: ядро, ключ MOK, GRUB-install и утилиты разметки/ФС ---
mkdir -p "$INITDIR/boot/tilos" "$INITDIR/usr/share/tilos" "$INITDIR/usr/sbin" "$INITDIR/etc"
cp "$OUT/vmlinuz" "$INITDIR/boot/tilos/vmlinuz"
cp "$OUT/MOK.cer" "$INITDIR/usr/share/tilos/MOK.cer"
cp "$OUT/grub-install.signed.efi" "$INITDIR/usr/share/tilos/grub-install.efi"
for tool in mkfs.ext4 mkfs.vfat parted partprobe efibootmgr ntfsresize ntfsfix ntfs-3g; do
    bin="$(command -v "$tool" 2>/dev/null || ls /usr/sbin/$tool /sbin/$tool /usr/bin/$tool 2>/dev/null | head -1 || true)"
    if [ -z "$bin" ]; then
        echo "WARN: installer tool $tool not found"
        continue
    fi
    cp -Lf "$bin" "$INITDIR/usr/sbin/$tool"
    copy_deps "$bin" 2>/dev/null || true
    copy_needed "$bin"
done
[ -e "$INITDIR/usr/sbin/mount.ntfs" ] || ln -sf ntfs-3g "$INITDIR/usr/sbin/mount.ntfs" 2>/dev/null || true
[ -f /etc/mke2fs.conf ] && cp /etc/mke2fs.conf "$INITDIR/etc/mke2fs.conf" || true
# часовые пояса для установщика
for z in UTC Etc/UTC Europe/Moscow Europe/Berlin Europe/London Asia/Novosibirsk Asia/Vladivostok America/New_York; do
    src="/usr/share/zoneinfo/$z"
    if [ -f "$src" ]; then
        mkdir -p "$INITDIR/usr/share/zoneinfo/$(dirname "$z")"
        cp -Lf "$src" "$INITDIR/usr/share/zoneinfo/$z"
    fi
done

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

# --- контрольные суммы rootfs для установщика ---
# Статичные каталоги (не меняющиеся при live-старте). etc/var пропускаем:
# /etc/tilos.conf и логи могут перезаписываться во время работы.
# Файл кладётся в /usr/share/tilos/ROOTFS.SHA256SUMS внутри initrd;
# tilos-install сверяет его перед копированием системы на диск.
if [ -d "$INITDIR/bin" ]; then
    ( cd "$INITDIR" && find ./bin ./usr ./lib ./lib64 ./init ./boot/tilos ./apps ./games ./videos \
        -type f -print0 2>/dev/null | xargs -0 sha256sum ) > "$WORK/rootfs.SHA256SUMS"
    mv "$WORK/rootfs.SHA256SUMS" "$INITDIR/usr/share/tilos/ROOTFS.SHA256SUMS"
    echo "rootfs checksums: $(wc -l < "$INITDIR/usr/share/tilos/ROOTFS.SHA256SUMS") files"
fi

if command -v lz4 >/dev/null 2>&1; then
    (cd "$INITDIR" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | lz4 -l -9 > "$OUT/initrd.img")
else
    (cd "$INITDIR" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$OUT/initrd.img")
fi

# ---------------------------------------------------------------- GRUB EFI (memdisk, small)
# В memdisk НЕ зашиваем vmlinuz/initrd — только grub.cfg + тема + шрифт (~3 МБ).
# Ядро/initrd читаются с носителя (как в BIOS), одна копия на ISO на оба пути:
# грub.cfg ниже делает search --file /boot/vmlinuz и грузит с $root.
echo "== grub standalone image =="
cd "$WORK/grub-$GRUB_VER"
MEM="$WORK/memdisk"
rm -rf "$MEM"
mkdir -p "$MEM/boot/grub/themes/tilos-ge" "$MEM/boot/grub/fonts" "$MEM/boot"
cp "$ROOT/overlay/boot/grub/grub.cfg" "$MEM/boot/grub/grub.cfg"
cp "$ROOT/overlay/boot/grub/themes/tilos-ge/"* "$MEM/boot/grub/themes/tilos-ge/"
cp /usr/share/grub/unicode.pf2 "$MEM/boot/grub/fonts/unicode.pf2" 2>/dev/null || \
    find /usr/share/grub -name 'unicode.pf2' -exec cp {} "$MEM/boot/grub/fonts/unicode.pf2" \; -quit
tar --format=ustar -cf "$WORK/memdisk.tar" -C "$MEM" boot

MODS="${GRUB_MODULES:-all_video gfxterm gfxmenu png part_gpt part_msdos fat ext2 gzio iso9660 normal configfile search search_fs_file test true font minicmd echo memdisk tar linux}"
./grub-mkimage -O x86_64-efi -o "$OUT/grubx64.efi" \
    -p "(memdisk)/boot/grub" -m "$WORK/memdisk.tar" -d "$PWD/grub-core" $MODS

sbsign --key "$KEYDIR/MOK.key" --cert "$KEYDIR/MOK.crt" --output "$OUT/grubx64.signed.efi" "$OUT/grubx64.efi"

# ---------------------------------------------------------------- GRUB BIOS (i386-pc, El Torito: classic grub-mkrescue layout)
# BIOS-ядро не может быть больше ~480 КБ (0x78000) — vmlinuz/initrd не
# зашиваются в core, а лежат файлами на носителе. Используем классическую
# схему grub-mkrescue: маленький core.img без memdisk (prefix=/boot/grub),
# а МОДУЛИ i386-pc + grub.cfg (grub-bios.cfg) лежат на носителе в /boot/grub.
# grub-bios.cfg сам ищет том с /boot/grub/grub.cfg (CD/USB) через search.
# (memdisk в BIOS-среде с El Torito не монтируется -> rescue, поэтому не юзаем.)
if [ -d /usr/lib/grub/i386-pc ]; then
    echo "== grub BIOS core =="
    GRUB_MKIMAGE_SYS="$(command -v grub-mkimage || echo /usr/bin/grub-mkimage)"
    MODS_PC=""
    for m in biosdisk iso9660 part_gpt part_msdos fat ext2 gzio normal configfile search search_fs_file test true echo linux all_video vbe vga gfxterm png font minicmd; do
        if [ -f "/usr/lib/grub/i386-pc/$m.mod" ]; then
            MODS_PC="$MODS_PC $m"
        else
            echo "  skip module (not in grub-pc-bin): $m"
        fi
    done
    "$GRUB_MKIMAGE_SYS" -O i386-pc -o "$OUT/core-pc.img" \
        -p /boot/grub -d /usr/lib/grub/i386-pc $MODS_PC
    if [ -f /usr/lib/grub/i386-pc/cdboot.img ]; then
        cat /usr/lib/grub/i386-pc/cdboot.img "$OUT/core-pc.img" > "$OUT/eltorito.img"
        echo "grub BIOS eltorito ready"
    else
        echo "WARN: cdboot.img not found - BIOS El Torito boot disabled"
        rm -f "$OUT/eltorito.img"
    fi
fi

# ---------------------------------------------------------------- ESP + ISO
echo "== ESP image =="
echo "sizes: initrd=$(du -h "$OUT/initrd.img" | cut -f1) grubx64=$(du -h "$OUT/grubx64.signed.efi" | cut -f1)"
ESP="$OUT/esp.img"
rm -f "$ESP"
# Небольшой ESP: grubx64.efi больше НЕ содержит initrd/vmlinuz в memdisk,
# поэтому 64 МБ с запасом хватает (BOOTX64.EFI + grubx64.efi + mmx + MOK.cer).
truncate -s 64M "$ESP"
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
if [ -f "$OUT/eltorito.img" ]; then
    echo "grub BIOS eltorito: $(du -h "$OUT/eltorito.img" | cut -f1)"
    mkdir -p "$ISODIR/boot/grub/i386-pc" "$ISODIR/boot/grub/fonts" "$ISODIR/boot/grub/themes/tilos-ge"
    cp "$OUT/eltorito.img" "$ISODIR/boot/grub/i386-pc/eltorito.img"
    # BIOS: классический макет grub-mkrescue — модули i386-pc лежат на носителе,
    # core (prefix=/boot/grub) подгружает их по требованию и читает boot/grub/grub.cfg.
    cp -r /usr/lib/grub/i386-pc/. "$ISODIR/boot/grub/i386-pc/"
    # BIOS: ядро/initrd/тема/шрифт лежат на носителе файлами (в core их не зашить).
    cp "$OUT/vmlinuz" "$ISODIR/boot/vmlinuz"
    cp "$OUT/initrd.img" "$ISODIR/boot/initrd.img"
    cp "$ROOT/overlay/boot/grub/grub-bios.cfg" "$ISODIR/boot/grub/grub.cfg"
    cp "$ROOT/overlay/boot/grub/themes/tilos-ge/"* "$ISODIR/boot/grub/themes/tilos-ge/"
    cp /usr/share/grub/unicode.pf2 "$ISODIR/boot/grub/fonts/unicode.pf2" 2>/dev/null || \
        find /usr/share/grub -name 'unicode.pf2' -exec cp {} "$ISODIR/boot/grub/fonts/unicode.pf2" \; -quit
    HYB="/usr/lib/grub/i386-pc/boot_hybrid.img"
    if [ -f "$HYB" ]; then
        xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -R -J -V "TILOS_GE" \
            -b boot/grub/i386-pc/eltorito.img -no-emul-boot -boot-load-size 4 -boot-info-table \
            -eltorito-alt-boot -e efi.img -no-emul-boot \
            -isohybrid-mbr "$HYB" \
            -o "$OUT/TilOS-GE.iso" "$ISODIR" >/dev/null
    else
        xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -R -J -V "TILOS_GE" \
            -b boot/grub/i386-pc/eltorito.img -no-emul-boot -boot-load-size 4 -boot-info-table \
            -eltorito-alt-boot -e efi.img -no-emul-boot \
            -o "$OUT/TilOS-GE.iso" "$ISODIR" >/dev/null
    fi
else
    xorriso -as mkisofs -iso-level 3 -full-iso9660-filenames -R -J -V "TILOS_GE" \
        -e efi.img -no-emul-boot -o "$OUT/TilOS-GE.iso" "$ISODIR" >/dev/null
fi

echo "== CHECKSUMS =="
# Контрольные суммы всех файлов $OUT (без ручного списка) + тут же самопроверка.
cd "$OUT"
shopt -s nullglob
SUM_FILES=()
for f in *; do
    case "$f" in
        SHA256SUMS|MD5SUMS) : ;;
        *) [ -f "$f" ] && SUM_FILES+=( "$f" ) ;;
    esac
done
if [ ${#SUM_FILES[@]} -eq 0 ]; then
    echo "WARN: no files to checksum in $OUT"
else
    sha256sum "${SUM_FILES[@]}" > SHA256SUMS
    md5sum    "${SUM_FILES[@]}" > MD5SUMS
    echo "SHA256SUMS:"; cat SHA256SUMS
    echo "MD5SUMS:";   cat MD5SUMS
    echo "verify:"; sha256sum -c SHA256SUMS
fi
cd - >/dev/null

echo "== DONE =="
ls -l "$OUT"
