#!/usr/bin/env python3
"""Generate image-only scans of one table, fed through the scanner askew.

``tilted_table_scan.pdf`` is tilted by 3 degrees, enough for the right end of a row
to stand level with the left end of the next one. ``sideways_table_scan.pdf`` is a
quarter turn clockwise. Neither has a text layer.

Regenerate with (Pillow is the only dependency):

    python3 test/data/gen_tilted_table_scan.py
"""

import os

from PIL import Image, ImageDraw, ImageFont

ROWS = [
    ("Claimant", "Status", "Reported", "Incurred"),
    ("Anderson", "Closed", "03/14/2025", "12,500.00"),
    ("Baker", "Open", "04/02/2025", "9,210.55"),
    ("Coleman", "Closed", "04/28/2025", "3,475.20"),
    ("Dawson", "Open", "05/19/2025", "27,300.00"),
    ("Ellison", "Closed", "06/07/2025", "6,842.75"),
    ("Freeman", "Open", "07/23/2025", "15,960.40"),
    ("Grant", "Closed", "08/30/2025", "2,385.90"),
]
COLUMNS = (150, 560, 940, 1350)
TILT_DEGREES = -3
HERE = os.path.dirname(os.path.abspath(__file__))


def load_font(size):
    for path in (
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
    ):
        if os.path.exists(path):
            return ImageFont.truetype(path, size)
    return ImageFont.load_default(size=size)


def main():
    font = load_font(28)
    page = Image.new("L", (1700, 1100), 255)
    draw = ImageDraw.Draw(page)
    for i, row in enumerate(ROWS):
        for x, text in zip(COLUMNS, row):
            draw.text((x, 220 + i * 62), text, fill=0, font=font)
    scans = {
        "tilted_table_scan.pdf": page.rotate(TILT_DEGREES, resample=Image.BICUBIC, fillcolor=255),
        "sideways_table_scan.pdf": page.transpose(Image.ROTATE_270),
    }
    for name, scan in scans.items():
        # Black and white keeps the files small.
        scan.point(lambda v: 255 if v > 150 else 0).convert("1").save(os.path.join(HERE, name), "PDF", resolution=200.0)


if __name__ == "__main__":
    main()
