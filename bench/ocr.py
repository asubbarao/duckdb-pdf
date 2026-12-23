#!/usr/bin/env python3
"""OCR: accuracy and speed on pages whose text is known.

    python bench/ocr.py --duckdb build/release/duckdb --tools duckdb,pytesseract,rapidocr <pdf or folder>...

Each PDF's first page is drawn as a picture the way a scanner would give it (--dpi, grey,
a tilt of --tilt degrees, --noise and a slight blur) and put in a PDF without text. The
right answer is the text the original PDF holds, as pypdfium2 reads it.

Two numbers per tool, over all pages: the share of the words found, whatever their order,
and the share of characters that survive in order (as in bench/text.py). Every tool sees
the same picture. duckdb-pdf and pytesseract both run Tesseract, so what differs between
them is the preparation of the page and the language model they bring.
"""

import argparse
import collections
import io
import pathlib
import re
import statistics
import subprocess
import sys
import tempfile
import time

import numpy
import pymupdf
import pypdfium2
from PIL import Image, ImageFilter
from rapidfuzz.distance import Levenshtein

MIN_WORDS = 60


def scan(path, args, seed):
    pixels = pymupdf.open(path)[0].get_pixmap(dpi=args.dpi, colorspace=pymupdf.csGRAY)
    page = Image.frombytes("L", (pixels.width, pixels.height), pixels.samples)
    page = page.rotate(args.tilt, resample=Image.Resampling.BICUBIC, fillcolor=255)
    page = page.filter(ImageFilter.GaussianBlur(args.dpi / 300 * 0.7))
    noise = numpy.random.default_rng(seed).normal(0, args.noise, (page.height, page.width))
    return Image.fromarray(numpy.clip(numpy.asarray(page) * 0.92 + noise, 0, 255).astype("uint8"))


def write_pdf(page, dpi, path):
    picture = io.BytesIO()
    page.save(picture, "PNG")
    pdf = pymupdf.open()
    rect = pymupdf.Rect(0, 0, page.width * 72 / dpi, page.height * 72 / dpi)
    pdf.new_page(width=rect.width, height=rect.height).insert_image(rect, stream=picture.getvalue())
    pdf.save(path)


def duckdb_text(args, page, path):
    sql = f"SET threads = 1; SELECT text FROM read_pdf('{path}', ocr_dpi := {args.dpi});"
    command = [args.duckdb, "-no-agent", "-list", "-noheader", "-c", sql]
    return subprocess.run(command, capture_output=True, text=True, check=True).stdout


def pytesseract_text(args, page, path):
    import pytesseract

    return pytesseract.image_to_string(page, config=f"--dpi {args.dpi}")


def rapidocr_text(args, page, path):
    from rapidocr_onnxruntime import RapidOCR

    if not hasattr(rapidocr_text, "engine"):
        rapidocr_text.engine = RapidOCR(intra_op_num_threads=1, inter_op_num_threads=1)
    lines, _ = rapidocr_text.engine(numpy.asarray(page.convert("RGB")))
    return "\n".join(line[1] for line in lines or [])


TOOLS = {"duckdb": duckdb_text, "pytesseract": pytesseract_text, "rapidocr": rapidocr_text}


def words(text):
    return collections.Counter(re.findall(r"\w+", text))


def flat(text):
    return re.sub(r"\s+", " ", text).strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("inputs", nargs="+", type=pathlib.Path)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--dpi", type=int, default=200)
    parser.add_argument("--tilt", type=float, default=0.4)
    parser.add_argument("--noise", type=float, default=8.0)
    parser.add_argument("--limit", type=int, default=20, help="pages to read")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()

    pages = []
    with tempfile.TemporaryDirectory() as folder:
        for path in (f for p in args.inputs for f in (sorted(p.rglob("*.pdf")) if p.is_dir() else [p])):
            truth = pypdfium2.PdfDocument(path)[0].get_textpage().get_text_range()
            if len(pages) < args.limit and sum(words(truth).values()) >= MIN_WORDS:
                page = scan(path, args, len(pages))
                pdf = f"{folder}/{len(pages)}.pdf"
                write_pdf(page, args.dpi, pdf)
                pages.append((path.name, truth, page, pdf))
        if not pages:
            sys.exit("no page with enough text")
        for name in args.tools.split(","):
            found = wanted = 0
            in_order, seconds = [], []
            for source, truth, page, pdf in pages:
                start = time.perf_counter()
                got = TOOLS[name](args, page, pdf)
                seconds.append(time.perf_counter() - start)
                right = sum((words(got) & words(truth)).values())
                found += right
                wanted += sum(words(truth).values())
                in_order.append(Levenshtein.normalized_similarity(flat(got), flat(truth)))
                if args.verbose:
                    share = right / sum(words(truth).values())
                    print(f"  {source:14} words {share:.3f}  in order {in_order[-1]:.3f}  {seconds[-1]:.2f} s")
            print(
                f"{name:12} words {found / wanted:.4f}  in order {statistics.mean(in_order):.4f}"
                f"  {statistics.median(seconds):6.2f} s a page  {len(pages)} pages, {args.dpi} dpi"
            )


if __name__ == "__main__":
    main()
