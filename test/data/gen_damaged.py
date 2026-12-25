#!/usr/bin/env python3
"""Forms that writers got wrong, and a file whose end is lost.

unlisted_form.pdf   fields stand on the page, but the document has no form that lists them
stale_form.pdf      one widget of a field kept an old value of its own
cut_off.pdf         ends in the middle of an object: no table of objects, no trailer
bad_stream.pdf      the content of the second page cannot be unpacked
long_list.pdf       a page with a list of 10,001 annotations, none of which is one
"""
import os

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
