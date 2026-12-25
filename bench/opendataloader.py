#!/usr/bin/env python3
"""Markdown of the 200 documents of opendataloader-bench, scored by its own evaluator.

    git clone --depth 1 https://github.com/opendataloader-project/opendataloader-bench
    pip install apted beautifulsoup4 lxml rapidfuzz
    python bench/opendataloader.py opendataloader-bench --duckdb build/release/duckdb

Prints the published scores of the other engines, then ours: reading order (NID), tables
(TEDS), headings (MHS) and their mean per document. Writes only to prediction/duckdb-pdf
in the clone. Development looks at the documents with an odd number; the score of the even
ones, which nobody opens, is printed on a line of its own.
"""

import argparse
import json
import pathlib
import subprocess
import sys
import tempfile
import time

NAME = "duckdb-pdf"
METRICS = ("overall", "nid", "teds", "mhs")


def convert(repo, args):
    """Write one markdown file per document; returns the seconds the query took."""
    files = sorted((repo / "pdfs").glob("*.pdf"))
    names = ", ".join("'" + str(f).replace("'", "''") + "'" for f in files)
    folder = repo / "prediction" / NAME
    (folder / "markdown").mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as scratch:
        result = pathlib.Path(scratch, "markdown.json")
        sql = (
            f"SET threads = {args.threads}; COPY (SELECT f, pdf_text(f, {{format: 'markdown'}}) AS md "
            f"FROM (SELECT unnest([{names}]) AS f)) TO '{result}' (FORMAT json);"
        )
        start = time.perf_counter()
        command = [args.duckdb, "-no-agent", "-c", sql]
        out = subprocess.run(command, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        seconds = time.perf_counter() - start
        if out.returncode:
            sys.exit(out.stderr)
        for line in result.read_text(encoding="utf-8").splitlines():
            row = json.loads(line)
            path = folder / "markdown" / (pathlib.Path(row["f"]).stem + ".md")
            path.write_text(row["md"] or "", encoding="utf-8")
    summary = {
        "engine_name": NAME,
        "engine_version": "source",
        "processor": "",
        "document_count": len(files),
        "total_elapsed": seconds,
        "elapsed_per_doc": seconds / len(files),
        "date": time.strftime("%Y-%m-%d"),
    }
    (folder / "summary.json").write_text(json.dumps(summary, indent=2))
    return seconds


def mean(values):
    values = [v for v in values if v is not None]
    return sum(values) / len(values) if values else 0.0


def show(name, documents, note=""):
    scores = "  ".join(f"{m} {mean([d['scores'].get(m) for d in documents]):.3f}" for m in METRICS)
    print(f"{name:24} {scores}  {note}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("repo", type=pathlib.Path)
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--threads", type=int, default=4)
    args = parser.parse_args()
    repo = args.repo.resolve()
    seconds = convert(repo, args)
    evaluate = [sys.executable, "src/evaluator.py", "--engine", NAME, "--log-level", "WARNING"]
    subprocess.run(evaluate, cwd=repo, check=True, stdout=subprocess.DEVNULL)
    for path in sorted(repo.glob("prediction/*/evaluation.json")):
        documents = json.loads(path.read_text())["documents"]
        if path.parent.name != NAME:
            show(path.parent.name, documents, "published")
            continue
        show(NAME, documents, f"{seconds:.1f} s for all, {args.threads} threads")
        show("  held-back half", [d for d in documents if int(d["document_id"]) % 2 == 0])


if __name__ == "__main__":
    main()
