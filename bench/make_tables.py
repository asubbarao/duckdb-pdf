#!/usr/bin/env python3
"""Prints tables whose cells are known, for bench/tables.py --generated.

    python bench/make_tables.py <out folder> [--seeds 6] [--chromium <program>]

Every document is a pair <kind>-<seed>.pdf and .json. The JSON holds the tables of the
document in reading order, each a list of rows of [text, columns covered, rows covered].
Kinds that begin with "no-" are pages without a table (prose, lists, contents pages, forms,
charts, formulas, slides): whatever a tool reports there is a false table.

The seed picks the words, the numbers, the font, its size and the space around the cells, so
no two documents of a kind are laid out alike. Fixes are developed on the odd seeds and
confirmed on the even ones, which are held back.

The columns of Arabic and Hebrew tables run from right to left on the page. The cells are
listed the way they stand, from left to right, which is also what PyMuPDF, pdfplumber and
Camelot do.

Chromium prints most kinds and reportlab the kinds that begin with "rl-". The scripts need
the Noto fonts (Ubuntu: fonts-noto-core fonts-noto-cjk) and the python package reportlab.
"""

import argparse
import concurrent.futures
import html
import json
import pathlib
import random
import shutil
import subprocess
import tempfile

PLACES = "Ashford,Bellmere,Carrow Point,Dunhaven,Eastwick,Farley Bridge,Glenmoor,Harwick,Isle of Tern,Jarrow Hill,Kingsmead,Lower Penn,Marbury,Northcote,Oakhurst,Port Ellen,Quarry Bank,Redcliff,Stonebridge,Thornbury".split(",")
GOODS = "Clock oil,Brass pendulum rod,Glass dome,Oak case,Winding key,Copper wire,Steel spring,Dial plate,Leather strap,Felt pad,Hinge set,Paint (white),Rope 12 mm,Lamp wick,Tin box,Repair kit".split(",")
ACCOUNTS = "Admissions,Shop sales,Grants and gifts,Membership fees,Room hire,Salaries,Repairs to the roof,Insurance,Printing and postage,Heat and light,Travel,Professional fees,Bank charges,Depreciation".split(",")
PEOPLE = "R. Okafor,M. Alvarez,J. Lindqvist,T. Nakamura,S. O'Neill,P. Banerjee,A. Kowalski,L. Haddad,C. Moreau,D. van Dijk".split(",")
MEASURES = "Population,Area,Rainfall,Visitors,Ferries,Boats,Schools,Income,Exports,Households,Median age,Growth".split(",")
STATES = "open,closed,planned,in repair,under review,approved,late,on time".split(",")
SENTENCES = (
    "The roof was repaired in the spring and has held since.",
    "Visitors arrive by ferry, mostly before noon.",
    "The harbour office keeps the original record.",
    "No measurement was taken in the year of the flood.",
    "Costs rose because the old supplier closed.",
    "A second inspection is due before the winter season begins.",
    "The keeper reported a small leak behind the north wall.",
    "Both clocks were set by hand on the first day of the month.",
    "Members may bring one guest without charge.",
    "The board approved the change at its last meeting.",
    "Deliveries stop when the wind is above force seven.",
    "The figures were restated after the northern branch was sold.",
)
WORDS = {
    "hebrew": ("he", "Noto Sans Hebrew", "עיר,אוכלוסייה,שטח,הכנסה,מבקרים".split(","), "חיפה,ירושלים,תל אביב,באר שבע,אילת,נתניה,רמת גן,עכו".split(",")),
    "arabic": ("ar", "Noto Naskh Arabic", "المدينة,السكان,المساحة,الدخل,الزوار".split(","), "القاهرة,بيروت,عمان,الرباط,تونس,بغداد,دمشق,مسقط".split(",")),
    "chinese": ("zh-CN", "Noto Sans CJK SC", "城市,人口,面积,收入,游客".split(","), "北京,上海,广州,深圳,成都,杭州,南京,西安".split(",")),
    "japanese": ("ja", "Noto Sans CJK JP", "都市,人口,面積,収入,観光客".split(","), "東京,大阪,京都,札幌,福岡,名古屋,神戸,仙台".split(",")),
}
FONTS = ("Liberation Sans", "Liberation Serif", "DejaVu Sans", "Noto Sans", "Noto Serif", "Liberation Sans Narrow")


