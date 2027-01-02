# duckdb-pdf

A DuckDB extension that reads, searches, checks, changes and writes PDF files in SQL.
Scanned pages are read through OCR. Everything runs inside the DuckDB process and on your
machine.

- [Quick start](#quick-start): install, read, search, get a table out, write.
- [Functions](#functions): the list.
- [Cookbook](COOKBOOK.md): longer recipes, such as search indexes, redaction and scans.

## Quick start

Install the extension and load it:

```sql
INSTALL pdf FROM community;
LOAD pdf;
```

This page describes the source in this repository. The published build can be older; see
[Building](#building) for the newest one.

Make a small PDF to try things on. This writes the result of a query as a table:

```sql
COPY (SELECT * FROM (VALUES (1, 'Tea', 4.50), (2, 'Coffee', 7.25), (3, 'Sugar', 1.20)) AS t(id, item, price))
TO 'orders.pdf' (FORMAT pdf, LAYOUT 'table');
```

**Read** it. You get one row per page:

```sql
SELECT filename, page, text FROM 'orders.pdf';
```

That is short for `read_pdf('orders.pdf')`, which also takes options.

**Search** all PDFs in a folder. With `grain := 'line'` you get one row per line:

```sql
SELECT filename, page, text
FROM read_pdf('*.pdf', grain := 'line')
WHERE text ILIKE '%coffee%';
```

```text
┌────────────┬──────┬───────────────┐
│  filename  │ page │     text      │
├────────────┼──────┼───────────────┤
│ orders.pdf │ 1    │ 2 Coffee 7.25 │
└────────────┴──────┴───────────────┘
```

**Get a table out.** With `grain := 'table'` you get one row per table row, and the cells
as a list of text. Row 0 is the first row of the table, here its column names:

```sql
SELECT cells[1]::INTEGER AS id, cells[2] AS item, cells[3]::DECIMAL(9, 2) AS price
FROM read_pdf('orders.pdf', grain := 'table')
WHERE row_index > 0;
```

```text
┌────┬────────┬───────┐
│ id │  item  │ price │
├────┼────────┼───────┤
│ 1  │ Tea    │ 4.50  │
│ 2  │ Coffee │ 7.25  │
│ 3  │ Sugar  │ 1.20  │
└────┴────────┴───────┘
```

**Convert or change** a file. Functions that write a file return its path:

```sql
SELECT pdf_text('orders.pdf', {format: 'markdown'});
SELECT pdf_merge(['orders.pdf', 'orders.pdf'], 'twice.pdf');
SELECT pdf_stamp('twice.pdf', 'draft.pdf', {mode: 'watermark', text: 'DRAFT'});
```

DuckDB can tell you about every function, with an example:

```sql
SELECT function_name, parameters, description, examples
FROM duckdb_functions()
WHERE function_name = 'read_pdf';
```

## Functions

| Name | Used in | What it does |
|---|---|---|
| **Read** | | |
| `read_pdf` | `FROM` | Pages, lines, elements, chunks or tables. |
| `read_pdf_words` | `FROM` | Words with their boxes and fonts. |
| `pdf_text` | `SELECT` | A whole file as text, Markdown, HTML, XML or JSON. |
| `pdf_render` | both | Pictures of pages, as PNG or SVG. |
| **Look inside** | | |
| `pdf_info` | `FROM` | Title, dates, page count, encryption, permissions. |
| `pdf_page_count` | `SELECT` | How many pages a file or a BLOB has. |
| `pdf_objects` | `FROM` | Bookmarks, tags, fonts, form fields, links, attachments, pictures, signatures, changes and more. |
| `pdf_check` | `FROM` | What breaks the archive format PDF/A. |
| **Change** | | |
| `pdf_merge` | `SELECT` | Join files. |
| `pdf_pages` | `SELECT` | Take pages out, reorder or rotate them. |
| `pdf_split` | `FROM` | One file per page, or per document in a scanned batch. |
| `pdf_stamp` | `SELECT` | Watermark or page numbers. |
| `pdf_fill_form` | `SELECT` | Fill in a form. |
| `pdf_rewrite` | `SELECT` | Compress, repair, encrypt, decrypt or go back to an earlier save. |
| `pdf_redact`, `pdf_redact_lateral` | `FROM` | Remove what is under a box. |
| `pdf_sign` | `FROM` | Sign with a certificate. |
| **Write** | | |
| `COPY ... (FORMAT pdf)` | | A query result as a PDF. |
| `write_pdf` | `SELECT` | Text or pictures as a PDF. |
| `to_pdf` | `SELECT` | An Office document as a PDF. |
| **OCR** | | |
| `ocr_image` | both | Text in a picture. |
| `pdf_ocr` | `FROM` | A copy of a scan that can be searched. |
| **Apple Vision (macOS)** | | |
| `image_document` | `SELECT` | The picture of a page as text, tables, lists, amounts and dates (macOS 26). |
| `image_barcodes` | `SELECT` | Barcodes and QR codes in a picture, and what they say. |
| `image_quality` | `SELECT` | Is the picture sharp and straight enough to read? On every platform. |
| `image_objects` | `SELECT` | What a picture shows: labels, faces, people, animals, rectangles. |
| `image_embedding` | `SELECT` | A picture as numbers, to find similar ones. |
| `image_straighten` | `SELECT` | The page in a photo, cut out and flat. On every platform. |
| **Other** | | |
| `poppler_version` | `SELECT` | The version of the library that reads PDFs. |
| `pdf_licenses` | `SELECT` | The licenses of the fonts and data built into the extension. |

`read_pdf_elements` and `pdf_to_text` are [old names](#migration).

## Files

`files` is a path, a glob or a list of them. Paths go through DuckDB, so `https://` and
`s3://` work with the `httpfs` extension and your secrets. From here on, names such as `document.pdf` stand
for files of your own.

```sql
SELECT count(*) FROM 'docs/*.pdf';
SELECT count(*) FROM read_pdf(['a.pdf', 'b.pdf'], ignore_errors := true);
SELECT title FROM pdf_info('locked.pdf', password := 'secret');
```

- **A file as a table.** `FROM 'file.pdf'` is `FROM read_pdf('file.pdf')`, for a path, glob or URL that ends
  in `.pdf`. A table, view or CTE of that name goes first. It works once the extension is loaded.
- **Files that cannot be read.** Damage is repaired in memory where possible. A file that stays unreadable,
  is locked or is missing is an error. With
  `ignore_errors := true` it is skipped. `read_pdf`, `read_pdf_words`, `pdf_info`,
  `pdf_objects` and the table form of `pdf_render` take it. `pdf_check` does not, because
  no rows from it means no findings.
- **Encrypted files.** Every function that reads a PDF takes `password`, except `pdf_redact_lateral`.
- **Order.** Rows come in the order of the list, a glob is sorted by name, and each file is
  read from its first page to its last. Use `ORDER BY` when a query groups, joins or aggregates.
- **Files that a query finds.** The arguments of a table function are constants. Put the
  list in a variable:

```sql
SET VARIABLE papers = (SELECT list(file) FROM glob('docs/*.pdf') WHERE NOT contains(file, 'draft'));
SELECT filename, page, text FROM read_pdf(getvariable('papers'));
```

- **Memory.** The files that functions read, the pictures of `pdf_render`, and page content that is unpacked
  to change or check it count against `memory_limit`. Many files, and the pages of one file, are read on all
  threads. `pdf_ocr` keeps its temporary files in DuckDB's `temp_directory`.
- **Hostile files.** A few kilobytes can unpack to gigabytes, and objects can be nested without end. Page
  content, a font or a profile that unpacks to more than 512 MB is an error where a function needs it, and so are
  objects nested more than 1,000 levels deep where a function copies them. The size of a file, its pictures and
  its number of pages have no such limit.

Options are named arguments (`grain := 'line'`) in functions used in `FROM`, and fields of
a STRUCT (`{format: 'html'}`) in functions used in `SELECT`. An unknown option, or one that
does not belong to the chosen grain, kind, format or mode, is an error. NULL as an option of
a table function is an error too; leave the option out. In a scalar function a NULL argument
or option gives NULL, except that `ocr_image` takes its default for a NULL option.

## Reading text

### `read_pdf(files, grain := 'page', ...)`

| `grain` | One row per | Columns |
|---|---|---|
| `page` | page | `filename` VARCHAR, `page` INTEGER, `page_count` INTEGER, `text` VARCHAR, `width` DOUBLE, `height` DOUBLE, `has_text_layer` BOOLEAN, `used_ocr` BOOLEAN, `ocr_confidence` DOUBLE, `label` VARCHAR, `ocr_dpi_used` INTEGER, `layer_agreement` DOUBLE, `ocr_engine` VARCHAR, `ocr_unread` DOUBLE, `ocr_missing_language` VARCHAR, `ocr_unsure` DOUBLE |
| `line` | line | `filename` VARCHAR, `page` INTEGER, `line` INTEGER, `text` VARCHAR, `label` VARCHAR |
| `element` | heading, paragraph or list item | `file` VARCHAR, `page_number` INTEGER, `element_idx` INTEGER, `element_type` VARCHAR, `text` VARCHAR, `font_size` DOUBLE, `bbox_x0` DOUBLE, `bbox_y0` DOUBLE, `bbox_x1` DOUBLE, `bbox_y1` DOUBLE, `font_name` VARCHAR |
| `chunk` | piece of text | `file` VARCHAR, `chunk_idx` INTEGER, `text` VARCHAR, `page_start` INTEGER, `page_end` INTEGER, `n_chars` INTEGER, `heading` VARCHAR |
| `table` | table row | `filename` VARCHAR, `page` INTEGER, `table_index` INTEGER, `row_index` INTEGER, `cells` VARCHAR[] |

- `text` of a page has its lines in reading order. `has_text_layer` says that the page holds
  text, `used_ocr` that the text comes from OCR, `ocr_confidence` is 0 to 100.
- `width` and `height` are the size of the page as displayed, in points (1/72 inch).
- `label` is the page number that a viewer shows, such as `iv`, or NULL.
- `element_type` is `heading`, `paragraph`, `list_item` or `other`. Its box is in points from the top left corner
  of the page.
- `table_index` counts from 0 through the whole file and `row_index` from 0 in each table.
  Tables are found by their lines or by the space between columns. Merged cells, and tables
  that have neither, are not reliable.
- A chunk is a piece of text for search or a language model. It keeps paragraphs together,
  carries the `heading` above it and repeats the end of the chunk before it. `chunk_size`
  and `overlap` count bytes, `n_chars` counts characters.

### `read_pdf_words(files, ...)`

One row per word: `filename`, `page`, `word`, `x0`, `y0`, `x1`, `y1`, `font_name`,
`font_size`, `source` (`text` or `ocr`), `confidence` (OCR only), `line`, `column_index`,
`page_width`, `page_height`, `label`. Boxes are in points from the **top left** corner of the
page as displayed. `line` numbers the lines of a page in reading order.

### Options

| Option | Default | For | Meaning |
|---|---|---|---|
| `first_page`, `last_page` | all | all | Pages to read, from 1. Pages after the last one give no rows. |
| `password` | | all | Opens an encrypted file. |
| `ignore_errors` | false | all | Skip files that cannot be read. An empty list of files gives no rows instead of an error. |
| `layout` | `'auto'` | page, line | `'auto'` finds the reading order. `'physical'` keeps columns side by side with spaces, `'reading'` is Poppler's own order, `'raw'` the order in the file. |
| `chunk_size`, `overlap` | 1200, 150 | chunk | Size of a chunk and of the repeated part, in bytes. `overlap` has to be smaller than `chunk_size`. |
| `force` | false | table | Also return tables without lines that look doubtful. |
| `auto_ocr` | true | all | Read pages without a text layer through OCR. |
| `ocr` | false | all | Read every page through OCR. |

The [OCR options](#ocr) work with every grain and with `read_pdf_words`. `parse_tables` is an old
option of the page grain: it selects `layout := 'physical'`, and the others ignore it.

### Reading order

`layout := 'auto'` finds the columns of a page and reads each from top to bottom. A line across
the columns, such as a title, divides them. A figure or caption across two columns does not join
them. A table with a narrow first column stays one column, so that its rows read across. Text
that is set sideways comes after the upright text of the page, as lines of its own; use
`grain := 'line'` for it, because the order of its words is not the order of their `x0`.

### `pdf_text(input [, options])`

Returns a whole file as one VARCHAR. `input` is a path or a BLOB.

```sql
SELECT pdf_text('document.pdf');
SELECT pdf_text('document.pdf', {format: 'markdown', first_page: 1, last_page: 2});
SELECT pdf_text(content, {layout: 'physical'}) FROM read_blob('document.pdf');
-- PDFs kept in a table, page by page
SELECT name, page, pdf_text(content, {first_page: page, last_page: page})
FROM stored, unnest(range(1, pdf_page_count(content) + 1)) AS t(page);
```

| Option | Default | Meaning |
|---|---|---|
| `format` | `'text'` | `'text'`, `'markdown'`, `'html'`, `'xml'` (words with boxes) or `'json'` (the objects of the file, by qpdf). |
| `first_page`, `last_page` | all | Not for `'json'`. |
| `layout` | `'auto'` | Only for `'text'`; the values are those of `read_pdf`. |
| `auto_ocr` | true | Only for `'markdown'`: read pages without a text layer through OCR. |
| `password` | | Opens an encrypted file. |

Only Markdown reads scans. The other formats return no text for them; use `read_pdf`.

Markdown is GitHub-flavored: headings, paragraphs, bold, italic, lists, tables and code.
Links keep their text without the address, and pictures are left out. Characters such as `*`
and `<` are escaped only in tables, so sanitize the result before you show it as HTML when you
do not trust the file.

### `pdf_render`

In `SELECT` it draws one page and returns a BLOB. In `FROM` it draws all pages:

```sql
SELECT pdf_render('document.pdf', 1, {dpi: 200});
SELECT decode(pdf_render('document.pdf', 1, {format: 'svg'}));
SELECT page, png FROM pdf_render('docs/*.pdf', dpi := 100, last_page := 1);
SELECT page, out_path FROM pdf_render('document.pdf', output_dir := 'previews');
```

`format` is `'png'` (default) or `'svg'`, `dpi` is 1 to 2400 (default 150). An SVG holds a
picture of the page, not its lines and letters.

The table form returns `file`, `page`, `page_count`, `dpi`, `width`, `height` and `png` (BLOB) or
`svg` (VARCHAR); width and height are pixels. With `output_dir` it writes
`<output_dir>/<file name>/p1.png` and so on, makes the directories it needs, and returns `file`,
`page`, `out_path`, `width`, `height` and `bytes`. Two input files with the same name are an error. All pages are
written, also when a LIMIT takes only some of the rows.

A page with more pixels than fit in 2 GB, at four bytes each, is an error: use a lower `dpi` for a poster.

## Looking inside

### `pdf_info(files, detail := 'basic')`

One row per file. The columns are:

```text
file, title, author, subject, keywords, creator, producer, creation_date, mod_date,
page_count, is_encrypted, is_linearized, pdf_version, width, height, file_size,
pdfa_part, pdfa_conformance, is_locked, perm_print, perm_print_high_resolution,
perm_change, perm_copy, perm_add_notes, perm_fill_forms, perm_accessibility,
perm_assemble, has_javascript, form_type, page_mode, page_layout, permanent_id, update_id
```

What a file does not say is NULL. `width` and `height` are those of the first page, before
rotation. `pdfa_part` is what the file claims; `pdf_check` says whether that is true.

`detail := 'qpdf'` returns other columns, about the structure and the encryption of the file:

```text
file, is_linearized, linearized_ok, page_count, object_count, xref_total, xref_free,
xref_uncompressed, xref_compressed, is_encrypted, enc_R, enc_P, enc_V, stream_method,
string_method, file_method, owner_password_matched, user_password_matched,
allow_accessibility, allow_extract, allow_print_low, allow_print_high,
allow_modify_assembly, allow_modify_form, allow_modify_annotation,
allow_modify_other, allow_modify_all, warning_count
```

### `pdf_objects(files, kind := ...)`

`kind` is required. Each kind has its own columns:

| `kind` | Columns |
|---|---|
| `outline` | `file` VARCHAR, `ord` INTEGER, `depth` INTEGER, `title` VARCHAR, `page` INTEGER |
| `structure` | `file` VARCHAR, `ord` INTEGER, `depth` INTEGER, `parent_ord` INTEGER, `tag` VARCHAR, `role` VARCHAR, `page` INTEGER, `alt` VARCHAR, `actual_text` VARCHAR, `lang` VARCHAR, `mcids` INTEGER[] |
| `destinations` | `file` VARCHAR, `name` VARCHAR, `type` VARCHAR, `page` INTEGER, `left` DOUBLE, `bottom` DOUBLE, `right` DOUBLE, `top` DOUBLE, `zoom` DOUBLE, `change_left` BOOLEAN, `change_top` BOOLEAN, `change_zoom` BOOLEAN |
| `fonts` | `file` VARCHAR, `page` INTEGER, `name` VARCHAR, `type` VARCHAR, `embedded` BOOLEAN, `subset` BOOLEAN, `font_file` VARCHAR |
| `form_fields` | `file` VARCHAR, `page` INTEGER, `field_name` VARCHAR, `field_type` VARCHAR, `value` VARCHAR, `is_required` BOOLEAN |
| `annotations` | `file` VARCHAR, `page` INTEGER, `subtype` VARCHAR, `contents` VARCHAR, `uri` VARCHAR, `rect_x0` DOUBLE, `rect_y0` DOUBLE, `rect_x1` DOUBLE, `rect_y1` DOUBLE |
| `attachments` | `file` VARCHAR, `name` VARCHAR, `description` VARCHAR, `size` BIGINT, `mime_type` VARCHAR, `data` BLOB |
| `images` | `file` VARCHAR, `page` INTEGER, `image_index` INTEGER, `name` VARCHAR, `width` INTEGER, `height` INTEGER, `bits_per_component` INTEGER, `colorspace` VARCHAR, `format` VARCHAR, `data` BLOB |
| `signatures` | `file` VARCHAR, `field_name` VARCHAR, `subfilter` VARCHAR, `signing_time` TIMESTAMP, `signer_name` VARCHAR, `reason` VARCHAR, `location` VARCHAR, `covers_whole_file` BOOLEAN, `verified` BOOLEAN, `revision_index` INTEGER, `certification` VARCHAR, `certificate_name` VARCHAR, `issuer` VARCHAR, `serial_number` VARCHAR, `certificate_sha256` VARCHAR, `valid_from` TIMESTAMP, `valid_until` TIMESTAMP, `digest_algorithm` VARCHAR, `timestamp_time` TIMESTAMP, `timestamp_authority` VARCHAR, `timestamp_verified` BOOLEAN, `trusted` BOOLEAN, `trust_problem` VARCHAR |
| `revisions` | `revision_index` INTEGER, `startxref_offset` BIGINT, `eof_offset` BIGINT, `size_bytes` BIGINT, `is_incremental` BOOLEAN, `filename` VARCHAR |
| `changes` | `file` VARCHAR, `revision_index` INTEGER, `change` VARCHAR, `kind` VARCHAR, `page` INTEGER, `name` VARCHAR, `old_value` VARCHAR, `new_value` VARCHAR, `object_id` INTEGER, `after_signature` BOOLEAN |
| `pages` | `file` VARCHAR, `page` INTEGER, `page_count` INTEGER, `width` DOUBLE, `height` DOUBLE, `media_width` DOUBLE, `media_height` DOUBLE, `crop_width` DOUBLE, `crop_height` DOUBLE, `rotation` INTEGER, `orientation` VARCHAR, `label` VARCHAR, `duration` DOUBLE |

- `structure` also takes `first_page` and `last_page`.
- `annotations` and `destinations` have positions in points from the **bottom left** corner, as in the PDF format.
- `pages`: `width` and `height` are before `rotation`, unlike those of `read_pdf`.
- `form_fields` has one row per field. The value of a check box or radio button is its state, such as
  `Yes` or `Off`.
- `images` returns the pictures as they are stored. `format` says how to read `data`.
- `signatures`: `verified` says that the signed bytes are unchanged. `covers_whole_file` is false when something was
  added after signing, and `revision_index` is the save that was signed. `signer_name` is what the signer typed, if
  anything; `certificate_name` and `issuer` come from the certificate. `certification` says what the first
  signature allows to change: `no_changes`, `form_filling` or `comments`.
- `trusted` is NULL unless you give `trust := 'roots.pem'`, a file of certificates that you trust. It is then true when
  the certificate of the signer leads to one of them, and `trust_problem` says why not. A certificate has to be valid
  now, or at `timestamp_time` when the time stamp authority leads to a certificate in the file as well. Whether a
  certificate was revoked is not checked.
- `signing_time` is the clock of the signer. `timestamp_time` was confirmed by a time stamp authority. Both are in UTC as
  far as the file says so.
- `revisions` has one row per save that was appended to the file, oldest first.
- `changes` has one row per object that such a save added, changed or removed. `kind` is `form field`, `property`,
  `comment`, `link`, `signature`, `page`, `page content`, `image`, `drawing`, `font`, `attachment`, `script`, `metadata`,
  `document structure` or `other`. Fields, properties, comments and links have their `old_value` and `new_value`.
  `after_signature` says that the file had been signed before that save.

### `pdf_check(files, standard := 'pdfa')`

Checks files against PDF/A, the archive format (ISO 19005). One row per broken requirement, page
and object; no rows for a file without findings:

```sql
SELECT file, clause, requirement, page, detail
FROM pdf_check('archive/*.pdf', standard := 'pdfa-2b');
```

The columns are `file`, `standard`, `clause`, `requirement`, `page`, `object_id` and `detail`. `page`
and `object_id` are NULL when a finding is about the whole file.

`standard` is `pdfa-1b`, `pdfa-2b`, `pdfa-2u`, `pdfa-3b` or `pdfa-3u`. The default `pdfa` takes the
level that the file claims, and 2b when it claims none. Tags are not checked, so a file that claims
level A is checked as the level below it. PDF/A-4 is not covered.

The result is right for all 1,878 public test files of these levels (veraPDF, Isartor and TWG,
`bench/pdfa.py`). The rules were written with those files at hand, so no rows is strong
evidence and not a certificate.

## Changing files

These functions read a local file and write a new one. The output replaces a file of that name, but
only when it is complete. It cannot be the input. Its directory has to exist. A cancelled query removes the
file it was writing; files that `pdf_split` or `pdf_render` finished before stay.

```sql
SELECT pdf_merge(['a.pdf', 'b.pdf'], 'merged.pdf');
SELECT pdf_pages('document.pdf', 'excerpt.pdf', '1-2');
SELECT pdf_pages('document.pdf', 'reversed.pdf', 'z-1');
SELECT pdf_pages('document.pdf', 'rotated.pdf', {rotate: 90});
SELECT pdf_stamp('document.pdf', 'draft.pdf', {mode: 'watermark', text: 'DRAFT', opacity: 0.3});
SELECT pdf_stamp('document.pdf', 'numbered.pdf', {mode: 'bates', prefix: 'DOC-', start: 1});
SELECT pdf_rewrite('document.pdf', 'small.pdf', {mode: 'compress'});
SELECT pdf_rewrite('damaged.pdf', 'repaired.pdf', {mode: 'repair'});
SELECT pdf_rewrite('document.pdf', 'closed.pdf', {mode: 'encrypt', password: 'reader', owner_password: 'owner'});
SELECT pdf_rewrite('closed.pdf', 'open.pdf', {mode: 'decrypt', password: 'reader'});
```

- **`password`** opens an encrypted input: a field of the options, or a named argument in table
  functions. The output is encrypted like the input, and a merged file like the first encrypted one.
  `decrypt`, `repair` and redaction return an open file.
- **`pdf_merge`**, `pdf_pages` with ranges and `pdf_split` keep what belongs to the pages they take:
  bookmarks, links, page labels, form fields, tags, layers and named destinations. A bookmark or a link
  to a page that is left out goes with it. When two files use the same field name, the second becomes
  `name+1`, because one name would make them one field. Title, author, language and viewer settings come from
  the first file. Attachments are kept, except by `pdf_split`. A signature stays visible on its page but no
  longer counts as one, and a merged file does not claim PDF/A.
- **`pdf_pages`** takes ranges such as `'1-3,7'`. `z` is the last page, `r2` the last but one, and
  `'z-1'` reverses the file; an empty range is an error. `rotate` is a multiple of 90.
  `rotate_pages` says which pages to turn. With
  ranges it counts pages of the output. Without ranges all pages, bookmarks and metadata stay.
- **`pdf_stamp`** with `bates` prints the prefix and a number of at least six digits, such as
  `DOC-000001`, on each page. Stamps are upright and in view on rotated and cropped pages too.
- **`pdf_rewrite`** with `compress` loses nothing: pictures stay as they are. `encrypt` uses AES-256.

### `pdf_split(input, output_dir, mode := 'page')`

```sql
SELECT page, file FROM pdf_split('document.pdf', 'parts');
SELECT document, first_page, last_page, file FROM pdf_split('batch.pdf', 'parts', mode := 'blank');
```

The directory has to exist. `page` writes one file per page and returns `page` and `file`. `blank` starts a new file after each
blank page, leaves the blank pages out, and returns `document`, `first_page`, `last_page`, `page_count`
and `file`. `blank_threshold`, up to 1 (default 0.995), is how white a blank page has to be.

### `pdf_fill_form(input, output, fields [, options])`

```sql
SELECT field_name, field_type, value FROM pdf_objects('form.pdf', kind := 'form_fields');
SELECT pdf_fill_form('form.pdf', 'filled.pdf', {notes: 'Call first', terms: true});
SELECT pdf_fill_form('form.pdf', 'final.pdf', MAP {'applicant.name': 'Ada', 'applicant.city': 'London'}, {flatten: true});
```

`fields` is a STRUCT or a MAP from the full name of a field to its value. A check box takes true, false
or the name of its state; a radio button or a choice takes one of its values. NULL or an empty text
clears a field, and fields that you do not name stay. An unknown name or value is an error that lists the
valid ones. A signed file is refused. Scripts in the form do not run, so fill in calculated fields too.

Every value is drawn into the page, so viewers that do not draw forms show it too. It prints in the font of
the field when that has the letters, and otherwise in Helvetica (see [`write_pdf`](#write_pdfcontent--output_path)).
`flatten: true` turns the fields into page content, and keeps links and comments.

### `pdf_redact(input, output, boxes, method := 'image', dpi := 200)`

```sql
SELECT * FROM pdf_redact('document.pdf', 'redacted.pdf',
                         [{page: 1, x: 50, y: 700, w: 200, h: 20}], method := 'text');
```

Boxes are in points from the **bottom left** corner of the page, as in the PDF format. The boxes of
`read_pdf_words` count from the top left: on an upright page `y` is `page_height - y1`.

`image` turns every page that has a box into a picture with the box painted black. `text` takes out the
characters under the box and leaves the rest of the page as text. It then reads the page back. When
something is left, or when a picture or drawing touches the box, that page becomes a picture after
all. There is one row per page: `page`, `redacted`, `boxes_applied` and `method`, which says what was done.

What is around the text can repeat it, so it goes as well:

- Pages without a box keep their text, links, comments, form fields and tags. A page redacted as `text` keeps
  the links, comments and fields that no box touches; a page that becomes a picture keeps none.
- A form field has one value. When it goes from one page, because a box touches it or the page becomes a picture, it
  goes from all. Answers to a removed comment go with it, and so do links on the page to the same address.
- Tags stay, without the words that they repeat for a redacted page.
- Comments that the program which made the file left in the contents of a redacted page.
- Bookmarks, page labels, attachments, metadata, scripts, hidden fields and comments, layer names and encryption are
  always removed. Signatures become plain stamps.

The same words elsewhere, on this page or another, stay when no box covers them.

`pdf_redact_lateral(input, output, boxes)` does the same with `image` and 200 dpi, and its arguments can
be columns: `FROM jobs, pdf_redact_lateral(jobs.input, jobs.output, jobs.boxes)`.

### `pdf_sign(input, output, certificate, key)`

Signs with a certificate and a key in PEM files. Options: `key_password`, `reason`, `location`,
`signer_name`, `field_name`, `password`, `certify` and `timestamp_url`. An empty signature field called `field_name` (default
`Signature1`) is signed, and shows signer, date, reason and location; without one the signature is invisible.
Further certificates in the certificate file, up to the issuer, go into the signature. Returns
`output` and `field_name`.

A file that is signed already keeps its bytes, and the signature is appended, so the earlier ones stay valid:
`pdf_objects` then shows them as `verified`, with `covers_whole_file` only for the last. Without `field_name` it takes
the first free one of `Signature1`, `Signature2` and so on. A file whose certification allows no changes, whose
signatures lock the field, or that is encrypted as well, is refused.

`certify`, for the first signature only, says what may change afterwards: `no_changes`, `form_filling` (also further
signatures) or `comments` (also comments). Viewers report any other change.

`timestamp_url` is a time stamp authority (RFC 3161), such as `http://timestamp.digicert.com`. It confirms when the
file was signed, so that the signature still counts after the certificate has expired. The authority gets a digest of
the signature, not the file. The request goes through the
`httpfs` extension, which DuckDB loads by itself when it may.

```sql
SELECT * FROM pdf_sign('contract.pdf', 'signed.pdf', 'cert.pem', 'key.pem',
                       certify := 'form_filling', timestamp_url := 'http://timestamp.digicert.com');
```

## Writing PDFs

### `COPY (query) TO 'file.pdf' (FORMAT pdf, ...)`

```sql
COPY (SELECT file, page_count, file_size FROM pdf_info('docs/*.pdf') ORDER BY file)
TO 'census.pdf' (FORMAT pdf, LAYOUT 'table', HEADER 'Census', FOOTER 'page {page}', ORIENTATION 'landscape');
```

| Option | Default | Meaning |
|---|---|---|
| `LAYOUT` | `'text'` | `'text'` writes one line per row, `'table'` a table with lines and column names. |
| `PAGE_SIZE` | `'letter'` | `'letter'`, `'a4'` or `'legal'`. |
| `ORIENTATION` | `'portrait'` | `'portrait'` or `'landscape'`. |
| `MARGIN` | 54 | Points, 0 to 216; at least 24 with a header or footer. |
| `FONT_SIZE` | 10 | Points, 4 to 72. |
| `HEADER`, `FOOTER` | none | One line on every page; `{page}` in the footer is the page number. |
| `TITLE`, `AUTHOR` | none | Properties of the file; they are not printed. |

A table repeats its column names on every page, puts numbers on the right and wraps long text. When it is
too wide, the font gets smaller, down to 5 points; a table that still does not fit is an error. NULL is an
empty cell. All rows are collected before the file is written.

### `write_pdf(content [, output_path])`

Writes text to a PDF and returns its path. Without a path it writes a temporary file.

`content` can also be a picture, or a list of pictures, as BLOBs. Each fills a page. A JPEG goes in without a loss, and a
photo that was taken with the camera turned is set upright. From there on it is a PDF like others: search it, redact it,
sign it.

```sql
SELECT write_pdf(list(content ORDER BY filename), 'receipts.pdf') FROM read_blob('inbox/*.jpg');
SELECT * FROM pdf_ocr('receipts.pdf', 'receipts_searchable.pdf');
```

`write_pdf` and `COPY` print Latin, Greek and Cyrillic letters in Helvetica, and embed those that not every
viewer has. Any other character, such as an emoji, is an error that names it. For other scripts, convert a
document with `to_pdf`. The same input gives the same file.

### `to_pdf(input_path [, output_path])`

Converts an Office document, such as docx, xlsx, pptx or odt. Without an output path the ending
changes to `.pdf`. It needs an Office application:

- LibreOffice on every platform;
- on macOS first Microsoft Office, then Numbers, Pages or Keynote. macOS asks once for permission to control
  them. A conversion ends after two minutes.

## OCR

`read_pdf`, `read_pdf_words` and `pdf_text` with Markdown read pages without a text layer through
[Tesseract](https://github.com/tesseract-ocr/tesseract). OCR takes about a second per page, so for files
that you read more than once, write a copy with a text layer first:

```sql
FROM pdf_ocr('scan.pdf', 'searchable.pdf');
SELECT page, text FROM read_pdf('searchable.pdf');
SELECT ocr_image(content, {language: 'eng'}) FROM read_blob('scan.png');
```

The models for English and Russian are built in. Nothing is ever downloaded. For another language install its Tesseract
model (Debian: `tesseract-ocr-deu`, Homebrew: `tesseract-lang`). Models are looked for in `tessdata_dir`, then
`TESSDATA_PREFIX`, then the usual directories, and at last in the extension.

**Other scripts are found by themselves.** Without `ocr_language`, a page that reads badly as English is looked at for its
script, such as Cyrillic, Greek, Arabic or Chinese, and read with the model for it. When that model is not installed,
`ocr_missing_language` names it, for example `jpn`, and the text has no letters that only look right. Cyrillic is read
as Russian. Languages in Latin letters are not told apart: name them, `ocr_language := 'deu'`, or `'deu+eng'` for
both. A model that you name and that is not installed is an error that says which package to install.

| Option | Default | Meaning |
|---|---|---|
| `ocr_language` | `'eng'` | Model, or several joined with `+`. |
| `ocr_dpi` | 300 | Resolution for reading a page, 1 to 2400. A list of up to five tries each and keeps the best. Without it, a scan of more than 17 inches is read at its own resolution when that is lower. |
| `ocr_retry` | true | Read again what was not read well: see below. `false` is faster and can miss text. |
| `ocr_psm`, `ocr_oem` | 3, 3 | Tesseract's page segmentation mode and engine mode. |
| `ocr_preprocess` | true | Turn the page upright, straighten it, even out its light and enlarge small print first. |
| `ocr_smooth` | 0 | 0 to 50. Smooths printed halftones, in tenths of a pixel at 300 dpi. Values under 1500 / dpi do nothing. |
| `tessdata_dir` | | Directory with Tesseract models. |
| `ocr_vars` | | Tesseract variables, such as `MAP {'tessedit_char_whitelist': '0123456789'}`. Unknown ones are ignored. |
| `ocr_config` | | A Tesseract config file, or the name of one in the model directory. `ocr_vars` win over it. |
| `ocr_verify_layer` | false | Page grain only: read pages with a text layer too, and replace a layer that does not match. |
| `ocr_layer_agreement` | 0.5 | Page grain only: the share of words, 0 to 1, that has to match for the layer to stay. |
| `ocr_backend` | `'auto'` | The best engine that is there. `'tesseract'` or `'vision'` for that one alone, or `'external'` with `ocr_endpoint` or `ocr_plugin`. |
| `ocr_endpoint` | | The address of a server with a vision model. See [below](#a-vision-model-on-your-own-machine). |
| `ocr_plugin` | | A shared library with the C interface in `src/include/ocr_ops.hpp`. |

**`ocr := true` needs no other option.** On a Mac Apple Vision reads the page, elsewhere Tesseract does. A language that Vision
does not know, and settings of Tesseract such as `ocr_psm`, go to Tesseract. The dark bed of a scanner around the paper
is cleared first. Where letters are in no word, or words are not sure, that part of the page is read again:

- it is cut out, straightened by itself, turned when its lines run sideways, and brought to the size of print that
  the engines read best. Very small print is taken from the scan at its full resolution.
- Every engine reads it, in several ways. Word by word, what most readings have is taken. What one reading has alone
  has to be sure, or to stand in a line that is.

A page that reads well is read once. `ocr_engine` says which engine read the page first. Two columns say what is left:

- `ocr_unsure` is the share of the text on the page, 0 to 1, that may be wrong. In `read_pdf_words` these are the words with
  a `confidence` of 50 or less.
- `ocr_unread` is the share of the letters, 0 to 1, that are in no word. A page with a text layer has it too when letters
  are drawn there as shapes: some programs write headings so, and the text lacks them. `ocr := true` reads them.

Notes by hand, maps and drawings have much of both. So this finds every page that needs another look, such as by
[a vision model](#a-vision-model-on-your-own-machine):

```sql
SELECT filename, page, ocr_unsure, ocr_unread FROM read_pdf('scans/*.pdf', ocr := true)
WHERE greatest(ocr_unsure, ocr_unread) > 0.3;
```

**`ocr_image`** takes a picture as a BLOB, such as PNG, JPEG or TIFF. In `SELECT` it returns the text. In `FROM` it takes
one constant picture and returns `text`, `confidence` and `format`. The options are those above, with or
without `ocr_` in front: `language`, `dpi`, `psm`, `oem`, `preprocess`, `smooth`, `vars`, `config`, `backend`, `endpoint` and
`tessdata_dir`. `format` is `'text'` (default), `'hocr'` or `'tsv'`.

**`pdf_ocr(input, output)`** adds an invisible text layer to the pages that have none and leaves the
others as they are. It returns one row per page: `page`, `had_text_layer`, `ocr_applied`, `words`,
`mean_confidence`, `seconds` and `out_path`. `first_page` and `last_page` limit the pages that are read.
`force := true` reads pages with text too, whose text is then there twice. It needs Tesseract, and `ocr`,
`auto_ocr` and `parse_tables` do nothing here.

### Apple Vision (macOS)

`ocr_backend := 'vision'` uses only the text recognizer of macOS. It needs no models. Without it, `'auto'` uses it first.

```sql
SELECT page, text FROM read_pdf('scan.pdf', ocr := true, ocr_backend := 'vision');
SELECT ocr_image(content, {backend: 'vision'}) FROM read_blob('photo.jpg');
```

Vision reads one page at a time, at about 210 ms per page. Tesseract is about five times slower
per page and uses all threads: on 137 pages it took 1,060 ms per page on 1 thread, 329 on 4 and 218
on 15. Both read about equally well: Vision found 97% of the words and Tesseract 96%, with 9.5% and
8.5% wrong characters.

- With `layout := 'auto'` some tables come out row by row: those whose cells stand level on a page without running text
  beside them, mostly tables of short cells and numbers. Forms with labels beside values, and tables with long, wrapped
  or wordy cells, often still come out column after column. So do other pages, and `'raw'`, `'reading'` and
  `'physical'`, which keep Vision's own order.
- `ocr_language` takes Tesseract's codes (`eng`, `fra`, `deu`, `chi_sim`) or Vision's own names (`en-US`,
  `fr-FR`). `'auto'` finds the language (macOS 13). An unknown one is an error that lists the
  languages of your system.
- `confidence` is Vision's own, 0 to 100, and not comparable with Tesseract's.
- `ocr_psm`, `ocr_oem`, `ocr_preprocess`, `ocr_smooth`, `ocr_retry`, `ocr_config` and `tessdata_dir` do nothing.
  `format` has to be `'text'`.
- `ocr_vars` takes these keys, and another one is an error:

| Key | Default | Meaning |
|---|---|---|
| `recognition_level` | `accurate` | `fast` finds fewer words (93% against 97%) and was not reliably faster. |
| `language_correction` | `true` | `false` is 3 to 4 times faster and as good on clean pages, but worse on poor scans. |
| `custom_words` | | Words to expect, separated by commas, such as `'subrogation, deductible'`. |
| `minimum_text_height` | 0 | 0 to 1, a share of the height of the picture. A higher value is faster and can misread smaller text. |

On macOS 27 Vision can leave out a last line of one word, and close the last word of a line with Polish letters that are not
there (`$130,081.42` as `$130,081.4ąśą`). The `accurate` level looks for both and reads those places again. This
finds most of them, not all: a page drawn at 150 dpi instead of 300 can hold a word more.

A photo of a page on a darker table, taken at an angle, is flattened before either engine reads it. Word boxes lie on the
photo as given. `ocr_preprocess := false` turns this off.

Tesseract takes the lines of a drawn table for one when they stand so close that they nearly touch. Columns of numbers
like that are found by their rules, and each line in them is read alone. On a typed page with 318 small numbers this
raised those that are right from 153 to 304. It takes about a second for 30 numbers, on such tables only, and not when you
set `ocr_psm`, `ocr_vars` or `ocr_config`.

### A vision model on your own machine

With `ocr_backend := 'external'` and `ocr_endpoint`, each page goes as a picture to a server that speaks OpenAI's chat
format, such as `llama-server` of llama.cpp. Its answer is the text of the page, with the temperature at 0. It needs the
`httpfs` extension. Nothing else of the page leaves the process, and a model on `127.0.0.1` keeps it on your machine.

```sql
SELECT text FROM read_pdf('scan.pdf', first_page := 7, last_page := 7, ocr := true, ocr_dpi := 140,
                          ocr_backend := 'external', ocr_endpoint := 'http://127.0.0.1:8080/v1/chat/completions');
```

Such a model is slow and can write what is not there, so give it the pages that the fast reader fails on. Markdown and
HTML tables come as the model writes them; words have no boxes. Without `ocr_dpi` a page has 300 dots per inch, more than
most small models take: 140 makes the longer side of a letter page 1540 pixels. `ocr_vars` takes `prompt`, `model` and
`max_tokens`. A page that the server does not finish is an error, not a shorter text. Start `llama-server` with
`--cache-ram 0`: it keeps past pages in memory otherwise, up to 8 GB of them.

`ocr_image` takes `endpoint` too, so one query can choose the pages. Here two fast readers go first, and the model reads the
pages on which they agree about less than 90% of the words:

```sql
CREATE MACRO words_of(t) AS list_distinct(regexp_extract_all(lower(t), '[\p{L}\p{N}]{3,}'));

WITH vision AS (FROM read_pdf('scans/*.pdf', ocr := true, ocr_backend := 'vision')),
tesseract AS (FROM read_pdf('scans/*.pdf', ocr := true)),
compared AS (
  SELECT v.*, len(list_intersect(words_of(v.text), words_of(t.text)))
              / greatest(len(words_of(v.text)), len(words_of(t.text)), 1) AS agreement
  FROM vision v JOIN tesseract t USING (filename, page))
SELECT filename, page, agreement,
       CASE WHEN agreement >= 0.9 THEN text
            ELSE ocr_image(pdf_render(filename, page, {dpi: (1540 * 72 / greatest(width, height))::INTEGER}),
                           {backend: 'external', endpoint: 'http://127.0.0.1:8080/v1/chat/completions'}) END AS text
FROM compared;
```

On 70 pages of [olmOCR-bench](https://github.com/allenai/olmocr/tree/main/olmocr/bench), 10 of each kind, scored by its own program, on a MacBook Neo with
8 GB and [LightOnOCR-2-1B](https://huggingface.co/ggml-org/LightOnOCR-2-1B-GGUF) in 8 bits:

| | Score | Seconds a page (median) | Memory |
|---|---|---|---|
| Tesseract | 43.8 | 1.4 | 2.2 GB |
| Apple Vision | 44.6 | 0.7 | 1.8 GB |
| The query above, 38 pages through the model | 66.9 | 2, and 43 more for each of the 38 | 2 GB beside DuckDB |
| The model for every page | 76.0 | 43 | 2 GB |

148 of the 389 tests are formulas, which only the model can write.

## Pictures (macOS)

These functions take a picture as a BLOB: a photo, or a page drawn by `pdf_render`. Apple Vision does the work on your
machine, in a process of its own. The first call of each kind can take a minute or two, while macOS prepares the model.
Boxes are in pixels from the top left corner of the upright picture.

### `image_document(image_blob [, options])`

Reads a page with its structure. Needs macOS 26.

```sql
-- The rows of the first table
SELECT unnest(image_document(pdf_render('invoice.pdf', 1, {dpi: 200})).tables[1].cells);
-- Amounts and dates, as values to compute with
SELECT d.kind, d.text, d.value, d.unit
FROM (SELECT unnest(image_document(pdf_render('invoice.pdf', 1, {dpi: 200})).data) AS d);
```

It returns a STRUCT of `title`, `text`, `paragraphs`, `tables`, `lists` and `data`. The `kind` of `data` is `money` (with the
currency in `unit`), `date`, `address`, `phone`, `email`, `link`, `measurement`, `tracking_number`, `flight` or `payment`.
`language` works as `ocr_language` does, and `custom_words` takes words to expect, separated by commas.

**Check tables that matter.** On a page that leans by one degree, Vision can put amounts beside the wrong names and
gives no sign of it. The page is straightened first, which put every row right on our tilted test scan. For amounts that
count, compare with `read_pdf(..., grain := 'table')`, which reads the page in another way.

### `image_quality(image_blob)`

Says before OCR whether a picture can be read, on every platform. It returns a STRUCT of `width`, `height`, `sharpness` from
0 to 1 and `tilt`, the clockwise degrees that straighten the page.

```sql
-- Photos to take again
SELECT filename FROM read_blob('inbox/*.jpg') WHERE image_quality(content).sharpness < 0.45;
```

We blurred 21 pages (invoices, forms, tables, faxes, photos) in five steps. At a sharpness of 0.45 or more Tesseract found
85% of the words on average, below it 11%. Width and height are those of the stored picture, before a phone's turn mark.

### `image_objects(image_blob [, {kind: ...}])`

`labels` (default) are words for the whole picture, such as `document` or `receipt`, with a `confidence` from 0 to 100.
`faces`, `people`, `animals` and `rectangles` have a box each.

```sql
SELECT filename, [o.label FOR o IN image_objects(content)] FROM read_blob('inbox/*.jpg');
```

### `image_embedding(image_blob)`

A list of numbers. The smaller the `list_distance` of two pictures, the more they look alike: the same form, or a copy of
the same page. Compare only numbers from the same version of macOS.

### `image_straighten(image_blob)`

Finds the page in a photo, cuts it out and shows it from straight above, as a PNG. NULL when there is no page.
On Linux and Windows it finds a page that lies whole on something darker.

```sql
SELECT ocr_image(image_straighten(content)) FROM read_blob('receipt.jpg');
```

## Barcodes (macOS)

`image_barcodes(image_blob [, options])` finds barcodes and QR codes in a picture with Apple Vision. It
returns a list for each picture, empty when there is no code:

```
STRUCT(symbology VARCHAR, payload VARCHAR, raw_payload BLOB,
       supplemental_payload VARCHAR, is_gs1 BOOLEAN, color_inverted BOOLEAN,
       confidence DOUBLE, x0 DOUBLE, y0 DOUBLE, x1 DOUBLE, y1 DOUBLE,
       kind VARCHAR, fields MAP(VARCHAR, VARCHAR))[]
```

```sql
SELECT filename, b.symbology, b.payload
FROM read_blob('shelf/*.jpg') CROSS JOIN UNNEST(image_barcodes(content)) AS t(b);
-- Retail codes only, with the label text from the same image.
SELECT image_barcodes(content, {symbologies: 'EAN13,EAN8,UPCE'}),
       ocr_image(content, {backend: 'vision'})
FROM read_blob('label.jpg');
SELECT image_barcodes(pdf_render('packing-slip.pdf', 1, {dpi: 200}));
-- A medicine or a medical device: what it is, its batch, and when it expires
SELECT b.fields['gtin'], b.fields['batch'], b.fields['expiry']::DATE
FROM read_blob('box.jpg') CROSS JOIN UNNEST(image_barcodes(content)) AS t(b) WHERE b.kind = 'product';
```

- `symbology` is the kind of code, such as `EAN13`, `EAN8`, `UPCE`, `QR`, `Code128`, `DataMatrix`, `ITF14` or
  `PDF417`. A UPC-A code comes as `EAN13` with a zero in front.
- `payload` is the decoded text, or NULL. `raw_payload` is the data in the symbol before decoding.
  `supplemental_payload` is an add-on code, such as EAN-5. The last two, `is_gs1` and `color_inverted` need
  macOS 14.
- `x0, y0, x1, y1` are pixels from the top left corner of the upright picture. A box can reach past the edge.
- `kind` and `fields` say what is in the payload:

| `kind` | From | `fields`, where the code has them |
|---|---|---|
| `product` | EAN, UPC and ITF-14; GS1 codes on packages, medicines and devices | `gtin`, `isbn`, `batch`, `serial`, `expiry`, `best_before`, `production_date`, `net_weight_kg`, `price`, `sscc`, `order_number` and [more](src/barcode_content.cpp) |
| `payment` | European (EPC) and Swiss QR bills, UPI | `iban`, `bic`, `name`, `amount`, `currency`, `reference`, `message` |
| `contact` | vCard, MECARD | `name`, `organization`, `phone`, `email`, `address`, `url`; a second one is `phone_2` |
| `link`, `email`, `phone`, `sms`, `wifi`, `location`, `event` | The QR codes of these kinds | `url`, `email`, `subject`, `phone`, `network`, `latitude`, `start` and so on |
| `text` | Everything else, and GS1 codes that break their own rules | none |

  Dates come as `2027-12-31`. Nothing is opened or looked up.
- The option `symbologies` restricts the search to a list, separated by commas. An unknown name is an error
  that lists the names your system knows.

## Building

The source needs **DuckDB v2.0.0**.

```bash
git clone --recurse-submodules https://github.com/asubbarao/duckdb-pdf.git
cd duckdb-pdf
make release
make test
```

`build/release/duckdb` has the extension built in. To load it into your own DuckDB 2.0.0, start
that with `duckdb -unsigned`:

```sql
LOAD 'build/release/extension/pdf/pdf.duckdb_extension';
```

Packages to install first, on macOS: poppler, tesseract, leptonica, qpdf, openssl, libpng. On Linux:
libpoppler-cpp-dev, libpoppler-private-dev, libtesseract-dev, libleptonica-dev, libqpdf-dev, libssl-dev,
libfreetype-dev, libxml2-dev, libpng-dev.
The builds are for Linux and macOS (amd64 and arm64) and for Windows (amd64, MSVC). WebAssembly, MinGW and
Windows on ARM are not supported.

## Migration

`read_pdf_elements` and `pdf_to_text` still work, and will be removed no earlier than 1.0. New queries use
`read_pdf(..., grain := 'element')` and `pdf_text(input)`. The other old names are gone:

| Previous names | Replacement |
|---|---|
| `read_pdf_lines`, `read_pdf_tables`, `pdf_chunks` | `read_pdf(..., grain := 'line'/'table'/'chunk')` |
| `pdf_qpdf_info` | `pdf_info(..., detail := 'qpdf')` |
| `pdf_outline`, `pdf_structure`, `pdf_destinations`, `pdf_fonts`, `pdf_form_fields`, `pdf_annotations`, `pdf_attachments`, `pdf_images`, `pdf_signatures`, `pdf_revisions`, `pdf_pages_info` | `pdf_objects(..., kind := ...)` |
| `pdf_to_markdown`, `pdf_to_html`, `pdf_to_xml`, `pdf_json` | `pdf_text(input, {format: ...})` |
| `pdf_to_png`, `pdf_to_svg` | Scalar `pdf_render(input, page, {format: ..., dpi: ...})`. SVG is now a BLOB; `decode` makes it text. |
| `pdf_page_images`, `pdf_write_page_images` | Table `pdf_render(files, ...)`. The directory is now the option `output_dir`. |
| `pdf_rotate` | `pdf_pages(input, output, {rotate: degrees, rotate_pages: range})` |
| `pdf_split_blank` | `pdf_split(..., mode := 'blank')` |
| `pdf_watermark`, `pdf_bates` | `pdf_stamp(input, output, {mode: ..., ...})` |
| `pdf_compress`, `pdf_repair`, `pdf_encrypt`, `pdf_decrypt` | `pdf_rewrite(input, output, {mode: ..., ...})` |
| `tesseract_ocr` | Scalar `ocr_image(blob, {language: ..., ...})` |
| `read_pdf_layout` | `read_pdf_words` |
| `poppler_render_page` | Scalar `pdf_render`. |
| `read_pdf_meta`, `pdf_permissions` | `pdf_info`. `filename` is now `file`, `pages` is `page_count`, `encrypted` is `is_encrypted`, and missing metadata is NULL. |

## Limits and license

No language or layout model reads the pages: columns, headings and tables are found from the geometry of
the page, so an unusual layout can come out wrong. It does not check PDF/A tags or PDF/A-4.

It is built on [Poppler](https://poppler.freedesktop.org/) (reading and drawing),
[qpdf](https://qpdf.sourceforge.io/) (changing and writing files) and Tesseract (OCR).

GPL-2.0-or-later. Who distributes binaries linked with Poppler has to provide the source.
See [LICENSE](LICENSE). The built-in fonts, OCR model and character maps have licenses of their own, which
`SELECT pdf_licenses()` prints: keep that text with a copy of the binary.
