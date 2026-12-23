#!/usr/bin/env python3
"""Writes the files for pdf_check.test: pdf_check_1b.pdf, pdf_check_2u.pdf and pdf_check_3b.pdf
follow PDF/A; pdf_check_broken.pdf is the 2u file with one thing wrong for each rule under test.

Everything in them is made here, also the font (three simple shapes) and the colour profile.
Needs fonttools: python test/data/gen_pdf_check.py
"""

import io
import pathlib
import struct

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

HERE = pathlib.Path(__file__).parent


def font():
    """A TrueType font with a box for A (glyph 1) and a triangle for B (glyph 2)."""

    def shape(points):
        pen = TTGlyphPen(None)
        pen.moveTo(points[0])
        for point in points[1:]:
            pen.lineTo(point)
        pen.closePath()
        return pen.glyph()

    box = shape([(100, 0), (100, 700), (600, 700), (600, 0)])
    triangle = shape([(100, 0), (300, 700), (500, 0)])
    builder = FontBuilder(1000, isTTF=True)
    builder.setupGlyphOrder([".notdef", "A", "B"])
    builder.setupCharacterMap({0x41: "A", 0x42: "B"})
    builder.setupGlyf({".notdef": box, "A": box, "B": triangle})
    builder.setupHorizontalMetrics({".notdef": (700, 100), "A": (700, 100), "B": (600, 100)})
    builder.setupHorizontalHeader(ascent=800, descent=-200)
    builder.setupNameTable({"familyName": "Shapes", "styleName": "Regular"}, mac=False)
    builder.setupOS2()
    builder.setupPost()
    builder.font["head"].created = builder.font["head"].modified = 3800000000
    builder.font.recalcTimestamp = False
    data = io.BytesIO()
    builder.save(data)
    return data.getvalue()


def rgb_profile():
    """An ICC 2.1 display profile with the sRGB primaries and gamma 2.2."""

    def xyz(x, y, z):
        return b"XYZ \0\0\0\0" + b"".join(struct.pack(">i", round(v * 65536)) for v in (x, y, z))

    curve = b"curv\0\0\0\0" + struct.pack(">IH", 1, round(2.2 * 256)) + b"\0\0"
    name = b"Test RGB\0"
    description = b"desc\0\0\0\0" + struct.pack(">I", len(name)) + name + bytes(4 + 4 + 2 + 1 + 67)
    tags = {
        b"desc": description + bytes(-len(description) % 4),
        b"cprt": b"text\0\0\0\0No copyright\0\0\0\0",
        b"wtpt": xyz(0.9642, 1.0, 0.8249),
        b"rXYZ": xyz(0.4361, 0.2225, 0.0139),
        b"gXYZ": xyz(0.3851, 0.7169, 0.0971),
        b"bXYZ": xyz(0.1431, 0.0606, 0.7141),
        b"rTRC": curve,
        b"gTRC": curve,
        b"bTRC": curve,
    }
    offset = 128 + 4 + 12 * len(tags)
    table, body = struct.pack(">I", len(tags)), b""
    for tag, data in tags.items():
        table += tag + struct.pack(">II", offset + len(body), len(data))
        body += data
    size = offset + len(body)
    header = struct.pack(">I4sI4s4s4s", size, bytes(4), 0x02100000, b"mntr", b"RGB ", b"XYZ ")
    header += struct.pack(">6H", 2026, 1, 1, 0, 0, 0) + b"acsp" + bytes(28)
    header += b"".join(struct.pack(">i", round(v * 65536)) for v in (0.9642, 1.0, 0.8249))
    return header + bytes(128 - len(header)) + table + body


XMP = """<?xpacket begin="\ufeff" id="W5M0MpCehiHzreSzNTczkc9d"?>
<x:xmpmeta xmlns:x="adobe:ns:meta/">
<rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
<rdf:Description rdf:about="" xmlns:pdfaid="http://www.aiim.org/pdfa/ns/id/" xmlns:dc="http://purl.org/dc/elements/1.1/"
 xmlns:xmp="http://ns.adobe.com/xap/1.0/">
<pdfaid:part>{part}</pdfaid:part><pdfaid:conformance>{level}</pdfaid:conformance>
<dc:title><rdf:Alt><rdf:li xml:lang="x-default">Shapes</rdf:li></rdf:Alt></dc:title>
<xmp:CreateDate>{date}</xmp:CreateDate>{more}
</rdf:Description>
</rdf:RDF>
</x:xmpmeta>
<?xpacket end="w"?>"""

TO_UNICODE = b"""/CIDInit /ProcSet findresource begin 12 dict begin begincmap
/CMapName /Shapes def /CMapType 2 def
1 begincodespacerange <0000> <FFFF> endcodespacerange
2 beginbfchar <0001> <0041> <0002> <0042> endbfchar
endcmap end end"""