class Maker:
    def __init__(self, seed):
        self.r = random.Random(seed)
        r = self.r
        self.size = r.choice((7, 8, 9, 10, 11, 12))
        self.pad = r.choice((0.4, 0.8, 1.2, 1.8, 2.5))
        self.side = r.choice((1.2, 1.8, 2.5, 4))
        self.font = r.choice(FONTS)
        self.width = r.choice(("auto", "100%", "100%", "70%"))
        self.leading = r.choice((1.1, 1.25, 1.4))

    def number(self):
        r = self.r
        return r.choice((
            lambda: f"{r.randint(1000, 999999):,}",
            lambda: f"{r.uniform(0, 100):.1f}",
            lambda: f"{r.randint(1, 999)}",
            lambda: f"{r.uniform(0, 99):.2f}%",
        ))  # fmt: skip

    def column(self, rows, blank=0.0):
        kind = self.number()
        return ["" if self.r.random() < blank else kind() for _ in range(rows)]

    def data(self, rows=None, columns=None, labels=None, blank=0.0):
        """A plain table: names on top, labels at the left, a kind of number per column."""
        rows = rows or self.r.randint(4, 14)
        columns = columns or self.r.randint(2, 6)
        labels = labels or self.r.choice((PLACES, GOODS, ACCOUNTS))
        names = self.r.choice((self.r.sample(MEASURES, columns), [str(2020 + i) for i in range(columns)]))
        body = [self.r.sample(labels, min(rows, len(labels)))]
        body += [self.column(len(body[0]), blank) for _ in range(columns)]
        first = self.r.choice(("Place", "Item", "Name", ""))
        return [[first, *names], *map(list, zip(*body))]

    def prose(self, sentences=8):
        return "<p>" + " ".join(self.r.choice(SENTENCES) for _ in range(sentences)) + "</p>"

    def css(self, extra=""):
        return (
            f"@page{{size:A4;margin:18mm}}body{{font:{self.size}pt/{self.leading} '{self.font}'}}"
            f"table{{border-collapse:collapse;width:{self.width};margin:5mm 0}}"
            f"td,th{{padding:{self.pad}mm {self.side}mm;text-align:left;vertical-align:top}}"
            "td.n,th.n{text-align:right}" + extra
        )

    def page(self, body, extra="", lang="en"):
        return f"<html lang={lang}><meta charset=utf-8><style>{self.css(extra)}</style><body>{body}"


def cells(grid):
    """Rows of texts or [text, columns, rows] as rows of the latter."""
    return [[[c, 1, 1] if isinstance(c, str) else list(c) for c in row] for row in grid]


def is_number(text):
    return sum(c.isdigit() for c in text) * 2 >= len(text.replace(" ", "")) > 0


def table(grid, attributes="", numbers_right=True, header=1):
    out = [f"<table {attributes}>"]
    grid = cells(grid)
    right = set()
    if numbers_right:
        for c in range(max(map(len, grid))):
            texts = [row[c][0] for row in grid[header:] if c < len(row)]
            if texts and sum(map(is_number, texts)) * 2 >= len(texts):
                right.add(c)
    for r, row in enumerate(grid):
        out.append("<tr>")
        for c, (text, across, down) in enumerate(row):
            tag = "th" if r < header else "td"
            spans = (f" colspan={across}" if across > 1 else "") + (f" rowspan={down}" if down > 1 else "")
            kind = " class=n" if c in right and len(row) == max(map(len, grid)) else ""
            out.append(f"<{tag}{spans}{kind}>{html.escape(text)}</{tag}>")
        out.append("</tr>")
    return "".join(out) + "</table>"


RULED = "td,th{border:.25mm solid #333}"


def ruled(m):
    g = m.data()
    return m.page(f"<h2>Summary</h2>{m.prose()}{table(g)}{m.prose()}", RULED), [g]


def ruled_wrapped(m):
    g = [["Item", "Remark", "Amount"]] + [[a, m.r.choice(SENTENCES), m.number()()] for a in m.r.sample(GOODS, 7)]
    return m.page(m.prose() + table(g), RULED + "table{width:62%}"), [g]


def booktabs(m):
    g = m.data()
    css = "table{border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}"
    return m.page(f"{m.prose()}<p>Table 1. Results by place.</p>{table(g)}{m.prose()}", css), [g]


