#!/usr/bin/env python3
"""Table extraction accuracy on published PDFs whose tables are known.

    python bench/tables.py --duckdb build/release/duckdb \
        --tools duckdb,pdfplumber,pymupdf,camelot-lattice,camelot-stream \
        --dataset <icdar2013-dataset> --tabula <tabula-java> --camelot <camelot> \
        --opendataloader <opendataloader-bench> --generated <folder of bench/make_tables.py>

Five sets, each optional:

- --dataset: the ICDAR 2013 table competition, 67 published EU and US government PDFs
  with hand-made table structure, which ship in tabulapdf/tabula-java under
  src/test/resources/technology/tabula/icdar2013-dataset.
- --opendataloader: the documents of opendataloader-project/opendataloader-bench that hold
  tables, with hand-made HTML (reports, papers, books, slides, forms).
- --camelot, --tabula: the test files of these two tools with the tables their own tests
  expect. Those are the output of that tool, checked by its authors, so only the cases
  whose expected table is what the page shows are used. They name one or a few tables of
  the page, so only the tables a tool found that share cells with them count.
- --generated: the documents of bench/make_tables.py, tables in some forty styles with the
  cells they were made from. Its pages without a table have no score; the summary says on how
  many of them a tool reported one.

Score: the competition's own measure. Every non-blank cell is paired with its
nearest non-blank neighbour to the right and below. Precision and recall count
the pairs a tool got right, with whitespace removed from the text. A table found
but cut into the wrong cells scores near zero, and prose reported as a table
costs precision. Relations are pooled per document; the summary is the mean over
documents, as in the competition.
"""

import argparse
import ast
import collections
import csv
import dataclasses
import json
import pathlib
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ET


def norm(text):
    # Some hand-made tables have an x for a ballot cross, and some keep the dots that lead from
    # a label to its value.
    return re.sub(r"\.{5,}$", "", re.sub(r"\s+", "", text or "")).casefold().replace("\u2717", "x")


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


def pooled(grids):
    return sum((relations(plain(g)) for g in grids), collections.Counter())


@dataclasses.dataclass
class Case:
    """One document: the accepted readings of its tables, each as pooled relations."""

    path: pathlib.Path
    readings: list
    page: int = 0  # 0 for the whole document
    all_tables: bool = True  # whether the readings hold every table of the page


def icdar_cases(root):
    for f in sorted(root.glob("*/*.pdf")):
        # Four documents have two accepted readings, such as us-011a and us-011b. A tool
        # gets the better of the two.
        exact = f.with_name(f.stem + "-str.xml")
        readings = [exact] if exact.exists() else sorted(f.parent.glob(f.stem + "[a-z]-str.xml"))
        yield Case(f, [truth(path) for path in readings])


def html_grid(table):
    """The cells of an HTML table, a merged cell in every place it covers."""
    grid = {}
    for r, row in enumerate(table.find_all("tr")):
        c = 0
        for index, cell in enumerate(row.find_all(["td", "th"])):
            while (r, c) in grid:
                c += 1
            width, height = int(cell.get("colspan", 1)), int(cell.get("rowspan", 1))
            for rr in range(r, r + height):
                for cc in range(c, c + width):
                    grid[(rr, cc)] = ((r, index), norm(cell.get_text()))
            c += width
    rows = max((r for r, _ in grid), default=-1) + 1
    columns = max((c for _, c in grid), default=-1) + 1
    return [[grid.get((r, c), (None, "")) for c in range(columns)] for r in range(rows)]


def opendataloader_cases(root):
    import bs4

    for f in sorted((root / "pdfs").glob("*.pdf")):
        markdown = (root / "ground-truth" / "markdown" / (f.stem + ".md")).read_text()
        found = bs4.BeautifulSoup(markdown, "html.parser").find_all("table")
        if found:
            yield Case(f, [sum((relations(html_grid(t)) for t in found), collections.Counter())])


