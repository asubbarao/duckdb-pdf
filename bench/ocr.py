#!/usr/bin/env python3
"""OCR: accuracy and speed on pages whose text is known, scanned well and badly.

    python bench/ocr.py --duckdb build/release/duckdb --tools duckdb,pytesseract,pytesseract-osd,rapidocr \
        --conditions all --jobs 3 <pdf or folder>...

Each PDF's first page is drawn as a picture and spoiled the way --conditions says (see
CONDITIONS: resolution, tilt, a turned page, noise, blur, JPEG, shadow, print showing
through, coloured paper, white on black, a fax and so on), then put in a PDF without
text. The right answer is the text the original PDF holds, as pypdfium2 reads it. Pages
of several columns, tables and small print come with the PDFs given; --per-input takes
that many from each folder, spread over it.

Two numbers per tool and condition: the share of the words found, whatever their order,
and the share of characters that survive in order (as in bench/text.py). They are printed
for all pages, and for the odd and the even ones, so that work on one half can be checked
on the other. Every tool sees the same picture and uses one thread. pytesseract and
duckdb-pdf both run Tesseract, so what differs is the preparation of the page;
pytesseract-osd first asks Tesseract which way up the page is, as a careful user would.

Seconds are processor time, the median per page, with each library already imported.
--cache keeps what the Python tools read, which does not change between two builds.
"""

import argparse
import collections
import concurrent.futures
import hashlib
import io
import json
import os
import pathlib
import re
import resource
import statistics
import subprocess
import sys
import tempfile

os.environ["OMP_THREAD_LIMIT"] = "1"

import numpy
import pymupdf
import pypdfium2
from PIL import Image, ImageFilter
from rapidfuzz.distance import Levenshtein

MIN_WORDS = 60

PLAIN = {
    "dpi": 200,
    "tilt": 0.4,  # degrees
    "turn": 0,  # quarter turns of the paper in the scanner, in degrees
    "noise": 8.0,  # standard deviation, of 255
    "blur": 0.7,  # radius in pixels at 300 dpi
    "jpeg": 0,  # quality, 0 for none
    "shadow": 0.0,  # how much darker one side is
    "through": 0.0,  # ink of the other side that shows
    "paper": (235, 235, 235),
    "negative": False,
    "fax": False,  # 204 x 98 dots an inch are read as 1 bit
    "shrink": 1.0,  # the print is this much smaller
}

CONDITIONS = {
    "clean": {"tilt": 0.0, "noise": 0.0, "blur": 0.3},
    "scan": {},
    "100 dpi": {"dpi": 100},
    "150 dpi": {"dpi": 150},
    "300 dpi": {"dpi": 300},
    "tilt 1": {"tilt": 1.0},
    "tilt 3": {"tilt": 3.0},
    "tilt 5": {"tilt": -5.0},
    "tilt 10": {"tilt": 10.0},
    "turned 90": {"turn": 90},
    "turned 180": {"turn": 180},
    "turned 270": {"turn": 270},
    "noise": {"noise": 40.0},
    "blur": {"blur": 2.5},
    "jpeg": {"jpeg": 15},
    "shadow": {"shadow": 0.65},
    "show-through": {"through": 0.35},
    "coloured paper": {"paper": (150, 190, 110)},
    "dark paper": {"paper": (120, 105, 90)},
    "negative": {"negative": True},
    "small print": {"shrink": 0.65, "dpi": 200},
    "fax": {"fax": True, "noise": 14.0},
}


