#!/usr/bin/env python3
"""Text that is not written like English (see test/sql/read_pdf_scripts.test): Hebrew and
Arabic, Chinese, Japanese and Korean in encodings that a PDF only names, vertical text, and
the fonts Chromium makes. Then pages whose order is easy to get wrong
(test/sql/read_pdf_reading_order.test), and fonts that say too little about their
characters. Needs fonttools."""

import zlib
from io import BytesIO
from pathlib import Path

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

HERE = Path(__file__).resolve().parent

TO_UNICODE = "1 beginbfrange\n<0000><FFFF><0000>\nendbfrange\n"


def write(name, pages, fonts, objects=()):
    """`fonts` maps a name to the body of its dictionary; `objects` are numbered from 10. A
    page of bytes is compressed already."""
    first = 10 + len(objects)
    bodies = {1: "<</Type/Catalog/Pages 2 0 R>>"}
    kids = " ".join(f"{first + 2 * i} 0 R" for i in range(len(pages)))
    bodies[2] = f"<</Type/Pages/Kids[{kids}]/Count {len(pages)}>>"
    bodies[3] = "<<" + "".join(f"/{key}<<{body}>>" for key, body in fonts.items()) + ">>"
    bodies.update({10 + i: body for i, body in enumerate(objects)})
    for i, page in enumerate(pages):
        bodies[first + 2 * i] = (
            f"<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]/Contents {first + 2 * i + 1} 0 R"
            "/Resources<</Font 3 0 R>>>>"
        )
        if isinstance(page, bytes):
            bodies[first + 2 * i + 1] = stream(page.decode("latin-1"), "/Filter/FlateDecode")
        else:
            bodies[first + 2 * i + 1] = f"<</Length {len(page)}>>stream\n{page}endstream"
    out, offsets = b"%PDF-1.5\n", {}
    for number, body in sorted(bodies.items()):
        offsets[number] = len(out)
        out += f"{number} 0 obj\n{body}\nendobj\n".encode("latin-1")
    start = len(out)
    out += b"xref\n0 1\n0000000000 65535 f \n"
    for number, offset in offsets.items():
        out += f"{number} 1\n{offset:010} 00000 n \n".encode()
    out += f"trailer<</Size {max(bodies) + 1}/Root 1 0 R>>\nstartxref\n{start}\n%%EOF\n".encode()
    (HERE / name).write_bytes(out)


def composite(encoding, ordering, to_unicode="", widths=""):
    return (
        f"/Type/Font/Subtype/Type0/BaseFont/Sample/Encoding/{encoding}{to_unicode}/DescendantFonts[<</Type/Font"
        f"/Subtype/CIDFontType0/BaseFont/Sample{widths}/CIDSystemInfo<</Registry(Adobe)/Ordering({ordering})"
        "/Supplement 0>>>>]"
    )


def show(font, size, x, y, data):
    return f"BT /{font} {size} Tf 1 0 0 1 {x} {y} Tm <{data.hex()}> Tj ET\n"


def text(x, y, value, size=10, font="R"):
    return show(font, size, x, y, value.encode("cp1252"))


# Right to left: every string is drawn from the left, as the letters stand on the page.
def drawn(x, y, value):
    return show("U", 10, x, y, value.encode("utf-16-be"))


hebrew = drawn(72, 720, "םולש")
hebrew += drawn(72, 700, "2025 ץרמב 31 דע (םילקש) 1,284.50 םלשל שי")
hebrew += drawn(72, 680, "הנושארה הרושב Example Systems תרבח")
# one glyph that stands for a word, which it names in the order it is read
hebrew += show("L", 10, 72, 660, b"\0A")
WORD = "1 beginbfchar\n<0041><05E905DC05D505DD>\nendbfchar\n"
# the shapes of the letters, as old programs put them in: seen, lam-alef and meem joined
arabic = drawn(72, 720, "\ufee1\ufefc\ufeb3")
arabic += drawn(72, 700, "\u0661\u0662.\u0665 \u0631\u0639\u0633\u0644\u0627")
# a table, whose cells hold two words each
grid = "0.5 w\n" + "".join(f"{x} 660 m {x} 720 l S\n" for x in (72, 192, 312))
grid += "".join(f"72 {y} m 312 {y} l S\n" for y in (660, 680, 700, 720))
for row, (left, right) in enumerate([("ריחמ ךס", "רצומ םש"), ("20.00", "לוחכ טע"), ("35.50", "הנטק תרבחמ")]):
    grid += drawn(80, 706 - 20 * row, left) + drawn(200, 706 - 20 * row, right)
write(
    "right_to_left.pdf",
    [hebrew, arabic, grid],
    {
        "U": composite("Identity-H", "Identity", "/ToUnicode 10 0 R", "/DW 500"),
        "L": composite("Identity-H", "Identity", "/ToUnicode 11 0 R", "/DW 2000"),
    },
    [f"<</Length {len(cmap)}>>stream\n{cmap}endstream" for cmap in (TO_UNICODE, WORD)],
)