def row_rules(m):
    g = m.data()
    return m.page(m.prose() + table(g) + m.prose(), "td,th{border-bottom:.2mm solid #aaa}"), [g]


def zebra(m):
    g = m.data()
    return m.page(m.prose() + table(g) + m.prose(), "tr:nth-child(even){background:#e8eef6}th{background:#345;color:#fff}"), [g]


def bare(m):
    g = m.data()
    return m.page(m.prose() + table(g) + m.prose()), [g]


def header_rule(m):
    g = m.data()
    return m.page(m.prose() + table(g) + m.prose(), "th{border-bottom:.3mm solid}"), [g]


def bare_text(m):
    n = m.r.randint(4, 9)
    g = [["Name", "Place", "State"]] + [list(row) for row in zip(m.r.sample(PEOPLE, n), m.r.sample(PLACES, n), (m.r.choice(STATES) for _ in range(n)))]
    return m.page(m.prose() + table(g) + m.prose()), [g]


def invoice(m):
    g, total = [["Description", "Qty", "Unit price", "Amount"]], 0
    for item in m.r.sample(GOODS, m.r.randint(3, 7)):
        quantity, price = m.r.randint(1, 40), m.r.randint(100, 20000) / 100
        total += quantity * price
        g.append([item, str(quantity), f"${price:,.2f}", f"${quantity * price:,.2f}"])
    g += [["", "", "Subtotal", f"${total:,.2f}"], ["", "", "Tax 8%", f"${total * 0.08:,.2f}"], ["", "", "Total", f"${total * 1.08:,.2f}"]]
    css = m.r.choice(("td,th{border-bottom:.2mm solid #bbb}", "th{background:#ddd}", "th{border-bottom:.4mm solid}", RULED))
    head = f"<h1>Invoice {m.r.randint(1000, 9999)}</h1><p>Harbour Supplies Ltd<br>12 Quay Street, Port Ellen</p><p>Bill to:<br>Museum of Clocks<br>4 Church Lane</p>"
    return m.page(head + table(g) + "<p>Please pay within 30 days and quote the invoice number.</p>", css + "table{width:100%}"), [g]


def money(value):
    return f"({-value:,})" if value < 0 else f"{value:,}"


def balance(m):
    g = [["", "2025", "2024"]]
    names = m.r.sample(ACCOUNTS, 9)
    for group in range(3):
        values = [(m.r.randint(-900, 9000), m.r.randint(-900, 9000)) for _ in range(3)]
        g.append([("Income", "Running costs", "Other items")[group], "", ""])
        g += [[names[group * 3 + i], money(a), money(b)] for i, (a, b) in enumerate(values)]
        g.append([("Total income", "Total running costs", "Total other items")[group], *(money(sum(v[k] for v in values)) for k in (0, 1))])
    css = "tr:nth-child(5n+3) td:first-child,tr:nth-child(5n+4) td:first-child,tr:nth-child(5n+5) td:first-child{padding-left:7mm}"
    css += "tr:nth-child(5n+6) td+td{border-top:.2mm solid}tr:nth-child(5n+6),tr:nth-child(5n+2){font-weight:bold}"
    return m.page(f"<h1>Statement of activities</h1><p>In thousands.</p>{table(g)}{m.prose()}", css), [g]


def currency(m):
    rows = m.r.randint(4, 9)
    g = [["", "", "2025", "", "2024"]]
    for i, a in enumerate(m.r.sample(ACCOUNTS, rows)):
        sign = "$" if i in (0, rows - 1) else ""
        g.append([a, sign, f"{m.r.randint(1000, 99999):,}", sign, f"{m.r.randint(1000, 99999):,}"])
    css = "th{border-bottom:.2mm solid}td:nth-child(even){text-align:left;padding-right:0}table{width:80%}"
    return m.page(f"<h2>Results</h2>{table(g)}{m.prose()}", css), [g]


def multiline(m):
    g = [["Topic", "What was found", "What to do next"]]
    g += [[a, " ".join(m.r.sample(SENTENCES, 2)), m.r.choice(SENTENCES)] for a in m.r.sample(GOODS, 5)]
    css = m.r.choice(("td,th{border-bottom:.2mm solid #888}", RULED, "th{border-bottom:.3mm solid}td{padding-bottom:3mm}"))
    return m.page(m.prose() + table(g, numbers_right=False), css + "table{width:100%}td:first-child{width:20%}"), [g]


