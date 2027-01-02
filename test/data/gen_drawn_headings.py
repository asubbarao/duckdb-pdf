"""Writes drawn_headings.pdf: a page whose headings are filled shapes while its numbers are text, and one with a curve.

Some programs turn bold type into shapes, so that the text of the page lacks its headings.
Needs fontTools and the Liberation fonts.
"""

import sys

from fontTools.pens.basePen import BasePen
from fontTools.ttLib import TTFont

FONT = TTFont("/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf")


class PdfPen(BasePen):
    def __init__(self, glyphs):
        super().__init__(glyphs)
        self.out = []

    def _moveTo(self, p):
        self.out.append("%d %d m" % p)

    def _lineTo(self, p):
        self.out.append("%d %d l" % p)

    def _curveToOne(self, a, b, c):
        self.out.append("%.1f %.1f %.1f %.1f %.1f %.1f c" % (*a, *b, *c))

    def _closePath(self):
        self.out.append("h")


def drawn(text, x, y, size):
    glyphs, names = FONT.getGlyphSet(), FONT.getBestCmap()
    scale, out = size / FONT["head"].unitsPerEm, []
    for letter in text:
        glyph = glyphs[names[ord(letter)]]
        pen = PdfPen(glyphs)
        glyph.draw(pen)
        out.append("q %.5f 0 0 %.5f %.2f %.2f cm %s f Q" % (scale, scale, x, y, " ".join(pen.out)))
        x += glyph.width * scale
    return "\n".join(out)


def typed(text, x, y):
    return "BT /F 10 Tf %d %d Td (%s) Tj ET" % (x, y, text)


ROWS = [("Twenty One", "108", "1,958", "90,719"), ("Roulette", "96", "432", "34,809"), ("Baccarat", "30", "415", "115,529")]
NOTE = typed("The amounts are in thousands of dollars and cover every month of the year that ended in June.", 60, 200)
NUMBERS = [typed(cell, 60 + 110 * i, 250 - 16 * j) for j, row in enumerate(ROWS) for i, cell in enumerate(row)]
PAGES = [
    [
        drawn("Gaming Revenue Report", 60, 340, 16),
        drawn("Statewide - All Nonrestricted Locations", 60, 310, 10),
        drawn("Game", 60, 270, 10),
        drawn("Tables", 170, 270, 10),
        *NUMBERS,
        NOTE,
    ],
    [typed("Revenue by month", 60, 340), *NUMBERS, NOTE, "60 60 m 120 180 200 20 300 90 c 380 150 420 60 480 140 c S"],
]
objects = ["<< /Type /Catalog /Pages 2 0 R >>", "", "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"]
kids = []
for page in PAGES:
    content = "\n".join(page)
    objects.append("<< /Length %d >>\nstream\n%s\nendstream" % (len(content), content))
    objects.append(
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 540 380] /Contents %d 0 R /Resources << /Font << /F 3 0 R >> >> >>"
        % len(objects)
    )
    kids.append("%d 0 R" % len(objects))
objects[1] = "<< /Type /Pages /Count %d /Kids [%s] >>" % (len(kids), " ".join(kids))
out, offsets = b"%PDF-1.4\n", []
for number, body in enumerate(objects, 1):
    offsets.append(len(out))
    out += ("%d 0 obj\n%s\nendobj\n" % (number, body)).encode()
start = len(out)
out += ("xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)).encode()
out += "".join("%010d 00000 n \n" % offset for offset in offsets).encode()
out += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, start)).encode()
open(sys.argv[1] if len(sys.argv) > 1 else "drawn_headings.pdf", "wb").write(out)