# Encodings that are only named, and glyph numbers of Adobe's collection without any encoding.
named = show("J", 12, 72, 720, "日本語 ﾃｽﾄ ABC".encode("cp932"))
named += show("G", 12, 72, 700, "中文简体".encode("gbk"))
named += show("B", 12, 72, 680, "中文繁體".encode("big5"))
named += show("K", 12, 72, 660, "한국어 문장".encode("cp949"))
named += show("U", 12, 72, 640, "人権宣言".encode("utf-16-be"))
named += show("I", 12, 72, 620, bytes.fromhex("034A034B034C"))
upright = show("V", 12, 400, 720, "縦書きの文章です。".encode("utf-16-be"))
upright += show("V", 12, 380, 720, "右から左へ進む。".encode("utf-16-be"))
write(
    "cjk_encodings.pdf",
    [named, upright],
    {
        "J": composite("90ms-RKSJ-H", "Japan1"),
        "G": composite("GBK-EUC-H", "GB1"),
        "B": composite("ETen-B5-H", "CNS1"),
        "K": composite("KSCms-UHC-H", "Korea1"),
        "U": composite("UniJIS-UTF16-H", "Japan1"),
        "V": composite("UniJIS-UTF16-V", "Japan1"),
        "I": composite("Identity-H", "Japan1"),
    },
)

# Chromium draws the letters of some fonts as shapes, upside down on a page turned upside down,
# and each run from its own font.
box = "1000 0 0 -880 1000 120 d1\n50 -850 900 900 re f\n"
flipped = (
    "/Type/Font/Subtype/Type3/FontMatrix[.001 0 0 -.001 0 0]/FirstChar 65/LastChar 70/FontBBox[0 120 1000 -880]"
    "/Widths[1000 1000 1000 1000 1000 1000]/Encoding<</Type/Encoding/Differences[65/a/a/a/a/a/a]>>"
    "/CharProcs<</a 10 0 R>>/ToUnicode 11 0 R"
)
letters = "1 beginbfrange\n<41><46>[<4E16><754C><4EBA><6A29><5BA3><8A00>]\nendbfrange\n"
turned_page = "1 0 0 -1 0 792 cm\nBT /T 12 Tf 1 0 0 -1 72 72 Tm (ABCDEF) Tj 1 0 0 -1 72 92 Tm (FEDCBA) Tj ET\n"
# the same letters one below another, two columns of them, the right one first
stacked = "1 0 0 -1 0 792 cm\nBT /T 12 Tf\n"
for x, column in ((420, "ABCDEF"), (400, "FEDC")):
    for i, letter in enumerate(column):
        stacked += f"1 0 0 -1 {x} {72 + 12 * i} Tm ({letter}) Tj\n"
write(
    "type3_flipped.pdf",
    [turned_page, stacked + "ET\n"],
    {"T": flipped},
    [f"<</Length {len(box)}>>stream\n{box}endstream", f"<</Length {len(letters)}>>stream\n{letters}endstream"],
)

# Reading order. Each column line carries its number, so that a test can check the order.
WORDS = "the river carries sand and stones down to the plain where it slows".split()


def column(x, y, name, first, count, words=8, step=14):
    out = ""
    for i in range(count):
        start = (first + i) % 5
        out += text(x, y - step * i, f"{name}{first + i} " + " ".join(WORDS[start : start + words - 1]))
    return out


# 1: the last page of a paper, where the right column ends after a few lines
last_page = column(60, 730, "L", 1, 40) + column(330, 730, "R", 1, 6)
# 2: a heading over both columns starts them again, though it is short
sections = text(60, 740, "First part", 14) + column(60, 715, "A", 1, 14) + column(330, 715, "A", 15, 14)
sections += text(60, 490, "Second part", 14) + column(60, 465, "B", 1, 14) + column(330, 465, "B", 15, 14)
# 3: rows drawn one by one, with a gap wide enough for a gutter
rows = "".join(
    text(60, 730 - 16 * i, f"Item {i} delivered to the north gate") + text(420, 730 - 16 * i, f"{i} pieces of {i}0.00")
    for i in range(1, 25)
)
# 4: an article in two columns close together, beside a box of figures
beside = column(30, 730, "L", 1, 30, words=6, step=16) + column(208, 730, "M", 1, 30, words=6, step=16)
beside += "".join(text(440, 730 - 22 * i, f"Figure {i} of year {2000 + i}") for i in range(1, 16))
# 5: what a hyphen at the end of a line does
hyphens = text(60, 730, "The budget covers 2026-") + text(60, 716, "2027 and was signed by Jean-")
hyphens += text(60, 702, "Pierre, whose govern-") + text(60, 688, "ment changed by a margin of -")
hyphens += text(60, 674, "23 votes in the")
# a soft hyphen is seen only at the end of a line, and stands inside words that were not divided
hyphens += drawn(60, 640, "The soft\xadware bu\xad") + drawn(60, 626, "reau was closed.")
write(
    "reading_order.pdf",
    [last_page, sections, rows, beside, hyphens],
    {
        "R": "/Type/Font/Subtype/Type1/BaseFont/Times-Roman/Encoding/WinAnsiEncoding",
        "U": composite("Identity-H", "Identity", "/ToUnicode 10 0 R", "/DW 500"),
    },
    [f"<</Length {len(TO_UNICODE)}>>stream\n{TO_UNICODE}endstream"],
)

