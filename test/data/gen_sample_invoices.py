"""Made-up documents, each marked SAMPLE, and the truth about them (truth/*.csv), written before any reading.
Run: python gen/make_docs.py <folder>   needs reportlab, pillow, numpy, opencv, and pdftoppm on the path."""

import csv, os, random, subprocess, sys
from decimal import Decimal as D
import cv2, numpy as np
from PIL import Image
from reportlab.graphics.barcode import code128, qr
from reportlab.graphics.shapes import Drawing
from reportlab.graphics import renderPDF
from reportlab.lib.pagesizes import A4, letter
from reportlab.pdfgen import canvas

root = sys.argv[1]
docs = os.path.join(root, 'docs')
truth = os.path.join(root, 'truth')
os.makedirs(docs, exist_ok=True)
os.makedirs(truth, exist_ok=True)
heads, lines = [], []
q2 = lambda x: D(x).quantize(D('0.01'))


def money(x, eu=False, cur=''):
    s = f'{x:,.2f}'
    if eu:
        s = s.replace(',', '_').replace('.', ',').replace('_', '.')
    return cur + s


def finish(name, number, date, due, seller, buyer, items, taxrate, currency, discount=D(0)):
    sub = sum(q2(i[3] * i[4]) for i in items)
    tax = q2((sub - discount) * taxrate)
    total = sub - discount + tax
    heads.append([name, number, date, due, seller, buyer, currency, sub, discount, tax, total, len(items)])
    for n, i in enumerate(items, 1):
        lines.append([name, n, i[0], i[1], i[3], i[4], q2(i[3] * i[4])])
    return sub, tax, total


def right(c, x, y, s):
    c.drawRightString(x, y, s)


def inv_a():  # US, all lines ruled
    items = [
        ('HX-2040', 'Hex bolt M8 x 40, zinc', 'pc', 250, D('0.18')),
        ('WS-0800', 'Flat washer M8', 'pc', 500, D('0.04')),
        ('GL-NTR9', 'Nitrile gloves, size 9', 'box', 12, D('11.95')),
        ('CT-5L', 'Cutting oil, 5 L can', 'can', 4, D('38.50')),
        ('SB-115', 'Saw blade 115 mm', 'pc', 20, D('3.75')),
        ('FR-GRND', 'Freight, ground', '', 1, D('64.20')),
    ]
    sub, tax, total = finish(
        'inv_a',
        'INV-20931',
        '2026-11-03',
        '2026-12-03',
        'Harlow Fastener Supply',
        'Birch Street Machine Shop',
        items,
        D('0.0825'),
        'USD',
    )
    c = canvas.Canvas(f'{docs}/inv_a.pdf', pagesize=letter, invariant=1)
    c.setFont('Helvetica-Bold', 20)
    c.drawString(54, 730, 'INVOICE')
    c.setFont('Helvetica', 10)
    for i, s in enumerate(['Harlow Fastener Supply', '410 Foundry Road', 'Dayton, OH 45402']):
        c.drawString(54, 705 - 13 * i, s)
    for i, (a, b) in enumerate(
        [
            ('Invoice No.', 'INV-20931'),
            ('Invoice date', '11/03/2026'),
            ('Due date', '12/03/2026'),
            ('PO number', 'PO-7718'),
        ]
    ):
        c.drawString(360, 705 - 14 * i, a)
        right(c, 558, 705 - 14 * i, b)
    c.setFont('Helvetica-Bold', 10)
    c.drawString(54, 645, 'Bill to')
    c.setFont('Helvetica', 10)
    for i, s in enumerate(['Birch Street Machine Shop', '88 Birch Street', 'Springfield, OH 45503']):
        c.drawString(54, 631 - 13 * i, s)
    xs = [54, 124, 318, 372, 452, 558]
    y = 570
    h = 20
    c.setFont('Helvetica-Bold', 10)
    for x, t in zip(xs, ['Item', 'Description', 'Qty', 'Unit price', 'Amount']):
        c.drawString(x + 5, y + 6, t)
    c.setFont('Helvetica', 10)
    for n, i in enumerate(items, 1):
        yy = y - h * n
        c.drawString(xs[0] + 5, yy + 6, i[0])
        c.drawString(xs[1] + 5, yy + 6, i[1])
        right(c, xs[3] - 5, yy + 6, str(i[3]))
        right(c, xs[4] - 5, yy + 6, money(i[4]))
        right(c, xs[5] - 5, yy + 6, money(q2(i[3] * i[4])))
    bottom = y - h * len(items)
    for k in range(len(items) + 2):
        c.line(54, y + h - h * k, 558, y + h - h * k)
    for x in xs:
        c.line(x, y + h, x, bottom)
    for n, (a, b) in enumerate(
        [('Subtotal', money(sub)), ('Sales tax 8.25%', money(tax)), ('Total due', money(total, cur='$'))], 1
    ):
        c.setFont('Helvetica-Bold' if n == 3 else 'Helvetica', 10)
        c.drawString(372, bottom - 20 * n, a)
        right(c, 553, bottom - 20 * n, b)
    c.setFont('Helvetica', 8)
    c.drawString(54, 60, 'SAMPLE: made-up companies and amounts.')
    c.save()


