#!/usr/bin/env python3
"""Write form.pdf: one form field of every kind that pdf_fill_form handles, on two pages."""

from pathlib import Path

from gen_structure import make_pdf

LABELS = [
    (720, "Name"),
    (690, "City"),
    (600, "Notes"),
    (560, "Code"),
    (530, "Terms"),
    (500, "Color"),
    (470, "Size"),
    (440, "Country"),
    (410, "Greeting"),
    (350, "Plan"),
    (310, "Newsletter"),
    (280, "Serif"),
    (250, "Reference"),
]
# Times-Roman, characters 32 to 126.
TIMES = (
    "250 333 408 500 500 833 778 180 333 333 500 564 250 333 250 278 500 500 500 500 "
    "500 500 500 500 500 500 278 278 564 564 564 444 921 722 667 667 722 611 556 722 "
    "722 333 389 722 611 889 722 722 556 722 667 556 611 722 722 944 722 722 611 333 "
    "278 333 469 500 333 444 500 444 500 444 333 500 500 278 278 500 278 778 500 500 "
    "500 500 333 389 278 500 500 722 500 500 444 480 200 480 541"
)
BORDER = "/MK << /BC [0 0 0.6] /BG [0.96 0.97 1] >> /BS << /W 1 >>"


def stream(content, extra=""):
    return f"<< {extra} /Length {len(content)} >>\nstream\n{content}\nendstream"


def mark(content):
    return stream(content, "/Type /XObject /Subtype /Form /BBox [0 0 14 14]")


def form_objects():
    objects = {}
    widgets = {3: [], 4: []}

    def add(body):
        number = max(objects, default=24) + 1
        objects[number] = body
        return number

    def widget(body, rect, page=3, look=BORDER):
        number = add(f"<< /Type /Annot /Subtype /Widget /F 4 /P {page} 0 R /Rect [{rect}] {look} {body} >>")
        widgets[page].append(number)
        return number

    box = "0.5 0.5 13 13 re S"
    off = add(mark(box))
    on = add(mark(box + " 3 3 8 8 re f"))

    def button(state, rect, body):
        look = f"/AP << /N << /{state} {on} 0 R /Off {off} 0 R >> >> /AS /Off"
        return widget(body, rect, look=look)

    def refs(numbers):
        return "[" + " ".join(f"{number} 0 R" for number in numbers) + "]"

    fields = []
    # Nested names: applicant.name and applicant.city.
    fields.append(20)
    name = widget("/Parent 20 0 R /T (name) /FT /Tx /Ff 2 /DA (/Helv 0 Tf 0 g)", "120 712 320 732")
    city = widget("/Parent 20 0 R /T (city) /FT /Tx /Q 2 /DA (/Helv 12 Tf 0.6 0 0 rg)", "120 682 320 702")
    objects[20] = f"<< /T (applicant) /Kids {refs([name, city])} >>"
    fields.append(widget("/T (notes) /FT /Tx /Ff 4096 /DA (/Helv 0 Tf 0 g)", "120 580 320 670"))
    fields.append(widget("/T (code) /FT /Tx /Ff 16777216 /MaxLen 8 /DA (/Helv 0 Tf 0 g)", "120 552 280 572"))
    fields.append(button("Yes", "120 526 134 540", "/T (terms) /FT /Btn /V /Off"))
    # A radio group is one field with a widget for every button.
    fields.append(21)
    kids = [
        button(color, f"{120 + 40 * i} 496 {134 + 40 * i} 510", "/Parent 21 0 R")
        for i, color in enumerate(["red", "green", "blue"])
    ]
    objects[21] = f"<< /T (color) /FT /Btn /Ff 32768 /V /Off /Kids {refs(kids)} >>"
    # The states of this one are positions in /Opt.
    fields.append(22)
    kids = [button(i, f"{120 + 40 * i} 466 {134 + 40 * i} 480", "/Parent 22 0 R") for i in range(2)]
    objects[22] = f"<< /T (size) /FT /Btn /Ff 32768 /Opt [(Small) (Large)] /Kids {refs(kids)} >>"
    fields.append(
        widget(
            "/T (country) /FT /Ch /Ff 131072 /Opt [[(US) (United States)] [(DE) (Germany)] [(CA) (Canada)]] "
            "/DA (/Helv 0 Tf 0 g)",
            "120 432 320 452",
        )
    )
    fields.append(
        widget("/T (greeting) /FT /Ch /Ff 393216 /Opt [(Hello) (Dear)] /DA (/Helv 11 Tf 0 g)", "120 402 320 422")
    )
    plans = " ".join(f"(Plan {letter})" for letter in "ABCDEFGH")
    fields.append(widget(f"/T (plan) /FT /Ch /Opt [{plans}] /DA (/Helv 11 Tf 0 g)", "120 335 320 392"))
    # A check box that never got an appearance.
    fields.append(widget("/T (newsletter) /FT /Btn", "120 306 134 320"))
    fields.append(widget("/T (serif) /FT /Tx /DA (/TiRo 13 Tf 0 g)", "120 272 320 292"))
    # One value shown on both pages.
    fields.append(23)
    shown = [
        widget("/Parent 23 0 R", "120 242 320 262"),
        widget("/Parent 23 0 R", "120 712 320 732", page=4),
    ]
    objects[23] = f"<< /T (reference) /FT /Tx /DA (/Helv 0 Tf 0 g) /Kids {refs(shown)} >>"
    sideways = BORDER.replace("/MK <<", "/MK << /R 90")
    fields.append(widget("/T (sideways) /FT /Tx /DA (/Helv 0 Tf 0 g)", "360 560 380 732", look=sideways))
    fields.append(widget("/T (send) /FT /Btn /Ff 65536", "120 212 180 232"))
    fields.append(widget("/T (signature) /FT /Sig", "120 172 320 202"))

    others = [
        add("<< /Type /Annot /Subtype /Link /Rect [360 500 460 520] /A << /S /URI /URI (https://example.com/) >> >>"),
        add("<< /Type /Annot /Subtype /Text /Rect [360 460 380 480] /Contents (Ask about this) >>"),
    ]
    labels = "BT /Helv 11 Tf\n" + "".join(f"1 0 0 1 50 {y} Tm ({text}) Tj\n" for y, text in LABELS) + "ET"
    page = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 500 770] /Resources << /Font << /Helv 7 0 R >> >>"
    objects[1] = "<< /Type /Catalog /Pages 2 0 R /AcroForm 5 0 R >>"
    objects[2] = "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>"
    objects[3] = f"{page} /Contents 6 0 R /Annots {refs(widgets[3] + others)} >>"
    objects[4] = f"{page} /Annots {refs(widgets[4])} >>"
    objects[5] = (
        f"<< /Fields {refs(fields)} /DA (/Helv 0 Tf 0 g) /XFA 9 0 R " "/DR << /Font << /Helv 7 0 R /TiRo 8 0 R >> >> >>"
    )
    objects[6] = stream(labels)
    objects[7] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"
    objects[8] = (
        "<< /Type /Font /Subtype /Type1 /BaseFont /Times-Roman /Encoding /WinAnsiEncoding "
        f"/FirstChar 32 /LastChar 126 /Widths [{TIMES}] >>"
    )
    objects[9] = stream("<xdp:xdp/>")
    return [objects.get(number, "null").encode() for number in range(1, max(objects) + 1)]


if __name__ == "__main__":
    Path(__file__).with_name("form.pdf").write_bytes(make_pdf(form_objects()))