# Fonts and content that say less than they should, or something wrong. Page by page:
# 1: a character map that only refers to Adobe's own, 2: one that maps nothing
incomplete = show("A", 12, 72, 720, bytes.fromhex("034A034B034C"))
useless = show("E", 12, 72, 720, "人権宣言".encode("utf-16-be"))
# 3: no map, but a font file that knows its characters. It claims to be more than twice as high as
# its size, and its name is not UTF-8
LETTERS = " Helo"
builder = FontBuilder(1000, isTTF=True)
glyphs = [".notdef"] + [f"glyph{i}" for i in range(1, len(LETTERS) + 1)]
builder.setupGlyphOrder(glyphs)
builder.setupCharacterMap({ord(letter): glyphs[i + 1] for i, letter in enumerate(LETTERS)})
builder.setupGlyf({glyph: TTGlyphPen(None).glyph() for glyph in glyphs})
builder.setupHorizontalMetrics({glyph: (500, 0) for glyph in glyphs})
builder.setupHorizontalHeader(ascent=800, descent=-200)
builder.setupPost(keepGlyphNames=False)
builder.font["head"].created = builder.font["head"].modified = 0
builder.font.recalcTimestamp = False
file = BytesIO()
builder.save(file)
font_file = file.getvalue().decode("latin-1")
embedded = "".join(f"{LETTERS.index(letter) + 1:04X}" for letter in "Hello")
embedded = show("F", 10, 72, 720, bytes.fromhex(embedded))
# 4: Chinese in a font that only its own name, in GBK, tells from a Western one
gbk = show("S", 12, 72, 720, "中文 ABC".encode("gbk"))
# 5: a space that the font calls by its number, 3
numbered = drawn(72, 720, "two\3words")
# 6: compressed content whose checksum is wrong
broken = zlib.compress(text(72, 720, "The checksum of this page is wrong.").encode())[:-4] + b"\0\0\0\0"
# 7: an operator without its operands
short = text(72, 720, "Before") + "1 Td 2 Tm\n" + text(72, 700, "and after")
# 8: a glyph that stands for a dot and a space
dots = drawn(72, 720, "Total") + show("D", 10, 97, 720, b"\0A" * 4) + drawn(137, 720, "42")
# 9: a Latin word that touches the Arabic one after it, in a font of its own
mixed = drawn(72, 720, "\u0646\u0645") + show("W", 10, 82, 720, "Python".encode("utf-16-be"))
mixed += drawn(117, 720, "\u0629\u063a\u0644 \u0627\u0630\u0647")
# 10: a Thai vowel without a width, moved back over its letter
thai = drawn(72, 720, "\u0e1e") + drawn(75.8, 720, "\u0e35") + drawn(77, 720, "\u0e19")


def stream(data, extra=""):
    return f"<</Length {len(data)}{extra}>>stream\n{data}\nendstream"


write(
    "incomplete_fonts.pdf",
    [incomplete, useless, embedded, gbk, numbered, broken, short, dots, mixed, thai],
    {
        "R": "/Type/Font/Subtype/Type1/BaseFont/Times-Roman/Encoding/WinAnsiEncoding",
        "A": composite("Identity-H", "Japan1", "/ToUnicode 11 0 R"),
        "E": composite("UniJIS-UTF16-H", "Japan1", "/ToUnicode 12 0 R"),
        "F": "/Type/Font/Subtype/Type0/BaseFont/Sch#F6n/Encoding/Identity-H/DescendantFonts[<</Type/Font/Subtype"
        "/CIDFontType2/BaseFont/Sch#F6n/CIDToGIDMap/Identity/DW 500/CIDSystemInfo<</Registry(Adobe)"
        "/Ordering(Identity)/Supplement 0>>/FontDescriptor 14 0 R>>]",
        "S": "/Type/Font/Subtype/TrueType/BaseFont/#CB#CE#CC#E5/Encoding/WinAnsiEncoding",
        "U": composite("Identity-H", "Identity", "/ToUnicode 10 0 R", "/DW 500/W[3637[0]]"),
        "W": composite("Identity-H", "Identity", "/ToUnicode 10 0 R", "/DW 500").replace("Sample", "Other"),
        "D": composite("Identity-H", "Identity", "/ToUnicode 13 0 R", "/DW 1000"),
    },
    [
        stream(TO_UNICODE),
        stream("/Adobe-Japan1-UCS2 usecmap\n"),
        stream("begincmap\nendcmap\n"),
        stream("1 beginbfchar\n<0041><002E0020>\nendbfchar\n"),
        "<</Type/FontDescriptor/FontName/Sch#F6n/Flags 4/Ascent 1900/Descent -500/CapHeight 700/ItalicAngle 0"
        "/StemV 80/FontBBox[0 -200 1000 800]/FontFile2 15 0 R>>",
        stream(font_file, f"/Length1 {len(font_file)}"),
    ],
)
