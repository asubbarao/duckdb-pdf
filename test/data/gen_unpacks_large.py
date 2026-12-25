"""Writes unpacks_large.pdf: 4 KB, with page content and XMP that each unpack to 1.2 GB.

Deflate packs at most 1:1000, so both are packed twice. The content starts with a line of text.
"""

import os
import zlib

SIZE_MB = 1200
FILTER = b"/Filter [/FlateDecode /FlateDecode]"


def packed_twice(start):
    packer = zlib.compressobj(9)
    once = packer.compress(start)
    for _ in range(SIZE_MB):
        once += packer.compress(b" " * (1 << 20))
    return zlib.compress(once + packer.flush(), 9)


def stream(entries, data):
    return b"<< %s /Length %d >>\nstream\n%s\nendstream" % (entries, len(data), data)


objects = [
    b"<< /Type /Catalog /Pages 2 0 R /Metadata 6 0 R >>",
    b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
    b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R "
    b"/Resources << /Font << /F1 5 0 R >> >> >>",
    stream(FILTER, packed_twice(b"BT /F1 12 Tf 72 700 Td (Hello) Tj ET\n")),
    b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    stream(b"/Type /Metadata /Subtype /XML " + FILTER, packed_twice(b"")),
]
out = b"%PDF-1.7\n"
offsets = []
for number, body in enumerate(objects, 1):
    offsets.append(len(out))
    out += b"%d 0 obj\n%s\nendobj\n" % (number, body)
start = len(out)
out += b"xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)
out += b"".join(b"%010d 00000 n \n" % offset for offset in offsets)
out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, start)
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "unpacks_large.pdf"), "wb") as file:
    file.write(out)