def column_spans(m):
    n = m.r.randint(2, 3)
    g = [["Place", *(["Visitors", "Income", "Ferries"][i] for i in range(n))]]
    g[0] = [["Place", 1, 2]] + [[name, 2, 1] for name in g[0][1:]]
    g.append(["2024", "2025"] * n)
    g += [[p, *(m.number()() for _ in range(2 * n))] for p in m.r.sample(PLACES, m.r.randint(4, 9))]
    css = m.r.choice((RULED, "table{border-top:.4mm solid;border-bottom:.4mm solid}tr:nth-child(2) th{border-bottom:.2mm solid}th[colspan]{border-bottom:.2mm solid}"))
    return m.page(m.prose() + table(g, header=2) + m.prose(), css + "th{text-align:center!important}td:nth-child(n+2){text-align:right}"), [g]


def row_spans(m):
    g = [["Group", "Item", "Count", "Price"]]
    names = m.r.sample(GOODS, 9)
    for group in range(3):
        for i in range(3):
            row = [names[group * 3 + i], str(m.r.randint(1, 500)), f"{m.r.uniform(1, 90):.2f}"]
            g.append(([[f"Store {'ABC'[group]}", 1, 3]] if i == 0 else []) + row)
    return m.page(m.prose() + table(g, numbers_right=False) + m.prose(), RULED), [g]


def sections(m):
    g = [["Place", "Boats", "Income", "Growth"]]
    for group in ("Northern shore", "Southern shore"):
        g.append([[group, 4, 1]])
        g += [[p, *(m.number()() for _ in range(3))] for p in m.r.sample(PLACES, 4)]
    css = m.r.choice((RULED, "td[colspan]{background:#ddd}th{border-bottom:.3mm solid}", "th{border-bottom:.3mm solid}td[colspan]{font-weight:bold}"))
    return m.page(m.prose() + table(g, numbers_right=False) + m.prose(), css), [g]


def sparse(m):
    g = m.data(columns=m.r.randint(3, 5), blank=0.35)
    g = [row for row in g if any(row[1:])]
    css = m.r.choice((RULED, "td,th{border-bottom:.2mm solid #aaa}", "th{border-bottom:.3mm solid}"))
    return m.page(m.prose() + table(g) + m.prose(), css), [g]


def checks(m):
    marks = m.r.choice(("✓✗", "✓", "●○", "xX"))
    g = [["Feature", *m.r.sample(("Basic", "Plus", "Pro", "Team", "Trial"), 4)]]
    g += [[a, *(m.r.choice(marks + " ").strip() for _ in range(4))] for a in m.r.sample(GOODS, 7)]
    css = m.r.choice((RULED, "td,th{border-bottom:.2mm solid #aaa}", "th{border-bottom:.3mm solid}"))
    return m.page(m.prose() + table(g, numbers_right=False) + m.prose(), css + "td+td,th+th{text-align:center;font-family:'DejaVu Sans'}"), [g]


def tiny(m):
    g = m.data(rows=2, columns=2)
    css = m.r.choice((RULED, "table{border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}"))
    return m.page(m.prose() + table(g) + m.prose(), css), [g]


def wide(m):
    g = m.data(rows=m.r.randint(6, 16), columns=11, labels=PLACES)
    m.size, m.side = 6.5, 0.9
    css = m.r.choice((RULED, "th{border-bottom:.3mm solid}", "td,th{border-bottom:.1mm solid #aaa}"))
    return m.page(table(g), css + "table{width:100%}"), [g]


def side_by_side(m):
    a, b = (m.data(rows=6, columns=2) for _ in range(2))
    m.size, m.side = min(m.size, 9), 1.2
    css = m.r.choice((RULED, "table{border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}"))
    return m.page(f"{m.prose()}<div>{table(a)}{table(b)}</div>{m.prose()}", css + "div{display:flex;gap:12mm}table{width:80mm}"), [a, b]


def beside_prose(m):
    g = m.data(rows=6, columns=2)
    m.size = min(m.size, 10)
    css = m.r.choice((RULED, "th{border-bottom:.3mm solid}", "td,th{border-bottom:.2mm solid #aaa}"))
    return m.page(m.prose(4) + table(g) + m.prose(16) + m.prose(16), css + "table{float:right;width:80mm;margin:0 0 4mm 7mm}"), [g]


