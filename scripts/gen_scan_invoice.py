"""Writes test/data/scan_invoice.pdf: python3 scripts/gen_scan_invoice.py <output.pdf>. Needs pymupdf and pillow."""
import io, sys

import pymupdf
from PIL import Image
d=pymupdf.open(); p=d.new_page(width=420,height=300)
rows=[('Description','Quantity','Unit price','Amount'),('Clock oil, 50 ml bottle','12','$4.25','$51.00'),('Brass pendulum rod','2','$38.50','$77.00'),('Glass dome, hand blown','1','$145.00','$145.00'),('Labour, hours','6.5','$60.00','$390.00')]
p.insert_text((30,40),'Invoice 2025-0417',fontsize=16)
p.insert_text((30,62),'Harbour Supplies Ltd, 12 Quay Street, Port Ellen',fontsize=10)
for r,row in enumerate(rows):
    y=95+r*20
    for x,t in zip((32,190,262,342),row): p.insert_text((x,y),t,fontsize=10)
for x in (28,186,258,338,400): p.draw_line((x,82),(x,182),width=0.8)
p.insert_text((30,215),'Please pay within 30 days and quote the invoice number.',fontsize=10)
p.insert_text((30,232),'Thank you for your business.',fontsize=10)
q=p.get_pixmap(dpi=200,colorspace=pymupdf.csGRAY); im=Image.frombytes('L',(q.width,q.height),q.samples).point(lambda v:v*15//255*17)
b=io.BytesIO(); im.save(b,'PNG',optimize=True); o=pymupdf.open(); o.new_page(width=420,height=300).insert_image(pymupdf.Rect(0,0,420,300),stream=b.getvalue()); o.save(sys.argv[1],garbage=4,deflate=True)
