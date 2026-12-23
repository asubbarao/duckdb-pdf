#!/usr/bin/env python3
"""Write redact_text.pdf: text drawn in every way pdf_redact(method := 'text') must follow.

Page 1 draws words with all four text operators, inside a form, and with the words for
screen readers beside them. Page 2 has a picture under one line. The words to take out
all begin with ZQ."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE / "redact_text.pdf"

PAGE_1 = """q Q q
BT /F1 12 Tf 14 TL 72 720 Td (Name ZQONE stays) Tj
[(Ker) 120 (ned ZQ) -80 (TWO ) 30 (stays)] TJ
(Next line ZQTHREE stays) '
2 0.5 (Spaced ZQFOUR stays) " 0 Tw 0 Tc ET
/Span << /ActualText (ZQFIVE spoken) >> BDC BT /F1 12 Tf 72 640 Td (Spoken ZQFIVE stays) Tj ET EMC
/Span << /ActualText (kept words) >> BDC BT /F1 12 Tf 72 620 Td (k3pt words) Tj ET EMC
/Fm1 Do
0.5 w 72 578 m 300 578 l S
"""
FORM = "BT /F1 12 Tf 0 0 Td (Formed ZQSIX stays) Tj ET"
PAGE_2 = "q 200 0 0 20 72 700 cm /Im1 Do Q BT /F1 12 Tf 72 705 Td (Over ZQSEVEN a picture) Tj ET"


def stream(dictionary: str, body: str) -> str:
    return f"<< {dictionary} /Length {len(body)} >>\nstream\n{body}\nendstream"


def make_pdf() -> None:
    page = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents {} 0 R /Resources 7 0 R >>"
    objects = [
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
        page.format(5),
        page.format(6),
        stream("", PAGE_1),
        stream("", PAGE_2),
        "<< /Font << /F1 8 0 R >> /XObject << /Fm1 9 0 R /Im1 10 0 R >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        # The form shares the page's resources, and so names itself.
        stream("/Type /XObject /Subtype /Form /BBox [0 -5 400 20] /Matrix [1 0 0 1 72 600] /Resources 7 0 R", FORM),
        stream(
            "/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray /BitsPerComponent 8 "
            "/Filter /ASCIIHexDecode",
            "DD>",
        ),
    ]
    output = b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n"
    offsets = []
    for object_id, body in enumerate(objects, 1):
        offsets.append(len(output))
        output += f"{object_id} 0 obj\n{body}\nendobj\n".encode("ascii")
    xref = len(output)
    output += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode("ascii")
    output += b"".join(f"{offset:010d} 00000 n \n".encode("ascii") for offset in offsets)
    output += f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
    OUT.write_bytes(output)


if __name__ == "__main__":
    make_pdf()
