#!/usr/bin/env python3
"""pdf_check against the public PDF/A test files, whose names say what is right.

    git clone --depth 1 https://github.com/veraPDF/veraPDF-corpus
    python bench/pdfa.py veraPDF-corpus --duckdb build/release/duckdb

A "pass" file must give no rows. A "fail" file must give at least one; whether one of them
stands under the clause in the file's name is counted separately, because one mistake often
breaks two clauses and part 1 numbers some of them differently. Covers the levels that
pdf_check knows: 1b, 2b, 2u and 3b, the Isartor files (1b) and those of the TWG. The files
for tagging (level A) are left out, since tags are not checked.
"""

import argparse
import collections
import json
import pathlib
import re
import subprocess

FOLDERS = {
    "PDF_A-1b": "pdfa-1b",
    "Isartor test files": "pdfa-1b",
    "PDF_A-2b": "pdfa-2b",
    "PDF_A-2u": "pdfa-2u",
    "PDF_A-3b": "pdfa-3b",
    "TWG test files": None,  # the part is in the file name
}


def cases(corpus):
    for folder, standard in FOLDERS.items():
        for path in sorted((corpus / folder).rglob("*.pdf")):
            verdict = re.search(r"-(pass|fail)-", path.name)
            if not verdict:
                continue
            clause = re.search(r"(\d(?:-\d+)+)-t\d+", path.name)
            part = re.search(r"-pdfa(\d)-", path.name)
            yield {
                "folder": folder,
                "standard": standard or f"pdfa-{part[1]}b",
                "path": path,
                "verdict": verdict[1],
                "clause": clause[1].replace("-", ".") if clause else None,
            }


def check(duckdb, batch):
    """The clauses reported for each file of the batch, None when it could not be read."""
    statements = []
    for index, case in enumerate(batch):
        path = str(case["path"]).replace("'", "''")
        statements.append(f"SELECT '@@{index}' AS mark;")
        statements.append(f"SELECT clause FROM pdf_check('{path}', standard := '{case['standard']}');")
    run = subprocess.run([duckdb, "-json"], input="\n".join(statements), capture_output=True, text=True)
    parts = re.split(r'\[\{"mark":"@@(\d+)"\}\]\n?', run.stdout)
    found = [None] * len(batch)
    for index, rows in zip(parts[1::2], parts[2::2]):
        rows = rows.strip()
        found[int(index)] = [row["clause"] for row in json.loads(rows)] if rows.startswith('[{"') else []
    failed = [line for line in run.stderr.splitlines() if "Error" in line]
    return found, failed


def related(clause, wanted):
    return clause == wanted or clause.startswith(wanted + ".") or wanted.startswith(clause + ".")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("corpus", type=pathlib.Path)
    parser.add_argument("--duckdb", default="duckdb")
    args = parser.parse_args()

    every = list(cases(args.corpus))
    counts = collections.defaultdict(collections.Counter)
    for start in range(0, len(every), 100):
        batch = every[start : start + 100]
        results, errors = check(args.duckdb, batch)
        for error in errors:
            print("not read:", error)
        for case, clauses in zip(batch, results):
            row = counts[case["folder"]]
            row[case["verdict"]] += 1
            right = clauses == [] if case["verdict"] == "pass" else bool(clauses)
            row[case["verdict"] + " right"] += right
            if not right:
                print("differs:", case["path"].name, clauses)
            elif case["verdict"] == "fail" and case["clause"]:
                row["named"] += any(related(clause, case["clause"]) for clause in clauses)
                row["with clause"] += 1
    print(f"{'':20} {'good files':>14} {'broken files':>14} {'same clause':>14}")
    for folder, row in counts.items():
        good = f"{row['pass right']}/{row['pass']}"
        broken = f"{row['fail right']}/{row['fail']}"
        print(f"{folder:20} {good:>14} {broken:>14} {row['named']:>8}/{row['with clause']}")


if __name__ == "__main__":
    main()
