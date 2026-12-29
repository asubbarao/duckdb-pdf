#!/usr/bin/env python3
"""Write page_photo.jpg: a printed page on a dark table, photographed from the side. Needs Pillow."""

from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

HERE = Path(__file__).resolve().parent
LINES = [
    "Claim receipt",
    "",
    "Policy number: 7741932",
    "Received on: 14 March 2025",
    "Amount: 12,500.00 USD",
    "",
    "Keep this receipt with your records.",
]


def main() -> None:
    page = Image.new("RGB", (850, 1100), "white")
    draw = ImageDraw.Draw(page)
    font = ImageFont.truetype("DejaVuSans.ttf", 34)
    for number, line in enumerate(LINES):
        draw.text((90, 120 + 70 * number), line, fill=(20, 20, 20), font=font)
    # The corners of the page in the photo; the perspective transform maps each output pixel back to the page.
    width, height = 1200, 1500
    corners = [(260, 190), (930, 260), (1040, 1330), (120, 1230)]
    source = [(0, 0), (850, 0), (850, 1100), (0, 1100)]
    rows, right = [], []
    for (x, y), (u, v) in zip(corners, source):
        rows += [[x, y, 1, 0, 0, 0, -u * x, -u * y], [0, 0, 0, x, y, 1, -v * x, -v * y]]
        right += [u, v]
    for column in range(8):  # Gauss-Jordan elimination
        pivot = max(range(column, 8), key=lambda row: abs(rows[row][column]))
        rows[column], rows[pivot] = rows[pivot], rows[column]
        right[column], right[pivot] = right[pivot], right[column]
        scale = rows[column][column]
        rows[column] = [value / scale for value in rows[column]]
        right[column] /= scale
        for row in range(8):
            if row != column:
                factor = rows[row][column]
                rows[row] = [a - factor * b for a, b in zip(rows[row], rows[column])]
                right[row] -= factor * right[column]
    flat = page.transform((width, height), Image.Transform.PERSPECTIVE, right, Image.Resampling.BICUBIC)
    mask = Image.new("L", page.size, 255).transform((width, height), Image.Transform.PERSPECTIVE, right)
    photo = Image.new("RGB", (width, height), (62, 48, 40))
    photo.paste(flat, mask=mask)
    photo.save(HERE / "page_photo.jpg", quality=80)


if __name__ == "__main__":
    main()
