#!/usr/bin/env python3
"""Generate ``scanner_bed.pdf``, four scans that came out empty or without most of their text. Needs Pillow.

1. A typed card that lies askew on the black, speckled bed of a scanner.
2. A page with a stamp at the top, upright, and a text below it that lies on its side.
3. A black page with a white label at its foot.
4. An empty sheet on black, a little askew, with such a label beside it.

    python3 test/data/gen_scanner_bed.py
"""

import os
import random

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
STAMP = "Approved For Release 1999/09/20 : CIA-RDP78-05867A000100350013-7"
LINES = [
    "The relation between the spin and the limits",
    "of a gas mixture was found by changing the",
    "pressure of the mixture or its concentration.",
    "Five photographs are typical of hydrogen and",
    "oxygen. Experiments confirm the instability",
    "of the plane front near the lower boundary.",
]
WIDTH, HEIGHT = 2550, 3300
random.seed(7)


def block(lines, size, margin):
    font = ImageFont.truetype(FONT, size)
    width = int(max(font.getlength(line) for line in lines)) + 2 * margin
    image = Image.new("L", (width, 2 * margin + int(1.5 * size * len(lines))), 255)
    draw = ImageDraw.Draw(image)
    for i, line in enumerate(lines):
        draw.text((margin, margin + int(1.5 * size * i)), line, fill=0, font=font)
    return image


def bed(width, height):
    image = Image.new("L", (width, height), 0)
    draw = ImageDraw.Draw(image)
    for _ in range(width * height // 900):
        x, y, r = random.randrange(width), random.randrange(height), random.choice([1, 1, 2, 2, 3, 5])
        draw.ellipse((x, y, x + r, y + random.choice([r, r + 2])), fill=255)
    return image


card = Image.new("L", (WIDTH, HEIGHT), 255)
card.paste(bed(WIDTH, 1700), (0, 1600))
paper = block(LINES, 44, 130).convert("L")
mask = Image.new("L", paper.size, 255).rotate(11, expand=True)
card.paste(paper.rotate(11, expand=True, resample=Image.BICUBIC), (420, 1850), mask)
ImageDraw.Draw(card).text((300, 200), STAMP, fill=0, font=ImageFont.truetype(FONT, 40))

side = Image.new("L", (WIDTH, HEIGHT), 255)
side.paste(block(LINES * 3, 40, 60).rotate(90, expand=True), (500, 900))
ImageDraw.Draw(side).text((300, 200), STAMP, fill=0, font=ImageFont.truetype(FONT, 40))

label = bed(WIDTH, HEIGHT)
label.paste(block([STAMP], 30, 6).resize((1250, 44)), (600, 3256))

sheet = bed(WIDTH, HEIGHT)
ImageDraw.Draw(sheet).polygon([(330, 300), (2200, 360), (2170, 2700), (300, 2640)], fill=255)
sheet.paste(block([STAMP], 30, 6).resize((1250, 44)), (600, 3100))

pages = [page.point(lambda v: 255 if v > 128 else 0).convert("1") for page in (card, side, label, sheet)]
pages[0].save(os.path.join(HERE, "scanner_bed.pdf"), "PDF", resolution=300.0, save_all=True, append_images=pages[1:])
