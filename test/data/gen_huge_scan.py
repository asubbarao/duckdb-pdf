#!/usr/bin/env python3
"""Generate ``huge_scan.pdf``: a photo that was made a page of 53 by 21 inches, at 72 dots per inch, and a letter page.

Cameras and web tools write no or a low resolution, so the page comes out as large as a table. Needs Pillow.

    python3 test/data/gen_huge_scan.py
"""

import os

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
LINES = ["HUGE SCAN FIXTURE", "The quick brown fox jumps", "Invoice Number 12345"]


def page(width, height, size, resolution):
    image = Image.new("1", (width, height), 1)
    draw = ImageDraw.Draw(image)
    for i, line in enumerate(LINES):
        draw.text((width // 10, height // 6 + 3 * size * i), line, fill=0, font=ImageFont.truetype(FONT, size))
    image.info["dpi"] = (resolution, resolution)
    return image


huge, letter = page(3840, 1512, 100, 72), page(1700, 2200, 60, 200)
huge.save("/tmp/huge_1.pdf", "PDF", resolution=72.0)
letter.save("/tmp/huge_2.pdf", "PDF", resolution=200.0)
os.system(f"qpdf --empty --deterministic-id --pages /tmp/huge_1.pdf /tmp/huge_2.pdf -- {HERE}/huge_scan.pdf")
