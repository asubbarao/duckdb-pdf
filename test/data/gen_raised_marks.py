"""Writes raised_marks.pdf: a table with a raised footnote mark inside and one before a row, and a headline beside small rows."""

import sys


def text(x, y, size, words):
    return "BT /F %g Tf %g %g Td (%s) Tj ET" % (size, x, y, words)


rows = [["January", "--", "32,071", "15,713"], ["February", "10,790", "27,588", "10,326"], ["March", "9,204", "31,610", "20,017"]]
content = [text(60 + 90 * i, 300 - 13.2 * j, 8, cell) for j, row in enumerate(rows) for i, cell in enumerate(row)]
content.append(text(163, 303, 5, "1"))  # behind the "--" of January
content.append(text(56, 276.6, 5, "2"))  # before March
content += [text(60, 180, 30, "Headline"), text(260, 188, 8, "first small row"), text(260, 177, 8, "second small row")]
stream = "\n".join(content)
objects = [
    "<< /Type /Catalog /Pages 2 0 R >>",
    "<< /Type /Pages /Count 1 /Kids [5 0 R] >>",
    "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
    "<< /Length %d >>\nstream\n%s\nendstream" % (len(stream), stream),
    "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 420 360] /Contents 4 0 R /Resources << /Font << /F 3 0 R >> >> >>",
]
out, offsets = b"%PDF-1.4\n", []
for number, body in enumerate(objects, 1):
    offsets.append(len(out))
    out += ("%d 0 obj\n%s\nendobj\n" % (number, body)).encode()
start = len(out)
out += ("xref\n0 %d\n0000000000 65535 f \n" % (len(objects) + 1)).encode()
out += "".join("%010d 00000 n \n" % offset for offset in offsets).encode()
out += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (len(objects) + 1, start)).encode()
open(sys.argv[1] if len(sys.argv) > 1 else "raised_marks.pdf", "wb").write(out)
