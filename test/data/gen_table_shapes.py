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

page6 = "q 0 1 -1 0 760 100 cm /X1 Do Q\n"


def upright_heading(x, y, value):
    return f"BT /F1 10 Tf 0 1 -1 0 {x} {y} Tm ({value}) Tj ET\n"


# 7: a whole table set sideways, bottom to top, below upright text.
page7 = text(72, 740, "The next table is set sideways.")
page7 += "q 0 1 -1 0 760 100 cm\n" + form + "Q\n"

# 8: a table inside a cell of another table.
page8 = grid([72, 172, 432], [700, 660, 520]) + text(76, 676, "Term") + text(176, 676, "Whole life")
page8 += text(76, 640, "Benefit") + text(176, 640, "Paid at death, more by age:")
page8 += grid([200, 280, 360], [620, 600, 580, 560]) + cells(
    [200, 280], [620, 600, 580], [["Age", "Extra"], ["18-75", "1%"], ["76-80", "2%"]]
)
page8 += text(176, 536, "No other benefit.")

# 9: the rules leave out the labels to the left, and the column names stand upright.
page9 = grid([172, 212, 252], [700, 640, 620, 600, 580])
page9 += upright_heading(196, 646, "Total") + upright_heading(236, 646, "Jim Hines")
for i, (town, total, votes) in enumerate([("Alcona", "439", "47"), ("Curtis", "349", "25"), ("Hawes", "293", "27")]):
    page9 += text(100, 626 - 20 * i, town) + text(180, 626 - 20 * i, total) + text(220, 626 - 20 * i, votes)

# 10: a form to fill in; a list with a rule under each entry; one row between rules.
page10 = grid([72, 172, 252, 332], [740, 720, 700, 680, 660]) + cells(
    [72, 172, 252], [740, 720, 700, 680], [["", "Mitosis", "Meiosis"], ["Copies"], ["Divisions"], ["Purpose"]]
)
page10 += grid([72, 332], [600, 580, 560, 540]) + cells([72], [600, 580, 560], [["Areas"], ["Reuse"], ["Energy"]])
page10 += line(72, 480, 332, 480) + line(72, 464, 332, 464) + line(72, 448, 332, 448)
for x, (name, value) in zip([80, 150, 220, 290], [("ARC", "0.06"), ("MMLU", "0.15"), ("GSM", "0.70"), ("QA", "N/A")]):
    page10 += text(x, 468, name, 8) + text(x, 452, value, 8)

# 11: a running head far above the table, a numbered caption with its unit, a rule made of
# dashes, and names so close together that they read like one sentence.
page11 = text(72, 750, "ANNUAL REPORT") + text(500, 750, "2024")
page11 += text(72, 700, "Table 5: Outlay") + text(480, 700, "in 000")
page11 += text(72, 686, "Saccharometer") + text(142, 686, "Water") + text(172, 686, "Glucose") + text(212, 686, "Yeast")
page11 += text(72, 672, "-----------") + text(142, 672, "----") + text(172, 672, "------") + text(212, 672, "-----")
for i, row in enumerate([("1", "24", "0", "4"), ("2", "12", "8", "4"), ("3", "4", "9", "7")]):
    page11 += "".join(text(x, 658 - 14 * i, value) for x, value in zip([72, 142, 172, 212], row))

# 12: titles and page numbers without dots, and the grid lines of a chart: no tables.
page12 = ""
for i, (title, number) in enumerate(
    [("Introduction", 1), ("Methods", 4), ("Results", 9), ("Discussion", 15), ("Notes", 21), ("Index", 30)]
):
    page12 += text(72, 740 - 14 * i, title) + text(400, 740 - 14 * i, str(number))
page12 += grid([72, 132, 192, 252, 312], [500, 480, 460, 440, 420])
page12 += text(80, 486, "60") + text(200, 486, "46") + text(140, 466, "30") + text(260, 466, "17") + text(80, 446, "20")

# 13: a balance sheet: indented labels, currency signs in a column of their own, negative
# numbers in brackets, a wrapped label beside filled rows, and a rule above the total.
page13 = text(260, 716, "2024") + text(350, 716, "2023")
for i, (indent, label, a, b) in enumerate(
    [
        (0, "Assets", "", ""),
        (12, "Cash", "1,204", "980"),
        (12, "Receivables, net", "(310)", "(295)"),
        (12, "Inventories", "2,113", "1,870"),
        (0, "Total assets", "3,007", "2,555"),
    ]
):
    y = 700 - 14 * i
    page13 += text(72 + indent, y, label)
    if a:
        page13 += text(250, y, "$") + text(340, y, "$") if i in (1, 4) else ""
        page13 += text(300 - 5 * len(a), y, a) + text(390 - 5 * len(b), y, b)
page13 += line(250, 655, 302, 655) + line(340, 655, 392, 655)

# 14: every second row is shaded, no rule parts the rows, and labels wrap.
page14 = grid([72, 112, 252, 332], [700, 680, 580])
page14 += cells([72, 112, 252], [700], [["No.", "Name", "Observers"]])
for y, number, name, more, count in [
    (666, "1", "Union of Youth", "Federations", "17,266"),
    (638, "2", "Women for Peace", "and Development", "9,835"),
    (610, "3", "Our Friends", "", "27"),
]:
    page14 += text(76, y, number) + text(116, y, name) + text(116, y - 12, more) + text(256, y, count)