def in_column(m):
    g = m.data(rows=6, columns=2)
    m.size = min(m.size, 10)
    css = m.r.choice((RULED, "table{border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}"))
    css += "div{columns:2;column-gap:8mm;text-align:justify}table{width:100%;break-inside:avoid}"
    return m.page(f"<h1>On harbours</h1><div>{m.prose(12)}{m.prose(8)}{table(g)}{''.join(m.prose(10) for _ in range(3))}</div>", css), [g]


def landscape(m):
    body, grids = m.r.choice((ruled, booktabs, zebra))(m)
    return body.replace("size:A4", "size:A4 landscape"), grids


def sideways(m):
    g = m.data(rows=8, columns=4)
    css = m.r.choice((RULED, "table{border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}"))
    turn = m.r.choice(("vertical-rl", "sideways-lr"))
    return m.page(table(g), css + f"body{{writing-mode:{turn}}}table{{width:auto}}"), [g]


def continued(m):
    g = m.data(rows=16, columns=4, labels=PLACES)
    parts = [g[:9], [g[0], *g[9:]]]
    css = m.r.choice((RULED, "th{border-bottom:.3mm solid}", "td,th{border-bottom:.2mm solid #aaa}"))
    return m.page(f"{m.prose()}{table(parts[0])}<div style='break-before:page'></div>{table(parts[1])}{m.prose()}", css), parts


def tight(m):
    """Columns that stand hardly further apart than words, as on typewritten lists."""
    m.size, m.side, m.pad = m.r.choice((7, 8, 9)), 0.5, 0.4
    n = m.r.randint(8, 16)
    columns = [m.r.sample(range(1000, 9999), n), m.r.sample(PLACES, n), [m.r.choice(PEOPLE) for _ in range(n)], [m.r.choice(STATES) for _ in range(n)], m.column(n), m.column(n)]
    g = [["No.", "Place", "Keeper", "State", "Boats", "Income"]] + [[str(c) for c in row] for row in zip(*columns)]
    css = m.r.choice(("th{border-bottom:.3mm solid}", "", "td,th{border-bottom:.1mm solid #aaa}"))
    return m.page(m.prose() + table(g) + m.prose(), css + "table{width:auto}td,th{white-space:nowrap}"), [g]


def middle(m):
    """Short cells centred, or set on the last line, beside cells of several lines."""
    g = [["Item", "Remark", "State", "Amount"]]
    g += [[a, " ".join(m.r.sample(SENTENCES, m.r.randint(1, 2))), m.r.choice(STATES), m.number()()] for a in m.r.sample(GOODS, 6)]
    css = m.r.choice(("td,th{border-bottom:.2mm solid #888}", RULED, "th{border-bottom:.3mm solid}td{padding-bottom:3mm}"))
    return m.page(m.prose() + table(g) + m.prose(), css + f"td{{vertical-align:{m.r.choice(('middle', 'bottom'))}!important}}table{{width:100%}}td:nth-child(2){{width:45%}}"), [g]


def centred(m):
    g = m.data(blank=0.1)
    g = [row for row in g if any(row[1:])]
    css = m.r.choice((RULED, "th{border-bottom:.3mm solid}", "td,th{border-bottom:.2mm solid #aaa}", "table{border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}"))
    return m.page(m.prose() + table(g, numbers_right=False) + m.prose(), css + "td+td,th+th{text-align:center}"), [g]


def european(m):
    """Spaces between thousands, decimal commas, dashes for nothing, a unit under each name."""
    n = m.r.randint(3, 5)
    g = [["Region", *m.r.sample(MEASURES, n)], ["", *(m.r.choice(("EUR m", "%", "km", "'000", "t")) for _ in range(n))]]
    kinds = [m.r.choice((lambda: f"{m.r.randint(1000, 9999999):,}".replace(",", " "), lambda: f"{m.r.uniform(0, 99):.1f}".replace(".", ","), lambda: f"-{m.r.uniform(0, 9):.1f}".replace(".", ","))) for _ in range(n)]
    g += [[p, *(m.r.choice((k, k, k, lambda: "–"))() for k in kinds)] for p in m.r.sample(PLACES, m.r.randint(5, 12))]
    css = m.r.choice((RULED, "tr:nth-child(2) td{border-bottom:.3mm solid}", "table{border-top:.4mm solid;border-bottom:.4mm solid}tr:nth-child(2) td{border-bottom:.2mm solid}"))
    return m.page(m.prose() + table(g, header=1) + m.prose(), css + "td+td,th+th{text-align:right;white-space:nowrap}"), [g]


