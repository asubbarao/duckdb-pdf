#!/usr/bin/env python3
"""Write odd_names.pdf: a file whose names hold bytes that are not UTF-8.

PDF names can hold any bytes, and strings are in PDFDocEncoding or UTF-16. One glyph means a control character. For the
tests of functions that return such text.
"""

from pathlib import Path


def stream(body, extra=b""):
    return b"<< %s /Length %d >>\nstream\n%s\nendstream" % (extra, len(body), body)


def utf16(text):
    return b"<" + ("\ufeff" + text).encode("utf-16-be").hex().encode() + b">"


def make_pdf():
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [8 0 R] >> /StructTreeRoot 13 0 R /Names << "
        b"/Dests << /Names [(caf\xe9) [3 0 R /Fit]] >> /EmbeddedFiles << /Names [(a) 10 0 R (b) 11 0 R] >> >> >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Annots [8 0 R 9 0 R] /Resources << "
        b"/Font << /F1 5 0 R >> /XObject << /Im#ff 7 0 R >> >> >>",
        stream(b"/P#ff << /MCID 0 >> BDC BT /F1 12 Tf 20 150 Td (Hello wor~ld) Tj ET EMC"),
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Caf#e9Sans /ToUnicode 6 0 R >>",
        stream(b"1 begincodespacerange <00> <FF> endcodespacerange 1 beginbfchar <7E> <0001> endbfchar"),
        stream(b"\x7f", b"/Type /XObject /Subtype /Image /Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /Odd#ff"),
        b"<< /Type /Annot /Subtype /Widget /FT /Ch#ff /T (field) /V /On#ff /Rect [10 10 30 30] /P 3 0 R >>",
        b"<< /Type /Annot /Subtype /Li#ff /Contents (note) /Rect [40 10 60 30] >>",
        b"<< /Type /Filespec /F (plain.txt) /UF " + utf16("r\u00e9sum\u00e9 \u4e2d.txt") + b" /EF << /F 12 0 R >> >>",
        b"<< /Type /Filespec /F (caf\xe9 \x8dx\x8e.txt) /EF << /F 12 0 R >> >>",
        stream(b"attached", b"/Type /EmbeddedFile /Subtype /text#ff"),
        b"<< /Type /StructTreeRoot /K 14 0 R >>",
        b"<< /Type /StructElem /S /P#ff /P 13 0 R /Pg 3 0 R /K 0 >>",
    ]
    out = bytearray(b"%PDF-1.7\n")
    offsets = []
    for number, body in enumerate(objects, 1):
        offsets.append(len(out))
        out += b"%d 0 obj\n%s\nendobj\n" % (number, body)
    xref = len(out)
    out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
    out += b"".join(b"%010d 00000 n \n" % offset for offset in offsets)
    out += b"trailer << /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, xref)
    return bytes(out)


if __name__ == "__main__":
    Path(__file__).with_name("odd_names.pdf").write_bytes(make_pdf())
