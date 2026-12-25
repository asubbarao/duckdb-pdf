#!/usr/bin/env python3
"""Prints documents whose structure is known, for bench/markdown.py --structure.

    python bench/make_markdown.py <out folder> [--count 40] [--chromium <program>]

Each document is a pair <seed>-<language>.pdf and .md. The seed picks the content and the
look: fonts, sizes, how headings differ from the text (size, weight, colour, capitals,
numbers), the signs of lists, how code, quotations and tables are drawn, one column or two,
running heads. The Markdown file holds what was typed. Even seeds are held back: look at
their score, not at the documents. Words and fonts are those of make_corpus.py.
"""

import argparse
import html
import pathlib
import random
import re
import shutil
import subprocess
import tempfile

from make_corpus import LANGUAGES, NOTES, PROSE

TITLES = [
    "Why two clocks are enough", "Method", "Results of the spring survey", "What the engineer found",
    "Cost and benefit", "Installation", "Known limits", "Reading the tide tables", "Data and sources",
    "The museum and its visitors", "Next steps", "Safety at the harbour", "Before you begin",
    "Comparison with other towns", "Maintenance of the tower", "Questions for the board", "Related work",
    "How the times were measured", "A note on accuracy", "Summary",
]
ITEMS = [
    "Oil the bearings before the first frost", "Compare both dials at noon", "Write the difference in the log",
    "Tell the harbour master when it is more than five minutes", "Keep the key in the blue drawer",
    "Close the shutters when the wind is from the west, since salt gets into the movement and the hands begin to stick "
    "after a few weeks", "Order new weights", "Ask the church for its records", "Check the rope", "Lock the door",
    "Send one copy of the report to the town and one to the railway company, which still pays for half of the repairs",
]
FOREIGN_TITLES = {
    "ar": ["ساعات الميناء", "طريقة القياس", "نتائج المسح", "المتحف وزواره", "الخطوات القادمة", "حدود معروفة", "مصادر البيانات", "ملخص"],
    "he": ["שעוני הנמל", "שיטת המדידה", "תוצאות הסקר", "המוזיאון ומבקריו", "הצעדים הבאים", "מגבלות ידועות", "מקורות הנתונים", "סיכום"],
    "zh-CN": ["港口的时钟", "测量方法", "调查结果", "博物馆与参观者", "后续步骤", "已知的限制", "数据来源", "总结"],
    "ja": ["港の時計", "測定の方法", "調査の結果", "博物館と来館者", "次の手順", "既知の制限", "データの出典", "まとめ"],
}
CODE = [
    "def drift(clock, minutes):\n    if minutes < 0:\n        return None\n    for hour in range(24):\n"
    "        clock.advance(hour)\n\n    return clock.error",
    "SELECT town, count(*) AS clocks\nFROM towers\nWHERE built < 1900\nGROUP BY town;",
    "{\n  \"tower\": \"customs house\",\n  \"error\": 4,\n  \"unit\": \"minutes\"\n}",
    "make install\n./clock --set 09:00 --verbose",
]
HEAD = ["Year", "Visitors", "Repairs", "Income", "Clock", "Error"]
SHARES = {"en": 6, "ar": 1, "he": 1, "zh-CN": 1, "ja": 1}
RTL = ("ar", "he")
ROMAN = ("i", "ii", "iii", "iv", "v", "vi", "vii", "viii")


