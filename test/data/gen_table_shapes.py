#!/usr/bin/env python3
"""Tables whose rules or gaps are drawn in ways that are easy to misread. One case per
page; see test/sql/read_pdf_table_shapes.test for what each one must give."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "table_shapes.pdf"


def text(x, y, value, size=10):
    value = value.replace("(", "\\(").replace(")", "\\)")
    return f"BT /F1 {size} Tf {x} {y} Td ({value}) Tj ET\n"


def line(x0, y0, x1, y1):
    return f"{x0} {y0} m {x1} {y1} l S\n"


def grid(xs, ys):
    return "".join(line(xs[0], y, xs[-1], y) for y in ys) + "".join(line(x, ys[0], x, ys[-1]) for x in xs)


def cells(xs, ys, rows):
    out = ""
    for y, row in zip(ys, rows):
        out += "".join(text(x + 4, y - 14, value) for x, value in zip(xs, row) if value)
    return out


ROWS = [["Fruit", "Count"], ["Apple", "3"], ["Pear", "5"]]
XS, YS = [72, 172, 252], [700, 680, 660, 640]

# 1: two ruled tables side by side, with different rows, under a saved graphics state
# whose scale must not leak into the second table.
SIDE = [["Tool", "Price"], ["Saw", "10"]]
page1 = "q 0.5 0 0 0.5 0 0 cm\n" + grid([144, 344, 504], [1400, 1360, 1320, 1280]) + "Q\n"
page1 += cells(XS, YS, ROWS) + grid([320, 420, 500], [700, 670, 640]) + cells([320, 420], [700, 670], SIDE)

# 2: a merged heading, and a clip path that must not count as a line.
page2 = "q 72 660 60 40 re 132 660 60 40 re W n Q\n"
page2 += line(72, 700, 312, 700) + line(72, 680, 312, 680) + line(72, 660, 312, 660) + line(72, 640, 312, 640)
page2 += line(72, 700, 72, 640) + line(312, 700, 312, 640) + line(152, 680, 152, 640) + line(232, 680, 232, 640)
page2 += text(150, 686, "Results of the year")
page2 += cells([72, 152, 232], [680, 660], [["Name", "Spring", "Autumn"], ["Ada", "12", "14"]])

# 3: only the header and the body are ruled off, and only groups of columns.
page3 = grid([72, 172, 332], [700, 660, 580])
page3 += text(76, 686, "Age") + text(210, 686, "People") + text(196, 666, "Men") + text(276, 666, "Women")
for i, (age, men, women) in enumerate([("0-19", "110", "104"), ("20-39", "95", "99"), ("40-59", "71", "80")]):
    y = 640 - 20 * i
    page3 += text(76, y, age) + text(200, y, men) + text(280, y, women)

# 4: no rules: a heading between rows, a label that wraps, and dots that lead to values.
page4 = text(72, 700, "Region") + text(232, 700, "2024") + text(302, 700, "2025")
for i, (label, a, b) in enumerate(
    [
        ("Europe", "", ""),
        ("North", "14", "15"),
        ("Central and", "21", "22"),
        ("eastern", "", ""),
        ("South ........", "31", "35"),
        ("West", "40", "44"),
    ]
):
    y = 686 - 14 * i
    page4 += text(72, y, label) + (text(232, y, a) + text(302, y, b) if a else "")

# 5: a table of contents and a page frame around prose are not tables.
page5 = grid([60, 552], [720, 60])
for i, title in enumerate(["Introduction", "Methods", "Results", "Discussion"]):
    page5 += text(72, 690 - 14 * i, title + " ....................") + text(500, 690 - 14 * i, str(3 + 8 * i))

# 6: the same table as page 1, drawn inside a form that is turned to stand upright on a
# turned and cropped page.
form = grid(XS, YS) + cells(XS, YS, ROWS)

PAGES = [page1, page2, page3, page4, page5, "q 0 1 -1 0 760 100 cm /X1 Do Q\n"]


def make_pdf() -> None:
    objects = {1: "<< /Type /Catalog /Pages 2 0 R >>", 3: "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"}
    resources = "<< /Font << /F1 3 0 R >> /XObject << /X1 4 0 R >> >>"
    objects[4] = (
        "<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Resources << /Font << /F1 3 0 R >> >> "
        f"/Length {len(form)} >>\nstream\n{form}endstream"
    )
    kids = []
    for i, content in enumerate(PAGES):
        page, stream = 5 + 2 * i, 6 + 2 * i
        turned = " /Rotate 90 /CropBox [40 100 600 760]" if i == 5 else ""
        kids.append(f"{page} 0 R")
        objects[page] = (
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792]{turned} /Contents {stream} 0 R "
            f"/Resources {resources} >>"
        )
        objects[stream] = f"<< /Length {len(content)} >>\nstream\n{content}endstream"
    objects[2] = f"<< /Type /Pages /Kids [{' '.join(kids)}] /Count {len(kids)} >>"
    output = b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n"
    offsets = []
    for object_id in sorted(objects):
        offsets.append(len(output))
        output += f"{object_id} 0 obj\n{objects[object_id]}\nendobj\n".encode("ascii")
    xref = len(output)
    output += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode("ascii")
    output += b"".join(f"{offset:010d} 00000 n \n".encode("ascii") for offset in offsets)
    output += f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
    OUT.write_bytes(output)


if __name__ == "__main__":
    make_pdf()
