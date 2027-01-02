"""Writes scan_in_parts.pdf: scans on which a part is harder to read than the rest.

1. a letter with a note in very small print, scanned at 600 dpi
2. a letter with a card askew below it
3. notes by hand, which no engine reads

Needs Pillow, numpy and the DejaVu and Liberation fonts. The pages are pictures only.
"""

import io
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

SERIF = "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf"
MONO = "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"
HEIGHT = 500  # points
LETTER = [
    "To the director of the water works",
    "",
    "The pumps at the northern station were inspected on 14 March. Two of",
    "the five pumps lose pressure above 1450 turns a minute, and the seals",
    "of the third must be replaced before the summer. The costs are listed",
    "below. We ask for your decision by the end of the month.",
]
NOTE = [
    "Measured with gauge 7731 on the pressure side at 12 degrees. Values above 8.45 bar were read",
    "twice. The seals were ordered from the workshop in Hartford under number 20586 and arrive in",
    "April. Until then the third pump runs at night only, and the valves stay open by one quarter.",
    "The report of last autumn, number 19377, counted the running hours from January and not from",
    "the repair, so its table cannot be compared with this one. Copies went to the town council.",
]
CARD = [
    "Card 318 Hartford workshop",
    "Seals for pump three, 12 pieces",
    "Ordered 20586, paid in advance",
    "Deliver to the northern station",
]


def write(draw, at, lines, font, size, dpi, spacing=1.35):
    face = ImageFont.truetype(font, round(size * dpi / 72))
    x, y = (round(v * dpi / 72) for v in at)
    for line in lines:
        draw.text((x, y), line, font=face, fill=45)
        y += round(size * spacing * dpi / 72)


def block(lines, font, size, dpi, width, height):
    image = Image.new("L", (round(width * dpi / 72), round(height * dpi / 72)), 236)
    write(ImageDraw.Draw(image), (12, 12), lines, font, size, dpi)
    return image


def scribble(draw, seed, dpi):
    """Strokes that look like lines of handwriting."""
    rng = np.random.default_rng(seed)
    for row in range(11):
        x, y = 75.0, 90 + 34 * row
        while x < 530:
            points, at = [], x
            for _ in range(rng.integers(3, 9)):
                for step in np.linspace(0, 2 * np.pi, 14):
                    points.append((at + 2.4 * step / np.pi + 2.2 * np.sin(step), y - rng.uniform(4, 11) * np.sin(step)))
                at += rng.uniform(4, 6)
            draw.line([(px * dpi / 72, py * dpi / 72) for px, py in points], fill=45, width=3)
            x = at + rng.uniform(9, 14)


def scanned(image, seed, blur):
    rng = np.random.default_rng(seed)
    pixels = np.asarray(image.filter(ImageFilter.GaussianBlur(blur)), dtype=float)
    pixels += rng.normal(0, 3, pixels.shape)
    return Image.fromarray(np.clip(pixels, 0, 255).astype("uint8"))


def page(number):
    dpi = 600 if number == 1 else 200
    image = Image.new("L", (round(612 * dpi / 72), round(HEIGHT * dpi / 72)), 236)
    if number == 3:
        scribble(ImageDraw.Draw(image), 5, dpi)
        return scanned(image, number, 0.6)
    write(ImageDraw.Draw(image), (72, 80), LETTER, SERIF, 12, dpi)
    if number == 1:
        write(ImageDraw.Draw(image), (72, 300), NOTE, SERIF, 3.6, dpi)
    else:
        card = block(CARD, MONO, 9, dpi, 250, 90).rotate(-11, expand=True, fillcolor=236, resample=Image.BICUBIC)
        image.paste(card, (round(160 * dpi / 72), round(380 * dpi / 72)))
    return scanned(image, number, 0.9 if number == 1 else 0.6)


def main(path):
    objects = [b"<< /Type /Catalog /Pages 2 0 R >>", None]
    kids = []
    for number in (1, 2, 3):
        picture = io.BytesIO()
        image = page(number)
        image.save(picture, "JPEG", quality=40)
        first = len(objects) + 1
        kids.append(f"{first} 0 R")
        content = b"q 612 0 0 %d 0 0 cm /Im Do Q" % HEIGHT
        objects.append(
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 {HEIGHT}] /Contents {first + 1} 0 R "
            f"/Resources << /XObject << /Im {first + 2} 0 R >> >> >>".encode()
        )
        objects.append(b"<< /Length %d >>\nstream\n%s\nendstream" % (len(content), content))
        data = picture.getvalue()
        objects.append(
            f"<< /Type /XObject /Subtype /Image /Width {image.width} /Height {image.height} /ColorSpace /DeviceGray "
            f"/BitsPerComponent 8 /Filter /DCTDecode /Length {len(data)} >>\nstream\n".encode() + data + b"\nendstream"
        )
    objects[1] = f"<< /Type /Pages /Kids [{' '.join(kids)}] /Count {len(kids)} >>".encode()
    out, offsets = bytearray(b"%PDF-1.4\n"), []
    for number, body in enumerate(objects, 1):
        offsets.append(len(out))
        out += f"{number} 0 obj\n".encode() + body + b"\nendobj\n"
    start = len(out)
    out += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode()
    out += b"".join(b"%010d 00000 n \n" % offset for offset in offsets)
    out += f"trailer << /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{start}\n%%EOF\n".encode()
    with open(path, "wb") as file:
        file.write(out)


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "scan_in_parts.pdf")
