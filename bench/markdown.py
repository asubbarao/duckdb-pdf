#!/usr/bin/env python3
"""Markdown quality and speed against pymupdf4llm.

    python bench/markdown.py --duckdb build/release/duckdb --tools duckdb,pymupdf4llm \
        [--dataset <icdar2013-dataset>] [<pdf or folder>...]

For the PDFs given, three numbers per tool, each the mean over the documents:

- letters: the share of the letters and digits of the page text, as PyMuPDF reads
  it, that are in the markdown too;
- order: the share of the text's runs of five words that are in the markdown, which
  drops when columns are read across or table cells are cut;
- headings: the share of a document's bookmarks that are headings in the markdown,
  over the documents that have bookmarks, and how many pairs of them keep their order
  of level (a chapter above its section).

With --dataset, the pipe tables are scored as bench/tables.py scores tables.
"""

import argparse
import collections
import itertools
import json
import pathlib
import re
import subprocess
import sys
import time
import unicodedata

import tables


def run_duckdb(files, args):
    names = ", ".join("'" + str(f).replace("'", "''") + "'" for f in files)
    sql = f"SELECT f, pdf_text(f, {{format: 'markdown'}}) AS md FROM (SELECT unnest([{names}]) AS f)"
    script = f"SET threads = {args.threads}; {sql}"
    out = subprocess.run([args.duckdb, "-no-agent", "-json", "-c", script], capture_output=True, text=True)
    if out.returncode:
        sys.exit(out.stderr)
    return {row["f"]: row["md"] or "" for row in json.loads(out.stdout)}


def run_pymupdf4llm(files, _):
    import pymupdf4llm

    result = {}
    for f in files:
        try:
            result[str(f)] = pymupdf4llm.to_markdown(str(f), show_progress=False)
        except Exception as error:  # a tool that fails on a file scores zero there
            print(f"pymupdf4llm: {f.name}: {error}", file=sys.stderr)
    return result


TOOLS = {"duckdb": run_duckdb, "pymupdf4llm": run_pymupdf4llm}


def plain(markdown):
    """The text without the marks around it."""
    markdown = re.sub(r"<br>", " ", markdown)
    markdown = re.sub(r"<!--.*?-->|</?(?:sup|sub|mark|u|s)>", "", markdown)
    return re.sub(r"\*+|(?<!\w)_+|_+(?!\w)|`|\\(?=\|)", "", markdown)


def pipe_tables(markdown):
    """The cells of each pipe table, without the line under the header."""
    found, rows = [], []
    for line in markdown.split("\n") + [""]:
        if line.startswith("|"):
            rows.append([c.strip() for c in re.split(r"(?<!\\)\|", line.strip())[1:-1]])
        elif rows:
            found.append([row for i, row in enumerate(rows) if i != 1])
            rows = []
    return found


def letters(text):
    return collections.Counter(c for c in unicodedata.normalize("NFKC", text).casefold() if c.isalnum())


def runs(text):
    words = re.findall(r"\w+", unicodedata.normalize("NFKC", text).casefold())
    return collections.Counter(zip(*(words[i:] for i in range(5))))


def kept(got, want):
    return sum((got & want).values()) / max(1, sum(want.values()))


def title_key(text):
    return re.sub(r"[\W_]+", "", unicodedata.normalize("NFKC", text)).casefold()


def heading_scores(markdown, bookmarks):
    """Share of the bookmarks that are headings, and of their pairs with levels in order."""
    code = re.compile(r"^(`{3,}).*?^\1", re.M | re.S)
    headings = [
        (len(m[1]), title_key(m[2])) for m in re.finditer(r"^(#+) (.*)$", plain(code.sub("", markdown)), re.M)
    ]
    levels = []
    for level, title in bookmarks:
        # Many bookmarks leave out the number in front of the title.
        match = next((h for h in headings if h[1].endswith(title) and len(h[1]) - len(title) <= 12), None)
        if match:
            headings.remove(match)
            levels.append((level, match[0]))
    pairs = [(a, b) for a, b in itertools.combinations(levels, 2) if a[0] != b[0]]
    in_order = sum((a[0] < b[0]) == (a[1] < b[1]) and a[1] != b[1] for a, b in pairs)
    return len(levels) / len(bookmarks), in_order / len(pairs) if pairs else None


def mean(values):
    values = [v for v in values if v is not None]
    return sum(values) / len(values) if values else 0.0


def score_documents(name, files, args):
    import pymupdf

    start = time.perf_counter()
    result = TOOLS[name](files, args)
    seconds = time.perf_counter() - start
    rows = []
    for f in files:
        document = pymupdf.open(f)
        want = "\n".join(page.get_text() for page in document)
        markdown = result.get(str(f), "")
        bookmarks = [(level, title_key(title)) for level, title, _ in document.get_toc() if title_key(title)]
        found, in_order = heading_scores(markdown, bookmarks) if len(bookmarks) > 2 else (None, None)
        got = plain(markdown)
        rows.append((kept(letters(got), letters(want)), kept(runs(got), runs(want)), found, in_order))
        if args.detail:
            print(name, f.name, *("-" if v is None else f"{v:.3f}" for v in rows[-1]), sep="\t")
    values = [mean(column) for column in zip(*rows)]
    print(
        f"{name:12} letters {values[0]:.3f}  order {values[1]:.3f}  headings {values[2]:.3f}  "
        f"levels {values[3]:.3f}  {seconds:.2f} s  {len(files)} documents"
    )


def score_tables(name, args):
    files = sorted(args.dataset.glob("*/*.pdf"))
    result = TOOLS[name](files, args)
    scores = []
    for f in files:
        exact = f.with_name(f.stem + "-str.xml")
        readings = [exact] if exact.exists() else sorted(f.parent.glob(f.stem + "[a-z]-str.xml"))
        grids = pipe_tables(plain(result.get(str(f), "")))
        got = sum((tables.relations(tables.plain(g)) for g in grids), collections.Counter())
        scores.append(max((tables.score(got, tables.truth(path)) for path in readings), key=sum))
    precision, recall = (sum(column) / len(scores) for column in zip(*scores))
    f1 = 2 * precision * recall / (precision + recall)
    print(f"{name:12} tables: precision {precision:.3f}  recall {recall:.3f}  F1 {f1:.3f}  {len(files)} documents")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs", nargs="*", type=pathlib.Path)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--dataset", type=pathlib.Path)
    parser.add_argument("--detail", action="store_true", help="print one line per document")
    args = parser.parse_args()
    files = [f for p in args.inputs for f in (sorted(p.rglob("*.pdf")) if p.is_dir() else [p])]
    for name in args.tools.split(","):
        if files:
            score_documents(name, files, args)
        if args.dataset:
            score_tables(name, args)


if __name__ == "__main__":
    main()