def inv_b():  # European, no lines at all
    items = [
        ('10-114', 'Olivenöl extra, 5 l', 'Kan', 24, D('41.90')),
        ('10-220', 'Balsamico, 0,5 l', 'Fl', 60, D('6.35')),
        ('22-008', 'Parmesan, 24 Monate', 'kg', 35, D('18.40')),
        ('31-500', 'Hartweizennudeln, 500 g', 'Pk', 480, D('1.12')),
        ('40-071', 'Kapern in Salz, 1 kg', 'Gl', 18, D('14.75')),
        ('90-001', 'Versand', '', 1, D('89.00')),
    ]
    sub, tax, total = finish(
        'inv_b',
        'RE-2026-0417',
        '2026-10-21',
        '2026-11-20',
        'Feinkost Lindner GmbH',
        'Gasthaus Zur Mühle',
        items,
        D('0.07'),
        'EUR',
    )
    c = canvas.Canvas(f'{docs}/inv_b.pdf', pagesize=A4, invariant=1)
    c.setFont('Times-Bold', 18)
    c.drawString(60, 780, 'Feinkost Lindner GmbH')
    c.setFont('Times-Roman', 10)
    c.drawString(60, 764, 'Hafenstraße 12, 20457 Hamburg')
    for i, s in enumerate(['Gasthaus Zur Mühle', 'Mühlenweg 3', '24103 Kiel']):
        c.drawString(60, 715 - 13 * i, s)
    c.setFont('Times-Bold', 14)
    c.drawString(60, 650, 'Rechnung')
    c.setFont('Times-Roman', 10)
    for i, (a, b) in enumerate(
        [('Rechnungsnummer:', 'RE-2026-0417'), ('Rechnungsdatum:', '21.10.2026'), ('Fällig am:', '20.11.2026')]
    ):
        c.drawString(360, 676 - 13 * i, a)
        c.drawString(455, 676 - 13 * i, b)
    y = 610
    cols = [60, 115, 300, 360, 440, 535]
    c.setFont('Times-Bold', 10)
    c.drawString(60, y, 'Artikel')
    c.drawString(115, y, 'Bezeichnung')
    right(c, 330, y, 'Menge')
    c.drawString(345, y, 'Einheit')
    right(c, 450, y, 'Einzelpreis')
    right(c, 535, y, 'Betrag')
    c.setFont('Times-Roman', 10)
    for n, i in enumerate(items, 1):
        yy = y - 18 * n
        c.drawString(60, yy, i[0])
        c.drawString(115, yy, i[1])
        right(c, 330, yy, str(i[3]))
        c.drawString(345, yy, i[2])
        right(c, 450, yy, money(i[4], True))
        right(c, 535, yy, money(q2(i[3] * i[4]), True))
    yy = y - 18 * len(items) - 30
    for n, (a, b) in enumerate([('Nettobetrag', sub), ('USt. 7 %', tax), ('Rechnungsbetrag EUR', total)]):
        c.setFont('Times-Bold' if n == 2 else 'Times-Roman', 10)
        c.drawString(345, yy - 16 * n, a)
        right(c, 535, yy - 16 * n, money(b, True))
    c.setFont('Times-Roman', 8)
    c.drawString(60, 50, 'MUSTER: erfundene Firmen und Beträge (sample, made up).')
    c.save()