# 15: the notes under a table are not a table.
page15 = ""
for i, (mark, note) in enumerate([("(1)", "Provisional."), ("(:)", "Not available."), ("Source:", "Eurostat.")]):
    page15 += text(72, 600 - 14 * i, mark) + text(130, 600 - 14 * i, note)

# 16: numbered labels and a value with a dash in front do not make a list.
page16 = ""
for i, (label, a, b, c) in enumerate(
    [
        ("Department", "Revenue", "Capital", "Total"),
        ("1. Agriculture", "22,260", "48", "22,309"),
        ("2. Research", "3,715", "\\261 38", "3,677"),
        ("3. Animals", "2,154", "19", "2,174"),
        ("4. Energy", "1,483", "3,427", "4,910"),
    ]
):
    y = 700 - 14 * i
    page16 += text(72, y, label) + text(200, y, a) + text(290, y, b) + text(380, y, c)

# 17: two lists side by side.
page17 = ""
for i, (a, b) in enumerate(
    [("Bring water", "Close doors"), ("Wear boots", "Turn off lights"), ("Take maps", "Lock up")]
):
    page17 += text(72, 700 - 14 * i, f"{i + 1}. {a}") + text(300, 700 - 14 * i, f"{i + 4}. {b}")

# 18: a contents page with numbered headings.
page18 = ""
for i, (heading, number) in enumerate([("Purpose", "2"), ("Method", "5"), ("Results", "11"), ("Summary", "19")]):
    page18 += text(72, 700 - 14 * i, f"{i + 1}. {heading}") + text(400, 700 - 14 * i, number)

# 19: a rule under each row, and lines that wrap in two columns at once.
page19 = line(72, 712, 432, 712) + text(72, 698, "Part") + text(172, 698, "Remark") + text(332, 698, "Next step")
for i, (part, remarks, steps) in enumerate(
    [
        ("Clock oil", ["The bottle was opened in", "the spring and has held."], ["Buy more before", "the winter."]),
        ("Felt pad", ["No wear was seen this year."], ["None."]),
        ("Dial plate", ["Two marks near the edge", "came from the old key."], ["Ask the maker", "for a new one."]),
        ("Oak case", ["Cleaned and waxed."], ["Clean again", "next year."]),
    ]
):
    y = 678 - 32 * i
    page19 += line(72, y + 13, 432, y + 13) + text(72, y, part)
    page19 += "".join(text(172, y - 12 * k, value) for k, value in enumerate(remarks))
    page19 += "".join(text(332, y - 12 * k, value) for k, value in enumerate(steps))
page19 += line(72, 563, 432, 563)

# 20: columns no further apart than words, as a typewriter sets them, each beginning at one place.
page20 = ""
for i, (town, keeper, state, boats) in enumerate(
    [
        ("Dunhaven", "A. Kowalski", "open", "86"),
        ("Carrow Point", "R. Okafor", "on time", "10"),
        ("Jarrow Hill", "J. Lindqvist", "planned", "74"),
        ("Farley Bridge", "T. Nakamura", "on time", "40"),
        ("Oakhurst", "P. Banerjee", "late", "31"),
        ("Ashford", "S. Neill", "open", "96"),
        ("Isle of Tern", "D. van Dijk", "closed", "88"),
        ("Kingsmead", "C. Moreau", "planned", "22"),
    ]
):
    y = 700 - 14 * i
    page20 += text(72, y, town) + text(136, y, keeper) + text(196, y, state) + text(260, y, boats)

# 21: names of one, two and three lines that end at the same height.
page21 = text(172, 724, "Boats") + text(172, 712, "in the") + text(172, 700, "harbour")
page21 += text(72, 700, "Port") + text(252, 712, "Landed") + text(252, 700, "weight") + text(332, 700, "Price")
for i, row in enumerate(
    [("Ashford", "41", "310.5", "2.10"), ("Harwick", "38", "295.0", "2.05"), ("Marbury", "12", "88.4", "1.95")]
):
    page21 += "".join(text(x, 684 - 14 * i, value) for x, value in zip([72, 172, 252, 332], row))

# 22: labels alone on a line name the rows below them.
page22 = text(172, 700, "2024") + text(252, 700, "2025")
for i, (label, a, b) in enumerate(
    [
        ("North", "", ""),
        ("Ashford", "14", "15"),
        ("Harwick Bay", "21", "22"),
        ("South", "", ""),
        ("Marbury", "31", "35"),
        ("Thornbury", "40", "44"),
        ("West", "", ""),
        ("Redcliff", "50", "58"),
        ("Eastwick", "", ""),
        ("Old town", "61", "63"),
    ]
):
    y = 686 - 14 * i
    page22 += text(72, y, label) + (text(172, y, a) + text(252, y, b) if a else "")

# 23: the numbers along the axes of a chart, and the head of a letter: no tables.
page23 = "".join(text(80, 700 - 30 * i, str(50 - 10 * i)) for i in range(6))
page23 += "".join(text(110 + 50 * i, 535, str(2019 + i)) for i in range(5))
for i, (left, right) in enumerate(
    [("Harbour Office", "14 March 2024"), ("2 Quay Street", "Reference 118"), ("Ashford", "Page 1 of 2")]
):
    page23 += text(72, 400 - 14 * i, left) + text(400, 400 - 14 * i, right)

PAGES = [
    page1,
    page2,
    page3,
    page4,
    page5,
    page6,
    page7,
    page8,
    page9,
    page10,
    page11,
    page12,
    page13,
    page14,
    page15,
    page16,
    page17,
    page18,
    page19,
    page20,
    page21,
    page22,
    page23,
]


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
