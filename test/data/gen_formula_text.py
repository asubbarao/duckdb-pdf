#!/usr/bin/env python3
"""Write a page set the way TeX sets it: no space characters, indices in a smaller
font, and a symbol font whose declared height reaches into the next line."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "formula_text.pdf"

# x, y, font, size, text. Helvetica at 10 pt: x is 5 wide, a parenthesis 3.3.
RUNS = [
    # f(x1, x2): the index ends 0.4 pt before the next character
    (72, 720, "F1", 10, "f\\(x"),
    (83.2, 717, "F1", 7, "1"),
    (87.5, 720, "F1", 10, ",x"),
    (95.5, 717, "F1", 7, "2"),
    (99.8, 720, "F1", 10, "\\)"),
    # words of a line, 2.2 pt apart
    (105.4, 720, "F1", 10, "holds"),
    (132.1, 720, "F1", 10, "here"),
    # a tall symbol at the end of the line, then a line 12 pt further down
    (156, 720, "F2", 10, "A"),
    (72, 708, "F1", 10, "and"),
    (91, 708, "F1", 10, "there"),
    (117, 708, "F1", 10, "too"),
    # letters spaced out with drawn spaces stay apart however close they are
    (72, 690, "F1", 10, "kept"),
]
CONTENT = "BT\n" + "".join(f"/{f} {s} Tf 1 0 0 1 {x} {y} Tm ({t}) Tj\n" for x, y, f, s, t in RUNS)
CONTENT += "-1.9 Tw ( apart) Tj 0 Tw\nET"


def make_pdf() -> None:
    widths = " ".join(["600"] * 224)
    objects = [
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R "
        "/Resources << /Font << /F1 5 0 R /F2 6 0 R >> >> >>",
        f"<< /Length {len(CONTENT)} >>\nstream\n{CONTENT}\nendstream",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        f"<< /Type /Font /Subtype /Type1 /BaseFont /TallSymbols /FirstChar 32 /LastChar 255 /Widths [{widths}] "
        "/Encoding /WinAnsiEncoding /FontDescriptor 7 0 R >>",
        "<< /Type /FontDescriptor /FontName /TallSymbols /Flags 32 /FontBBox [-30 -960 1116 1000] /ItalicAngle 0 "
        "/Ascent 1000 /Descent -960 /CapHeight 700 /StemV 80 >>",
    ]
    output = b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n"
    offsets = []
    for object_id, body in enumerate(objects, 1):
        offsets.append(len(output))
        output += f"{object_id} 0 obj\n{body}\nendobj\n".encode("ascii")
    xref = len(output)
    output += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode("ascii")
    output += b"".join(f"{offset:010d} 00000 n \n".encode("ascii") for offset in offsets)
    output += f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
    OUT.write_bytes(output)


if __name__ == "__main__":
    make_pdf()
