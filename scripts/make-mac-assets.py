#!/usr/bin/env python3
"""Draw RinCast's macOS app icon, menu-bar template and DMG background.

The mark matches assets/brand and server/web/logo.svg: a ring, a centre dot and
a short arc, in the purple-to-cyan gradient (#9d8bff → #4fd1ff) on #111118.
"""
from __future__ import annotations

import math
import os
import shutil
import subprocess
import sys

from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
OUT = os.path.join(ROOT, "pc", "mac", "ui")
BG = (17, 17, 24, 255)
PURPLE = (157, 139, 255)
CYAN = (79, 209, 255)


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def gradient_color(x, y, size):
    t = max(0.0, min(1.0, (x + y) / (2.0 * size)))
    return lerp(PURPLE, CYAN, t)


def draw_mark(draw_img: Image.Image, cx, cy, scale, fill_fn=None, color=None):
    """Draw the RinCast mark centred at (cx, cy). scale is the outer ring radius."""
    px = draw_img.load()
    w, h = draw_img.size
    ring_r = scale
    ring_w = scale * 0.34
    dot_r = scale * 0.36
    arc_r = scale * 1.42
    arc_w = scale * 0.29

    def put(x, y, rgba):
        if 0 <= x < w and 0 <= y < h:
            px[x, y] = rgba

    # Ring and centre, sampled per pixel so the gradient follows the logo.
    r_outer = ring_r + ring_w / 2 + 1
    r_inner = max(0, ring_r - ring_w / 2 - 1)
    x0, x1 = int(cx - r_outer - 2), int(cx + r_outer + 3)
    y0, y1 = int(cy - r_outer - 2), int(cy + r_outer + 3)
    for y in range(y0, y1):
        for x in range(x0, x1):
            dx, dy = x + 0.5 - cx, y + 0.5 - cy
            d = math.hypot(dx, dy)
            cover = 0.0
            if r_inner <= d <= r_outer:
                edge = min(d - r_inner, r_outer - d)
                cover = max(0.0, min(1.0, edge + 0.5))
            if d <= dot_r + 0.8:
                cover = max(cover, max(0.0, min(1.0, dot_r + 0.6 - d)))
            if cover <= 0:
                continue
            if color is not None:
                rgb = color
            else:
                rgb = fill_fn(x, y) if fill_fn else CYAN
            a = int(255 * cover)
            put(x, y, rgb + (a,) if len(rgb) == 3 else rgb)

    # Arc: from about -20° to 70° (logo's top-right stroke), round caps.
    start = math.radians(-18)
    end = math.radians(72)
    steps = max(80, int(arc_r * 4))
    for i in range(steps + 1):
        t = start + (end - start) * i / steps
        ax = cx + math.cos(t) * arc_r
        ay = cy - math.sin(t) * arc_r
        rad = int(arc_w / 2 + 2)
        for y in range(int(ay - rad), int(ay + rad + 1)):
            for x in range(int(ax - rad), int(ax + rad + 1)):
                d = math.hypot(x + 0.5 - ax, y + 0.5 - ay)
                cover = max(0.0, min(1.0, arc_w / 2 + 0.55 - d))
                if cover <= 0:
                    continue
                if color is not None:
                    rgb = color[:3]
                    a = int((color[3] if len(color) == 4 else 255) * cover)
                else:
                    rgb = fill_fn(x, y) if fill_fn else CYAN
                    a = int(255 * cover)
                if 0 <= x < w and 0 <= y < h:
                    old = px[x, y]
                    na = min(255, old[3] + a) if old[3] else a
                    px[x, y] = rgb + (max(old[3], a),)


def make_app_icon(size: int) -> Image.Image:
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    pad = size * 0.06
    radius = size * 0.22
    draw.rounded_rectangle([pad, pad, size - pad, size - pad], radius=radius, fill=BG)
    # Soft inner glow
    glow = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse(
        [size * 0.22, size * 0.22, size * 0.78, size * 0.78],
        fill=(79, 209, 255, 40),
    )
    glow = glow.filter(ImageFilter.GaussianBlur(radius=size * 0.08))
    img = Image.alpha_composite(img, glow)
    mark = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    draw_mark(
        mark,
        size * 0.50,
        size * 0.52,
        size * 0.22,
        fill_fn=lambda x, y: gradient_color(x, y, size),
    )
    return Image.alpha_composite(img, mark)


