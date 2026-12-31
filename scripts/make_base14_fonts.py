#!/usr/bin/env python3
"""Make third_party/fonts/*.pfb, the stand-ins for the 14 fonts every PDF may use, from freely licensed fonts.

    python3 scripts/make_base14_fonts.py <Liberation 2.1.5 folder> <folder with FoxitSymbol.cpp, FoxitDingbats.cpp> <out folder>

Helvetica, Times and Courier come from Liberation Sans, Serif and Mono (SIL Open Font License 1.1), Symbol and
ZapfDingbats from PDFium's Foxit fonts (BSD). The outlines stay as they are, but the format becomes Type 1, which
text_font.cpp cuts subsets from and Poppler looks for by these file names. The license keeps the name "Liberation"
for the original, so the fonts are renamed. Needs fontTools, reportlab (for
the codes of the last two) and t1asm (t1utils).
"""
import io, pathlib, re, subprocess, sys
from fontTools import agl
from fontTools.cffLib import CFFFontSet
from fontTools.pens.basePen import BasePen
from fontTools.pens.reverseContourPen import ReverseContourPen
from fontTools.pens.boundsPen import BoundsPen
from fontTools.ttLib import TTFont
from reportlab.pdfbase._fontdata import encodings

OFL = "Digitized data copyright (c) 2010 Google Corporation; Copyright (c) 2012 Red Hat, Inc. SIL Open Font License 1.1"
BSD = "Copyright 2014 Foxit Software Inc. and The PDFium Authors. BSD license"
TEXT = {"n0190": ("LiberationSans", "PdfSans"), "n0210": ("LiberationSerif", "PdfSerif"), "n0220": ("LiberationMono", "PdfMono")}
STYLE = {"03": "Regular", "04": "Bold", "23": "Italic", "24": "BoldItalic"}
# Latin, Greek, Cyrillic, and signs
RANGES = [(0x20, 0x24F), (0x2C6, 0x2DD), (0x370, 0x3FF), (0x400, 0x4FF), (0x1E80, 0x1EF9), (0x2010, 0x25FF), (0x263A, 0x266B), (0xFB01, 0xFB02)]

class Type1Pen(BasePen):
    """Charstring commands with whole numbers, each relative to the last point as it was written."""

    def __init__(self, glyphs, scale):
        super().__init__(glyphs)
        self.scale, self.at, self.out = scale, (0, 0), []

    def to(self, *points):
        for x, y in points:
            x, y = round(x * self.scale), round(y * self.scale)
            yield from (x - self.at[0], y - self.at[1])
            self.at = (x, y)

    def _moveTo(self, p):
        self.out.append("%d %d rmoveto" % tuple(self.to(p)))

    def _lineTo(self, p):
        self.out.append("%d %d rlineto" % tuple(self.to(p)))

    def _curveToOne(self, a, b, c):
        self.out.append("%d %d %d %d %d %d rrcurveto" % tuple(self.to(a, b, c)))

    def _closePath(self):
        self.out.append("closepath")


# Where Liberation, which follows Arial, is not as wide as Adobe's Helvetica and Times. The letter is centred in the right width.
WIDTHS = {"divide": (584, 584, 584, 584, 564, 570, 675, 570), "plusminus": (584, 584, 584, 584, 564, 570, 675, 570), "macron": (333,) * 8,
          "periodcentered": (278, 278, 278, 278, 250, 250, 250, 250), "mu": (556, 611, 556, 611, 500, 556, 500, 576)}