# File, and the names of its tables in Camelot's tests/data.py.
CAMELOT_CASES = [
    ("anticlockwise_table_1.pdf", ["data_lattice_table_rotated"]),
    ("anticlockwise_table_2.pdf", ["data_network_table_rotated"]),
    ("background_lines_1.pdf", ["data_lattice_process_background"]),
    ("clockwise_table_1.pdf", ["data_lattice_table_rotated"]),
    ("clockwise_table_2.pdf", ["data_network_table_rotated"]),
    ("column_span_2.pdf", ["data_lattice_shift_text_left_top"]),
    ("detect_vertical_false.pdf", ["data_network_strip_text"]),
    ("health.pdf", ["data_stream"]),
    ("mexican_towns.pdf", ["data_stream_columns"]),
    ("multiple_tables.pdf", ["data_network_two_tables_b_1", "data_network_two_tables_b_2"]),
    ("split_text_lattice.pdf", ["data_lattice_split_text"]),
    ("stream_inner_outer_columns.pdf", ["data_stream_inner_outer_columns"]),
    ("superscript.pdf", ["data_stream_flag_size"]),
    ("table_region.pdf", ["data_lattice_table_regions"]),
    ("twotables_2.pdf", ["data_lattice_two_tables_1", "data_lattice_two_tables_2"]),
    ("vertical_header.pdf", ["data_network_vertical_headers"]),
]


def camelot_cases(root):
    # Only literals are read from data.py; it is not run.
    module = ast.parse((root / "tests" / "data.py").read_text())
    data = {}
    for node in module.body:
        if isinstance(node, ast.Assign):
            try:
                data.setdefault(node.targets[0].id, ast.literal_eval(node.value))
            except ValueError:
                base = node.value.value if isinstance(node.value, ast.Subscript) else None
                if isinstance(base, ast.Name) and base.id in data:  # name = other[1:]
                    ends = [node.value.slice.lower, node.value.slice.upper]
                    start, stop = (ast.literal_eval(e) if e else None for e in ends)
                    data[node.targets[0].id] = data[base.id][start:stop]
    for name, tables in CAMELOT_CASES:
        grids = [[[re.sub(r"</?s>", "", c) for c in row] for row in data[t]] for t in tables]
        yield Case(root / "tests" / "files" / name, [pooled(grids)], page=1, all_tables=False)


# File and page; the expected CSV has the name of the file.
TABULA_CASES = [
    ("Publication_of_award_of_Bids_for_Transport_Sector__August_2016.pdf", 1),
    ("argentina_diputados_voting_record.pdf", 1),
    ("frx_2012_disclosure.pdf", 1),
    ("schools.pdf", 1),
    ("spanning_cells.pdf", 1),
    ("spreadsheet_no_bounding_frame.pdf", 1),
    ("twotables.pdf", 1),
    ("us-020.pdf", 2),
]


def tabula_cases(root):
    folder = root / "src/test/resources/technology/tabula"
    for name, page in TABULA_CASES:
        with open(folder / "csv" / (pathlib.Path(name).stem + ".csv"), newline="") as f:
            yield Case(folder / name, [pooled([list(csv.reader(f))])], page=page, all_tables=False)


def generated_cases(root):
    for f in sorted(root.glob("*.pdf")):
        wanted = collections.Counter()
        for table in json.loads(f.with_suffix(".json").read_text()):
            grid = {}
            for r, row in enumerate(table):
                c = 0
                for index, (text, across, down) in enumerate(row):
                    while (r, c) in grid:
                        c += 1
                    for rr in range(r, r + down):
                        for cc in range(c, c + across):
                            grid[(rr, cc)] = ((r, index), norm(text))
            columns = max(c for _, c in grid) + 1
            wanted += relations([[grid.get((r, c), (None, "")) for c in range(columns)] for r in range(len(table))])
        yield Case(f, [wanted])


def run_duckdb(files, args):
    names = ", ".join("'" + str(f).replace("'", "''") + "'" for f in files)
    sql = f"""
        SELECT filename, page, table_index, list(cells ORDER BY row_index) AS grid
        FROM read_pdf([{names}], grain := 'table', auto_ocr := false{args.options})
        GROUP BY ALL ORDER BY ALL
    """
    out = subprocess.run([args.duckdb, "-no-agent", "-json"], input=sql, capture_output=True, text=True)
    if out.returncode or "Error" in out.stderr:
        sys.exit(out.stderr)
    grids = collections.defaultdict(list)
    for row in json.loads(out.stdout or "[]"):
        grid = row["grid"]
        grids[row["filename"]].append((row["page"], json.loads(grid) if isinstance(grid, str) else grid))
    return grids


