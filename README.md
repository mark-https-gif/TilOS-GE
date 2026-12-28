# TilOS Gaming Edition

Ретро-консольная ОС от TITEL: **UEFI + GRUB 2.12 + Linux 7.4**, всё собирается
из исходников через GitHub Actions.

## Что внутри

- **Загрузчик GRUB 2.12 (UEFI)** — свой логотип *TilOS Gaming Edition*,
  меню скрыто (`timeout=0`, `hidden`), тихая загрузка ядра
  (`quiet loglevel=0 splash vt.global_cursor_default=0`).
- **Ядро Linux 7.4** + патч `patches/linux/kernel/tilos_panic.c`: при
  **kernel panic** вместо перезагрузки рисуется **синий экран** с QR-кодом
  на страницу решения проблем (`https://titel-site.pages.dev/panic.html`).
- **initramfs** (BusyBox): выводит логотип в фреймбуфер и запускает
  `tilos-pad-daemon`.
- **Секретная комбинация на геймпаде**: зажать **Home + A**, затем **3× Home** —
  открывается отладочная консоль (VT2, root shell). Повторить комбинацию —
  вернуться на логотип (VT1).
- **Secure Boot**: GRUB и ядро подписываются ключом MOK (`sbsign`); в цепочке
  используется Microsoft-подписанный `shim` (`shim-signed`), ключ для
  регистрации — `MOK.cer`.
- Брендинг: `branding/background.png`, `branding/tilos-logo.png`
  (генерируются `tools/make_branding.py`; используются в теме GRUB).

## Структура

```
branding/                   логотип и фон (генерируется скриптом)
overlay/boot/grub/          grub.cfg и тема tilos-ge
overlay/initramfs/init      init для initramfs (BusyBox)
overlay/src/                tilos-pad-daemon.c, tilos-splash.c
patches/linux/kernel/       tilos_panic.c + assets (QR, шрифт 8x16)
configs/kernel.config       фрагмент конфига ядра
tools/                      make_branding.py, make_kernel_assets.py
scripts/build.sh            сборка: GRUB + ядро + initramfs + подпись + ISO
.github/workflows/build.yml GitHub Actions
linux-7.4.tar.xz            исходники ядра (в git не попадает)
grub-2.12~rc1.tar.gz        исходники GRUB (в git не попадает)
```

## Сборка

GitHub Actions (`.github/workflows/build.yml`) — на `push` или вручную.
Артефакты: `TilOS-GE.iso`, `esp.img` (образ ESP для записи на флешку), `vmlinuz`,
`initrd.img`, `MOK.cer`.

Локально (Linux):

```
bash scripts/build.sh
```

## Secure Boot

1. Записать `esp.img`/`TilOS-GE.iso` на флешку, загрузиться в UEFI с Secure Boot.
2. При первой загрузке `shim` откроет MokManager — **Enroll key** →
   выбрать `MOK.cer` с ESP/ISO (или `mokutil --import MOK.cer` из системы) →
   перезагрузиться.
3. После регистрации ключа загрузчик и ядро проходят проверку Secure Boot.

Свой постоянный ключ: положить `MOK.key`/`MOK.crt` в `keys/` или задать
secrets `MOK_KEY_B64`/`MOK_CRT_B64` (base64).

## Лицензия игр (tilos-launch)

Рядом с каждой игрой в `/games` лежит файл лицензии `<имя>.lic` — 16
шестнадцатеричных цифр `0-9a-f`, все разные (ровно по одной каждой) —
это 16-значное hex-число. Игра запускается только если число **делится на 16**
(в hex это значит, что последняя цифра — `0`). Пример: `TilOS Pong.lic` =
`7c3e91a4f2b8d560`.

Десятичных цифр всего 10, поэтому «16 разных десятичных цифр» не бывает —
используем hex-цифры.

## QR на синем экране

Ссылка зашита в `tools/make_kernel_assets.py` (`PANIC_URL`), QR-матрица и
шрифт 8×16 генерируются в `patches/linux/kernel/tilos_panic_assets.h`.
После изменения — перегенерировать и пересобрать.
