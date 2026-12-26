#!/usr/bin/env python3
"""Write redact_traces.pdf: a document that repeats the words under a box everywhere a PDF can.

What must go with the box on page 1 (over the word ZQTEXT) begins with ZQ, and what must stay with KEEP. Every stream
that must go has a name with ZQ in its dictionary too, so that the structure of the output shows whether it is there.
Page 2 has no box and shares its resources and one form field with page 1."""

from pathlib import Path

OUT = Path(__file__).resolve().parent / "redact_traces.pdf"

PAGE_1 = """/H1 << /MCID 0 >> BDC BT /F1 12 Tf 72 700 Td (ZQTEXT KEEPAFTER) Tj ET EMC
/P << /MCID 1 >> BDC BT /F1 12 Tf 72 660 Td (KEEPLINE) Tj ET EMC
/Span /ZQProperties BDC BT /F1 12 Tf 72 702 Td (ZQTEXT) Tj ET EMC
/ZQForm Do
"""
PAGE_2 = """/P << /MCID 0 >> BDC BT /F1 12 Tf 72 700 Td (KEEPPAGE) Tj ET EMC
/Shared Do
"""


def stream(dictionary: str, body: str) -> str:
    return f"<< {dictionary} /Length {len(body)} >>\nstream\n{body}\nendstream"


def form(name: str, body: str) -> str:
    return stream(
        f"/Type /XObject /Subtype /Form /Name /{name} /BBox [0 0 100 20] /Resources << /Font << /F1 7 0 R >> >>",
        f"BT /F1 10 Tf 2 4 Td ({body}) Tj ET",
    )


