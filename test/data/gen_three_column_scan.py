#!/usr/bin/env python3
"""Writes three_column_scan.pdf: a picture of a page set in three columns, with no text layer.

Needs pymupdf: python test/data/gen_three_column_scan.py
"""

import pathlib

import pymupdf

COLUMNS = [
    """The harbour opens at dawn
and the first boats leave
before the market fills.
Crews check their nets
while the ice is loaded
and the engines warm up.""",
    """Prices follow the weather
more than the season does.
A storm keeps every boat
tied up for several days
and the cooks in town
change what they serve.""",
    """By noon the quay is quiet
and the hall is washed.
Nothing is sold after two
because fish that waits
loses most of its value
long before evening.""",
]

page = pymupdf.open().new_page(width=500, height=140)
for number, text in enumerate(COLUMNS):
    page.insert_text((24 + number * 158, 30), text.split("\n"), fontname="helv", fontsize=10, lineheight=1.5)
picture = page.get_pixmap(dpi=200, colorspace=pymupdf.csGRAY).tobytes("png")
pdf = pymupdf.open()
sheet = pdf.new_page(width=500, height=140)
sheet.insert_image(sheet.rect, stream=picture)
pdf.save(pathlib.Path(__file__).with_name("three_column_scan.pdf"), deflate=True, garbage=3, no_new_id=True)
