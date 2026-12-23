#!/usr/bin/env python3
"""Write pages whose reading order and characters TeX leaves to the reader: a fraction, a
matrix, a wrapped table cell, signs known by TeX's glyph names only, and a list of
symbols in two short columns."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "formula_order.pdf"

# x, y, font, text, in the order TeX draws them. Everything is 10 pt.
FORMULAS = [
    # g = (a + b) / (c + d) holds
    (72, 700, "F1", "g ="),
    (92, 706.5, "F1", "a + b"),
    (92, 693.5, "F1", "c + d"),
    (122, 700, "F1", "holds"),
    # M = the two rows of a matrix, the name beside the gap between them
    (72, 660, "F1", "M ="),
    (96, 668, "F1", "p q"),
    (96, 652, "F1", "r s"),
    # a table row whose middle cell has two lines
    (72, 620, "F1", "Total"),
    (120, 626, "F1", "number of"),
    (120, 614, "F1", "students"),
    (190, 620, "F1", "154"),
    # x' /= y |-> z
    (72, 580, "F1", "x"),
    (77, 580, "F2", "A"),
    (84, 580, "F2", "B"),
    (84, 580, "F1", "="),
    (94, 580, "F1", "y"),
    (104, 580, "F2", "C"),
    (116, 580, "F1", "z"),
    # an ellipsis set with thin spaces
    (72, 560, "F1", "1,"),
    (82, 560, "F1", "."),
    (86.5, 560, "F1", "."),
    (91, 560, "F1", "."),
    (97, 560, "F1", ", n"),
]
NAMES = ["Basis", "Torus", "Kreis", "Gruppe", "Rand", "Bild", "Raum", "Weg", "Ring", "Menge"]
SYMBOLS = [
    (x, 700 - 14 * i, "F1", f"{letter}{i} {name} of the {kind}")
    for x, letter, kind in ((72, "A", "first space, set to run on"), (267, "B", "second space, set to run on"))
    for i, name in enumerate(NAMES)
]


def content(runs) -> str:
    return "BT\n" + "".join(f"/{f} 10 Tf 1 0 0 1 {x} {y} Tm ({t}) Tj\n" for x, y, f, t in runs) + "ET"


def make_pdf() -> None:
    page = (
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents {} 0 R "
        "/Resources << /Font << /F1 7 0 R /F2 8 0 R >> >> >>"
    )
    streams = [content(FORMULAS), content(SYMBOLS)]
    objects = [
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
        page.format(5),
        page.format(6),
        *(f"<< /Length {len(stream)} >>\nstream\n{stream}\nendstream" for stream in streams),
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /TeXSigns /FirstChar 65 /LastChar 67 /Widths [280 0 1000] "
        "/Encoding << /Type /Encoding /Differences [65 /prime /negationslash /mapsto] >> /FontDescriptor 9 0 R >>",
        "<< /Type /FontDescriptor /FontName /TeXSigns /Flags 4 /FontBBox [0 -200 1000 800] /ItalicAngle 0 "
        "/Ascent 800 /Descent -200 /CapHeight 700 /StemV 80 >>",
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
