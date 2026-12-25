#!/usr/bin/env python3
"""Text extraction: speed on any PDFs, accuracy where the right text is known.

    python bench/text.py --duckdb build/release/duckdb \
        --tools duckdb,pypdfium2,pymupdf,pypdf,pdfplumber,pdftotext \
        [--truth <file.pdf>=<file.txt>] <pdf or folder>...

Speed is wall time over the whole set, the median of --repeats runs and the
fastest one, with each library already imported. DuckDB's time is the query's own (.timer), so neither
side pays for process start. --threads sets DuckDB's; the Python tools use one
thread, which is what they do.

Accuracy is the share of characters that survive (1 - edit distance / length of
the longer text) after runs of whitespace become one space, so it sees wrong
characters, lost spaces and wrong reading order. py-pdf/benchmarks publishes a
hand-corrected text for the 117-page GeoTopo book in py-pdf/sample-files.

--corpus takes a folder of <category>/<name>.pdf and .txt, as bench/make_corpus.py makes,
and prints both the share of characters and the share of words that are right, as a mean
per category. --detail prints every document.
"""

import argparse
import collections
import pathlib
import re
import statistics
import subprocess
import sys
import time
import unicodedata


def duckdb_run(args, files, sql):
    names = ", ".join("'" + str(f).replace("'", "''") + "'" for f in files)
    script = [f"SET threads = {args.threads};", f"CREATE TEMP TABLE files AS SELECT unnest([{names}]) AS f;", ".timer on"]
    script += [sql] * args.repeats
    out = subprocess.run([args.duckdb, "-no-agent", "-list", "-noheader"], input="\n".join(script), capture_output=True, text=True)
    if out.returncode or "Error" in out.stderr:
        sys.exit(out.stderr)
    return [float(t) for t in re.findall(r"real ([\d.]+)", out.stdout + out.stderr)][-args.repeats :]


def duckdb_seconds(args, files):
    if len(files) == 1:
        source = "'" + str(files[0]).replace("'", "''") + "'"
        return duckdb_run(args, files, f"SELECT sum(length(text)) FROM read_pdf({source}, auto_ocr := false);")
    return duckdb_run(args, files, "SELECT sum(length(pdf_text(f))) FROM files;")


def duckdb_text(args, path):
    sql = f"SELECT string_agg(text, chr(10) ORDER BY page) FROM read_pdf('{path}', auto_ocr := false);"
    return subprocess.run([args.duckdb, "-no-agent", "-list", "-noheader", "-c", sql], capture_output=True, text=True, check=True).stdout


def pypdfium2_text(path):
    import pypdfium2

    return "\n".join(page.get_textpage().get_text_range() for page in pypdfium2.PdfDocument(path))


def pymupdf_text(path):
    import pymupdf

    return "\n".join(page.get_text() for page in pymupdf.open(path))


def pypdf_text(path):
    import pypdf

    return "\n".join(page.extract_text() for page in pypdf.PdfReader(path).pages)


def pdfplumber_text(path):
    import pdfplumber

    with pdfplumber.open(path) as doc:
        return "\n".join(page.extract_text() or "" for page in doc.pages)


def pdftotext_text(path):
    return subprocess.run(["pdftotext", str(path), "-"], capture_output=True).stdout.decode("utf-8", "replace")


PYTHON = {
    "pypdfium2": pypdfium2_text,
    "pymupdf": pymupdf_text,
    "pypdf": pypdf_text,
    "pdfplumber": pdfplumber_text,
    "pdftotext": pdftotext_text,
}


# Chinese, Japanese and Thai put no space between words, so a line end there is no space.
UNSPACED = "[\u0e00-\u0e7f\u3000-\u30ff\u3400-\u9fff\uf900-\ufaff\uff00-\uffef]"


def flat(text):
    text = re.sub(rf"(?<={UNSPACED})[ \t]*[\r\n]+[ \t]*(?={UNSPACED})", "", unicodedata.normalize("NFC", text))
    return re.sub(r"\s+", " ", text).strip()


def accuracy(got, want):
    from rapidfuzz.distance import Levenshtein

    return Levenshtein.normalized_similarity(flat(got), flat(want))


def words_right(got, want):
    """The F1 score of the words, whatever their order."""
    got, want = (collections.Counter(re.findall(rf"{UNSPACED}|\S+?(?={UNSPACED}|\s|$)", flat(t))) for t in (got, want))
    return 2 * sum((got & want).values()) / max(1, sum(got.values()) + sum(want.values()))


def score_corpus(args, name):
    scores = collections.defaultdict(list)
    for pdf in sorted(args.corpus.rglob("*.pdf")):
        want = pdf.with_suffix(".txt").read_text(encoding="utf-8")
        got = duckdb_text(args, pdf) if name == "duckdb" else PYTHON[name](pdf)
        scores[pdf.parent.name].append((accuracy(got, want), words_right(got, want)))
        if args.detail:
            print(f"{name:12} {scores[pdf.parent.name][-1][0]:.4f} {scores[pdf.parent.name][-1][1]:.4f}  {pdf.stem}")
    return {category: tuple(map(statistics.mean, zip(*pairs))) for category, pairs in scores.items()}


def print_corpus(results):
    """One line per category, one column per tool: characters / words."""
    print(f"{'':14}" + "".join(f"{name:>16}" for name in results))
    categories = sorted(set().union(*results.values()))
    for category in categories:
        print(f"{category:14}" + "".join("   {:.3f} / {:.3f}".format(*r[category]) for r in results.values()))
    means = [[statistics.mean(r[c][i] for c in categories) for i in (0, 1)] for r in results.values()]
    print(f"{'mean':14}" + "".join("   {:.3f} / {:.3f}".format(*mean) for mean in means))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs", nargs="*", type=pathlib.Path)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--threads", type=int, default=1)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--truth", action="append", default=[], metavar="PDF=TXT")
    parser.add_argument("--corpus", type=pathlib.Path)
    parser.add_argument("--detail", action="store_true", help="with --corpus, print every document")
    args = parser.parse_args()
    files = [f for p in args.inputs for f in (sorted(p.rglob("*.pdf")) if p.is_dir() else [p])]
    if args.corpus:
        print_corpus({name: score_corpus(args, name) for name in args.tools.split(",")})
    for name in args.tools.split(","):
        if files:
            if name == "duckdb":
                seconds = duckdb_seconds(args, files)
            else:
                PYTHON[name](files[0])
                seconds = []
                for _ in range(args.repeats):
                    start = time.perf_counter()
                    for f in files:
                        PYTHON[name](f)
                    seconds.append(time.perf_counter() - start)
            threads = f", {args.threads} threads" if name == "duckdb" else ""
            runs = f"{len(seconds)} runs, {len(files)} files{threads}"
            print(f"{name:12} {statistics.median(seconds):8.3f} s median {min(seconds):8.3f} s best  {runs}")
        for pair in args.truth:
            pdf, txt = pair.split("=")
            got = duckdb_text(args, pdf) if name == "duckdb" else PYTHON[name](pdf)
            print(f"{name:12} {accuracy(got, pathlib.Path(txt).read_text()):8.4f} accuracy  {pathlib.Path(pdf).name}")


if __name__ == "__main__":
    main()
