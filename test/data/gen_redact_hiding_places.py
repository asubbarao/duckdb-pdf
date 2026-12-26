#!/usr/bin/env python3
"""Write redact_hiding_places.pdf: places for a removed word that redact_traces.pdf does not have.

As there, what must go with the box on page 1 (over the word ZQTEXT) has ZQ in it, and what must stay has KEEP. The
words stand between others in one array of strings and distances, so that a wrong distance moves what stays."""

from pathlib import Path

import gen_redact_traces
from gen_redact_traces import form, stream

OUT = Path(__file__).resolve().parent / "redact_hiding_places.pdf"

PAGE_1 = """% ZQTEXT in a comment
q /GS gs
(ZQTEXT) 0 G
/P << /MCID 0 /ActualText (ZQTEXT) >> BDC
/Span << /E (ZQTEXT) >> BDC BT /F1 12 Tf 72 700 Td [ (KEEPONE ) -500 (ZQTEXT) -250 ( KEEPTWO) -1000 (KEEPTHREE) ] TJ ET EMC
EMC
Q
/Span << /ActualText (ZQTEXT) >> DP
/P << /MCID 1 >> BDC BT /F1 12 Tf 72 660 Td [ (KEEP) -100 (FOUR) ] TJ ET EMC
q /Plain Do Q
q 9 0 0 9 300 500 cm BI /W 1 /H 1 /BPC 8 /CS [/Indexed /RGB 0 (\\377\\000\\000)] ID \x00 EI Q
(ZQTEXT)
"""
PAGE_2 = """/P << /MCID 0 >> BDC BT /F1 12 Tf 72 700 Td (KEEPPAGE) Tj ET EMC
q /Plain Do Q
"""

LOOK = form("KEEPLook", "KEEPLOOK").replace(
    "/Font << /F1 7 0 R >>", "/Font << /F1 7 0 R >> /XObject << /ZQUnused 10 0 R >> /ZQKey (ZQ)"
)