class Document:
    """Collects the same blocks as HTML for the page and as Markdown for the truth."""

    def __init__(self, seed):
        self.random = random.Random(seed)
        pick = self.random.choice
        self.language = pick([name for name, share in SHARES.items() for _ in range(share)])
        self.html, self.markdown = [], []
        self.running = ""
        self.numbered_headings = self.language == "en" and pick([True, False])
        self.numbers = [0, 0, 0]
        self.bullet = pick(["disc", "square", "'– '", "'▪ '", "'➢ '", "'✓ '", "'• '"])
        self.ordered = pick([("decimal", "{}."), ("paren", "{})")])
        self.two_columns = self.language != "ar" and pick([True, False, False])
        self.figures = 0
        self.css = self.style()

    def style(self):
        pick = self.random.choice
        fonts = {
            "en": ["Liberation Serif", "Liberation Sans", "DejaVu Sans", "Noto Serif", "Noto Sans"],
            "ar": ["Noto Naskh Arabic"], "he": ["Noto Sans Hebrew"], "zh-CN": ["Noto Sans CJK SC"], "ja": ["Noto Sans CJK JP"],
        }
        size = pick([9.5, 10, 11, 12])
        look = pick(["size", "size", "size-bold", "size-bold", "bold", "colour", "capitals", "underlined"])
        if self.language != "en" and look in ("capitals", "bold"):
            look = "size-bold"
        self.look = look
        ratios = {"bold": (1.5, 1, 1), "capitals": (1.5, 1, 1), "colour": (1.5, 1.25, 1.1)}.get(look, pick([(2, 1.5, 1.2), (1.6, 1.3, 1.15), (1.8, 1.4, 1.2)]))
        weight = "normal" if look in ("size", "capitals", "underlined") else "bold"
        colour = pick(["#1a4f8a", "#8a1a1a", "#2e7d32"]) if look == "colour" else "black"
        extra = {"capitals": "text-transform:uppercase;", "underlined": "border-bottom:1px solid #555;"}.get(look, "")
        heading = "".join(f"h{i + 1}{{font-size:{size * r:.1f}pt}}" for i, r in enumerate(ratios))
        indent = pick([True, False])
        paragraph = "p{margin:0;text-indent:1.5em}p.first{text-indent:0}" if indent else f"p{{margin:{pick([0.5, 0.8, 1])}em 0}}"
        code = pick(["background:#f2f2f2;padding:6px;", "border:1px solid #999;padding:6px;", "margin-left:2em;"])
        self.quote_marks = ""
        quote = pick(["border-left:3px solid #999;padding-left:1em;margin-left:0;", "margin:0.8em 3em;", "font-style:italic;margin:0.8em 2em;"])
        if self.language != "en":
            quote = "margin:0.8em 3em;"  # these fonts have no italic
        if "italic" in quote:
            self.quote_marks = "*"
        # Nothing on the page tells two kinds of heading apart that look the same.
        self.deep = self.numbered_headings or ratios[1] != ratios[2]
        cells = pick(["border:1px solid #444;", "border-bottom:1px solid #bbb;", ""])
        margin = self.random.choice([18, 22, 26])
        running = ""
        if pick([True, True, False]):
            self.running = "The Two Clocks of the Harbour"
            top = f"@top-{pick(['left', 'center', 'right'])}{{content:'{self.running}';font-size:8pt}}"
            running = top + f"@bottom-{pick(['left', 'center', 'right'])}{{content:counter(page);font-size:8pt}}"
        mark = self.bullet if self.bullet in ("disc", "square") else f'"{self.bullet[1:-1]}"'
        align = pick(["justify", "start"])
        return (
            f"@page{{size:{pick(['A4', 'letter'])};margin:{margin}mm;{running}}}"
            f"body{{margin:0;font-family:'{pick(fonts[self.language])}';font-size:{size}pt;line-height:{pick([1.25, 1.4, 1.6])}}}"
            f"h1,h2,h3{{font-weight:{weight};color:{colour};line-height:1.2;margin:1em 0 0.4em;break-after:avoid;{extra}}}{heading}"
            f"{paragraph}p{{text-align:{align}}}ul{{list-style-type:{mark}}}ul,ol{{margin:0.5em 0}}"
            "@counter-style paren{system:extends decimal;suffix:') '}ol.paren{list-style-type:paren}"
            f"pre{{font:0.9em 'DejaVu Sans Mono';break-inside:avoid;{code}}}code{{font-family:'DejaVu Sans Mono';font-size:0.9em}}"
            f"blockquote{{{quote}}}table{{border-collapse:collapse;margin:0.8em 0;break-inside:avoid}}td,th{{{cells}padding:3px 10px;text-align:start}}"
            "th{border-bottom:1px solid #444}figure{margin:1em 0;break-inside:avoid}figcaption{font-size:0.9em}"
            ".columns{column-count:2;column-gap:8mm}a{color:#0645ad}h1.title{column-span:all}"
        )

    def text(self):
        """One paragraph, as (HTML, Markdown)."""
        if self.language == "en":
            source = self.random.choice(PROSE + NOTES)
        else:
            name = {"ar": "arabic", "he": "hebrew", "zh-CN": "chinese-simplified", "ja": "japanese"}[self.language]
            source = self.random.choice(LANGUAGES[name][2].strip().split("\n")[1:])
        words = source.split(" ")
        if len(words) < 12 or self.random.random() < 0.5:
            return html.escape(source), source
        start = self.random.randrange(1, len(words) - 6)
        end = start + self.random.randint(1, 4)
        run = " ".join(words[start:end])
        tail = re.search(r"[.,;:،]*$", run)[0]
        run = run[: len(run) - len(tail)]
        kinds = [("b", "**"), ("i", "*"), ("code", "`")] if self.language == "en" else [("b", "**")]
        tag, mark = self.random.choice(kinds)
        before, after = " ".join(words[:start]), tail + " " + " ".join(words[end:])
        page = f"{html.escape(before)} <{tag}>{html.escape(run)}</{tag}>{html.escape(after)}"
        return page, f"{before} {mark}{run}{mark}{after}"

    def paragraph(self, first=False):
        page, markdown = self.text()
        self.html.append(f"<p{' class=first' if first else ''}>{page}</p>")
        self.markdown.append(markdown)

    def heading(self, level):
        if self.language == "en":
            title = self.random.choice(TITLES)
        else:
            title = self.random.choice(FOREIGN_TITLES[self.language])
        if self.numbered_headings and level > 1:
            self.numbers[level - 2] += 1
            self.numbers[level - 1 :] = [0] * len(self.numbers[level - 1 :])
            number = ".".join(str(n) for n in self.numbers[: level - 1])
            title = f"{number}{'.' if level == 2 else ''} {title}"
        shown = title.upper() if self.look == "capitals" else title
        self.html.append(f"<h{level}{' class=title' if level == 1 else ''}>{html.escape(title)}</h{level}>")
        self.markdown.append("#" * level + " " + shown)

    def items(self, count):
        if self.language == "en":
            return self.random.sample(ITEMS, count)
        return [re.sub(r"[*`]", "", self.text()[1]) for _ in range(count)]

    def list(self):
        ordered = self.random.random() < 0.4
        nested = self.random.random() < 0.4
        page, lines = [], []
        for number, item in enumerate(self.items(self.random.randint(3, 5)), 1):
            mark = self.ordered[1].format(number) if ordered else "-"
            lines.append(f"{mark} {item}")
            inner = ""
            if nested and number == 2:
                below = self.items(2)
                inner = "<ul>" + "".join(f"<li>{html.escape(i)}</li>" for i in below) + "</ul>"
                lines += [f"    - {i}" for i in below]
            page.append(f"<li>{html.escape(item)}{inner}</li>")
        tag = "ol" if ordered else "ul"
        self.html.append(f"<{tag} class={self.ordered[0]}>{''.join(page)}</{tag}>")
        self.markdown.append("\n".join(lines))

    def code(self):
        source = self.random.choice(CODE)
        self.html.append(f"<pre>{html.escape(source)}</pre>")
        self.markdown.append(f"```\n{source}\n```")

    def quote(self):
        page, markdown = self.text()
        if self.quote_marks:
            markdown = re.sub(r"\*\*|[*`]", "", markdown)
            page = html.escape(markdown)
        self.html.append(f"<blockquote>{page}</blockquote>")
        self.markdown.append(f"> {self.quote_marks}{markdown}{self.quote_marks}")

    def table(self):
        columns = self.random.randint(3, 4)
        rows = [self.random.sample(HEAD, columns)]
        for year in range(self.random.randint(3, 6)):
            rows.append([str(1990 + year)] + [f"{self.random.randint(10, 9999):,}" for _ in range(columns - 1)])
        cells = [f"<tr>{''.join(f'<{tag}>{c}</{tag}>' for c in row)}</tr>" for tag, row in zip(["th"] + ["td"] * 9, rows)]
        self.html.append(f"<table>{''.join(cells)}</table>")
        lines = ["|" + "|".join(row) + "|" for row in rows]
        self.markdown.append("\n".join([lines[0], "|" + "---|" * columns] + lines[1:]))

    def figure(self):
        self.figures += 1
        caption = f"Figure {self.figures}: The tower in {self.random.randint(1880, 1950)}, seen from the harbour."
        art = "<svg width=200 height=70><rect width=200 height=70 fill='#cde'/><circle cx=60 cy=35 r=25 fill='#678'/></svg>"
        self.html.append(f"<figure>{art}<figcaption>{caption}</figcaption></figure>")
        self.markdown.append(caption)

    def write(self, stem, chromium):
        self.heading(1)
        self.paragraph(first=True)
        if self.two_columns:
            self.html.append("<div class=columns>")
        others = [self.list, self.list, self.quote, self.table, self.figure, self.code]
        if self.language != "en":
            others = [self.list, self.quote]
        for _ in range(self.random.randint(3, 5)):
            self.heading(2)
            self.paragraph(first=True)
            self.random.choice(others)()
            if self.deep and self.random.random() < 0.6:
                self.heading(3)
                self.paragraph(first=True)
                self.paragraph()
            self.random.choice(others)()
            self.paragraph()
        direction = "rtl" if self.language in RTL else "ltr"
        page = f"<meta charset=utf-8><html lang={self.language} dir={direction}><style>{self.css}</style>{''.join(self.html)}"
        with tempfile.TemporaryDirectory() as scratch:
            source = pathlib.Path(scratch, "page.html")
            source.write_text(page, encoding="utf-8")
            options = ["--headless", "--no-sandbox", "--disable-gpu", "--no-pdf-header-footer",
                       "--disable-background-networking", "--disable-component-update"]
            command = [chromium, *options, f"--user-data-dir={scratch}/profile", f"--print-to-pdf={stem}.pdf", source.as_uri()]
            subprocess.run(command, check=True, capture_output=True)
        pathlib.Path(f"{stem}.md").write_text("\n\n".join(self.markdown) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("out", type=pathlib.Path)
    parser.add_argument("--count", type=int, default=40)
    parser.add_argument("--chromium", default=shutil.which("chromium") or shutil.which("google-chrome") or "/opt/pw-browsers/chromium")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    for seed in range(1, args.count + 1):
        document = Document(seed)
        document.write(args.out / f"{seed:03}-{document.language}", args.chromium)
    print(f"{args.count} documents in {args.out}")


if __name__ == "__main__":
    main()
