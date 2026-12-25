#!/usr/bin/env python3
"""Write linked.pdf: four pages with everything that a catalog can say about them.

Bookmarks, links, page labels, form fields across pages, tags, a hidden layer, an attachment, a named destination, and
one list of resources for all pages. For the tests of pdf_merge, pdf_pages and pdf_split.
"""

from pathlib import Path


def stream(body, extra=""):
    data = body.encode("latin-1")
    return f"<< /Length {len(data)} {extra} >>\nstream\n".encode() + data + b"\nendstream"


def make_pdf():
    objects = {}
    pages = [10, 11, 12, 13]
    objects[
        1
    ] = """<< /Type /Catalog /Pages 2 0 R /Outlines 20 0 R /PageLabels << /Nums [0 << /S /r >> 2 << /S /D /P (A-) >>] >>
/Names << /Dests << /Names [(chapter) [12 0 R /XYZ 0 700 0]] >> /EmbeddedFiles << /Names [(data.csv) 30 0 R] >> >>
/AcroForm 40 0 R /StructTreeRoot 60 0 R /MarkInfo << /Marked true >> /Lang (en-US) /PageMode /UseOutlines
/OCProperties << /OCGs [35 0 R] /D << /OFF [35 0 R] /Order [35 0 R] >> >> /OpenAction [12 0 R /Fit] >>"""
    objects[2] = (
        "<< /Type /Pages /Kids [10 0 R 11 0 R 12 0 R 13 0 R] /Count 4 /MediaBox [0 0 300 200] /Resources 3 0 R >>"
    )
    objects[3] = "<< /Font << /F1 4 0 R /F2 5 0 R >> /Properties << /L1 35 0 R >> /XObject << /Im4 6 0 R >> >>"
    objects[4] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"
    objects[5] = "<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>"
    # Only page 4 shows this picture.
    objects[6] = stream(
        "abc" * 20000,
        "/Type /XObject /Subtype /Image /Width 200 /Height 100 /ColorSpace /DeviceRGB /BitsPerComponent 8",
    )
    annotations = {
        1: "[50 0 R 51 0 R 52 0 R]",
        2: "[41 0 R 43 0 R 45 0 R]",
        3: "[53 0 R]",
        4: "[42 0 R 46 0 R]",
    }
    for i, number in enumerate(pages, 1):
        content = f"/P << /MCID 0 >> BDC BT /F1 12 Tf 20 150 Td (Page number {i}) Tj ET EMC\n"
        if i == 1:
            content += "/OC /L1 BDC BT /F1 12 Tf 20 120 Td (Hidden layer) Tj ET EMC\n"
        if i == 2:
            content += "/TD << /MCID 1 >> BDC BT /F1 12 Tf 120 120 Td (second cell) Tj ET EMC\n"
        if i == 4:
            content += "q 40 0 0 20 20 20 cm /Im4 Do Q\n"
        objects[number] = (
            f"<< /Type /Page /Parent 2 0 R /Contents {number + 4} 0 R /Annots {annotations[i]} /StructParents {i - 1} >>"
        )
        objects[number + 4] = stream(content)

    objects[20] = "<< /Type /Outlines /First 21 0 R /Last 24 0 R /Count 3 >>"
    objects[21] = (
        "<< /Title (Part one) /Parent 20 0 R /Dest [10 0 R /Fit] /First 22 0 R /Last 23 0 R /Count -2 /Next 24 0 R >>"
    )
    objects[22] = "<< /Title (Section two) /Parent 21 0 R /A << /S /GoTo /D [11 0 R /Fit] >> /Next 23 0 R >>"
    objects[23] = "<< /Title (Section three) /Parent 21 0 R /Dest (chapter) /Prev 22 0 R >>"
    objects[24] = "<< /Title (Part four) /Parent 20 0 R /Dest [13 0 R /Fit] /Prev 21 0 R >>"

    objects[30] = "<< /Type /Filespec /F (data.csv) /UF (data.csv) /EF << /F 31 0 R >> >>"
    objects[31] = stream("a,b\n1,2\n", "/Type /EmbeddedFile")
    objects[35] = "<< /Type /OCG /Name (Draft notes) >>"

    # "person" has fields on pages 2 and 4, and the buttons of "plan" are on both.
    objects[40] = (
        "<< /Fields [44 0 R 47 0 R 45 0 R] /DA (/Helv 0 Tf 0 g) /DR << /Font << /Helv 4 0 R >> >> /CO [42 0 R 45 0 R] >>"
    )
    widget = "/Type /Annot /Subtype /Widget /F 4"
    objects[41] = f"<< {widget} /Rect [20 80 120 95] /Parent 44 0 R /FT /Tx /T (name) /V (Ada) /P 11 0 R >>"
    objects[42] = f"<< {widget} /Rect [20 80 120 95] /Parent 44 0 R /FT /Tx /T (city) /V (London) /P 13 0 R >>"
    objects[44] = "<< /T (person) /Kids [41 0 R 42 0 R] >>"
    objects[45] = f"<< {widget} /Rect [20 60 120 75] /FT /Tx /T (note) /V (none) /P 11 0 R >>"
    objects[47] = "<< /FT /Btn /Ff 49152 /T (plan) /V /basic /Kids [43 0 R 46 0 R] >>"
    objects[48] = stream("0 0 10 10 re S", "/Type /XObject /Subtype /Form /BBox [0 0 10 10]")
    for number, state, page in ((43, "basic", 11), (46, "full", 13)):
        shown = "basic" if state == "basic" else "Off"
        objects[number] = (
            f"<< {widget} /Rect [150 80 160 90] /Parent 47 0 R /P {page} 0 R /AS /{shown} "
            f"/AP << /N << /{state} 48 0 R /Off 48 0 R >> >> >>"
        )

    link = "/Type /Annot /Subtype /Link /Border [0 0 0]"
    objects[50] = f"<< {link} /Rect [20 20 60 30] /Dest [11 0 R /Fit] /StructParent 4 >>"
    objects[51] = f"<< {link} /Rect [70 20 110 30] /A << /S /GoTo /D (chapter) >> >>"
    objects[52] = f"<< {link} /Rect [120 20 160 30] /A << /S /URI /URI (https://example.com) >> >>"
    objects[53] = f"<< {link} /Rect [20 20 60 30] /Dest [13 0 R /Fit] /StructParent 5 >>"

    objects[60] = (
        "<< /Type /StructTreeRoot /K 61 0 R /ParentTree 80 0 R /ParentTreeNextKey 6 /RoleMap << /Body /P >> >>"
    )
    objects[61] = "<< /Type /StructElem /S /Document /P 60 0 R /K [62 0 R 63 0 R 67 0 R 68 0 R] >>"
    objects[62] = "<< /S /Body /P 61 0 R /Pg 10 0 R /K [0 << /Type /OBJR /Obj 50 0 R >>] >>"
    objects[63] = "<< /S /Table /P 61 0 R /K [64 0 R] >>"
    objects[64] = "<< /S /TR /P 63 0 R /K [65 0 R 66 0 R] >>"
    objects[65] = "<< /S /TD /P 64 0 R >>"
    objects[66] = "<< /S /TD /P 64 0 R /Pg 11 0 R /K [0 1] >>"
    objects[67] = "<< /S /Body /P 61 0 R /Pg 12 0 R /K [0 << /Type /OBJR /Obj 53 0 R >>] >>"
    objects[68] = "<< /S /Body /P 61 0 R /K << /Type /MCR /Pg 13 0 R /MCID 0 >> >>"
    objects[80] = "<< /Nums [0 [62 0 R] 1 [66 0 R 66 0 R] 2 [67 0 R] 3 [68 0 R] 4 62 0 R 5 67 0 R] >>"
    objects[90] = "<< /Title (Linked) /Author (Ada) >>"

    output = bytearray(b"%PDF-1.6\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for number, body in sorted(objects.items()):
        offsets[number] = len(output)
        output += f"{number} 0 obj\n".encode() + (body if isinstance(body, bytes) else body.encode()) + b"\nendobj\n"
    start = len(output)
    size = max(objects) + 1
    output += f"xref\n0 {size}\n0000000000 65535 f \n".encode()
    for number in range(1, size):
        output += f"{offsets[number]:010d} 00000 n \n".encode() if number in offsets else b"0000000000 00001 f \n"
    output += f"trailer\n<< /Size {size} /Root 1 0 R /Info 90 0 R >>\nstartxref\n{start}\n%%EOF\n".encode()
    Path(__file__).with_name("linked.pdf").write_bytes(output)


if __name__ == "__main__":
    make_pdf()