def with_notes(m):
    """A title right above, a total with a rule, and notes right below."""
    g = m.data(rows=m.r.randint(5, 9), columns=m.r.randint(2, 4))
    g.append(["Total", *(m.number()() for _ in g[0][1:])])
    css = "table{margin:1mm 0;border-top:.4mm solid;border-bottom:.4mm solid}th{border-bottom:.2mm solid}tr:last-child td{border-top:.2mm solid;font-weight:bold}h4{margin:2mm 0 0}small p{margin:0}"
    notes = "<small><p>Source: Harbour office, own calculations.</p><p>(1) Provisional. (2) Without the northern branch.</p></small>"
    return m.page(f"{m.prose()}<h4>Table {m.r.randint(1, 20)}: Visitors and income by place</h4>{table(g)}{notes}{m.prose()}", css), [g]


def dates(m):
    n = m.r.randint(5, 12)
    g = [["Date", "Time", "From", "To", "Boat"]]
    g += [[f"{m.r.randint(1, 28):02}/{m.r.randint(1, 12):02}/2025", f"{m.r.randint(5, 22)}:{m.r.randint(10, 59)}", *m.r.sample(PLACES, 2), f"B-{m.r.randint(10, 99)}"] for _ in range(n)]
    css = m.r.choice((RULED, "th{border-bottom:.3mm solid}", "", "tr:nth-child(odd){background:#eee}"))
    return m.page(m.prose() + table(g, numbers_right=False) + m.prose(), css), [g]


def script(name):
    def make(m):
        lang, m.font, names, labels = WORDS[name]
        n = m.r.randint(3, 4)
        g = [names[: n + 1]] + [[p, *(m.number()() for _ in range(n))] for p in m.r.sample(labels, m.r.randint(5, 8))]
        css = m.r.choice((RULED, "th{border-bottom:.3mm solid}", "td,th{border-bottom:.2mm solid #aaa}"))
        page = m.page(f"<h2>{names[0]}</h2>{table(g, numbers_right=False)}", css, lang)
        if lang in ("ar", "he"):
            return page.replace("<body>", "<body dir=rtl>").replace("text-align:left", "text-align:right"), [[row[::-1] for row in g]]
        return page, [g]

    return make


TABLES = {
    "ruled": ruled, "ruled-wrapped": ruled_wrapped, "booktabs": booktabs, "row-rules": row_rules, "zebra": zebra,
    "bare": bare, "bare-text": bare_text, "header-rule": header_rule, "invoice": invoice, "balance": balance,
    "currency": currency, "multiline": multiline, "column-spans": column_spans, "row-spans": row_spans,
    "sections": sections, "sparse": sparse, "checks": checks, "tiny": tiny, "wide": wide,
    "side-by-side": side_by_side, "beside-prose": beside_prose, "in-column": in_column, "landscape": landscape,
    "sideways": sideways, "continued": continued, "tight": tight, "middle": middle, "centred": centred,
    "european": european, "with-notes": with_notes, "dates": dates, **{name: script(name) for name in WORDS},
}  # fmt: skip


def no_prose(m):
    return m.page("<h1>Two clocks</h1>" + "".join(m.prose(m.r.randint(4, 14)) for _ in range(6)))


def no_columns(m):
    n = m.r.choice((2, 2, 3))
    m.size = min(m.size, 10)
    return m.page(f"<h1>Two clocks</h1><div>{''.join(m.prose(10) for _ in range(9))}</div>", f"div{{columns:{n};column-gap:7mm}}")


def no_lists(m):
    mark = m.r.choice(("disc", "square", "decimal", "lower-alpha"))
    items = "".join(f"<li>{m.r.choice(SENTENCES + tuple(GOODS))}</li>" for _ in range(9))
    terms = "".join(f"<dt><b>{a}</b><dd>{m.r.choice(SENTENCES)}" for a in m.r.sample(GOODS, 5))
    return m.page(f"<h2>Tasks</h2>{m.prose()}<ul>{items}</ul><h2>Terms</h2><dl>{terms}</dl><ul>{items}</ul>", f"ul{{list-style:{mark}}}")


