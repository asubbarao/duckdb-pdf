
from PIL import Image,ImageDraw,ImageFont
im=Image.new("RGB",(2550,3300),"white");d=ImageDraw.Draw(im);f=ImageFont.load_default(size=40)
for i in range(40): d.text((200,150+i*75),"Row %d Anderson Closed 03/14/2025 12,500.00"%i,fill="black",font=f)
im.save("big.tiff")
