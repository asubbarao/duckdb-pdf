# Benchmarks

Speed and accuracy against the usual Python PDF tools. The results and what they
led to are in [ROADMAP.md](../ROADMAP.md).

```sh
python -m venv .venv && .venv/bin/pip install pymupdf pypdf pdfplumber pypdfium2 "camelot-py[base]" rapidfuzz beautifulsoup4
git clone --depth 1 https://github.com/tabulapdf/tabula-java
git clone --depth 1 https://github.com/py-pdf/benchmarks py-pdf-benchmarks
git clone --depth 1 https://github.com/py-pdf/sample-files
git clone --depth 1 https://github.com/camelot-dev/camelot
git clone --depth 1 https://github.com/opendataloader-project/opendataloader-bench

.venv/bin/python bench/tables.py --dataset tabula-java/src/test/resources/technology/tabula/icdar2013-dataset \
    --opendataloader opendataloader-bench --camelot camelot --tabula tabula-java \
    --tools duckdb,pymupdf,pdfplumber,camelot-lattice,camelot-stream
.venv/bin/pip install pymupdf4llm
.venv/bin/python bench/markdown.py --tools duckdb,pymupdf4llm \
    --dataset tabula-java/src/test/resources/technology/tabula/icdar2013-dataset GeoTopo.pdf
.venv/bin/python bench/text.py GeoTopo.pdf --tools duckdb,pypdfium2,pymupdf,pypdf,pdfplumber,pdftotext \
    --truth GeoTopo.pdf=py-pdf-benchmarks/read/extraction-ground-truth/GeoTopo-book.txt --repeats 20
# Markdown of 60 printed documents of known structure: headings, lists, code, tables, in columns
# and in five languages. Even seeds are held back. Needs Chromium
.venv/bin/pip install "markitdown[pdf]"
.venv/bin/python bench/make_markdown.py structure --count 60
.venv/bin/python bench/markdown.py --structure structure --tools duckdb,pymupdf4llm,markitdown
# 81 documents in 18 kinds of writing and layout, printed here together with their text. Needs
# Chromium, pdflatex (texlive-latex-extra, texlive-fonts-recommended, lmodern) and the
# packages fonts-noto-core and fonts-noto-cjk
.venv/bin/pip install reportlab
.venv/bin/python bench/make_corpus.py corpus
.venv/bin/python bench/text.py --corpus corpus --tools duckdb,pypdfium2,pymupdf,pypdf,pdfplumber,pdftotext
# Tables in some forty styles, printed here with their cells, and pages without a table
.venv/bin/python bench/make_tables.py tables --seeds 10
.venv/bin/python bench/tables.py --generated tables --half even --tools duckdb,pymupdf,pdfplumber,camelot-lattice,camelot-stream
# Any folder of PDFs without known text: letters that pypdfium2 and PyMuPDF agree on and we miss
.venv/bin/python bench/text.py --agreement pdf.js/test/pdfs --agreement pdfplumber/tests/pdfs --detail
# pytesseract and pytesseract-osd also need the tesseract program. --conditions all reads
# each page scanned in 22 ways: resolutions, tilts, turned pages, shadow, dark paper, a fax
.venv/bin/pip install pytesseract rapidocr_onnxruntime
.venv/bin/python bench/ocr.py --tools duckdb,pytesseract --conditions all --per-input 3 --jobs 4 \
    tabula-java/src/test/resources/technology/tabula/icdar2013-dataset/competition-dataset-eu \
    tabula-java/src/test/resources/technology/tabula/icdar2013-dataset/competition-dataset-us \
    opendataloader-bench/pdfs
# Markdown of 200 documents next to the published scores of a dozen other engines
.venv/bin/pip install apted beautifulsoup4 lxml
.venv/bin/python bench/opendataloader.py opendataloader-bench
# PDF/A: public files whose names say what is wrong with them
git clone --depth 1 https://github.com/veraPDF/veraPDF-corpus
python bench/pdfa.py veraPDF-corpus --duckdb build/release/duckdb
```

`GeoTopo.pdf` is in py-pdf/sample-files. None of these files are copied into this
repository. `--corpus` prints, for each kind, the share of characters and of words that
survive in order; `--detail` lists the documents. `--half`
picks the odd documents, which fixes are developed on, or the even ones, which are held back. Run on an otherwise idle machine; tables.py takes a few minutes with
every tool and a few seconds with `--tools duckdb`.