def inv_c():  # three pages, only lines across
    r = random.Random(7)
    things = [
        'Ballpoint pen blue',
        'Copy paper A4 500 sheets',
        'Stapler',
        'Staples 24/6',
        'Ring binder 50 mm',
        'Sticky notes',
        'Desk lamp',
        'USB cable 2 m',
        'Whiteboard marker',
        'Envelope C5',
        'Toner black',
        'Paper clips',
        'Notebook ruled',
        'Calculator',
        'Scissors 21 cm',
    ]
    items = [
        (f'OF{1000 + 7 * k}', f'{r.choice(things)}', 'pc', r.randint(1, 40), D(r.randint(45, 8999)) / 100)
        for k in range(74)
    ]
    sub, tax, total = finish(
        'inv_c',
        '8840127',
        '2026-09-30',
        '2026-10-30',
        'Ostrander Office Products',
        'Lakeview School District 9',
        items,
        D('0.06'),
        'USD',
    )
    c = canvas.Canvas(f'{docs}/inv_c.pdf', pagesize=letter, invariant=1)
    pages = [items[:30], items[30:64], items[64:]]
    n = 0
    for p, part in enumerate(pages, 1):
        c.setFont('Helvetica-Bold', 14)
        c.drawString(54, 745, 'Ostrander Office Products')
        c.setFont('Helvetica', 9)
        right(c, 558, 745, f'Page {p} of 3')
        right(c, 558, 731, 'Invoice 8840127')
        y = 700
        if p == 1:
            c.drawString(54, 725, 'Sold to: Lakeview School District 9')
            c.drawString(54, 712, 'Invoice date: September 30, 2026')
            c.drawString(300, 712, 'Payment due: October 30, 2026')
            y = 685
        c.setFont('Helvetica-Bold', 9)
        c.drawString(54, y, 'Line')
        c.drawString(90, y, 'Product')
        c.drawString(150, y, 'Description')
        right(c, 400, y, 'Qty')
        right(c, 480, y, 'Price')
        right(c, 558, y, 'Extended')
        c.line(54, y - 4, 558, y - 4)
        c.setFont('Helvetica', 9)
        for i in part:
            n += 1
            y -= 17
            c.drawString(54, y, str(n))
            c.drawString(90, y, i[0])
            c.drawString(150, y, i[1])
            right(c, 400, y, str(i[3]))
            right(c, 480, y, money(i[4]))
            right(c, 558, y, money(q2(i[3] * i[4])))
        c.line(54, y - 5, 558, y - 5)
        if p == 3:
            for k, (a, b) in enumerate([('Merchandise total', sub), ('Tax 6%', tax), ('Amount due', total)], 1):
                c.drawString(400, y - 5 - 16 * k, a)
                right(c, 558, y - 5 - 16 * k, money(b))
        else:
            c.drawString(54, y - 20, 'Continued on next page')
        c.setFont('Helvetica', 7)
        c.drawString(54, 40, 'SAMPLE: made-up companies and amounts.')
        c.showPage()
    c.save()


def inv_d():  # descriptions of two lines, a discount
    items = [
        ('P-100', ['Site survey and soil sampling,', 'four borings to 6 m'], 'lot', 1, D('4250.00')),
        ('P-210', ['Structural drawings for the retaining', 'wall, sheets S1 to S4'], 'sheet', 4, D('685.00')),
        ('P-330', ['Engineer on site, pour inspection', 'and compaction tests'], 'h', 18, D('145.00')),
        ('P-900', ['Printing and courier'], 'lot', 1, D('112.40')),
    ]
    flat = [(a, ' '.join(b), u, q, p) for a, b, u, q, p in items]
    sub, tax, total = finish(
        'inv_d',
        '26-1187',
        '2026-12-01',
        '2026-12-31',
        'Corvane Engineering LLC',
        'Tidewater Builders Inc.',
        flat,
        D('0'),
        'USD',
        D('500.00'),
    )
    c = canvas.Canvas(f'{docs}/inv_d.pdf', pagesize=letter, invariant=1)
    c.setFillGray(0.15)
    c.rect(0, 740, 612, 52, fill=1, stroke=0)
    c.setFillGray(1)
    c.setFont('Helvetica-Bold', 16)
    c.drawString(54, 760, 'Corvane Engineering LLC')
    right(c, 558, 760, 'INVOICE 26-1187')
    c.setFillGray(0)
    c.setFont('Helvetica', 10)
    c.drawString(54, 715, 'Client: Tidewater Builders Inc.')
    c.drawString(54, 701, 'Project: Harbor Lane retaining wall')
    c.drawString(380, 715, 'Date: Dec 1, 2026')
    c.drawString(380, 701, 'Due: Dec 31, 2026')
    y = 665
    c.setFillGray(0.85)
    c.rect(54, y - 6, 504, 20, fill=1, stroke=0)
    c.setFillGray(0)
    c.setFont('Helvetica-Bold', 10)
    c.drawString(60, y, 'Code')
    c.drawString(110, y, 'Service')
    right(c, 380, y, 'Quantity')
    right(c, 465, y, 'Rate')
    right(c, 552, y, 'Amount')
    c.setFont('Helvetica', 10)
    y -= 22
    for a, b, u, q, p in items:
        c.drawString(60, y, a)
        right(c, 380, y, f'{q} {u}')
        right(c, 465, y, money(p))
        right(c, 552, y, money(q2(q * p)))
        for k, t in enumerate(b):
            c.drawString(110, y - 12 * k, t)
        y -= 12 * len(b) + 10
    c.line(330, y, 558, y)
    for k, (a, b) in enumerate(
        [('Subtotal', money(sub)), ('Early payment discount', '-500.00'), ('Balance due', money(total, cur='$'))], 1
    ):
        c.drawString(330, y - 16 * k, a)
        right(c, 552, y - 16 * k, b)
    c.setFont('Helvetica', 8)
    c.drawString(54, 50, 'SAMPLE: made-up companies and amounts.')
    c.save()