OBJECTS = {
    1: """<< /Type /Catalog /Pages 2 0 R /Outlines 20 0 R /Names << /Dests 22 0 R /EmbeddedFiles 23 0 R /JavaScript 25 0 R >>
/AcroForm 30 0 R /StructTreeRoot 50 0 R /MarkInfo << /Marked true >> /Lang (en) /Metadata 24 0 R
/PageLabels << /Nums [0 << /P (ZQ-) /S /D >>] >> /OCProperties << /OCGs [26 0 R] /D << /Name (ZQ) /OFF [26 0 R]
/Order [(ZQ) 26 0 R] >> >> /PieceInfo << /App << /Private (ZQCATALOG) >> >> >>""",
    2: "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 612 792] /Rotate 180 /Resources 5 0 R /ZQPages (ZQ) >>",
    3: """<< /Type /Page /Parent 2 0 R /Contents 8 0 R /StructParents 0 /Metadata 24 0 R
/Annots [31 0 R 33 0 R 40 0 R 41 0 R 42 0 R 43 0 R 44 0 R 45 0 R 46 0 R 47 0 R] >>""",
    4: """<< /Type /Page /Parent 2 0 R /Contents 9 0 R /StructParents 1 /PieceInfo << /App << /Private (ZQPIECE) >> >>
/Annots [32 0 R 34 0 R 35 0 R 48 0 R 49 0 R 37 0 R 38 0 R] >>""",
    5: """<< /Font << /F1 7 0 R >> /XObject << /ZQForm 10 0 R /Shared 11 0 R >>
/Properties << /ZQProperties << /ActualText (ZQTEXT) >> >> >>""",
    7: "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
    8: stream("", PAGE_1),
    9: stream("", PAGE_2),
    10: form("ZQForm", "KEEPFORM").replace(
        "/BBox", "/PieceInfo << /App << /Private (ZQFORM) >> >> /Matrix [1 0 0 1 72 500] /BBox"
    ),
    11: form("KEEPShared", "KEEPSHARED").replace("/BBox", "/Metadata 24 0 R /Matrix [1 0 0 1 72 500] /OC 26 0 R /BBox"),
    20: "<< /Type /Outlines /First 21 0 R /Last 21 0 R /Count 1 >>",
    21: "<< /Title (ZQTITLE) /Parent 20 0 R /Dest [3 0 R /Fit] >>",
    22: "<< /Names [(ZQDEST) [3 0 R /XYZ 0 700 0]] >>",
    23: "<< /Names [(ZQFILE) << /Type /Filespec /F (ZQ.txt) /EF << /F 24 0 R >> >>] >>",
    24: stream("/Name /ZQStream", "ZQMETADATA"),
    25: "<< /Names [(ZQ) << /S /JavaScript /JS (ZQSCRIPT) >>] >>",
    26: "<< /Type /OCG /Name (ZQLAYER) >>",
    # ssn has a widget on each page; person is a group that keeps only one of its fields.
    30: """<< /Fields [36 0 R 39 0 R 35 0 R 48 0 R] /DA (/F1 10 Tf 0 g) /DR << /Font << /F1 7 0 R >> /XObject << /ZQ 10 0 R >> >>
/XFA [(ZQXFA) 24 0 R] /CO [36 0 R] /NeedAppearances false >>""",
    31: """<< /Type /Annot /Subtype /Widget /Parent 36 0 R /Rect [72 696 200 712] /P 3 0 R /F 4
/AP << /N 12 0 R >> >>""",
    32: """<< /Type /Annot /Subtype /Widget /Parent 36 0 R /Rect [72 600 200 620] /P 4 0 R /F 4
/AP << /N 12 0 R >> >>""",
    12: form("ZQLook", "ZQVALUE"),
    36: "<< /FT /Tx /T (ssn) /V (ZQVALUE) /DV (ZQVALUE) /TU (ZQ) /Kids [31 0 R 32 0 R] >>",
    39: "<< /T (person) /TU (KEEPGROUP) /Kids [33 0 R 34 0 R] >>",
    33: """<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /V (KEEPNAME) /Parent 39 0 R /Rect [300 600 400 620]
/P 3 0 R /F 4 /AP << /N 13 0 R >> /AA << /F << /S /JavaScript /JS (ZQFORMAT) >> >> >>""",
    34: """<< /Type /Annot /Subtype /Widget /FT /Tx /T (city) /V (KEEPCITY) /Parent 39 0 R /Rect [72 560 200 580]
/P 4 0 R /F 4 /AP << /N 13 0 R >> >>""",
    13: form("KEEPLook", "KEEPLOOK"),
    35: """<< /Type /Annot /Subtype /Widget /FT /Tx /T (hidden) /V (ZQHIDDEN) /Rect [72 520 200 540] /P 4 0 R /F 2 >>""",
    48: """<< /Type /Annot /Subtype /Widget /FT /Tx /T (ssn) /V (ZQVALUE) /Rect [72 480 200 500] /P 4 0 R /F 4 >>""",
    # A link over two lines, of which the box touches one.
    40: "<< /Type /Annot /Subtype /Link /Rect [72 696 120 712] /A << /S /URI /URI (https://example.com/ZQLINK) >> >>",
    41: "<< /Type /Annot /Subtype /Link /Rect [72 676 120 692] /A << /S /URI /URI (https://example.com/ZQLINK) >> >>",
    42: "<< /Type /Annot /Subtype /Link /Rect [72 656 120 672] /A << /S /URI /URI (https://example.com/KEEPLINK) >> >>",
    43: "<< /Type /Annot /Subtype /Highlight /Rect [72 696 120 712] /QuadPoints [72 712 120 712 72 696 120 696] "
    "/Contents (ZQCOMMENT) /Popup 44 0 R >>",
    44: "<< /Type /Annot /Subtype /Popup /Rect [400 100 500 200] /Parent 43 0 R /Contents (ZQPOPUP) >>",
    45: "<< /Type /Annot /Subtype /Text /Rect [500 500 520 520] /IRT 43 0 R /F 30 /Contents (ZQREPLY) >>",
    46: "<< /Type /Annot /Subtype /Text /Rect [500 400 520 420] /Contents (KEEPCOMMENT) /Popup 47 0 R >>",
    47: "<< /Type /Annot /Subtype /Popup /Rect [400 300 500 400] /Parent 46 0 R >>",
    49: "<< /Type /Annot /Subtype /Link /Rect [72 696 120 712] /StructParent 2 /A << /S /GoTo /D (ZQDEST) >> >>",
    37: "<< /Type /Annot /Subtype /Text /Rect [500 400 520 420] /Contents (KEEPNOTE) >>",
    38: "<< /Type /Annot /Subtype /Link /Rect [72 400 120 420] /A << /S /JavaScript /JS (ZQSCRIPT) >> >>",
    50: """<< /Type /StructTreeRoot /K 51 0 R /ParentTree << /Nums [0 [52 0 R 53 0 R] 1 [54 0 R] 2 55 0 R] >>
/ParentTreeNextKey 3 /RoleMap << /Kop /H1 >> >>""",
    51: "<< /Type /StructElem /S /Document /P 50 0 R /T (ZQDOCUMENT) /K [52 0 R 53 0 R 54 0 R 55 0 R] >>",
    52: "<< /Type /StructElem /S /Kop /P 51 0 R /Pg 3 0 R /ActualText (ZQACTUAL) /Alt (ZQALT) /K 0 >>",
    53: "<< /Type /StructElem /S /P /P 51 0 R /Pg 3 0 R /K [1] >>",
    54: "<< /Type /StructElem /S /P /P 51 0 R /Pg 4 0 R /ActualText (KEEPACTUAL) /K [<< /Type /MCR /MCID 0 /Pg 4 0 R >>] >>",
    55: "<< /Type /StructElem /S /Link /P 51 0 R /Pg 4 0 R /K << /Type /OBJR /Obj 49 0 R >> >>",
    56: "<< /Title (ZQINFO) >>",
}


def write(objects: dict[int, str], path: Path) -> None:
    output = b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n"
    table = b""
    for number in range(1, max(objects) + 1):
        if number in objects:
            table += f"{len(output):010d} 00000 n \n".encode("ascii")
            output += f"{number} 0 obj\n{objects[number]}\nendobj\n".encode("ascii")
        else:
            table += b"0000000000 00000 f \n"
    size = max(objects) + 1
    info = " /Info 56 0 R" if 56 in objects else ""
    xref = len(output)
    output += f"xref\n0 {size}\n0000000000 65535 f \n".encode("ascii") + table
    output += f"trailer\n<< /Size {size} /Root 1 0 R{info} >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
    path.write_bytes(output)


if __name__ == "__main__":
    write(OBJECTS, OUT)
