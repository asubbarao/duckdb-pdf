#!/usr/bin/env python3
"""no_pages.pdf: a document that opens, but whose only page is missing from the file."""
import os

OBJECTS = [
    b"<< /Type /Catalog /Pages 2 0 R >>",
    b"<< /Type /Pages /Kids [9 0 R] /Count 1 >>",
]

out = b"%PDF-1.4\n"
offsets = []
for number, body in enumerate(OBJECTS, 1):
    offsets.append(len(out))
    out += b"%d 0 obj\n%s\nendobj\n" % (number, body)
xref = len(out)
out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(OBJECTS) + 1)
out += b"".join(b"%010d 00000 n \n" % offset for offset in offsets)
out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(OBJECTS) + 1, xref)

with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "no_pages.pdf"), "wb") as f:
    f.write(out)
