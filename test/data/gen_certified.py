#!/usr/bin/env python3
"""Write certified_final.pdf and certified_lock.pdf: signatures with rules for what may follow them.

The first certifies the document and allows no change, the second locks the field Approval. pdf_sign has to read the
rules only, so the signatures themselves are empty."""

from pathlib import Path

HERE = Path(__file__).resolve().parent


def write(name: str, method: str, rule: str, perms: str) -> None:
    objects = [
        f"<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] /SigFlags 3 >> {perms} >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
        "<< /Type /Annot /Subtype /Widget /FT /Sig /T (Author) /V 5 0 R /F 132 /Rect [0 0 0 0] /P 3 0 R >>",
        "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /ByteRange [0 0 0 0] /Contents <00> "
        f"/Reference [<< /Type /SigRef /TransformMethod /{method} /TransformParams << /Type /TransformParams {rule} >> >>] >>",
    ]
    output = b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n"
    table = b"0000000000 65535 f \n"
    for number, body in enumerate(objects, 1):
        table += f"{len(output):010d} 00000 n \n".encode("ascii")
        output += f"{number} 0 obj\n{body}\nendobj\n".encode("ascii")
    size = len(objects) + 1
    xref = len(output)
    output += f"xref\n0 {size}\n".encode("ascii") + table
    output += f"trailer\n<< /Size {size} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n".encode("ascii")
    (HERE / name).write_bytes(output)


if __name__ == "__main__":
    write("certified_final.pdf", "DocMDP", "/V /1.2 /P 1", "/Perms << /DocMDP 5 0 R >>")
    write("certified_lock.pdf", "FieldMDP", "/V /1.2 /Action /Include /Fields [(Approval)]", "")
