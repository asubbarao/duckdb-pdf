#!/usr/bin/env python3
"""Table extraction accuracy on the ICDAR 2013 table competition dataset.

    python bench/tables.py --dataset <icdar2013-dataset> --duckdb build/release/duckdb \
        --tools duckdb,pdfplumber,pymupdf,camelot-lattice,camelot-stream

The dataset (67 published EU and US government PDFs with hand-made table
structure) ships in tabulapdf/tabula-java under
src/test/resources/technology/tabula/icdar2013-dataset.

Score: the competition's own measure. Every non-blank cell is paired with its
nearest non-blank neighbour to the right and below. Precision and recall count
the pairs a tool got right, with whitespace removed from the text. A table found
but cut into the wrong cells scores near zero, and prose reported as a table
costs precision. Relations are pooled per document; the summary is the mean over
documents, as in the competition.
"""

import argparse
import collections
import json
import pathlib
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ET


def norm(text):
    return re.sub(r"\s+", "", text or "").casefold()


def relations(grid):
    """grid: rows of (cell id, text). Returns a Counter of (from, to, direction)."""
    found = {}
    rows = len(grid)
    cols = max((len(r) for r in grid), default=0)

    def at(r, c):
        return grid[r][c] if c < len(grid[r]) else (None, "")

    for r in range(rows):
        for c in range(cols):
            cell, text = at(r, c)
            if not text:
                continue
            for direction, steps in (
                ("right", ((r, k) for k in range(c + 1, cols))),
                ("down", ((k, c) for k in range(r + 1, rows))),
            ):
                for rr, cc in steps:
                    other, other_text = at(rr, cc)
                    if other == cell or not other_text:
                        continue
                    found[(cell, other, direction)] = (text, other_text, direction)
                    break
    return collections.Counter(found.values())


def truth(xml_path):
    total = collections.Counter()
    for region in ET.parse(xml_path).getroot().iter("region"):
        cells = {}
        for index, cell in enumerate(region.iter("cell")):
            r0, c0 = int(cell.get("start-row")), int(cell.get("start-col"))
            r1, c1 = int(cell.get("end-row", r0)), int(cell.get("end-col", c0))
            text = norm(cell.findtext("content"))
            for r in range(r0, r1 + 1):
                for c in range(c0, c1 + 1):
                    cells[(r, c)] = (index, text)
        if not cells:
            continue
        rows = max(r for r, _ in cells) + 1
        cols = max(c for _, c in cells) + 1
        total += relations([[cells.get((r, c), (None, "")) for c in range(cols)] for r in range(rows)])
    return total


def score(got, want):
    right = sum((want & got).values())
    precision = right / sum(got.values()) if got else 0.0
    recall = right / sum(want.values()) if want else 0.0
    return precision, recall


def plain(grid):
    return [[((r, c), norm(text)) for c, text in enumerate(row)] for r, row in enumerate(grid)]


def run_duckdb(files, args):
    sql = f"""
        SELECT filename, page, table_index, list(cells ORDER BY row_index) AS grid
        FROM read_pdf('{args.glob}', grain := 'table', auto_ocr := false{args.options})
        GROUP BY ALL ORDER BY ALL
    """
    out = subprocess.run([args.duckdb, "-no-agent", "-json", "-c", sql], capture_output=True, text=True)
    if out.returncode:
        sys.exit(out.stderr)
    grids = collections.defaultdict(list)
    for row in json.loads(out.stdout or "[]"):
        grid = row["grid"]
        grids[row["filename"]].append(json.loads(grid) if isinstance(grid, str) else grid)
    return grids


def run_pdfplumber(files, _):
    import pdfplumber

    return {str(f): [t for page in pdfplumber.open(f).pages for t in page.extract_tables()] for f in files}


def run_pymupdf(files, _):
    import pymupdf

    return {str(f): [t.extract() for page in pymupdf.open(f) for t in page.find_tables().tables] for f in files}


def camelot_runner(flavor):
    def run(files, _):
        import camelot

        out = {}
        for f in files:
            try:
                tables = camelot.read_pdf(str(f), pages="all", flavor=flavor, suppress_stdout=True)
                out[str(f)] = [t.df.values.tolist() for t in tables]
            except Exception as error:  # a tool that fails on a file scores zero there
                print(f"camelot {flavor}: {f.name}: {error}", file=sys.stderr)
                out[str(f)] = []
        return out

    return run


TOOLS = {
    "duckdb": run_duckdb,
    "pdfplumber": run_pdfplumber,
    "pymupdf": run_pymupdf,
    "camelot-lattice": camelot_runner("lattice"),
    "camelot-stream": camelot_runner("stream"),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dataset", type=pathlib.Path, required=True)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--options", default="", help="extra read_pdf arguments, starting with a comma")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--detail", action="store_true", help="print one line per document")
    args = parser.parse_args()
    args.glob = str(args.dataset / "*" / "*.pdf")
    files = sorted(args.dataset.glob("*/*.pdf"))
    truths = {}
    for f in files:
        # Four documents have two accepted readings, such as us-011a and us-011b. A tool
        # gets the better of the two.
        exact = f.with_name(f.stem + "-str.xml")
        readings = [exact] if exact.exists() else sorted(f.parent.glob(f.stem + "[a-z]-str.xml"))
        truths[str(f)] = [truth(path) for path in readings]
    for name in args.tools.split(","):
        start = time.perf_counter()
        result = TOOLS[name](files, args)
        seconds = time.perf_counter() - start
        scores = []
        for f in files:
            got = sum((relations(plain(g)) for g in result.get(str(f), [])), collections.Counter())
            precision, recall = max((score(got, want) for want in truths[str(f)]), key=sum)
            scores.append((precision, recall))
            if args.detail:
                print(f"{name}\t{f.stem}\t{precision:.3f}\t{recall:.3f}\t{len(result.get(str(f), []))} tables")
        p = sum(s[0] for s in scores) / len(scores)
        r = sum(s[1] for s in scores) / len(scores)
        f1 = 2 * p * r / (p + r) if p + r else 0.0
        print(f"{name:16} precision {p:.3f}  recall {r:.3f}  F1 {f1:.3f}  {seconds:6.2f} s  {len(files)} documents")


if __name__ == "__main__":
    main()
