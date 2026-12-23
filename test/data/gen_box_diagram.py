#!/usr/bin/env python3
"""Writes box_diagram.pdf: a diagram of labelled boxes that touch, which is not a table, and
below it a form with headings over empty columns, which is one.

Needs pymupdf: python test/data/gen_box_diagram.py
"""

import pathlib

import pymupdf

pdf = pymupdf.open()
page = pdf.new_page(width=500, height=420)
for x0, y0, x1, y1, label in [
    (60, 40, 160, 100, "Dashboards and\njoins"),
    (200, 40, 300, 100, None),
    (340, 40, 440, 100, "Column store"),
    (60, 100, 160, 160, "Alerts"),
    (200, 100, 300, 160, None),
    (340, 100, 440, 160, "Inverted index"),
    (60, 160, 160, 220, "Log search"),
]:
    if label:
        page.insert_text((x0 + 8, y0 + 24), label.split("\n"), fontsize=9)
    page.draw_rect(pymupdf.Rect(x0, y0, x1, y1), width=0.8)
page.draw_line((60, 40), (440, 40), width=0.8)
page.draw_line((60, 160), (440, 160), width=0.8)

for row in range(6):
    page.draw_line((60, 260 + row * 20), (440, 260 + row * 20), width=0.8)
for column in range(9):
    page.draw_line((60 + column * 47.5, 260), (60 + column * 47.5, 360), width=0.8)
for column, heading in enumerate(["Day", "Shift", "Name", "Start", "End", "Break", "Total", "Sign"]):
    page.insert_text((64 + column * 47.5, 274), heading, fontsize=8)
for row, day in enumerate(["Mon", "Tue", "Wed", "Thu"]):
    page.insert_text((64, 294 + row * 20), day, fontsize=8)
    page.insert_text((111.5, 294 + row * 20), "early", fontsize=8)
pdf.save(pathlib.Path(__file__).with_name("box_diagram.pdf"), deflate=True, garbage=3, no_new_id=True)
