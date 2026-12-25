#!/usr/bin/env python3
"""Write odd_pages.pdf: pages on which something drawn on top is easily misplaced.

Rotated, cropped, with a negative origin, in larger units, with swapped corners, very wide and very small ones. Two have
content that leaves the graphics state open or closes it more often than it opened it. For the tests of pdf_stamp.
"""

from pathlib import Path

PAGES = [
    ("/MediaBox [0 0 612 792]", "BT /F1 24 Tf 100 700 Td (upright) Tj ET"),
    ("/MediaBox [0 0 612 792] /Rotate 90", "BT /F1 24 Tf 100 700 Td (quarter) Tj ET"),
    ("/MediaBox [0 0 612 792] /CropBox [100 200 500 600] /Rotate 180", "BT /F1 24 Tf 150 400 Td (half) Tj ET"),
    ("/MediaBox [-300 -400 312 392] /CropBox [-200 -300 250 100] /Rotate -90", "BT /F1 24 Tf 0 0 Td (left) Tj ET"),
    ("/MediaBox [0 0 200 300] /UserUnit 3", "BT /F1 8 Tf 20 200 Td (units) Tj ET"),
    ("/MediaBox [612 792 0 0]", "q 0.5 0 0 0.5 9 9 cm q 1 0 0 1 50 50 cm BT /F1 24 Tf 100 700 Td (open) Tj"),
    ("/MediaBox [0 0 612 792]", "2 0 0 2 0 0 cm 1 0 0 rg Q Q BT /F1 24 Tf 50 200 Td (closed) Tj ET (no end"),
    ("/MediaBox [0 0 1500 200]", "BT /F1 24 Tf 100 100 Td (wide) Tj ET"),
    ("/MediaBox [0 0 144 72]", "BT /F1 12 Tf 10 50 Td (label) Tj ET"),
]


def make_pdf():
    kids = " ".join(f"{4 + 2 * i} 0 R" for i in range(len(PAGES)))
    objects = [
        "<< /Type /Catalog /Pages 2 0 R >>",
        f"<< /Type /Pages /Count {len(PAGES)} /Kids [{kids}] /Resources << /Font << /F1 3 0 R >> >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Times-Roman /Encoding /WinAnsiEncoding >>",
    ]
    for entries, content in PAGES:
        objects.append(f"<< /Type /Page /Parent 2 0 R {entries} /Contents {len(objects) + 2} 0 R >>")
        objects.append(f"<< /Length {len(content)} >>\nstream\n{content}\nendstream")
    out = "%PDF-1.7\n"
    offsets = []
    for number, body in enumerate(objects, 1):
        offsets.append(len(out))
        out += f"{number} 0 obj\n{body}\nendobj\n"
    table = "".join(f"{offset:010} 00000 n \n" for offset in offsets)
    size = len(objects) + 1
    out += f"xref\n0 {size}\n0000000000 65535 f \n{table}trailer\n<< /Size {size} /Root 1 0 R >>\n"
    return (out + f"startxref\n{out.rindex('xref')}\n%%EOF\n").encode("latin-1")


if __name__ == "__main__":
    Path(__file__).with_name("odd_pages.pdf").write_bytes(make_pdf())
