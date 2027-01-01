#!/usr/bin/env python3
"""Two pages of one-line paragraphs set double-spaced (see
test/sql/read_pdf_wide_spacing_elements.test): every paragraph is a single
line, the gap between paragraphs is the same as the gap between the lines of
one paragraph, and a 14 pt heading sits over 12 pt body. A gap-only
segmentation merges the whole page into a handful of elements; the
sentence-final line and the font step are what part the paragraphs again.

Regenerates test/data/wide_spacing_elements.pdf; run from the repo root:
  python3 test/data/gen_wide_spacing_elements.py
"""

from pathlib import Path

HERE = Path(__file__).resolve().parent

FONTS = {
    "R": "Times-Roman",
    "B": "Times-Bold",
}

STEP = 22.4  # baseline step: double-spaced 12 pt body


def show(x, y, *runs, size=12):
    """One line: each run is a font and its text, right behind the run before it."""
    out = f"BT 1 0 0 1 {x} {y} Tm "
    for font, value in runs:
        value = value.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")
        out += f"/{font} {size} Tf ({value}) Tj "
    return out + "ET\n"


def filler(n):
    return f"Filler paragraph number {n} to push the next heading along."


# Page 1: a 16 pt heading, one paragraph, a two-item bullet list, then
# 23 one-line paragraphs and the page number.
page1 = show(72, 690, ("B", "Page One Heading"), size=16)
y = 690 - STEP
page1 += show(72, y, ("R", "First page paragraph with bold text."))
y -= STEP
page1 += show(72, y, ("R", "\x95 alpha"))
y -= STEP
page1 += show(72, y, ("R", "\x95 beta"))
for n in range(1, 24):
    y -= STEP
    page1 += show(72, y, ("R", filler(n)))
page1 += show(300, 72, ("R", "1"))

# Page 2: 11 more one-line paragraphs, a 14 pt heading, one paragraph,
# a two-item numbered list and the page number.
page2 = ""
y = 706.2
for n in range(24, 35):
    page2 += show(72, y, ("R", filler(n)))
    y -= STEP
page2 += show(72, y, ("B", "Page Two Heading"), size=14)
y -= STEP
page2 += show(72, y, ("R", "Second page paragraph."))
y -= STEP
page2 += show(72, y, ("R", "1. one"))
y -= STEP
page2 += show(72, y, ("R", "2. two"))
page2 += show(300, 72, ("R", "2"))


def make_pdf(name, pages, fonts=FONTS) -> None:
    objects = ["<< /Type /Catalog /Pages 2 0 R >>", ""]
    for font in fonts.values():
        objects.append(f"<< /Type /Font /Subtype /Type1 /BaseFont /{font} /Encoding /WinAnsiEncoding >>")
    names = " ".join(f"/{key} {i} 0 R" for i, key in enumerate(fonts, 3))
    kids = []
    for page in pages:
        kids.append(f"{len(objects) + 1} 0 R")
        objects.append(
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents {len(objects) + 2} 0 R "
            f"/Resources << /Font << {names} >> >> >>"
        )
        objects.append(f"<< /Length {len(page.encode('latin-1'))} >>\nstream\n{page}\nendstream")
    objects[1] = f"<< /Type /Pages /Kids [{' '.join(kids)}] /Count {len(pages)} >>"
    output = b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n"
    offsets = []
    for object_id, body in enumerate(objects, 1):
        offsets.append(len(output))
        output += f"{object_id} 0 obj\n{body}\nendobj\n".encode("latin-1")
    xref = len(output)
    output += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode("ascii")
    output += b"".join(f"{offset:010d} 00000 n \n".encode("ascii") for offset in offsets)
    output += f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
    (HERE / name).write_bytes(output)


if __name__ == "__main__":
    make_pdf("wide_spacing_elements.pdf", [page1, page2])