def write(out, name, notice, glyphs, chars, scale, turn, encoding, angle, fixed, widths=None):
    """`chars`: glyph name in the new font -> glyph name in the old one."""
    box, body = [0, 0, 0, 0], []
    for new, old in chars.items():
        width = round(glyphs[old].width * scale)
        wanted = (widths or {}).get(new, width)
        pen, bounds = Type1Pen(glyphs, scale), BoundsPen(glyphs)
        pen.at = (round((width - wanted) / 2), 0)  # the origin moves, not the outline
        glyphs[old].draw(ReverseContourPen(pen) if turn else pen)
        glyphs[old].draw(bounds)
        if bounds.bounds:
            b = [round(v * scale) for v in bounds.bounds]
            box = [min(box[0], b[0]), min(box[1], b[1]), max(box[2], b[2]), max(box[3], b[3])]
        body.append("/%s {\n0 %d hsbw\n%s\nendchar\n} ND" % (new, wanted, "\n".join(pen.out)))
    codes = "StandardEncoding def" if encoding is None else "256 array\n0 1 255 {1 index exch /.notdef put} for\n" + "".join("dup %d /%s put\n" % code for code in sorted(encoding.items())) + "readonly def"
    text = f"""%!PS-AdobeFont-1.0: {name} 1.00
% {notice}
12 dict begin
/FontInfo 9 dict dup begin
/version (1.00) readonly def
/Notice ({notice.replace("(", chr(92) + "(").replace(")", chr(92) + ")")}) readonly def
/FullName ({name}) readonly def
/FamilyName ({name.split("-")[0]}) readonly def
/Weight ({"Bold" if "Bold" in name else "Regular"}) readonly def
/ItalicAngle {angle} def
/isFixedPitch {str(fixed).lower()} def
end readonly def
/FontName /{name} def
/PaintType 0 def
/FontType 1 def
/FontMatrix [0.001 0 0 0.001 0 0] readonly def
/Encoding {codes}
/FontBBox {{{" ".join(map(str, box))}}} readonly def
currentdict end
currentfile eexec
dup /Private 8 dict dup begin
/RD {{string currentfile exch readstring pop}} executeonly def
/ND {{noaccess def}} executeonly def
/NP {{noaccess put}} executeonly def
/BlueValues [] def
/MinFeature {{16 16}} def
/password 5839 def
/Subrs 0 array ND
2 index /CharStrings {len(chars)} dict dup begin
{chr(10).join(body)}
end
end
readonly put
noaccess put
dup /FontName get exch definefont pop
mark currentfile closefile
cleartomark
"""
    out.write_bytes(subprocess.run(["t1asm", "-b"], input=text.encode("latin-1"), capture_output=True, check=True).stdout)
    print(f"{out.name}: {name}, {len(chars)} glyphs, {out.stat().st_size} bytes")


def main():
    liberation, foxit, out = map(pathlib.Path, sys.argv[1:4])
    names = {value: name for name, value in reversed(list(agl.AGL2UV.items()))} | agl.UV2AGL
    names |= {0xB9: "onesuperior", 0xB2: "twosuperior", 0xB3: "threesuperior", 0xFB01: "fi", 0xFB02: "fl", 0xB5: "mu", 0x3BC: "uni03BC", 0x2126: "Omega", 0x3A9: "uni03A9", 0x2206: "Delta", 0x394: "uni0394", 0x162: "Tcommaaccent", 0x163: "tcommaaccent"}
    for prefix, (family, new) in TEXT.items():
        for code, style in STYLE.items():
            font = TTFont(liberation / f"{family}-{style}.ttf")
            cmap = font.getBestCmap()
            widths = {} if new == "PdfMono" else {name: all_[4 * (new == "PdfSerif") + list(STYLE).index(code)] for name, all_ in WIDTHS.items()}
            chars = {".notdef": ".notdef"}
            for first, last in RANGES:
                for letter in range(first, last + 1):
                    if letter in cmap and letter not in (0xA0, 0xAD):
                        chars[names.get(letter, "uni%04X" % letter)] = cmap[letter]
            write(out / f"{prefix}{code}l.pfb", f"{new}-{style}", OFL, font.getGlyphSet(), chars, 1000 / font["head"].unitsPerEm, True, None, font["post"].italicAngle, new == "PdfMono", widths)
    for source, target, new, codes in (
        ("FoxitSymbol", "s050000l", "PdfSymbol", "SymbolEncoding"),
        ("FoxitDingbats", "d050000l", "PdfDingbats", "ZapfDingbatsEncoding"),
    ):
        array = re.search(r"\{\{(.*?)\}\}", (foxit / f"{source}.cpp").read_text(), re.S).group(1)
        fonts = CFFFontSet()
        fonts.decompile(io.BytesIO(bytes(int(v, 16) for v in re.findall(r"0x[0-9a-fA-F]+", array))), None)
        font = fonts[0]
        encoding = {i: n for i, n in enumerate(encodings[codes]) if n}  # PDFium keeps the codes in its program, not in the font
        write(out / f"{target}.pfb", new, BSD, _Glyphs(font), {n: n for n in font.getGlyphOrder()}, 1.0, False, encoding, 0, False)


class _Glyphs(dict):
    """Outlines of a CFF font, with their widths."""

    def __init__(self, font):
        super().__init__()
        for name in font.getGlyphOrder():
            glyph = font.CharStrings[name]
            glyph.draw(BoundsPen(None))  # reads the width
            self[name] = glyph


if __name__ == "__main__":
    main()
