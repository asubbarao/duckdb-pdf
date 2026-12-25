#!/usr/bin/env python3
"""Forms that writers got wrong, and a file whose end is lost.

unlisted_form.pdf   fields stand on the page, but the document has no form that lists them
stale_form.pdf      one widget of a field kept an old value of its own
cut_off.pdf         ends in the middle of an object: no table of objects, no trailer
bad_stream.pdf      the content of the second page cannot be unpacked
long_list.pdf       a page with a list of 10,001 annotations, none of which is one
giant_picture.pdf   100 bytes that claim a picture of 30000 x 30000 pixels, once as content of the page and once drawn
                    on it, there also with 60000 x 60000 pixels
parts_picture.pdf   a JPEG 2000 picture whose table names one part of the only tile, with 200 parts in the file, and one
                    that claims 60000 x 60000 pixels
tiny_steps.pdf      a square repeated every thousandth of a point, 40 billion times on the page
"""
import os
import struct

DIR = os.path.dirname(os.path.abspath(__file__))


def pdf(objects, has_end=True):
    out = b"%PDF-1.7\n"
    offsets = []
    for number, body in enumerate(objects, 1):
        offsets.append(len(out))
        out += b"%d 0 obj\n%s\nendobj\n" % (number, body)
    if not has_end:
        return out + b"%d 0 obj\n<< /Type /Font" % (len(objects) + 1)
    table = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    out += b"".join(b"%010d 00000 n \n" % offset for offset in offsets)
    return out + b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, table)


def save(name, data):
    with open(os.path.join(DIR, name), "wb") as file:
        file.write(data)


PAGES = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
PAGE = b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] %s >>"
WIDGET = b"<< /Type /Annot /Subtype /Widget %s >>"

save(
    "unlisted_form.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            PAGES,
            PAGE % b"/Annots [4 0 R 5 0 R]",
            WIDGET % b"/FT /Tx /T (name) /V (Ada) /Rect [10 10 90 30]",
            WIDGET % b"/FT /Tx /T (city) /Rect [10 50 90 70]",
        ]
    ),
)
save(
    "stale_form.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> >>",
            PAGES,
            PAGE % b"/Annots [5 0 R 6 0 R]",
            b"<< /FT /Tx /T (total) /V (232324) /Kids [5 0 R 6 0 R] >>",
            WIDGET % b"/Parent 4 0 R /V (3) /Rect [10 10 90 30]",
            WIDGET % b"/Parent 4 0 R /Rect [10 50 90 70]",
        ]
    ),
)
TEXT = b"BT /F1 12 Tf 20 100 Td (Saved after all) Tj ET"
PLAIN = b"<< /Length %d >>\nstream\n%s\nendstream" % (len(TEXT), TEXT)
HELVETICA = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"
CONTENT = b"/Contents %d 0 R /Resources << /Font << /F1 5 0 R >> >>"
save(
    "cut_off.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            PAGES,
            PAGE % (CONTENT % 4),
            PLAIN,
            HELVETICA,
        ],
        has_end=False,
    ),
)
save(
    "bad_stream.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R 6 0 R] /Count 2 >>",
            PAGE % (CONTENT % 4),
            PLAIN,
            HELVETICA,
            PAGE % (CONTENT % 7),
            b"<< /Length 12 /Filter /FlateDecode >>\nstream\nnot deflated\nendstream",
        ]
    ),
)
save(
    "long_list.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            PAGES,
            PAGE % (CONTENT % 4 + b" /Annots [%s]" % (b"0 " * 10001)),
            PLAIN,
            HELVETICA,
        ]
    ),
)


def jbig2(side):
    """A JBIG2 picture that says how large it is, and has next to no data for its pixels."""

    def segment(number, kind, body):
        return struct.pack(">IBBBI", number, kind, 0, 1, len(body)) + body

    page = segment(0, 48, struct.pack(">IIIIBH", side, side, 0, 0, 0, 0))
    adaptive = bytes([3, 0xFF, 0xFD, 0xFF, 2, 0xFE, 0xFE, 0xFE])
    region = segment(1, 38, struct.pack(">IIIIBB", side, side, 0, 0, 0, 0) + adaptive + bytes(8))
    data = page + region
    head = b"<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceGray /BitsPerComponent 1" % (
        side,
        side,
    )
    return head + b" /Filter /JBIG2Decode /Length %d >>\nstream\n%s\nendstream" % (len(data), data)


DRAWN = TEXT + b" q 50 0 0 50 20 20 cm /P1 Do Q q 50 0 0 50 90 20 cm /P2 Do Q"
save(
    "giant_picture.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            b"<< /Type /Pages /Kids [3 0 R 7 0 R] /Count 2 >>",
            PAGE % b"/Contents [4 0 R 6 0 R 4 0 R] /Resources << /Font << /F1 5 0 R >> >>",
            PLAIN,
            HELVETICA,
            jbig2(30000),
            PAGE % b"/Contents 8 0 R /Resources << /Font << /F1 5 0 R >> /XObject << /P1 6 0 R /P2 9 0 R >> >>",
            b"<< /Length %d >>\nstream\n%s\nendstream" % (len(DRAWN), DRAWN),
            jbig2(60000),
        ]
    ),
)


def jpeg2000(side, parts):
    """A gray JPEG 2000 picture of one empty tile, whose table of tile parts names the first part only."""

    def segment(marker, body):
        return struct.pack(">HH", marker, len(body) + 2) + body

    data = (
        b"\xff\x4f"
        + segment(0xFF51, struct.pack(">HIIIIIIIIHBBB", 0, side, side, 0, 0, side, side, 0, 0, 1, 7, 1, 1))
        + segment(0xFF52, bytes([0, 0, 0, 1, 0, 0, 4, 4, 0, 1]))
        + segment(0xFF5C, bytes([0x40, 0x40]))
        + segment(0xFF55, struct.pack(">BBBI", 0, 0x50, 0, 14))
        + b"".join(segment(0xFF90, struct.pack(">HIBB", 0, 14, part, 0)) + b"\xff\x93" for part in range(parts))
        + b"\xff\xd9"
    )
    head = b"<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceGray" % (side, side)
    return head + b" /Filter /JPXDecode /Length %d >>\nstream\n%s\nendstream" % (len(data), data)


save(
    "parts_picture.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            PAGES,
            PAGE % b"/Contents 4 0 R /Resources << /Font << /F1 5 0 R >> /XObject << /P1 6 0 R /P2 7 0 R >> >>",
            b"<< /Length %d >>\nstream\n%s\nendstream" % (len(DRAWN), DRAWN),
            HELVETICA,
            jpeg2000(64, 200),
            jpeg2000(60000, 1),
        ]
    ),
)

TILED = b"/Pattern cs /P1 scn 0 0 200 200 re f"
save(
    "tiny_steps.pdf",
    pdf(
        [
            b"<< /Type /Catalog /Pages 2 0 R >>",
            PAGES,
            b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R"
            b" /Resources << /Pattern << /P1 5 0 R >> >> >>",
            b"<< /Length %d >>\nstream\n%s\nendstream" % (len(TILED), TILED),
            b"<< /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] /XStep 0.001 /YStep 0.001 /Resources << >>"
            b" /Length 25 >>\nstream\n1 0 0 rg 0 0 10 10 re f  \nendstream",
        ]
    ),
)