def write(name, part, level, broken=False):
    objects = {}

    def stream(number, entries, data):
        objects[number] = b"<< %s /Length %d >>\nstream\n%s\nendstream" % (entries.encode(), len(data), data)

    catalog = "<< /Type /Catalog /Pages 2 0 R /Metadata 9 0 R /OutputIntents [10 0 R]"
    if part == 3:
        catalog += " /AF [13 0 R]"
    if broken:
        catalog += " /OpenAction << /S /JavaScript /JS (app.beep\\(\\);) >>"
    objects[1] = (catalog + " >>").encode()
    objects[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objects[3] = (
        b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources"
        b" << /Font << /F1 5 0 R >> /ExtGState << /G1 << /Type /ExtGState %s >> >> >> >>"
        % (b"/TR /Identity" if broken else b"/ca 1")
    )
    content = b"/G1 gs 0 0.2 0.6 rg BT /F1 40 Tf 40 100 Td <00010002> Tj ET\n40 60 120 4 re f\n"
    if broken:  # an odd number of digits, a character that the font does not have, CMYK, an unknown operator
        content += b"BT /F1 20 Tf 40 20 Td <0001000> Tj <0009> Tj ET\n1 0 0 0 k 200 60 40 4 re f\nblah\n"
    stream(4, "", content)
    objects[5] = (
        b"<< /Type /Font /Subtype /Type0 /BaseFont /ABCDEF+Shapes /Encoding /Identity-H /DescendantFonts [6 0 R]%s >>"
        % (b"" if broken else b" /ToUnicode 12 0 R")
    )
    objects[6] = (
        b"<< /Type /Font /Subtype /CIDFontType2 /BaseFont /ABCDEF+Shapes /CIDToGIDMap /Identity /FontDescriptor 7 0 R"
        b" /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) /Supplement 0 >> /DW 700 /W [2 [%d]] >>"
        % (500 if broken else 600)
    )
    objects[7] = (
        b"<< /Type /FontDescriptor /FontName /ABCDEF+Shapes /Flags 4 /FontBBox [100 0 600 700] /ItalicAngle 0"
        b" /Ascent 800 /Descent -200 /CapHeight 700 /StemV 80 /FontFile2 8 0 R /CIDSet 14 0 R >>"
    )
    program = font()
    stream(8, "/Length1 %d" % len(program), program)
    more = "\n<xmp:Colour>blue</xmp:Colour>" if broken else ""
    date = "yesterday" if broken else "2026-01-31T12:00:00Z"
    metadata = XMP.format(part=part, level=level, date=date, more=more)
    stream(9, "/Type /Metadata /Subtype /XML", metadata.encode())
    objects[10] = (
        b"<< /Type /OutputIntent /S /GTS_PDFA1 /OutputConditionIdentifier (Test RGB) /Info (Test RGB)"
        b" /DestOutputProfile 11 0 R >>"
    )
    stream(11, "/N 3", rgb_profile())
    stream(12, "", TO_UNICODE)
    stream(14, "", b"\xe0")
    objects[15] = b"<< /Title (Shapes) /CreationDate (D:20260131120000Z) >>"
    if part == 3:
        objects[13] = (
            b"<< /Type /Filespec /F (note.txt) /UF (note.txt) /AFRelationship /Supplement /Desc (A note)"
            b" /EF << /F 16 0 R /UF 16 0 R >> >>"
        )
        stream(16, "/Type /EmbeddedFile /Subtype /text#2Fplain /Params << /Size 5 >>", b"hello")

    out = io.BytesIO()
    out.write(b"%%PDF-1.%d\n%%\xe2\xe3\xcf\xd3\n" % (4 if part == 1 else 7))
    offsets = {}
    for number in sorted(objects):
        offsets[number] = out.tell()
        out.write(b"%d 0 obj\n%s\nendobj\n" % (number, objects[number]))
    start = out.tell()
    size = max(objects) + 1
    out.write(b"xref\n0 %d\n0000000000 65535 f \n" % size)
    for number in range(1, size):
        used = number in offsets
        out.write(b"%010d %05d %s \n" % (offsets.get(number, 0), 0 if used else 65535, b"n" if used else b"f"))
    identifier = b"" if broken else b" /ID [<00112233445566778899AABBCCDDEEFF> <00112233445566778899AABBCCDDEEFF>]"
    out.write(b"trailer\n<< /Size %d /Root 1 0 R /Info 15 0 R%s >>\n" % (size, identifier))
    out.write(b"startxref\n%d\n%%%%EOF\n" % start)
    (HERE / name).write_bytes(out.getvalue())


write("pdf_check_1b.pdf", 1, "B")
write("pdf_check_2u.pdf", 2, "U")
write("pdf_check_3b.pdf", 3, "B")
write("pdf_check_broken.pdf", 2, "U", broken=True)
