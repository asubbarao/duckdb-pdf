#!/usr/bin/env python3
"""markdown_structure.pdf: what a browser prints of headings, lists, code and paragraphs, in
scripts that run either way (see test/sql/markdown_structure.test). Needs Chromium:

    python test/data/gen_markdown_structure.py [<chromium>]
"""

import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

PROSE = (
    "The harbour town had two clocks, and they had never agreed. The one on the customs house ran four "
    "minutes fast, because the first harbour master wanted the clerks at their desks before the tide turned. "
)
ARABIC = (
    "يولد جميع الناس أحرارا متساوين في الكرامة والحقوق. وقد وهبوا عقلا وضميرا وعليهم أن يعامل بعضهم بعضا بروح الإخاء."
)
JAPANESE = "すべての人間は、生れながらにして自由であり、かつ、尊厳と権利とについて平等である。人間は、理性と良心とを授けられており、互いに同胞の精神をもって行動しなければならない。"

HTML = f"""<!DOCTYPE html><meta charset="utf-8">
<style>
@page {{ size: 420pt 560pt; margin: 50pt; @top-center {{ content: "The Two Clocks"; font-size: 8pt }}
         @bottom-center {{ content: counter(page); font-size: 8pt }} }}
body {{ font: 10pt/1.3 "Liberation Serif", serif; margin: 0 }}
p, pre, blockquote {{ margin: 0 0 6pt }}
h1 {{ font-size: 18pt }}
h2, h3 {{ font-size: 13pt; margin: 8pt 0 4pt }}
h4 {{ font-size: 10pt; font-weight: normal; margin: 8pt 0 0 }}
ul, ol {{ margin: 0 0 6pt; padding-left: 20pt }}
pre, code {{ font: 9pt "Liberation Mono", monospace }}
.arrows {{ list-style-type: "\\25BA  " }}
.new {{ break-before: page }}
.columns {{ columns: 2; column-gap: 22pt; text-align: left }}
</style>
<h1>Notes on two clocks</h1>
<h2>1. Before the railway</h2>
<p>{PROSE}It is <b>wrong</b>, but <b>not slow</b>.</p>
<h3>1.1 The dials</h3>
<ul><li>Oil the bearings<ul><li>Keep the key in the drawer</li><li>Lock the door</li></ul></li><li>Read both dials</li></ul>
<ul class="arrows"><li>Close the shutters</li><li>{PROSE}</li></ul>
<h4>THE PROGRAM</h4>
<p style="margin: 0">This prints the town:</p>
<pre>{{
  "tower": "customs house",
  "error": 4
}}</pre>
<p>{PROSE * 6}</p>
<h2>2. After the railway</h2>
<p>The end.</p>
<div dir="rtl" lang="ar" style="font-family: 'Noto Naskh Arabic'"><p>{ARABIC}</p><ul><li>{ARABIC}</li><li>حرية</li></ul></div>
<div lang="ja" style="font-family: 'Noto Sans CJK JP', 'Noto Serif CJK JP', sans-serif"><p>{JAPANESE}</p><ol><li>{JAPANESE}</li><li>時計</li></ol></div>
<div class="new"><h2>3. Side by side</h2><p>{PROSE}</p>
<div class="columns"><p>{PROSE}</p><ul><li>one</li><li>two</li><li>three</li></ul><p>{PROSE * 2}</p><ul><li>four</li><li>five</li></ul><p>{PROSE}</p></div></div>
"""

with tempfile.TemporaryDirectory() as scratch:
    source = Path(scratch) / "page.html"
    source.write_text(HTML, encoding="utf-8")
    options = [
        "--headless",
        "--no-sandbox",
        "--disable-gpu",
        "--no-pdf-header-footer",
        f"--user-data-dir={scratch}/profile",
    ]
    target = HERE / "markdown_structure.pdf"
    chromium = sys.argv[1] if len(sys.argv) > 1 else "chromium"
    subprocess.run([chromium, *options, f"--print-to-pdf={target}", source.as_uri()], check=True, capture_output=True)