def no_contents(m):
    lines, page = [], 1
    for i, title in enumerate(m.r.sample(PLACES + GOODS, 18), 1):
        page += m.r.randint(0, 9)
        lines.append(f"<div><span>{i}. {title}</span><i></i><span>{page}</span></div>")
    css = "div{display:flex}" + m.r.choice(("i{flex:1;border-bottom:.3mm dotted}", "i{flex:1}"))
    return m.page("<h1>Contents</h1>" + "".join(lines), css)


def no_form(m):
    fields = "Name,Address,Town,Telephone,Date of birth,Signature,Account number".split(",")
    lines = "".join(f"<p>{f}: <u></u></p>" for f in m.r.sample(fields, 6))
    return m.page(f"<h1>Application</h1>{m.prose(3)}{lines}<p>☐ Yes &nbsp; ☐ No</p>{m.prose(3)}", "u{display:inline-block;width:80mm;border-bottom:.2mm solid;text-decoration:none}body{font-family:'DejaVu Sans'}")


def no_bars(m):
    top = m.r.choice((50, 100, 400))
    bars = "".join(
        f"<rect x={60 + 50 * i} y={250 - h} width=30 height={h} fill='#47a'/><text x={60 + 50 * i} y=268 font-size=11>{2015 + i}</text>"
        + (f"<text x={64 + 50 * i} y={245 - h} font-size=10>{h * top // 200}</text>" if m.r.random() < 0.6 else "")
        for i, h in enumerate(m.r.randint(20, 200) for _ in range(8))
    )
    axis = "".join(f"<line x1=50 x2=460 y1={250 - 40 * i} y2={250 - 40 * i} stroke='#bbb'/><text x=20 y={254 - 40 * i} font-size=11>{top * i // 5}</text>" for i in range(6))
    return m.page(f"<h2>Visitors by year</h2>{m.prose()}<svg width=480 height=280>{axis}{bars}</svg><p>Figure 1. Visitors, in thousands.</p>{m.prose()}")


def no_pie(m):
    names = m.r.sample(PLACES, 5)
    legend = "".join(f"<rect x=240 y={40 + 24 * i} width=10 height=10 fill='hsl({70 * i} 60% 50%)'/><text x=256 y={50 + 24 * i} font-size=11>{n}</text>" for i, n in enumerate(names))
    labels = "".join(f"<text x={x} y={y} font-size=11>{m.r.randint(5, 40)}%</text>" for x, y in ((60, 80), (130, 70), (150, 140), (90, 170), (50, 130)))
    return m.page(f"<h2>Share by place</h2><svg width=420 height=220><circle cx=110 cy=115 r=95 fill='#dde'/>{labels}{legend}</svg>{m.prose()}{m.prose()}")


def no_formula(m):
    def fraction(top, bottom):
        return f"<mfrac><mrow>{top}</mrow><mrow>{bottom}</mrow></mfrac>"

    lines = "".join(
        f"<p><math display=block><mi>{m.r.choice('xyzf')}</mi><mo>=</mo>{fraction('<mi>a</mi><mo>+</mo><mn>%d</mn>' % m.r.randint(1, 9), '<mi>b</mi>')}<mo>+</mo><msup><mi>c</mi><mn>{m.r.randint(2, 9)}</mn></msup></math><span>({i})</span></p>{m.prose(2)}"
        for i in range(1, 6)
    )
    return m.page(f"<h2>Error of a clock</h2>{lines}", "p:has(math){display:flex;justify-content:space-between}math{flex:1}")


def no_slide(m):
    boxes = "".join(f"<section><h3>{a}</h3><ul>{''.join(f'<li>{b}</li>' for b in m.r.sample(PLACES, 3))}</ul></section>" for a in m.r.sample(ACCOUNTS, 3))
    m.size += 5
    return m.page(f"<h1>Plan for the year</h1><div>{boxes}</div><p>{m.r.choice(SENTENCES)}</p>", "div{display:flex;gap:10mm}").replace("size:A4", "size:A4 landscape")


def no_references(m):
    items = "".join(f"<p><span>[{i}]</span> {m.r.choice(PEOPLE)} and {m.r.choice(PEOPLE)}, {m.r.choice(SENTENCES)} Harbour Press, {m.r.randint(1950, 2024)}, pp. {i * 7}–{i * 7 + 12}.</p>" for i in range(1, 15))
    return m.page(f"<h2>References</h2>{items}", "p{padding-left:10mm;text-indent:-10mm;margin:1mm 0}span{display:inline-block;width:10mm;text-indent:0}")