def python_runner(find):
    def run(files, _):
        out = {}
        for f in files:
            try:
                out[str(f)] = list(find(str(f)))
            except Exception as error:  # a tool that fails on a file scores zero there
                print(f"{f.name}: {type(error).__name__}: {error}", file=sys.stderr)
        return out

    return run


def pdfplumber_tables(path):
    import pdfplumber

    return [(page.page_number, t) for page in pdfplumber.open(path).pages for t in page.extract_tables()]


def pymupdf_tables(path):
    import pymupdf

    return [(page.number + 1, t.extract()) for page in pymupdf.open(path) for t in page.find_tables().tables]


def camelot_tables(flavor):
    def find(path):
        import camelot

        tables = camelot.read_pdf(path, pages="all", flavor=flavor, suppress_stdout=True)
        return [(int(t.page), t.df.values.tolist()) for t in tables]

    return find


TOOLS = {
    "duckdb": run_duckdb,
    "pdfplumber": python_runner(pdfplumber_tables),
    "pymupdf": python_runner(pymupdf_tables),
    "camelot-lattice": python_runner(camelot_tables("lattice")),
    "camelot-stream": python_runner(camelot_tables("stream")),
}


def score_case(case, tables):
    found = [relations(plain(grid)) for page, grid in tables if case.page in (0, page)]
    scores = []
    for want in case.readings:
        used = found if case.all_tables else [grid for grid in found if grid & want]
        scores.append(score(sum(used, collections.Counter()), want))
    return max(scores, key=sum)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--dataset", type=pathlib.Path, help="folder icdar2013-dataset")
    parser.add_argument("--opendataloader", type=pathlib.Path, help="clone of opendataloader-project/opendataloader-bench")
    parser.add_argument("--camelot", type=pathlib.Path, help="clone of camelot-dev/camelot")
    parser.add_argument("--tabula", type=pathlib.Path, help="clone of tabulapdf/tabula-java")
    parser.add_argument("--generated", type=pathlib.Path, help="folder that bench/make_tables.py wrote")
    parser.add_argument("--duckdb", default="build/release/duckdb")
    parser.add_argument("--options", default="", help="extra read_pdf arguments, starting with a comma")
    parser.add_argument("--tools", default="duckdb")
    parser.add_argument("--detail", action="store_true", help="print one line per document")
    parser.add_argument("--half", choices=["odd", "even"], help="of opendataloader-bench and the generated tables, only the odd documents, used for development, or only the even ones")
    args = parser.parse_args()
    sets = [
        ("ICDAR 2013", args.dataset, icdar_cases),
        ("opendataloader-bench", args.opendataloader, opendataloader_cases),
        ("Camelot tests", args.camelot, camelot_cases),
        ("Tabula tests", args.tabula, tabula_cases),
        ("Generated tables", args.generated, generated_cases),
    ]
    for title, root, read_cases in sets:
        if not root:
            continue
        cases = list(read_cases(root))
        if args.half and read_cases in (opendataloader_cases, generated_cases):
            cases = [case for case in cases if int(case.path.stem.split("-")[-1]) % 2 == (args.half == "odd")]
        if len([s for s in sets if s[1]]) > 1:
            print(f"{title}:")
        for name in args.tools.split(","):
            start = time.perf_counter()
            result = TOOLS[name]([case.path for case in cases], args)
            seconds = time.perf_counter() - start
            scores, false_tables, without = [], 0, 0
            for case in cases:
                tables = result.get(str(case.path), [])
                if not any(case.readings):
                    without += 1
                    false_tables += bool(tables)
                    if args.detail:
                        print(f"{name}\t{case.path.stem}\t-\t-\t{len(tables)} tables")
                    continue
                precision, recall = score_case(case, tables)
                scores.append((precision, recall))
                if args.detail:
                    print(f"{name}\t{case.path.stem}\t{precision:.3f}\t{recall:.3f}\t{len(tables)} tables")
            p = sum(s[0] for s in scores) / len(scores)
            r = sum(s[1] for s in scores) / len(scores)
            f1 = 2 * p * r / (p + r) if p + r else 0.0
            print(f"{name:16} precision {p:.3f}  recall {r:.3f}  F1 {f1:.3f}  {seconds:6.2f} s  {len(scores)} documents")
            if without:
                print(f"{'':16} false tables on {false_tables} of {without} pages without one")


if __name__ == "__main__":
    main()
