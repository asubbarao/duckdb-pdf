#!/usr/bin/env python3
"""Generate ``scan_scripts.pdf``: a scanned page in Russian, and one in Greek. Needs Pillow.

    python3 test/data/gen_scan_scripts.py
"""

import os

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf"
RUSSIAN = [
    "Электродвигатели предназначены для работы",
    "в закрытых помещениях при температуре воздуха",
    "не выше тридцати пяти градусов. Перед пуском",
    "необходимо проверить сопротивление изоляции",
    "обмоток и правильность соединения выводов.",
    "Подшипники следует смазывать каждые шесть",
    "месяцев. Мощность двигателя 4,5 кВт, скорость",
    "вращения 1450 оборотов в минуту, вес 85 кг.",
]
GREEK = [
    "Οι ηλεκτρικοί κινητήρες προορίζονται για",
    "λειτουργία σε κλειστούς χώρους με θερμοκρασία",
    "αέρα έως τριάντα πέντε βαθμούς. Πριν από την",
    "εκκίνηση πρέπει να ελέγχεται η αντίσταση της",
    "μόνωσης των περιελίξεων και η σωστή σύνδεση",
    "των ακροδεκτών. Τα έδρανα λιπαίνονται κάθε",
    "έξι μήνες. Η ισχύς του κινητήρα είναι 4,5 kW,",
    "η ταχύτητα 1450 στροφές, το βάρος 85 κιλά.",
]

pages = []
for lines in (RUSSIAN, GREEK):
    page = Image.new("L", (1700, 2200), 255)
    draw = ImageDraw.Draw(page)
    font = ImageFont.truetype(FONT, 42)
    for i, line in enumerate(lines * 2):
        draw.text((180, 250 + 80 * i + 60 * (i // len(lines))), line, fill=0, font=font)
    pages.append(page.point(lambda v: 255 if v > 128 else 0).convert("1"))
pages[0].save(os.path.join(HERE, "scan_scripts.pdf"), "PDF", resolution=200.0, save_all=True, append_images=pages[1:])
