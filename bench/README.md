# Benchmarks

Speed and accuracy against the usual Python PDF tools. The results and what they
led to are in [ROADMAP.md](../ROADMAP.md).

```sh
python -m venv .venv && .venv/bin/pip install pymupdf pypdf pdfplumber pypdfium2 "camelot-py[base]" rapidfuzz
git clone --depth 1 https://github.com/tabulapdf/tabula-java
git clone --depth 1 https://github.com/py-pdf/benchmarks py-pdf-benchmarks
git clone --depth 1 https://github.com/py-pdf/sample-files

.venv/bin/python bench/tables.py --dataset tabula-java/src/test/resources/technology/tabula/icdar2013-dataset \
    --tools duckdb,pymupdf,pdfplumber,camelot-lattice,camelot-stream
.venv/bin/pip install pymupdf4llm
.venv/bin/python bench/markdown.py --tools duckdb,pymupdf4llm \
    --dataset tabula-java/src/test/resources/technology/tabula/icdar2013-dataset GeoTopo.pdf
.venv/bin/python bench/text.py GeoTopo.pdf --tools duckdb,pypdfium2,pymupdf,pypdf,pdfplumber,pdftotext \
    --truth GeoTopo.pdf=py-pdf-benchmarks/read/extraction-ground-truth/GeoTopo-book.txt --repeats 20
# 81 documents in 18 kinds of writing and layout, printed here together with their text. Needs
# Chromium, pdflatex (texlive-latex-extra, texlive-fonts-recommended, lmodern) and the
# packages fonts-noto-core and fonts-noto-cjk
.venv/bin/pip install reportlab
.venv/bin/python bench/make_corpus.py corpus
.venv/bin/python bench/text.py --corpus corpus --tools duckdb,pypdfium2,pymupdf,pypdf,pdfplumber,pdftotext
# pytesseract also needs the tesseract program; one thread each
.venv/bin/pip install pytesseract
OMP_THREAD_LIMIT=1 .venv/bin/python bench/ocr.py --tools duckdb,pytesseract --dpi 200 --limit 11 \
    tabula-java/src/test/resources/technology/tabula/icdar2013-dataset/competition-dataset-us
# PDF/A: public files whose names say what is wrong with them
git clone --depth 1 https://github.com/veraPDF/veraPDF-corpus
python bench/pdfa.py veraPDF-corpus --duckdb build/release/duckdb
```

`GeoTopo.pdf` is in py-pdf/sample-files. None of these files are copied into this
repository. `--corpus` prints, for each kind, the share of characters and of words that
survive in order; `--detail` lists the documents. Run on an otherwise idle machine; tables.py takes a few minutes with
every tool and a few seconds with `--tools duckdb`.