def make_menubar_icon(size: int) -> Image.Image:
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    draw_mark(img, size * 0.48, size * 0.52, size * 0.28, color=(0, 0, 0, 255))
    return img


def load_font(size: int, bold=False):
    candidates = [
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/SFNSRounded.ttf",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
        "/Library/Fonts/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
    ]
    for path in candidates:
        if os.path.exists(path):
            try:
                return ImageFont.truetype(path, size=size)
            except OSError:
                continue
    return ImageFont.load_default()


def make_dmg_background(width=720, height=440) -> Image.Image:
    img = Image.new("RGBA", (width, height), BG)
    draw = ImageDraw.Draw(img)
    # Subtle vertical wash
    for y in range(height):
        t = y / max(1, height - 1)
        c = lerp((17, 17, 24), (12, 16, 28), t)
        draw.line([(0, y), (width, y)], fill=c + (255,))
    # Accent orbs
    orb = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    od = ImageDraw.Draw(orb)
    od.ellipse([-80, -60, 260, 240], fill=(157, 139, 255, 50))
    od.ellipse([width - 280, height - 220, width + 40, height + 40], fill=(79, 209, 255, 45))
    orb = orb.filter(ImageFilter.GaussianBlur(radius=36))
    img = Image.alpha_composite(img, orb)

    mark = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    draw_mark(
        mark,
        width * 0.50,
        78,
        28,
        fill_fn=lambda x, y: gradient_color(x - width * 0.4, y, 160),
    )
    img = Image.alpha_composite(img, mark)

    draw = ImageDraw.Draw(img)
    title = load_font(28)
    sub = load_font(15)
    hint = load_font(13)
    def center_text(text, y, font, fill):
        bbox = draw.textbbox((0, 0), text, font=font)
        tw = bbox[2] - bbox[0]
        draw.text(((width - tw) / 2, y), text, font=font, fill=fill)

    center_text("RinCast", 118, title, (255, 255, 255, 255))
    center_text("Drag RinCast into Applications", 156, sub, (200, 206, 220, 255))
    # Arrow between the two icon slots
    ax0, ax1, ay = 300, 420, 268
    draw.line([(ax0, ay), (ax1, ay)], fill=(79, 209, 255, 220), width=3)
    draw.polygon([(ax1, ay), (ax1 - 14, ay - 8), (ax1 - 14, ay + 8)], fill=(79, 209, 255, 230))
    center_text("Then Control-click RinCast in Applications and choose Open.", 408, hint, (150, 158, 176, 255))
    return img.convert("RGB")


def write_iconset(icon_png_dir: str):
    os.makedirs(icon_png_dir, exist_ok=True)
    mapping = {
        "icon_16x16.png": 16,
        "icon_16x16@2x.png": 32,
        "icon_32x32.png": 32,
        "icon_32x32@2x.png": 64,
        "icon_128x128.png": 128,
        "icon_128x128@2x.png": 256,
        "icon_256x256.png": 256,
        "icon_256x256@2x.png": 512,
        "icon_512x512.png": 512,
        "icon_512x512@2x.png": 1024,
    }
    master = make_app_icon(1024)
    for name, size in mapping.items():
        master.resize((size, size), Image.Resampling.LANCZOS).save(os.path.join(icon_png_dir, name))
    return master


def main():
    os.makedirs(OUT, exist_ok=True)
    iconset = os.path.join(OUT, "RinCast.iconset")
    if os.path.isdir(iconset):
        shutil.rmtree(iconset)
    master = write_iconset(iconset)
    master.resize((512, 512), Image.Resampling.LANCZOS).save(os.path.join(OUT, "AppIcon-512.png"))
    icns = os.path.join(OUT, "RinCast.icns")
    subprocess.check_call(["iconutil", "-c", "icns", iconset, "-o", icns])
    shutil.rmtree(iconset)

    make_menubar_icon(18).save(os.path.join(OUT, "MenuBarIcon.png"))
    make_menubar_icon(36).save(os.path.join(OUT, "MenuBarIcon@2x.png"))
    make_dmg_background().save(os.path.join(OUT, "dmg-background.png"), quality=95)
    print("wrote", icns)
    print("wrote menu bar icons and DMG background in", OUT)


if __name__ == "__main__":
    sys.exit(main())
