#!/usr/bin/env python3
"""Writes horizontal_rules.pdf: tables as journals set them, with no vertical lines.

Page 1: a caption, a heading over two groups of columns, labels of two lines beside values
centred between them, a note and prose, then a table whose head has one rule only.
Page 2: rules around the values of a table but not around its labels, and a box that holds
two columns, names and numbers.

Pages 3 and 4: no table. A list of bullets, and the numbers along a chart beside prose.

Needs pymupdf: python test/data/gen_horizontal_rules.py
"""

import pathlib

import pymupdf

pdf = pymupdf.open()


def line(page, y, x0=50, x1=450):
    page.draw_line((x0, y), (x1, y), width=0.6)


def row(page, y, texts, columns, size=8):
    for text, x in zip(texts, columns):
        page.insert_text((x, y), text, fontsize=size)


page = pdf.new_page(width=500, height=420)
columns = [50, 190, 240, 290, 350, 400]
page.insert_text((50, 40), "Table 1. Landed weight and price by port and season", fontsize=8)
line(page, 48)
row(page, 60, ["Summer", "Winter"], [232, 372])
line(page, 65, 185, 330)
line(page, 65, 345, 450)
row(page, 76, ["Port", "Boats", "Tonnes", "Price", "Boats", "Price"], columns)
line(page, 82)
row(page, 94, ["North quay", "41", "310.5", "2.10", "17", "3.40"], columns)
for y, label, values in [
    (108, ("South quay, with the", "old fish market"), ["38", "295.0", "2.05", "15", "3.55"]),
    (128, ("West harbour, without", "visiting boats"), ["1,120", "8,870.4", "1.95", "970", "2.85"]),
]:
    page.insert_text((50, y), label[0], fontsize=8)
    row(page, y + 4.5, values, columns[1:])
    page.insert_text((50, y + 9), label[1], fontsize=8)
row(page, 150, ["All ports", "1,199", "9,475.9", "2.03", "1,002", "3.27"], columns)
line(page, 156)
page.insert_text((50, 166), "Prices are in euros per kilogram at the first sale.", fontsize=7)
page.insert_text(
    (50, 186),
    [
        "The two seasons differ less in the number of boats than in what they bring home, since the",
        "larger boats stay out for longer in the winter and land their catch in other ports.",
    ],
    fontsize=8,
)
row(page, 216, ["Measure", "2004", "2005", "2006"], [50, 200, 280, 360])
line(page, 222)
for y, values in [(234, ["Days at sea", "212", "208", "199"]), (246, ["Crew", "6.1", "5.9", "5.8"])]:
    row(page, y, values, [50, 200, 280, 360])
row(page, 258, ["Fuel", "71.5", "70.2", "68.8"], [50, 200, 280, 360])
line(page, 264)

page = pdf.new_page(width=500, height=300)
labels = ["Wages", "Fuel", "Ice", "Repairs", "Harbour fees"]
values = [("5,100", "4,900"), ("2,250", "2,410"), ("310", "295"), ("940", "1,180"), ("415", "415")]
for number, (label, pair) in enumerate(zip(labels, values)):
    row(page, 51 + number * 14, [label, *pair], [50, 170, 250])
for number in range(6):
    line(page, 40 + number * 14, 160, 320)
for x in (160, 240, 320):
    page.draw_line((x, 40), (x, 110), width=0.6)
line(page, 40, 50, 160)
line(page, 110, 50, 160)

for x in (50, 200, 350):
    page.draw_line((x, 150), (x, 235), width=0.6)
for y in (150, 176, 235):
    line(page, y, 50, 350)
for x in (56, 206):
    row(page, 160, ["Age", "Total"], [x, x + 80])
    row(page, 170, ["count"], [x + 80])
for number in range(4):
    row(
        page,
        188 + number * 13,
        [f"{number + 1} years", f"3,1{number}4", f"{number + 41} years", f"2,3{number}7"],
        [56, 136, 206, 286],
    )

page = pdf.new_page(width=500, height=300)
for number, item in enumerate(
    [
        "Boats that land before noon pay a lower fee than those that come later.",
        "The hall is closed on Sundays, and on days when no boat is expected.",
        "Ice is sold at the quay.",
        "Buyers register once a year, in January.",
    ]
):
    page.insert_text((54, 40 + number * 14), "\u00a7", fontsize=8)
    page.insert_text((72, 40 + number * 14), item, fontsize=8)
page = pdf.new_page(width=500, height=300)
prose = """the price rose in every port that year,
although fewer boats went out to sea, and
the reason given by most of the crews was
that fuel had become so expensive by then
that short trips were no longer worth the
time they took, so the boats that did go,
went further and stayed away much longer."""
for number, text in enumerate(prose.split("\n")):
    page.insert_text((60, 140 + number * 13), str(700 - number * 100), fontsize=8)
    page.insert_text((250, 140 + number * 13), text, fontsize=8)

# One tall ruled row whose entries are only parted by blank lines, the same height in both columns.
page = pdf.new_page(width=500, height=300)
for y in (40, 56, 176):
    line(page, y, 50, 410)
for x in (50, 130, 270, 410):
    page.draw_line((x, 40), (x, 176), width=0.6)
row(page, 51, ["Gear", "Used for", "Seen on"], [56, 136, 276])
blocks = [
    (68, "Trawl", ["Cod and haddock near", "the sea floor"], ["Large boats that stay", "out for days"]),
    (102, "Creel", ["Crab and lobster"], ["Small boats, most of", "them open"]),
    (136, "Line", ["Mackerel, and now and", "then a tuna"], ["Boats of any size"]),
]
for y, name, uses, boats in blocks:
    row(page, y, [name], [56])
    for number, text in enumerate(uses):
        row(page, y + number * 10, [text], [136])
    for number, text in enumerate(boats):
        row(page, y + number * 10, [text], [276])

# A bullet list with a heading between its items.
page = pdf.new_page(width=500, height=300)
for number, item in enumerate(
    [
        "Boats that land before noon pay a lower fee than those that come later.",
        "The hall is closed on Sundays, and on days when no boat is expected.",
        None,
        "Ice is sold at the quay.",
        "Buyers register once a year, in January.",
        "Lorries wait behind the hall.",
    ]
):
    if item is None:
        page.insert_text((54, 40 + number * 14), "Buyers", fontsize=8)
        continue
    page.insert_text((54, 40 + number * 14), "\u00a7", fontsize=8)
    page.insert_text((72, 40 + number * 14), item, fontsize=8)

pdf.save(pathlib.Path(__file__).with_name("horizontal_rules.pdf"), deflate=True, garbage=3, no_new_id=True)
