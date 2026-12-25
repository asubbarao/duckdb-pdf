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

With --structure and a folder of bench/make_markdown.py, whose documents come with the
Markdown they were typed in, seven numbers per tool and half of the seeds, each the mean over
the documents that have such parts:

- text: the share of characters that survive in order, without the marks of Markdown;
- headings, paragraphs, items, tables, code, style: F1. A heading is right when its text is
  and it is as deep below the title as it should be; a paragraph when it is one block, not cut
  and not joined; an item when its depth and its kind of marker are right too; a table by its
  cells next to each other; code by its lines with their indents; style by the words in bold,
  italic or code type.

Running heads and page numbers are left out of all of these.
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


def run_markitdown(files, _):
    import markitdown

    converter = markitdown.MarkItDown()
    return {str(f): converter.convert(str(f)).text_content for f in files}


TOOLS = {"duckdb": run_duckdb, "pymupdf4llm": run_pymupdf4llm, "markitdown": run_markitdown}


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


ITEM = re.compile(r"( *)([-*+]|\d{1,3}[.)]) +(.*)")
STYLED = re.compile(r"(\*{1,3}|`|(?<!\w)_)(?=\S)(.+?)(?<=\S)\1")


def squeezed(text):
    """Text to compare: one kind of space, quote and dash, and no marks."""
    text = unicodedata.normalize("NFKC", plain(re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", text)))
    return re.sub(r"\s+", "", text.translate(str.maketrans("\u2018\u2019\u201c\u201d\u2011", "''\"\"-")))


def structure(markdown):
    """Counters of the parts of a Markdown text, and its plain text."""
    parts = {name: collections.Counter() for name in ("headings", "paragraphs", "items", "tables", "code", "style")}
    markdown = re.sub(r"<!--.*?-->|\*\*==>.*?<==\*\*", "", markdown)
    text, block, indents = [], [], []
    base = None

    def end_paragraph():
        if block:
            parts["paragraphs"][squeezed(" ".join(block))] += 1
            block.clear()

    code = None
    for line in markdown.split("\n"):
        if line.lstrip().startswith("```"):
            end_paragraph()
            code = [] if code is None else None
            continue
        if code is not None:
            code.append(line)
            text.append(squeezed(line))
            if line.strip():
                parts["code"][line.rstrip()] += 1
            continue
        text.append(squeezed(re.sub(r"^\s*(#+|>|[-*+]) |\||^[|:-]+$", "", line)))
        heading, item = re.match(r"(#+) +(.*)", line), ITEM.match(line)
        content = heading[2] if heading else item[3] if item else line
        if not heading and not line.startswith("|"):
            for mark, run in STYLED.findall(content):
                kind = "code" if mark == "`" else "both" if len(mark) == 3 else "bold" if len(mark) == 2 else "italic"
                parts["style"].update((kind, squeezed(word).strip(".,;:")) for word in run.split())
        if not line.strip() or heading or item or line.startswith("|"):
            end_paragraph()
        if heading:
            base = len(heading[1]) if base is None else base
            parts["headings"][(len(heading[1]) - base, squeezed(heading[2]))] += 1
        elif item:
            while indents and indents[-1] > len(item[1]):
                indents.pop()
            if not indents or indents[-1] < len(item[1]):
                indents.append(len(item[1]))
            parts["items"][(len(indents), item[2][-1] if item[2][-1] in ".)" else "-", squeezed(item[3]))] += 1
        elif line.strip() and not line.startswith("|"):
            block.append(re.sub(r"^\s*> ?", "", line))
            indents = indents if line.startswith(" ") else []
    end_paragraph()
    for grid in pipe_tables(plain(markdown)):
        parts["tables"] += tables.relations(tables.plain(grid))
    return parts, "".join(text)


def without_running_heads(markdown):
    lines = markdown.split("\n")
    furniture = re.compile(r"[#*_\s]*(?:\d{1,2}|The Two Clocks of the Harbour)[*_\s]*")
    return "\n".join(line for line in lines if line.startswith("#") or not furniture.fullmatch(line))


def score_structure(name, args):
    from rapidfuzz.distance import Indel

    files = sorted(args.structure.glob("*.pdf"))
    start = time.perf_counter()
    result = TOOLS[name](files, args)
    seconds = time.perf_counter() - start
    halves = {"odd": [], "even": []}
    for f in files:
        want, want_text = structure(f.with_suffix(".md").read_text(encoding="utf-8"))
        got, got_text = structure(without_running_heads(result.get(str(f), "")))
        row = {"text": Indel.normalized_similarity(got_text, want_text)}
        for part, truth in want.items():
            if truth:
                row[part] = 2 * sum((truth & got[part]).values()) / (sum(truth.values()) + sum(got[part].values()))
        halves["even" if int(f.name.split("-")[0]) % 2 == 0 else "odd"].append(row)
        if args.detail:
            print(name, f.name, *(f"{k} {v:.2f}" for k, v in row.items()), sep="\t")
    for half, rows in halves.items():
        if rows:
            names = ("text", "headings", "paragraphs", "items", "tables", "code", "style")
            scores = "  ".join(f"{k} {mean([r.get(k) for r in rows]):.3f}" for k in names)
            print(f"{name:12} {half:4} {scores}  {len(rows)} documents, {seconds:.1f} s for both halves")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("inputs", nargs="*", type=pathlib.Path)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--dataset", type=pathlib.Path)
    parser.add_argument("--structure", type=pathlib.Path, help="folder that bench/make_markdown.py filled")
    parser.add_argument("--detail", action="store_true", help="print one line per document")
    args = parser.parse_args()
    files = [f for p in args.inputs for f in (sorted(p.rglob("*.pdf")) if p.is_dir() else [p])]
    for name in args.tools.split(","):
        if files:
            score_documents(name, files, args)
        if args.dataset:
            score_tables(name, args)
        if args.structure:
            score_structure(name, args)


if __name__ == "__main__":
    main()