def scan(name):  # as from an office scanner: 200 dpi grey, 1.3 degrees off, grain, soft, JPEG
    subprocess.run(['pdftoppm', '-r', '200', '-gray', '-png', f'{docs}/{name}.pdf', f'/tmp/{name}_p'], check=True)
    rng = np.random.default_rng(3)
    out = []
    for f in sorted(x for x in os.listdir('/tmp') if x.startswith(f'{name}_p') and x.endswith('.png')):
        g = cv2.imread('/tmp/' + f, 0)
        h, w = g.shape
        m = cv2.getRotationMatrix2D((w / 2, h / 2), 1.3, 1)
        g = cv2.warpAffine(g, m, (w, h), borderValue=255)
        g = cv2.GaussianBlur(g, (3, 3), 0.7).astype(float) * 0.93 + 8 + rng.normal(0, 7, g.shape)
        g = np.clip(g, 0, 255).astype('uint8')
        cv2.imwrite('/tmp/' + f + '.jpg', g, [cv2.IMWRITE_JPEG_QUALITY, 60])
        out.append(Image.open('/tmp/' + f + '.jpg'))
        os.remove('/tmp/' + f)
    out[0].save(f'{docs}/{name}_scan.pdf', save_all=True, append_images=out[1:], resolution=200)


def photo(name, page=1):  # as from a phone: at an angle, on a table, uneven light
    subprocess.run(
        [
            'pdftoppm',
            '-r',
            '170',
            '-f',
            str(page),
            '-l',
            str(page),
            '-singlefile',
            '-png',
            f'{docs}/{name}.pdf',
            f'/tmp/{name}_f',
        ],
        check=True,
    )
    p = cv2.imread(f'/tmp/{name}_f.png')
    h, w = p.shape[:2]
    W, H = int(w * 1.25), int(h * 1.2)
    rng = np.random.default_rng(5)
    bg = np.full((H, W, 3), (52, 78, 110), 'uint8')
    bg = np.clip(bg + np.repeat(rng.normal(0, 10, (H, 1, 1)), W, 1), 0, 255).astype('uint8')
    dst = np.float32([[W * 0.14, H * 0.07], [W * 0.90, H * 0.11], [W * 0.95, H * 0.93], [W * 0.05, H * 0.88]])
    m = cv2.getPerspectiveTransform(np.float32([[0, 0], [w, 0], [w, h], [0, h]]), dst)
    im = cv2.warpPerspective(p, m, (W, H))
    mask = cv2.warpPerspective(np.full((h, w), 255, 'uint8'), m, (W, H))
    im = np.where(mask[..., None] > 127, im, bg).astype(float)
    yy, xx = np.mgrid[0:H, 0:W]
    light = 0.62 + 0.42 * np.exp(-(((xx - W * 0.3) / W) ** 2 + ((yy - H * 0.25) / H) ** 2) / 0.35)
    im = im * light[..., None] + rng.normal(0, 4, im.shape)
    cv2.imwrite(
        f'{docs}/{name}_photo.jpg',
        cv2.GaussianBlur(np.clip(im, 0, 255).astype('uint8'), (3, 3), 0.6),
        [cv2.IMWRITE_JPEG_QUALITY, 80],
    )
    os.remove(f'/tmp/{name}_f.png')
    Image.open(f'{docs}/{name}_photo.jpg').save(f'{docs}/{name}_photo.pdf', resolution=170)