def scan(path, how, seed):
    dpi = how["dpi"]
    page = pymupdf.open(path)[0]
    zoom = how["shrink"] * dpi / 72
    pixels = page.get_pixmap(matrix=pymupdf.Matrix(zoom, zoom), colorspace=pymupdf.csRGB)
    picture = Image.frombytes("RGB", (pixels.width, pixels.height), pixels.samples)
    if how["shrink"] != 1.0:
        whole = Image.new("RGB", (round(page.rect.width * dpi / 72), round(page.rect.height * dpi / 72)), "white")
        whole.paste(picture, ((whole.width - picture.width) // 2, (whole.height - picture.height) // 2))
        picture = whole
    if how["negative"]:
        picture = Image.eval(picture, lambda v: 255 - v)
    outside = (0, 0, 0) if how["negative"] else (255, 255, 255)
    picture = picture.rotate(-how["tilt"], resample=Image.Resampling.BICUBIC, fillcolor=outside)
    picture = picture.filter(ImageFilter.GaussianBlur(dpi / 300 * how["blur"]))
    light = numpy.asarray(picture, dtype="float32") / 255
    if how["through"]:
        back = picture.transpose(Image.Transpose.FLIP_LEFT_RIGHT).filter(ImageFilter.GaussianBlur(dpi / 300 * 1.5))
        light = light * (1 - how["through"] * (1 - numpy.asarray(back, dtype="float32") / 255))
    if not how["negative"]:
        light = light * numpy.asarray(how["paper"], dtype="float32") / 255
    if how["shadow"]:
        across = numpy.linspace(0, 1, picture.width, dtype="float32") ** 2
        light = light * (1 - how["shadow"] * across)[None, :, None]
    noise = numpy.random.default_rng(seed).normal(0, how["noise"], light.shape[:2])
    picture = Image.fromarray(numpy.clip(light * 255 + noise[..., None], 0, 255).astype("uint8"))
    if how["fax"]:
        size = picture.size
        picture = picture.convert("L").resize((round(size[0] * 204 / dpi), round(size[1] * 98 / dpi)))
        picture = picture.point(lambda v: 255 if v > 140 else 0).resize(size, Image.Resampling.NEAREST).convert("RGB")
    if how["turn"]:
        picture = picture.rotate(-how["turn"], expand=True)
    return picture


def write_pdf(page, how, path):
    picture = io.BytesIO()
    if how["jpeg"]:
        page.save(picture, "JPEG", quality=how["jpeg"])
    else:
        page.save(picture, "PNG", compress_level=1)
    pdf = pymupdf.open()
    rect = pymupdf.Rect(0, 0, page.width * 72 / how["dpi"], page.height * 72 / how["dpi"])
    pdf.new_page(width=rect.width, height=rect.height).insert_image(rect, stream=picture.getvalue())
    pdf.save(path)
    return Image.open(picture).convert("RGB") if how["jpeg"] else page


def duckdb_text(args, page, dpi, path):
    """Read at the resolution the extension picks. The time is the query's own, as the
    Python tools are not charged for their start either."""
    sql = f"SET threads = 1;\n.timer on\nSELECT text FROM read_pdf('{path}'{args.options});"
    command = [args.duckdb, "-no-agent", "-list", "-noheader"]
    out = subprocess.run(command, input=sql, capture_output=True, text=True, check=True).stdout
    text, _, timer = out.rpartition("Run Time")
    return text, sum(map(float, re.search(r"user ([\d.]+) sys ([\d.]+)", timer).groups()))


def pytesseract_text(args, page, dpi, path):
    import pytesseract

    return pytesseract.image_to_string(page, config=f"--dpi {dpi}")


def pytesseract_osd_text(args, page, dpi, path):
    import pytesseract

    try:
        found = pytesseract.image_to_osd(page, config=f"--dpi {dpi}", output_type=pytesseract.Output.DICT)
        page = page.rotate(-found["rotate"], expand=True)
    except pytesseract.TesseractError:  # too few letters to tell
        pass
    return pytesseract_text(args, page, dpi, path)


def rapidocr_text(args, page, dpi, path):
    from rapidocr_onnxruntime import RapidOCR

    if not hasattr(rapidocr_text, "engine"):
        rapidocr_text.engine = RapidOCR(intra_op_num_threads=1, inter_op_num_threads=1)
    lines, _ = rapidocr_text.engine(numpy.asarray(page))
    return "\n".join(line[1] for line in lines or [])


TOOLS = {
    "duckdb": duckdb_text,
    "pytesseract": pytesseract_text,
    "pytesseract-osd": pytesseract_osd_text,
    "rapidocr": rapidocr_text,
}


def whole_words(text):
    """Tools differ in whether they join a word that is hyphenated at the end of a line."""
    return re.sub(r"(?<=[^\W\d])(?:[-\u00ad\u2010]\s*\n|[\x02\ufffe]\s*)(?=[^\W\d])", "", text)


def words(text):
    return collections.Counter(re.findall(r"\w+", whole_words(text)))


def flat(text):
    return re.sub(r"\s+", " ", whole_words(text)).strip()


def cpu_seconds():
    """Of this process and of the tesseract programs it ran."""
    used = [resource.getrusage(who) for who in (resource.RUSAGE_SELF, resource.RUSAGE_CHILDREN)]
    return sum(u.ru_utime + u.ru_stime for u in used)


def read_page(args, condition, number, path, truth):
    """What each tool read from one page: {tool: (words found, words, in order, seconds)}."""
    how = {**PLAIN, **CONDITIONS[condition]}
    scores = {}
    page = None
    with tempfile.TemporaryDirectory() as folder:
        for name in args.tools.split(","):
            key = hashlib.sha256(repr((name, sorted(how.items()), number, str(path))).encode()).hexdigest()
            cached = args.cache / key if args.cache and name != "duckdb" else None
            if cached and cached.exists():
                got, seconds = json.loads(cached.read_text())
            else:
                if page is None:
                    page = write_pdf(scan(path, how, number), how, f"{folder}/page.pdf")
                start = cpu_seconds()
                got = TOOLS[name](args, page, how["dpi"], f"{folder}/page.pdf")
                got, seconds = got if isinstance(got, tuple) else (got, cpu_seconds() - start)
                if cached:
                    cached.write_text(json.dumps((got, seconds)))
            right = sum((words(got) & words(truth)).values())
            in_order = Levenshtein.normalized_similarity(flat(got), flat(truth))
            scores[name] = (right, sum(words(truth).values()), in_order, seconds)
    return scores


def share(rows):
    return sum(r[0] for r in rows) / max(1, sum(r[1] for r in rows))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("inputs", nargs="+", type=pathlib.Path)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--options", default="", help="extra read_pdf arguments, starting with a comma")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--conditions", default="scan", help="comma-separated, or all: " + ", ".join(CONDITIONS))
    parser.add_argument("--per-input", type=int, default=8, help="pages to read from each folder")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--cache", type=pathlib.Path)
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    if args.cache:
        args.cache.mkdir(parents=True, exist_ok=True)

    pages = []
    for source in args.inputs:
        files = []
        for path in sorted(source.rglob("*.pdf")) if source.is_dir() else [source]:
            truth = pypdfium2.PdfDocument(path)[0].get_textpage().get_text_range()
            if sum(words(truth).values()) >= MIN_WORDS:
                files.append((path, truth))
        step = max(1.0, len(files) / args.per_input)
        pages += [files[int(i * step)] for i in range(min(len(files), args.per_input))]
    if not pages:
        sys.exit("no page with enough text")

    tools = args.tools.split(",")
    print(f"{len(pages)} pages: words found (odd / even pages), characters in order, seconds a page")
    with concurrent.futures.ProcessPoolExecutor(args.jobs) as pool:
        for condition in list(CONDITIONS) if args.conditions == "all" else args.conditions.split(","):
            jobs = [pool.submit(read_page, args, condition, i, *page) for i, page in enumerate(pages)]
            results = [job.result() for job in jobs]
            for name in tools:
                rows = [r[name] for r in results]
                if args.verbose:
                    for (path, _), row in zip(pages, rows):
                        print(f"  {path.name:24} words {row[0] / row[1]:.3f}  in order {row[2]:.3f}  {row[3]:.2f} s")
                print(
                    f"{condition:15} {name:16} {share(rows):.4f} ({share(rows[::2]):.3f} / {share(rows[1::2]):.3f})"
                    f"  {statistics.mean(r[2] for r in rows):.4f}  {statistics.median(r[3] for r in rows):6.2f} s",
                    flush=True,
                )


if __name__ == "__main__":
    main()
