#!/usr/bin/env python3
"""Генерация встроенного boot-логотипа ядра TilOS (ASCII PPM P3, <=224 цветов).

Ядро рисует этот логотип (CONFIG_LOGO=y + LOGO_LINUX_CLUT224) сразу после
инициализации framebuffer, ещё до распаковки initramfs: вместо чёрного экрана
видна заставка TilOS. Оформлена в стиле tilos-bootanim (тёмно-синий фон,
свечение, пиксельный логотип TilOS + молния, кольцо из блоков, подпись TITEL).
Края сведены в чёрный, чтобы сливаться с чёрным фоном консоли.

Использование: make_bootlogo.py <out.ppm> [preview.png]
"""

import math
import os
import re
import sys

from PIL import Image

W, H = 800, 450


def load_font():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    p = os.path.join(root, "patches", "linux", "kernel", "tilos_panic_assets.h")
    s = open(p, encoding="utf-8").read()
    m = re.search(r"tilos_font8x16\s*\[96\]\[16\]\s*=\s*\{(.*?)\};", s, re.S)
    if not m:
        raise SystemExit("tilos_font8x16 not found in " + p)
    rows = re.findall(r"\{([^{}]*)\}", m.group(1))
    font = []
    for r in rows[:96]:
        font.append([int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", r)])
    if len(font) < 96:
        raise SystemExit("tilos_font8x16 is incomplete: %d glyphs" % len(font))
    return font


def clamp(v):
    return 0 if v < 0 else (255 if v > 255 else int(v))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "logo.ppm"
    preview = sys.argv[2] if len(sys.argv) > 2 else None
    font = load_font()

    img = Image.new("RGB", (W, H))
    px = img.load()
    cx, cy = W / 2.0, H * 0.45

    # фон: тёмно-синий градиент + виньетка + свечение вокруг логотипа
    sg2 = 2.0 * (H * 0.30) ** 2
    for y in range(H):
        fy = y / (H - 1)
        for x in range(W):
            dx = (x - W / 2.0) / (W / 2.0 + 1)
            dy = (y - H / 2.0) / (H / 2.0 + 1)
            d = math.sqrt(dx * dx + dy * dy * 0.6)
            vig = 1.0 - 0.38 * min(1.0, d)
            r = (4.0 + 6.0 * fy) * vig
            g = (7.0 + 9.0 * fy) * vig
            b = (14.0 + 18.0 * fy) * vig
            q = ((x - cx) ** 2 + (y - cy) ** 2) / sg2
            if q < 3.0:
                a = 0.8 * math.exp(-q)
                r += a * 16.0
                g += a * 78.0
                b += a * 62.0
            px[x, y] = (clamp(r), clamp(g), clamp(b))

    # кольцо из блоков (застывшая «волна»)
    n = 44
    ring_r = int(H * 0.34)
    if ring_r > int(W * 0.36):
        ring_r = int(W * 0.36)
    bsz = max(5, min(14, H // 110))
    phase = 0.07
    for i in range(n):
        a = 2.0 * math.pi * i / n
        bx = cx + ring_r * math.cos(a)
        by = cy + ring_r * math.sin(a)
        dd = (i / n - phase) % 1.0
        bb = (1.0 - dd) ** 3.2
        col = (clamp(20 + 148 * bb), clamp(28 + 227 * bb), clamp(46 + 34 * bb))
        sz = bsz - (0 if bb > 0.6 else 1)
        x0 = int(bx + 0.5) - sz // 2
        y0 = int(by + 0.5) - sz // 2
        for yy in range(y0, y0 + sz):
            if 0 <= yy < H:
                for xx in range(x0, x0 + sz):
                    if 0 <= xx < W:
                        px[xx, yy] = col

    def draw_text(x, y, text, sc, color):
        for ch in text:
            idx = ord(ch) - 32
            if 0 <= idx < 96:
                glyph = font[idx]
                for gy in range(16):
                    bits = glyph[gy]
                    if not bits:
                        continue
                    for gx in range(8):
                        if bits & (1 << (7 - gx)):
                            for py in range(sc):
                                yy = y + gy * sc + py
                                if not (0 <= yy < H):
                                    continue
                                for pxx in range(sc):
                                    xx = x + gx * sc + pxx
                                    if 0 <= xx < W:
                                        px[xx, yy] = color
            x += 9 * sc

    # логотип "TilOS" + молния + подпись "GAMING EDITION"
    sc, sc2 = 5, 2
    tw, th = len("TilOS") * 9 * sc, 16 * sc
    bh = int(th * 1.10)
    bw = int(bh * 0.62)
    gap = int(th * 0.16)
    sub = "GAMING EDITION"
    subw, subh = len(sub) * 9 * sc2, 16 * sc2
    gap2 = int(th * 0.20)
    spw, sph = tw + gap + bw, th + gap2 + subh
    x0 = int(cx - spw / 2.0)
    y0 = int(cy - sph / 2.0)
    draw_text(x0, y0, "TilOS", sc, (205, 246, 200))

    bolt = [
        (0.66, 0.0),
        (0.08, 0.58),
        (0.40, 0.58),
        (0.18, 1.0),
        (0.92, 0.4),
        (0.56, 0.4),
        (0.84, 0.0),
    ]
    ox, oy = x0 + tw + gap, y0 + int((th - bh) / 2.0)
    pts = [(ox + sx * bw, oy + sy * bh) for sx, sy in bolt]
    ymin = int(min(p[1] for p in pts))
    ymax = int(max(p[1] for p in pts))
    xmin = int(min(p[0] for p in pts))
    xmax = int(max(p[0] for p in pts))
    for yy in range(max(0, ymin), min(H - 1, ymax) + 1):
        for xx in range(max(0, xmin), min(W - 1, xmax) + 1):
            inside = False
            j = len(pts) - 1
            for i2 in range(len(pts)):
                xi, yi = pts[i2]
                xj, yj = pts[j]
                if ((yi > yy) != (yj > yy)) and (
                    xx < (xj - xi) * (yy - yi) / (yj - yi) + xi
                ):
                    inside = not inside
                j = i2
            if inside:
                px[xx, yy] = (168, 255, 80)

    draw_text(x0 + (spw - subw) // 2, y0 + th + gap2, sub, sc2, (143, 181, 168))

    # подпись TITEL внизу
    tsc = 2
    ttw = len("TITEL") * 9 * tsc
    draw_text((W - ttw) // 2, H - 16 * tsc - 20, "TITEL", tsc, (80, 98, 120))

    # плавное сведение краёв в чёрный (чёрный фон консоли -> без рамки)
    fade_px = 26
    for y in range(H):
        for x in range(W):
            d = min(x, y, W - 1 - x, H - 1 - y)
            if d < fade_px:
                f = d / float(fade_px)
                r, g, b = px[x, y]
                px[x, y] = (int(r * f), int(g * f), int(b * f))

    # квантование до <=224 цветов (CLUT224)
    q = img.quantize(
        colors=224, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG
    )
    img = q.convert("RGB")
    cols = img.getcolors(maxcolors=65536)
    if len(cols) > 224:
        raise SystemExit("too many colors after quantization: %d" % len(cols))

    if preview:
        img.save(preview)

    # ASCII PPM (P3) — формат, который понимает drivers/video/logo/pnmtologo.c
    raw = img.tobytes()
    with open(out, "w", newline="\n") as f:
        f.write("P3\n%d %d\n255\n" % (W, H))
        for y in range(H):
            row = raw[y * W * 3 : (y + 1) * W * 3]
            f.write(
                " ".join(
                    "%d %d %d" % (row[i], row[i + 1], row[i + 2])
                    for i in range(0, len(row), 3)
                )
            )
            f.write("\n")
    print(
        "bootlogo: %s (%dx%d, %d colors, %d bytes)"
        % (out, W, H, len(cols), os.path.getsize(out))
    )


if __name__ == "__main__":
    main()
