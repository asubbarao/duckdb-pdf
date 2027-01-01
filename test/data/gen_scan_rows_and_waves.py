#!/usr/bin/env python3
"""Generate three image-only scans for the layout of words that Apple Vision reads.

``scan_results_table.pdf`` leans by 3 degrees and has a table without lines whose right half
starts with a word on every row, before the numbers. ``scan_wavy_lines.pdf`` has lines of text
that climb and fall by more than the space between them, as handwriting and curled paper do.
``scan_prose_and_figures.pdf`` has running text beside a column of figures that is set by itself,
at another line spacing.

Regenerate with (Pillow is the only dependency):

    python3 test/data/gen_scan_rows_and_waves.py
"""

import math
import os

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
SITES = "Saltbrook 11,Harrowgate 13,Cinderfield 22,Millhaven 19,Harrowgate 28,Ashgrove 3,Dunmarrow 3,Pellworth 25,Larkspur 16,Dunmarrow 27"
PEOPLE = "Lucille Pikeham,Fern Quillmore,Yolanda Lindqvist,Priya Delacourt,Tobias Ferreby,Ingrid Delacourt,Callum Obuya,Owen Tremblett,Marta Hastwick,Hector Obuya"
RESULTS = "Fail 71 402.11,Pass 90 77.25,Fail 48 305.63,Pass 82 118.40,Pass 95 230.08,Recheck 61 95.17,Fail 44 512.90,Pass 88 64.35,Recheck 59 149.72,Pass 93 81.06"
WAVES = [
    "The meeting began at nine and",
    "nobody had brought the maps that",
    "we needed for the northern road",
    "so the plan was put off again",
    "until the first week of October",
]


PROSE = """The committee noted that rainfall over the northern basin was smaller than expected and that
rivers ran low through the spring while farmers waited for relief from their council which met again before the
harvest to discuss wells pumps canals and older dams along every valley of the district and the towns below them
where the water had been rationed since the first warm days of the year and where nobody believed that a new
reservoir would be ready before another dry summer had passed over the fields and orchards of the whole region
although the engineers had promised it more than once and had shown their drawings to anyone who asked for them
in the hall beside the station every second evening until the last train left and the lamps were put out again"""
FIGURE_SPACING = 50


def font(size):
    for path in (
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
    ):
        if os.path.exists(path):
            return ImageFont.truetype(path, size)
    raise SystemExit("no font")


def save(page, name):
    # Black and white keeps the files small.
    page.point(lambda v: 255 if v > 150 else 0).convert("1").save(os.path.join(HERE, name), "PDF", resolution=200.0)


def main():
    page = Image.new("L", (1700, 1300), 255)
    draw = ImageDraw.Draw(page)
    letters = font(28)
    rows = [("Site", "Inspector", "Result", "Score", "Fee")] + [
        (site, person, *result.split())
        for site, person, result in zip(SITES.split(","), PEOPLE.split(","), RESULTS.split(","))
    ]
    for i, (site, person, result, score, fee) in enumerate(rows):
        y = 220 + i * 66
        for x, text in ((160, site), (520, person), (900, result)):
            draw.text((x, y), text, fill=0, font=letters)
        for x, text in ((1200, score), (1520, fee)):
            draw.text((x - draw.textlength(text, font=letters), y), text, fill=0, font=letters)
    save(page.rotate(-3, resample=Image.BICUBIC, fillcolor=255), "scan_results_table.pdf")

    page = Image.new("L", (1700, 900), 255)
    draw = ImageDraw.Draw(page)
    letters = font(50)
    for i, line in enumerate(WAVES):
        x = 160
        for letter in line:
            draw.text(
                (x, 200 + i * 76 + 85 * math.sin((x - 160) / 1100 * math.pi + i * 0.2)), letter, fill=0, font=letters
            )
            x += draw.textlength(letter, font=letters)
    save(page, "scan_wavy_lines.pdf")

    page = Image.new("L", (1700, 2200), 255)
    draw = ImageDraw.Draw(page)
    letters = font(27)
    y, line = 220, ""
    for word in (PROSE + " " + PROSE).split():
        if draw.textlength(f"{line} {word}", font=letters) > 700:
            draw.text((160, y), line, fill=0, font=letters)
            y, line = y + 33, word
        else:
            line = f"{line} {word}".strip()
    draw.text((160, y), line, fill=0, font=letters)
    for i in range(20):
        for x, text in ((1220, f"{1204 + i * i * 17 + i * 91:,}"), (1450, str(1990 + i))):
            draw.text((x - draw.textlength(text, font=letters), 220 + i * FIGURE_SPACING), text, fill=0, font=letters)
    save(page, "scan_prose_and_figures.pdf")


if __name__ == "__main__":
    main()
