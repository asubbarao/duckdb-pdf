#!/usr/bin/env python3
"""Write altered_form.pdf: a signed claim form that somebody changed afterwards.

The first revision holds the amount 1,000.00 and a signature; the signature is empty, since only its place matters.
The second one is appended: it raises the amount, names another author, adds a comment and drops an attachment note."""

from pathlib import Path

HERE = Path(__file__).resolve().parent

FIRST = {
    1: "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R 5 0 R] /SigFlags 3 >> >>",
    2: "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    3: "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Resources << >> /Annots [4 0 R 5 0 R 8 0 R] >>",
    4: "<< /Type /Annot /Subtype /Widget /FT /Tx /T (amount) /V (1,000.00) /F 4 /Rect [50 100 150 120] /P 3 0 R >>",
    5: "<< /Type /Annot /Subtype /Widget /FT /Sig /T (Adjuster) /V 6 0 R /F 132 /Rect [0 0 0 0] /P 3 0 R >>",
    6: "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /ByteRange [0 0 0 0] /Contents <00> >>",
    7: "<< /Title (Claim 4711) /Author (A. Adjuster) >>",
    8: "<< /Type /Annot /Subtype /Text /Contents (Receipts attached) /Rect [10 10 30 30] /P 3 0 R >>",
}
SECOND = {
    3: "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Resources << >> /Annots [4 0 R 5 0 R 9 0 R] >>",
    4: "<< /Type /Annot /Subtype /Widget /FT /Tx /T (amount) /V (9,000.00) /F 4 /Rect [50 100 150 120] /P 3 0 R >>",
    7: "<< /Title (Claim 4711) /Author (Someone Else) >>",
    9: "<< /Type /Annot /Subtype /Text /Contents (Approved) /Rect [40 10 60 30] /P 3 0 R >>",
}


def main() -> None:
    output = b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n"
    previous = None
    for objects, freed in ((FIRST, []), (SECOND, [8])):
        entries = {number: b"0000000000 00001 f \n" for number in freed}
        for number, body in objects.items():
            entries[number] = f"{len(output):010d} 00000 n \n".encode("ascii")
            output += f"{number} 0 obj\n{body}\nendobj\n".encode("ascii")
        xref = len(output)
        output += b"xref\n0 1\n0000000000 65535 f \n"
        for number in sorted(entries):
            output += f"{number} 1\n".encode("ascii") + entries[number]
        before = "" if previous is None else f" /Prev {previous}"
        output += f"trailer\n<< /Size 10 /Root 1 0 R /Info 7 0 R{before} >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
        previous = xref
    (HERE / "altered_form.pdf").write_bytes(output)


if __name__ == "__main__":
    main()
