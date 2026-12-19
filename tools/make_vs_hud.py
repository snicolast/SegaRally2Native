"""Compile the VS scoreboard font extension for TextHD (run from the repo root).
Same fonts and 8x scale as make_text_atlas.py. Slots are RGBA, including
their gradients. The game loads the compiled sheet from its resources.
"""
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

S = 8
FONT = Path("third_party/fonts")
SHEET = Image.new("RGBA", (16 * 80, 9 * 80))
slot = 0


def add(image):
    global slot
    # Keep a pixel of the adjoining cell around every tile for the mipmaps.
    for y in range(0, image.height, 64):
        for x in range(0, image.width, 64):
            SHEET.paste(image.crop((x - 8, y - 8, x + 72, y + 72)),
                        (slot % 16 * 80, slot // 16 * 80))
            slot += 1


def canvas(w, h):
    return Image.new("RGBA", (w * S, h * S))


def gradient(size, stops):
    w, h = size
    y = np.arange(h) / S
    rgb = np.stack([np.interp(y, [t for t, _ in stops], [c[i] for _, c in stops]) for i in range(3)], axis=1)
    return Image.fromarray(rgb.astype(np.uint8)[:, None, :]).resize((w, h)).convert("RGBA")


def label(image, text, box, stops, edge=1, italic=True):
    face = "Exo2-Italic[wght].ttf" if italic else "ArchivoBlack-Regular.ttf"
    font = ImageFont.truetype(str(FONT / face), 400)
    if italic:
        font.set_variation_by_axes([800])
    glyph = Image.new("L", (int(font.getlength(text)) + 300, 700))
    ImageDraw.Draw(glyph).text((100, 40), text, font=font, fill=255)
    x, y, w, h = (round(i * S) for i in box)
    mask = Image.new("L", image.size)
    mask.paste(glyph.crop(glyph.getbbox()).resize((w, h), Image.Resampling.LANCZOS), (x, y))
    # A circular stroke, matching the other race labels.
    outline = np.zeros((image.height, image.width), dtype=np.uint8)
    pixels = np.asarray(mask)
    radius = round(edge * S)
    for dy in range(-radius, radius + 1):
        for dx in range(-radius, radius + 1):
            if dx * dx + dy * dy <= radius * radius:
                np.maximum(outline, np.roll(pixels, (dy, dx), (0, 1)), out=outline)
    image.paste((0, 0, 0, 255), mask=Image.fromarray(outline))
    image.paste(gradient(image.size, stops), mask=mask)


silver = [(5, (255, 255, 225)), (22, (255, 255, 255)), (37, (166, 178, 224))]
for n in "234":
    plate = canvas(40, 40)
    label(plate, "/", (1.5, 7, 12.5, 30), silver, 1.1)
    label(plate, n, (16.5, 17, 18.5, 20), silver, 1.1)
    add(plate)

title = canvas(72, 16)
label(title, "RANKING", (2, 4, 65, 8), [(4, (241, 10, 5)), (12, (192, 0, 0))], italic=False)
add(title)

for n in "1234":
    badge = canvas(24, 16)
    stops = [(0, (25, 24, 36)), (2, (95, 95, 117)), (7, (246, 246, 255)),
             (10, (174, 172, 198)), (13, (75, 74, 92)), (16, (20, 18, 34))]
    badge.paste(gradient((17 * S, 16 * S), stops))
    ImageDraw.Draw(badge).rectangle((0, 0, 17 * S - 1, 16 * S - 1), outline="black", width=S)
    label(badge, n, (4 if n == "1" else 2.8, 1.6, 8 if n == "1" else 11.4, 12.8),
          [(2, (255, 255, 220)), (7, (255, 255, 250)), (14, (255, 216, 25))], 0.85)
    add(badge)

cpu = canvas(48, 16)
label(cpu, "CPU", (1.5, 2.1, 43, 11.8), [(2, (255, 255, 255)), (14, (219, 222, 237))])
add(cpu)

for colour in ("#ee140a", "#ffffff"):
    dot = canvas(16, 8)
    ImageDraw.Draw(dot).ellipse((4*S, S, 10*S-1, 7*S-1), fill=colour, outline="black", width=S)
    add(dot)

assert slot == 133  # remaining slots are transparent
SHEET.save("res/vs_hud.png", optimize=True)