def receipt():
    c = canvas.Canvas(f'{docs}/receipt.pdf', pagesize=(226, 470), invariant=1)
    c.setFont('Courier-Bold', 12)
    c.drawCentredString(113, 440, 'CORNER TABLE CAFE')
    c.setFont('Courier', 9)
    c.drawCentredString(113, 427, '19 Alder Ave, Portland OR')
    items = [
        ('Flat white', 2, D('4.75')),
        ('Avocado toast', 1, D('11.50')),
        ('Blueberry scone', 3, D('3.90')),
        ('Orange juice', 1, D('5.25')),
        ('Oat milk', 2, D('0.80')),
    ]
    c.drawString(14, 400, '2026-12-19 09:42   Table 7')
    y = 380
    for a, q, p in items:
        c.drawString(14, y, f'{q} {a}')
        right(c, 212, y, money(q * p))
        y -= 15
    sub = sum(q * p for _, q, p in items)
    tip = D('6.00')
    c.drawString(14, y - 5, '-' * 36)
    y -= 20
    for a, b in [('Subtotal', sub), ('Tip', tip), ('TOTAL', sub + tip)]:
        c.drawString(14, y, a)
        right(c, 212, y, money(b))
        y -= 15
    c.drawString(14, y - 10, 'Card ending 0000   Approved')
    c.drawCentredString(113, y - 40, 'SAMPLE - made up')
    c.save()
    with open(f'{truth}/receipt.csv', 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['item', 'qty', 'amount'])
        w.writerows([a, q, q * p] for a, q, p in items)
        w.writerow(['TOTAL', '', sub + tip])


def label():
    c = canvas.Canvas(f'{docs}/label.pdf', pagesize=(288, 432), invariant=1)
    c.setFont('Helvetica-Bold', 11)
    c.drawString(14, 410, 'NORTHSTAR FREIGHT  (SAMPLE)')
    c.setFont('Helvetica', 9)
    for i, s in enumerate(['FROM: Harlow Fastener Supply', '410 Foundry Road, Dayton, OH 45402']):
        c.drawString(14, 392 - 12 * i, s)
    c.setFont('Helvetica-Bold', 12)
    for i, s in enumerate(['SHIP TO:', 'Birch Street Machine Shop', '88 Birch Street', 'Springfield, OH 45503']):
        c.drawString(14, 352 - 15 * i, s)
    c.line(10, 296, 278, 296)
    c.setFont('Helvetica', 9)
    for i, (a, b) in enumerate(
        [('PO', 'PO-7718'), ('Weight', '27.4 kg'), ('Carton', '2 of 3'), ('Ship date', '2026-11-04')]
    ):
        c.drawString(14, 280 - 13 * i, f'{a}: {b}')
    d = Drawing(80, 80)
    w = qr.QrCodeWidget('https://example.com/track/00106141412345678908', barLevel='M', barWidth=80, barHeight=80)
    d.add(w)
    renderPDF.draw(d, c, 190, 212)
    code128.Code128('00106141412345678908', barHeight=70, barWidth=1.15, humanReadable=True).drawOn(c, 4, 100)
    code128.Code128('PO-7718', barHeight=36, barWidth=1.1, humanReadable=True).drawOn(c, 30, 30)
    c.save()
    with open(f'{truth}/label.csv', 'w', newline='') as f:
        w = csv.writer(f)
        w.writerow(['field', 'value'])
        w.writerows(
            [
                ['sscc', '00106141412345678908'],
                ['po', 'PO-7718'],
                ['qr', 'https://example.com/track/00106141412345678908'],
                ['weight', '27.4 kg'],
                ['carton', '2 of 3'],
                ['ship_to', 'Birch Street Machine Shop'],
            ]
        )


inv_a()
inv_b()
inv_c()
inv_d()
receipt()
label()
for n in ['inv_a', 'inv_b', 'inv_c', 'inv_d', 'label']:
    scan(n)
for n in ['inv_a', 'inv_b', 'inv_d', 'receipt', 'label']:
    photo(n)
with open(f'{truth}/invoice_heads.csv', 'w', newline='') as f:
    w = csv.writer(f)
    w.writerow('doc,number,invoice_date,due_date,seller,buyer,currency,subtotal,discount,tax,total,n_lines'.split(','))
    w.writerows(heads)
with open(f'{truth}/invoice_lines.csv', 'w', newline='') as f:
    w = csv.writer(f)
    w.writerow('doc,line,sku,description,qty,unit_price,amount'.split(','))
    w.writerows(lines)
