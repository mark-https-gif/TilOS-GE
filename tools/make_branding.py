#!/usr/bin/env python3
"""Генерация брендинга TilOS Gaming Edition (фон GRUB 1920x1080 + логотип)."""

import os
import sys
from PIL import Image, ImageDraw, ImageFont, ImageFilter

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BRAND = os.path.join(ROOT, "branding")
OVERLAY_THEME = os.path.join(ROOT, "overlay", "boot", "grub", "themes", "tilos-ge")
os.makedirs(BRAND, exist_ok=True)
os.makedirs(OVERLAY_THEME, exist_ok=True)

FONT_CANDIDATES_BOLD = [
    r"C:\Windows\Fonts\bahnschrift.ttf",
    r"C:\Windows\Fonts\segoeuib.ttf",
    r"C:\Windows\Fonts\arialbd.ttf",
    r"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    r"/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
]
FONT_CANDIDATES_REG = [
    r"C:\Windows\Fonts\segoeui.ttf",
    r"C:\Windows\Fonts\arial.ttf",
    r"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
]


def pick(cands):
    for p in cands:
        if os.path.exists(p):
            return p
    return None


BOLD = pick(FONT_CANDIDATES_BOLD)
REG = pick(FONT_CANDIDATES_REG) or BOLD


def fnt(path, size):
    if path:
        return ImageFont.truetype(path, size)
    return ImageFont.load_default()


def spaced(draw, xy, text, font, fill, spacing=0):
    x, y = xy
    for ch in text:
        draw.text((x, y), ch, font=font, fill=fill)
        bbox = draw.textbbox((0, 0), ch, font=font)
        x += (bbox[2] - bbox[0]) + spacing


def text_width_spaced(draw, text, font, spacing=0):
    w = 0
    for ch in text:
        bbox = draw.textbbox((0, 0), ch, font=font)
        w += (bbox[2] - bbox[0]) + spacing
    return w


def draw_bolt(draw, cx, cy, h, fill):
    """Молния — знак TilOS (в духе логотипа TITEL)."""
    s = h
    pts = [
        (cx + 0.10 * s, cy - 0.55 * s),
        (cx - 0.28 * s, cy + 0.08 * s),
        (cx - 0.02 * s, cy + 0.08 * s),
        (cx - 0.22 * s, cy + 0.58 * s),
        (cx + 0.30 * s, cy - 0.12 * s),
        (cx + 0.03 * s, cy - 0.12 * s),
        (cx + 0.16 * s, cy - 0.55 * s),
    ]
    draw.polygon(pts, fill=fill)


def make_background(w=1920, h=1080):
    img = Image.new("RGB", (w, h), (4, 6, 10))
    px = img.load()
    # вертикальный градиент с зелёным свечением в центре
    for y in range(h):
        t = y / h
        r = int(4 + 6 * (1 - t))
        g = int(7 + 16 * (1 - t))
        b = int(11 + 8 * (1 - t))
        for x in range(w):
            px[x, y] = (r, g, b)

    glow = Image.new("RGB", (w, h), (0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse((w * 0.20, h * 0.05, w * 0.80, h * 0.95), fill=(16, 64, 22))
    glow = glow.filter(ImageFilter.GaussianBlur(140))
    img = Image.blend(img, Image.blend(img, glow, 0.55), 0.75)

    # тонкая сетка-сканлайны
    d = ImageDraw.Draw(img)

    big = fnt(BOLD, 300)
    caption = fnt(BOLD, 54)
    hint = fnt(REG, 26)
    small = fnt(REG, 22)

    title = "TilOS"
    # замер ширины с учётом межбуквенного интервала
    spacing = 18
    tw = text_width_spaced(d, title, big, spacing)
    bolt_w = 180
    total = tw + 70 + bolt_w
    x0 = (w - total) // 2
    y0 = int(h * 0.30)

    # свечение текста (рисуем на отдельном слое и размываем)
    gl = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    ggd = ImageDraw.Draw(gl)
    spaced(ggd, (x0, y0), title, big, (120, 255, 90, 200), spacing)
    draw_bolt(ggd, x0 + tw + 70 + bolt_w // 2, y0 + 150, 330, (120, 255, 90, 200))
    gl = gl.filter(ImageFilter.GaussianBlur(28))
    img = Image.alpha_composite(img.convert("RGBA"), gl).convert("RGB")
    d = ImageDraw.Draw(img)

    # основной текст
    spaced(d, (x0, y0), title, big, (222, 255, 200), spacing)
    draw_bolt(d, x0 + tw + 70 + bolt_w // 2, y0 + 150, 330, (168, 255, 80))

    # подпись GAMING EDITION
    sub = "GAMING EDITION"
    sub_sp = 26
    sw = text_width_spaced(d, sub, caption, sub_sp)
    sx = (w - sw) // 2
    sy = y0 + 360
    d.line((sx - 90, sy + 32, sx - 30, sy + 32), fill=(120, 200, 90), width=3)
    d.line((sx + sw + 30, sy + 32, sx + sw + 90, sy + 32), fill=(120, 200, 90), width=3)
    spaced(d, (sx, sy), sub, caption, (190, 235, 170), sub_sp)

    # подсказка про секретную комбинацию прямо на логотипе
    hint_text = "by TITEL  ·  Home + A, затем Home ×3 — отладочная консоль"
    hw = d.textlength(hint_text, font=hint)
    d.text(((w - hw) / 2, h - 92), hint_text, font=hint, fill=(92, 122, 96))

    ver = "TilOS GE 0.1"
    d.text((44, h - 52), ver, font=small, fill=(70, 95, 74))

    out = os.path.join(OVERLAY_THEME, "background.png")
    img.save(out)
    img.save(os.path.join(BRAND, "background.png"))
    print("background:", out)


def make_logo(size=1024):
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    # круг-шильдик
    d.ellipse(
        (40, 40, size - 40, size - 40),
        fill=(7, 12, 10, 255),
        outline=(130, 220, 90, 255),
        width=14,
    )
    big = fnt(BOLD, 250)
    caption = fnt(BOLD, 58)
    title = "TilOS"
    sp = 14
    tw = text_width_spaced(d, title, big, sp)
    x0 = (size - tw - 120) // 2
    y0 = int(size * 0.30)
    spaced(d, (x0, y0), title, big, (222, 255, 200, 255), sp)
    draw_bolt(d, x0 + tw + 60, y0 + 125, 270, (168, 255, 80, 255))
    sub = "GAMING EDITION"
    sp2 = 8
    sw = text_width_spaced(d, sub, caption, sp2)
    spaced(
        d, ((size - sw) // 2, int(size * 0.66)), sub, caption, (190, 235, 170, 255), sp2
    )
    out = os.path.join(BRAND, "tilos-logo.png")
    img.save(out)
    img.resize((256, 256), Image.LANCZOS).save(
        os.path.join(BRAND, "tilos-logo-256.png")
    )
    print("logo:", out)


if __name__ == "__main__":
    make_background()
    make_logo()