def no_letterhead(m):
    left = "Museum of Clocks<br>4 Church Lane<br>Port Ellen<br>Telephone 555 0142"
    right = f"Date: {m.r.randint(1, 28)} March 2025<br>Our mark: {m.r.randint(100, 999)}/B<br>Page 1 of 1"
    return m.page(f"<div><p>{left}</p><p>{right}</p></div><p>Dear {m.r.choice(PEOPLE)},</p>{''.join(m.prose(5) for _ in range(4))}<div><p>R. Okafor<br>Keeper</p><p>M. Alvarez<br>Clerk</p></div>", "div{display:flex;justify-content:space-between}")


PAGES_WITHOUT = {
    "no-prose": no_prose, "no-columns": no_columns, "no-lists": no_lists, "no-contents": no_contents, "no-form": no_form,
    "no-bars": no_bars, "no-pie": no_pie, "no-formula": no_formula, "no-slide": no_slide, "no-references": no_references,
    "no-letterhead": no_letterhead,
}  # fmt: skip


def reportlab_table(style):
    def draw(m, path):
        from reportlab.lib import colors
        from reportlab.lib.styles import getSampleStyleSheet
        from reportlab.platypus import Paragraph, SimpleDocTemplate, Spacer, Table

        grid = m.data()
        size = min(m.size, 10)
        styles = [("FONTSIZE", (0, 0), (-1, -1), size), ("ALIGN", (1, 0), (-1, -1), "RIGHT"), *style(colors)]
        body = getSampleStyleSheet()["BodyText"]
        text = Paragraph(" ".join(m.r.choice(SENTENCES) for _ in range(6)), body)
        SimpleDocTemplate(str(path)).build([text, Spacer(1, 12), Table(grid, style=styles), Spacer(1, 12), text])
        return [grid]

    return draw


REPORTLAB = {
    "rl-grid": reportlab_table(lambda c: [("GRID", (0, 0), (-1, -1), 0.5, c.black)]),
    "rl-lines": reportlab_table(lambda c: [("LINEABOVE", (0, 0), (-1, 0), 1, c.black), ("LINEBELOW", (0, 0), (-1, 0), 0.5, c.black), ("LINEBELOW", (0, -1), (-1, -1), 1, c.black)]),
    "rl-shaded": reportlab_table(lambda c: [("BACKGROUND", (0, 0), (-1, 0), c.lightblue), ("ROWBACKGROUNDS", (0, 1), (-1, -1), [c.white, c.whitesmoke])]),
    "rl-bare": reportlab_table(lambda c: []),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("out", type=pathlib.Path)
    parser.add_argument("--seeds", type=int, default=6)
    parser.add_argument("--chromium", default=shutil.which("chromium") or shutil.which("google-chrome") or "/opt/pw-browsers/chromium")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    def save(name, grids):
        (args.out / f"{name}.json").write_text(json.dumps([cells(g) for g in grids], ensure_ascii=False))

    def print_page(job):
        name, page = job
        with tempfile.TemporaryDirectory() as scratch:
            source = pathlib.Path(scratch, "page.html")
            source.write_text(page, encoding="utf-8")
            command = [args.chromium, "--headless", "--no-sandbox", "--disable-gpu", "--disable-background-networking", "--no-pdf-header-footer", f"--user-data-dir={scratch}/profile"]
            target = (args.out / f"{name}.pdf").resolve()
            subprocess.run([*command, f"--print-to-pdf={target}", source.as_uri()], check=True, capture_output=True)

    jobs = []
    for seed in range(1, args.seeds + 1):
        for kind, make in {**TABLES, **PAGES_WITHOUT}.items():
            page = make(Maker(f"{kind}/{seed}"))
            page, grids = page if isinstance(page, tuple) else (page, [])
            save(f"{kind}-{seed}", grids)
            jobs.append((f"{kind}-{seed}", page))
        for kind, draw in REPORTLAB.items():
            save(f"{kind}-{seed}", draw(Maker(f"{kind}/{seed}"), args.out / f"{kind}-{seed}.pdf"))
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(print_page, jobs))
    print(f"{len(list(args.out.glob('*.pdf')))} documents in {args.out}")


if __name__ == "__main__":
    main()
