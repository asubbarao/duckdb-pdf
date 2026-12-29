# Cookbook

Recipes for the `pdf` extension. Each has a goal, SQL that runs and what to watch out for. The
[README](README.md) lists every function, option and column.

Load the extension first (`INSTALL pdf FROM community; LOAD pdf;`, or see
[Building](README.md#building)), and put your own file names in.

1. [Chunks for a language model](#chunks-for-a-language-model)
2. [Full-text search](#full-text-search)
3. [Tables from a scan](#tables-from-a-scan)
4. [Scans: OCR once](#scans-ocr-once)
5. [Words with boxes](#words-with-boxes)
6. [Find broken files](#find-broken-files)
7. [Was a signed file changed?](#was-a-signed-file-changed)
8. [Merge, split and stamp](#merge-split-and-stamp)
9. [Remove a word from a file](#remove-a-word-from-a-file)
10. [Pages as pictures](#pages-as-pictures)
11. [Reports as PDF](#reports-as-pdf)
12. [Files from the web](#files-from-the-web)
13. [The contents of a long document](#the-contents-of-a-long-document)
14. [Tagged files](#tagged-files)

## Chunks for a language model

**Goal:** one table with pieces of text from a folder of PDFs, ready for embeddings. Each piece knows its
file, its pages and the heading above it.

```sql
CREATE TABLE chunks AS
FROM read_pdf('docs/*.pdf', grain := 'chunk', chunk_size := 1200, overlap := 150);

SELECT file, chunk_idx, heading, page_start, page_end, n_chars
FROM chunks
ORDER BY file, chunk_idx;
```

Add the embeddings with a model of your choice, and search them with the `vss` extension:

```sql
ALTER TABLE chunks ADD COLUMN embedding FLOAT[384];
-- UPDATE chunks SET embedding = my_embedder(text);

INSTALL vss; LOAD vss;
SET hnsw_enable_experimental_persistence = true;  -- for a database on disk
CREATE INDEX chunks_hnsw ON chunks USING HNSW (embedding);
```

**Watch out:** the extension calls no model, so `my_embedder` is yours. Pages without a text layer are read
through OCR, which is slow for many scans: [do that once](#scans-ocr-once), or skip those pages with
`auto_ocr := false`. A whole script is in [`examples/rag_pdf_vss.sql`](examples/rag_pdf_vss.sql).

## Full-text search

**Goal:** find the pages of a folder that match a word, best match first.

```sql
INSTALL fts; LOAD fts;

CREATE TABLE pages AS
SELECT row_number() OVER () AS id, filename, page, text
FROM read_pdf('docs/*.pdf');

PRAGMA create_fts_index('pages', 'id', 'text');

SELECT filename, page, score
FROM (SELECT *, fts_main_pages.match_bm25(id, 'liquor') AS score FROM pages)
WHERE score IS NOT NULL
ORDER BY score DESC
LIMIT 10;
```

**Watch out:** the index does not follow the table. Run the `PRAGMA` again with `overwrite = 1` after you add
pages. For a single search you need no index:

```sql
SELECT filename, page, text FROM read_pdf('docs/*.pdf', grain := 'line') WHERE text ILIKE '%duck%';
```

## Tables from a scan

**Goal:** the rows of an invoice that was scanned.

```sql
SELECT page, table_index, row_index, cells
FROM read_pdf('scanned.pdf', grain := 'table');

-- The words behind it, with how sure the OCR is of each
SELECT page, word, x0, y0, confidence
FROM read_pdf_words('scanned.pdf')
WHERE source = 'ocr'
ORDER BY confidence;
```

A page without a text layer is read through OCR without asking. `ocr := true` does so for every page, for
example when the text layer of a scan is bad.

You can help Tesseract when you know what is on the page:

```sql
-- Only digits
SELECT page, text
FROM read_pdf('invoice_scan.pdf', ocr := true, ocr_psm := 6,
              ocr_vars := MAP {'tessedit_char_whitelist': '0123456789.,$'});

-- One page as a picture, with the position of each word as TSV
SELECT ocr_image(pdf_render('scan.pdf', 1, {dpi: 300}), {psm: 6, format: 'tsv'});
```

**Watch out:** OCR makes mistakes. In the test file of this repository "Item" comes back as "ltem". Look at
`confidence`, and at `ocr_confidence` for a page, before you trust an amount.

## Scans: OCR once

**Goal:** a copy of a scan with a text layer, so that no later query needs OCR.

```sql
FROM pdf_ocr('scan.pdf', 'scan.searchable.pdf');

SELECT page, text FROM read_pdf('scan.searchable.pdf');
SELECT chunk_idx, page_start, text FROM read_pdf('scan.searchable.pdf', grain := 'chunk');
```

The pages look the same, and links and bookmarks stay. Pages that have text already are left as they are.

**Watch out:** `force := true` reads those pages too, and then their text is there twice.

## Words with boxes

**Goal:** the position of each word, for example to highlight a match in a viewer.

```sql
CREATE TABLE words AS
SELECT filename, page, line, word, x0, y0, x1, y1, page_width, page_height
FROM read_pdf_words('docs/*.pdf');

-- The lines, without reading the files again
SELECT filename, page, line, string_agg(word, ' ' ORDER BY x0) AS text
FROM words
GROUP BY ALL
ORDER BY ALL;

-- The box of a match as a share of the page, for a picture of any size
SELECT filename, page, x0 / page_width AS "left", y0 / page_height AS top,
       (x1 - x0) / page_width AS width, (y1 - y0) / page_height AS height
FROM words
WHERE word ILIKE 'duckdb';
```

**Watch out:** `ORDER BY x0` is right for upright lines. For text that is set sideways use
`read_pdf(..., grain := 'line')`. When you need only the size of the pages, `pdf_objects(..., kind := 'pages')`
is faster.

## Find broken files

**Goal:** read a folder in which some files are damaged or locked, and list those files.

```sql
SELECT filename, page, text
FROM read_pdf('docs/*.pdf', ignore_errors := true)
WHERE text ILIKE '%invoice%';

SELECT file FROM glob('docs/*.pdf')
EXCEPT
SELECT file FROM pdf_info('docs/*.pdf', ignore_errors := true);
```

**Watch out:** without `ignore_errors := true` one bad file stops the query. A file with a password counts as
one that cannot be read, unless you give the `password`. To try a repair, use
`pdf_rewrite(input, output, {mode: 'repair'})`.

## Was a signed file changed?

**Goal:** see whether a signature is intact and whether something was added after signing.

```sql
SELECT file, field_name, signer_name, signing_time, verified, covers_whole_file
FROM pdf_objects('contracts/*.pdf', kind := 'signatures');

-- What was changed after somebody had signed
SELECT file, revision_index, change, kind, page, name, old_value, new_value
FROM pdf_objects('contracts/*.pdf', kind := 'changes')
WHERE after_signature;

-- The file as it was signed
SELECT pdf_rewrite(file, 'as_signed.pdf', {mode: 'revision', revision: revision_index})
FROM pdf_objects('contract.pdf', kind := 'signatures') LIMIT 1;
```

`verified` with `covers_whole_file = false` is the case to look at: the signed part is intact, but the file
grew afterwards. A further signature does that too, and is no reason to worry.

**Watch out:** `verified` does not say who signed: a certificate that somebody made for themselves passes too. Give the
certificates that you trust, and ask for `trusted`:

```sql
SELECT file, certificate_name, issuer, trusted, trust_problem, timestamp_time
FROM pdf_objects('contracts/*.pdf', kind := 'signatures', trust := 'roots.pem');
```

A program can also write a file anew, and then the older revisions are gone.

## Keep a log of files

**Goal:** notice when a file in a folder changes, also one that is not signed.

```sql
CREATE TABLE IF NOT EXISTS file_log (seen TIMESTAMP, file VARCHAR, sha256 VARCHAR);
INSERT INTO file_log
SELECT now()::TIMESTAMP, filename, sha256(content) FROM read_blob('contracts/*.pdf') AS f
WHERE NOT EXISTS (FROM file_log AS l WHERE l.file = f.filename AND l.sha256 = sha256(f.content));
-- Files with more than one state
SELECT file, list(seen ORDER BY seen) FROM file_log GROUP BY file HAVING count(*) > 1;
```

Run the `INSERT` as often as you like: it adds a row only for a new state.

## Merge, split and stamp

**Goal:** everyday work on files, for a whole folder.

```sql
-- Join a folder, then make the result smaller
SELECT pdf_rewrite(pdf_merge(list(file ORDER BY file), 'combined.pdf'), 'combined_small.pdf', {mode: 'compress'})
FROM glob('docs/*.pdf');

-- One file per page
SELECT page, file FROM pdf_split('combined.pdf', 'out');

-- A batch from a scanner: a new file after each blank page
SELECT document, first_page, last_page, page_count, file
FROM pdf_split('batch.pdf', 'out', mode := 'blank');

-- A number on each page: ACME000100, ACME000101 and so on
SELECT pdf_stamp('deposition.pdf', 'numbered.pdf', {mode: 'bates', prefix: 'ACME', start: 100});

-- A word across each page, and it can still be searched
SELECT pdf_stamp('report.pdf', 'draft.pdf', {mode: 'watermark', text: 'DRAFT', opacity: 0.15});
```

These functions return the path of the output, so that one can be the input of the next.

**Watch out:** an output file that exists is replaced. The directory has to exist, and the output cannot be
the input. If blank pages of a scan are missed, lower `blank_threshold` a little, for example to 0.99.

## Remove a word from a file

**Goal:** find words and take them out for good.

```sql
SET VARIABLE boxes = (
  SELECT list({page: page, x: x0, y: page_height - y1, w: x1 - x0, h: y1 - y0})
  FROM read_pdf_words('report.pdf')
  WHERE word ILIKE 'fox%'
);
SELECT * FROM pdf_redact('report.pdf', 'redacted.pdf', getvariable('boxes'), method := 'text');

-- No row: the word is gone
SELECT page, word FROM read_pdf_words('redacted.pdf') WHERE word ILIKE 'fox%';
```

**Watch out:** `pdf_redact` counts `y` from the bottom of the page and the word reader from the top, which is
why the query turns it over. This is right for upright pages that are not cropped. The column
`method` says for which pages a picture was needed. A word inside a picture is not found by
`read_pdf_words` unless you read the page with `ocr := true`.

## Pages as pictures

**Goal:** pictures of pages, for a preview or a vision model.

```sql
SELECT file, page, png FROM pdf_render('docs/*.pdf', dpi := 100);

-- As files: previews/<file name>/p1.png and so on
SELECT file, page, out_path FROM pdf_render('docs/*.pdf', output_dir := 'previews', dpi := 100);

-- One page to a file of your choice
COPY (SELECT pdf_render('report.pdf', 1, {dpi: 100})) TO 'page1.png' (FORMAT blob);
```

To get the pictures that are inside a file, as they are stored:

```sql
SELECT file, page, image_index, width, height, format, octet_length(data) AS bytes
FROM pdf_objects('scans/*.pdf', kind := 'images');
```

**Watch out:** look at `format` before you use `data`. `jpeg` and `png` open in any program. `ccitt` and `raw`
need `width`, `height`, `bits_per_component` and `colorspace` to be read.

## Reports as PDF

**Goal:** a PDF from a query, a text or an Office document.

```sql
COPY (SELECT file, page_count, file_size FROM pdf_info('docs/*.pdf') ORDER BY file)
TO 'census.pdf' (FORMAT pdf,
                 LAYOUT 'table',   -- without it, one line of text per row
                 TITLE 'Folder census',
                 PAGE_SIZE 'a4',
                 FONT_SIZE 11,
                 HEADER 'Internal',
                 FOOTER 'page {page}');

SELECT write_pdf('Hello from DuckDB.', 'hello.pdf');
```

```sql
SELECT to_pdf('resume.docx');   -- writes resume.pdf
```

**Watch out:** `COPY` and `write_pdf` print Latin, Greek and Cyrillic letters, and another character is an
error. For other scripts, write an HTML file and convert it with `to_pdf`, which needs LibreOffice or, on
macOS, another Office application.

## Files from the web

**Goal:** read a PDF without saving it first.

```sql
INSTALL httpfs; LOAD httpfs;

SELECT page, text FROM 'https://example.com/report.pdf';

-- Fetch once, use twice
SELECT pdf_text(content) AS body, pdf_render(content, 1) AS first_page
FROM read_blob('https://example.com/report.pdf');
```

**Watch out:** `pdf_text`, `pdf_render` and `ocr_image` take a BLOB. The functions in `FROM` take a path, which can be a URL. The
functions that write a PDF need local files.

## The contents of a long document

**Goal:** see the shape of a 100-page manual before you read it: every section, where it starts, how long it
is and how it opens. It needs a file with bookmarks.

```sql
WITH words AS (
  FROM read_pdf_words('https://blobs.duckdb.org/docs/ducklake-docs.pdf')
), lines AS (       -- read_pdf_words numbers lines per page, already in column order;
                    -- rotated text gets its own lines after the upright ones
  SELECT page, line, string_agg(word, ' ' ORDER BY x0) AS text,
         len(list(DISTINCT page) OVER ()) AS n_pages
  FROM words GROUP BY page, line
), furniture AS (   -- running headers and footers: the same text on over half the pages
  SELECT text FROM lines GROUP BY text, n_pages HAVING len(list(DISTINCT page)) > n_pages / 2
), body AS (
  SELECT page, line, text FROM lines ANTI JOIN furniture USING (text)
), anchors AS (     -- a bookmark starts at the line on its page that prints its title
  SELECT o.ord, o.depth, o.title, o.page, coalesce(min(b.line), 0) AS line
  FROM pdf_objects('https://blobs.duckdb.org/docs/ducklake-docs.pdf', kind := 'outline') o
  LEFT JOIN body b ON b.page = o.page AND b.text = o.title
  GROUP BY o.ord, o.depth, o.title, o.page
), sections AS (    -- each line belongs to the deepest bookmark at or before it
  SELECT a.ord, a.depth, a.title, a.page, b.page AS at_page, b.line, b.text
  FROM body b ASOF JOIN anchors a
    ON (b.page, b.line, 2147483647) >= (a.page, a.line, a.ord)
)
SELECT repeat('  ', depth) || title AS contents, page,
       len(list(text)) AS lines, sum(length(text)) AS chars,
       list(text ORDER BY at_page, line) FILTER (WHERE length(text) > 40)[1] AS opening
FROM sections GROUP BY ord, depth, title, page ORDER BY ord;
```

```text
contents                          page  lines  chars  opening
  Summary                            6      9    467  This document contains DuckLake's documentation in a single-file …
    Introduction                     9     18    900  This page contains the specification for the DuckLake format, version 1.0.
    Data Types                      10    272  10942  DuckLake specifies multiple different data types for field values, …
    Queries                         17    404  16284  This page explains the queries issued to the DuckLake catalog database …
      ducklake_column_mapping       30     13    587  Mappings contain the information used to map Parquet fields to column ids …
```

A bookmark knows its page. The query looks for the line on that page that prints its title, so two sections
on one page are kept apart.

**Watch out:** a file without bookmarks gives no rows. Use its headings instead:
`read_pdf(..., grain := 'element')` with `element_type = 'heading'`. The script is
[`examples/digest_long_document.sql`](examples/digest_long_document.sql).

## Tagged files

**Goal:** read the structure that the author's program wrote, instead of finding it from the look of the page.
PowerPoint and Word can write tags: heading, paragraph, list item, table cell, picture.

```sql
SELECT role, count(*) AS n
FROM pdf_objects('https://blobs.duckdb.org/events/duckcon7/floyd-berndsen-ducklake-on-hetzner.pdf', kind := 'structure')
GROUP BY role
ORDER BY n DESC;
```

A file without tags gives no rows. `role` is the standard name of a tag, `alt` the text that describes a
picture, and `parent_ord` leads to the element around it.

**Watch out:** the rows have no text. `mcids` are the numbers of the marked pieces of the page that belong to an
element.
