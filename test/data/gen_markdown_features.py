#!/usr/bin/env python3
"""A report with the things Markdown has a form for (see test/sql/markdown_features.test)
and pages in columns that stand close together (see test/sql/read_pdf_columns_offline.test)."""

from pathlib import Path

HERE = Path(__file__).resolve().parent

FONTS = {
    "R": "Times-Roman",
    "B": "Times-Bold",
    "I": "Times-Italic",
    "X": "Times-BoldItalic",
    "C": "Courier",
}


def show(x, y, *runs, size=10):
    """One line: each run is a font and its text, right behind the run before it."""
    out = f"BT 1 0 0 1 {x} {y} Tm "
    for font, value in runs:
        value = value.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")
        out += f"/{font} {size} Tf ({value}) Tj "
    return out + "ET\n"


def lines(x, y, *values, step=12):
    return "".join(show(x, y - step * i, ("R", value)) for i, value in enumerate(values))


# 1: headings by size and by weight, styles, hyphens, paragraphs without a gap between them
page1 = show(72, 740, ("B", "A Field Guide to Rivers"), size=20)
page1 += show(72, 705, ("B", "1. Water and its ways"), size=14)
page1 += show(72, 685, ("R", "Rain falls on the "), ("B", "upper valley"), ("R", " and feeds the "), ("I", "springs"))
page1 += show(260, 685, ("R", " that rise there; the "), ("X", "hydro-"))
page1 += show(72, 673, ("X", "logical"), ("R", " year begins in autumn. Records of the Rhine-"))
page1 += lines(72, 661, "Main region cover the wet winter and the dry summer months, and they end where the hills")
page1 += lines(72, 649, "begin.")
page1 += lines(84, 637, "A second paragraph is set in from the margin, as in most books, and no gap parts it")
page1 += lines(72, 625, "from the one above. It runs on for another line.")
page1 += show(72, 601, ("B", "Measuring the flow"))
page1 += lines(72, 589, "Gauges are read once a day.")

# lists: two levels, letters, a pipe that is no table
page1 += show(80, 560, ("R", "\x95 first point | with a pipe"))
page1 += show(100, 546, ("R", "\x95 a point below it"))
page1 += show(80, 532, ("R", "\x95 second point"))
page1 += show(80, 508, ("R", "a) one way"))
page1 += show(80, 494, ("R", "b) another way"))

# code, whose spaces count
page1 += lines(72, 470, "The gauge is read by this program:")
page1 += show(72, 446, ("C", "while open:"))
page1 += show(96, 434, ("C", "read(gauge)"))
page1 += show(72, 422, ("C", "close()"))

# a table between two paragraphs
page1 += lines(72, 390, "The table shows two rivers.")
xs, ys = [72, 172, 252], [370, 350, 330, 310]
page1 += "".join(f"{xs[0]} {y} m {xs[-1]} {y} l S\n" for y in ys)
page1 += "".join(f"{x} {ys[0]} m {x} {ys[-1]} l S\n" for x in xs)
for y, row in zip(ys, [("River", "Length"), ("Elbe", "1094"), ("Main", "527")]):
    page1 += show(xs[0] + 4, y - 14, ("R", row[0])) + show(xs[1] + 4, y - 14, ("R", row[1]))
page1 += lines(72, 280, "Both reach the sea in the end.")

# 2: nothing but a heading of the second size
page2 = show(72, 705, ("B", "2. Land and its uses"), size=14)
page2 += lines(72, 685, "Fields need water in spring, and the rivers bring it down from the hills.")

COLUMN_WORDS = {
    2: "the {} river runs down to the wide and open sea near here",
    3: "the {} river runs down to the sea",
}
NAMES = {2: ["left", "right"], 3: ["left", "middle", "right"]}
LINES = 24


def columns(count, width, gap, left):
    """Columns of one width, their lines at the same heights and stretched to the margin."""
    out = ""
    for column in range(count):
        for i in range(LINES):
            words = COLUMN_WORDS[count].format(NAMES[count][column])
            x = left + column * (width + gap)
            out += f"BT /R 10 Tf 1 0 0 1 {x} {700 - 12 * i} Tm " + justify(words, width) + " ET\n"
    return out


# Widths of Times-Roman in thousandths, for the letters used above.
WIDTHS = dict(
    zip(
        "abcdefghijklmnopqrstuvwxyz",
        [444, 500, 444, 500, 444, 333, 500, 500, 278, 278, 500, 278, 778]
        + [500, 500, 500, 500, 333, 389, 278, 500, 500, 722, 500, 500, 444],
    )
)
WIDTHS[" "] = 250


def justify(words, width):
    natural = sum(WIDTHS[c] for c in words) / 100
    return f"{(width - natural) / words.count(' '):.3f} Tw ({words}) Tj 0 Tw"


def make_pdf(name, pages) -> None:
    objects = ["<< /Type /Catalog /Pages 2 0 R >>", ""]
    for font in FONTS.values():
        objects.append(f"<< /Type /Font /Subtype /Type1 /BaseFont /{font} /Encoding /WinAnsiEncoding >>")
    fonts = " ".join(f"/{key} {i} 0 R" for i, key in enumerate(FONTS, 3))
    kids = []
    for page in pages:
        kids.append(f"{len(objects) + 1} 0 R")
        objects.append(
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents {len(objects) + 2} 0 R "
            f"/Resources << /Font << {fonts} >> >> >>"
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
    make_pdf("markdown_features.pdf", [page1, page2])
    # LaTeX sets its two columns 10 pt apart; journals set three of them 12 pt apart.
    make_pdf("close_columns.pdf", [columns(2, 235, 10, 66), columns(3, 152, 12, 66)])