OBJECTS = {
    1: """<< /Type /Catalog /Pages 2 0 R /AcroForm 30 0 R /StructTreeRoot 50 0 R /MarkInfo << /Marked true /ZQ (ZQ) >>
/OCProperties << /OCGs [26 0 R] /D << /BaseState /ON /Order [26 0 R] /Name (ZQ) >> /Configs [<< /Name (ZQ) >>] >> >>""",
    2: "<< /Type /Pages /Kids [6 0 R] /Count 2 /MediaBox [0 0 612 792] >>",
    6: "<< /Type /Pages /Parent 2 0 R /Kids [3 0 R 4 0 R] /Count 2 /Resources 5 0 R /ZQ (ZQGROUP) >>",
    3: "<< /Type /Page /Parent 6 0 R /Contents 8 0 R /StructParents 0 /Annots [40 0 R 44 0 R] >>",
    4: "<< /Type /Page /Parent 6 0 R /Contents 9 0 R /StructParents 1 /Annots [31 0 R 41 0 R 42 0 R 43 0 R 45 0 R] >>",
    5: """<< /Font << /F1 7 0 R /ZQFont 14 0 R >> /XObject << /Plain 11 0 R /ZQForm 10 0 R >>
/ExtGState << /GS << /LW 1 >> /ZQState << /SMask << /S /Alpha /G 10 0 R >> >> >> >>""",
    7: "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
    8: stream("", PAGE_1),
    9: stream("", PAGE_2),
    10: form("ZQForm", "ZQTEXT"),
    # Without resources of its own, it draws with those of the page.
    11: stream(
        "/Type /XObject /Subtype /Form /BBox [0 0 200 20] /Matrix [1 0 0 1 72 500]",
        "BT /F1 10 Tf 2 4 Td (KEEPSHARED) Tj ET",
    ),
    # The letters of this font are drawings, here of the removed word.
    14: """<< /Type /Font /Subtype /Type3 /FontBBox [0 0 10 10] /FontMatrix [0.1 0 0 0.1 0 0] /FirstChar 90 /LastChar 90
/Widths [10] /Encoding << /Type /Encoding /Differences [90 /ZQGlyph] >> /CharProcs << /ZQGlyph 15 0 R >>
/Resources << /Font << /F1 7 0 R >> >> >>""",
    15: stream("/Name /ZQGlyphStream", "10 0 d0 BT /F1 5 Tf (ZQTEXT) Tj ET"),
    26: """<< /Type /OCG /Name (ZQLAYER) /ZQ (ZQ)
/Usage << /CreatorInfo << /Creator (ZQ) /Subtype /Artwork >> /View << /ViewState /ON >> >> >>""",
    30: """<< /Fields [31 0 R] /DA (/F1 10 Tf 0 g)
/DR << /Font << /F1 7 0 R /ZQFont 14 0 R >> /Encoding << /KEEPEncoding << /Type /Encoding >> >> >> >>""",
    # A check box has a look for each state.
    31: """<< /Type /Annot /Subtype /Widget /FT /Btn /T (KEEPBOX) /V /Yes /AS /Yes /Rect [300 600 320 620] /P 4 0 R /F 4
/AP << /N << /Yes 32 0 R /Off 33 0 R >> >> >>""",
    32: LOOK,
    33: LOOK,
    40: "<< /Type /Annot /Subtype /Highlight /Rect [72 656 100 672] /QuadPoints [72 672 180 712 72 656 180 696] "
    "/P 3 0 R /Contents (ZQPASSAGE) >>",
    # Links to the page with the box, by a place on it.
    41: "<< /Type /Annot /Subtype /Link /Rect [72 400 120 420] /P 4 0 R /Dest [3 0 R /XYZ 72 712 0] >>",
    42: """<< /Type /Annot /Subtype /Link /Rect [72 380 120 400] /P 4 0 R
/A << /S /URI /URI (https://example.com/KEEPLINK) /ZQ (ZQ) /Next << /S /JavaScript /JS (ZQSCRIPT) >> >> >>""",
    # The window of a comment that is not there.
    43: "<< /Type /Annot /Subtype /Text /Rect [500 400 520 420] /P 4 0 R /Contents (KEEPNOTE) /Popup 46 0 R >>",
    44: "<< /Type /Annot /Subtype /Text /Rect [500 400 500 400] /P 3 0 R /Contents (ZQINVISIBLE) >>",
    45: "<< /Type /Annot /Subtype /FileAttachment /Rect [500 300 520 320] /P 4 0 R /Contents (ZQATTACHED) >>",
    46: "<< /Type /Annot /Subtype /Popup /Rect [400 100 500 200] /Contents (ZQWINDOW) >>",
    50: """<< /Type /StructTreeRoot /K [51 0 R] /ParentTree << /Nums [0 [52 0 R 53 0 R] 1 [54 0 R]] >>
/IDTree << /Names [(ZQID) 52 0 R (KEEPID) 54 0 R] >> /ClassMap << /ZQ << /O /ZQ >> >>
/Namespaces [<< /Type /Namespace /NS (http://example.com/KEEPNS) /ZQ (ZQ) >>] >>""",
    51: "<< /Type /StructElem /S /Document /P 50 0 R /K [52 0 R 53 0 R 54 0 R] >>",
    52: """<< /Type /StructElem /S /P /P 51 0 R /Pg 3 0 R /ID (ZQID) /T (ZQ) /E (ZQ) /A << /O /ZQ /ZQ (ZQ) >>
/K << /Type /MCR /MCID 0 /ZQ (ZQ) >> >>""",
    53: "<< /Type /StructElem /S /P /P 51 0 R /Pg 3 0 R /K << /Type /MCR /MCID 1 /Pg 3 0 R /ZQ (ZQ) >> >>",
    54: "<< /Type /StructElem /S /P /P 51 0 R /Pg 4 0 R /ID (KEEPID) /Alt (KEEPALT) /K << /Type /MCR /MCID 0 /ZQ (ZQ) >> >>",
}

if __name__ == "__main__":
    gen_redact_traces.write(OBJECTS, OUT)
