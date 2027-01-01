#!/usr/bin/env python3
"""Generate the image-only scan of an invoice whose title and references stand beside no amount.

Half the lines on the left have nothing to their right, which used to make the names and
the amounts look like two columns of text. The page leans by a degree, as scans do.

Regenerate with (Pillow is the only dependency):

    python3 test/data/gen_scan_invoice_references.py
"""

import os

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
ITEMS = [
    ("Wire rope sling", "14", "54.05", "756.70"),
    ("Gasket kit", "2", "302.29", "604.58"),
    ("Bronze check valve", "9", "202.03", "1,818.27"),
    ("Ledger stock", "10", "422.40", "4,224.00"),
    ("Service call", "10", "136.04", "1,360.40"),
]
TOTALS = [("Goods", "8,763.95"), ("Sales tax", "701.12"), ("Total", "9,465.07")]
REFERENCES = [("Our invoice", "CF6339"), ("Issued on", "January 6, 2021"), ("Your order", "73296")]


def main():
    font = next(
        ImageFont.truetype(path, 28)
        for path in (
            "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
            "/System/Library/Fonts/Supplemental/Arial.ttf",
        )
        if os.path.exists(path)
    )
    page = Image.new("L", (1700, 1100), 255)
    draw = ImageDraw.Draw(page)

    def right(x, y, text):
        draw.text((x - draw.textlength(text, font=font), y), text, fill=0, font=font)

    draw.text((140, 100), "AMOUNT DUE", fill=0, font=font)
    draw.text((140, 150), "$9,465.07", fill=0, font=font)
    right(1560, 100, "Harrowgate Marine Survey")
    y = 260
    for name, *values in ITEMS:
        draw.text((140, y), name, fill=0, font=font)
        for x, value in zip((920, 1200, 1560), values):
            right(x, y, value)
        y += 60
    for name, value in TOTALS:
        draw.text((980, y), name, fill=0, font=font)
        right(1560, y, value)
        y += 45
    for name, value in REFERENCES:
        draw.text((140, y + 60), name, fill=0, font=font)
        draw.text((560, y + 60), value, fill=0, font=font)
        y += 45
    scan = page.rotate(-1, resample=Image.BICUBIC, fillcolor=255)
    # Black and white keeps the file small.
    scan.point(lambda v: 255 if v > 150 else 0).convert("1").save(
        os.path.join(HERE, "scan_invoice_references.pdf"), "PDF", resolution=200.0
    )


if __name__ == "__main__":
    main()
