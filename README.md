# duckdb-pdf

**Everything PDF, in SQL.** A DuckDB community extension (`pdf`) that turns PDFs into tables and tables into PDFs: read text at every grain (page, line, word, layout element, retrieval chunk), inspect metadata / outlines / attachments / form fields / annotations / revisions / digital signatures, and do the everyday document operations people open Adobe Acrobat for — merge, split, rotate, compress, encrypt, decrypt, extract pages, write new PDFs. Built on [Poppler](https://poppler.freedesktop.org/) (parsing/rendering), [Tesseract](https://github.com/tesseract-ocr/tesseract) (OCR for scanned documents; on macOS, Apple Vision is a second OCR engine and also reads barcodes and QR codes) and [qpdf](https://qpdf.sourceforge.io/) (document surgery and native PDF writing) — in the DuckDB process. Office conversion through `to_pdf` uses installed Microsoft or Apple apps on macOS, with LibreOffice as a fallback.

The API is **22 functions**, listed below. Two deprecated aliases,
`read_pdf_elements` and `pdf_to_text`, remain until callers have moved.
Other retired names are removed. The community registry and released binaries
may lag this source tree.

```sql
INSTALL pdf FROM community;
LOAD pdf;

SELECT filename, page, text FROM read_pdf('docs/*.pdf');
SELECT * FROM read_pdf('report.pdf', grain := 'table');
SELECT * FROM pdf_objects('report.pdf', kind := 'outline');
SELECT pdf_text('report.pdf', {format: 'markdown'});
SELECT pdf_render('report.pdf', 1, {format: 'png', dpi: 150});
SELECT page, png FROM pdf_render('report.pdf', first_page := 1, last_page := 2);
```

See [COOKBOOK.md](COOKBOOK.md) for complete task recipes.

## Public API

Selectors on table functions are constant named arguments, resolved at bind time.
They select a typed schema before planning. Unknown selectors and options that do
not apply to the selected mode fail rather than being silently ignored.
Scalar options are dynamically shaped STRUCTs: the binder checks recognized field
names and field types, and execution checks which fields apply to the mode.

| Name | Form | Purpose |
|---|---|---|
| `read_pdf` | Table | Page, line, element, table or chunk grain. |
| `read_pdf_words` | Table | Positioned words and OCR provenance. |
| `pdf_info` | Table | Basic metadata/permissions or detailed qpdf statistics. |
| `pdf_objects` | Table | Eleven kinds of typed document objects. |
| `pdf_check` | Table | What breaks PDF/A, one row per broken requirement. |
| `pdf_text` | Scalar | Text, Markdown, HTML, XML or qpdf JSON. |
| `pdf_render` | Scalar and table | One encoded page, streamed pages, or page-image export. |
| `pdf_merge` | Scalar | Concatenate documents in list order. |
| `pdf_pages` | Scalar | Extract/reorder pages or rotate a document. |
| `pdf_split` | Table | Split by page or blank separator. |
| `pdf_stamp` | Scalar | Watermark or Bates numbering. |
| `pdf_fill_form` | Scalar | Fill form fields, and optionally flatten them. |
| `pdf_rewrite` | Scalar | Compress, repair, encrypt or decrypt. |
| `pdf_redact` | Table | Redaction with constant boxes and named options: removes the text, or makes the page a picture. |
| `pdf_redact_lateral` | In-out table | Raster redaction with per-row inputs. |
| `pdf_sign` | Table | Apply a detached CMS signature. |
| `write_pdf` | Scalar | Native text-to-PDF writer. |
| `to_pdf` | Scalar | Office conversion through installed desktop apps or LibreOffice. |
| `ocr_image` | Scalar and table | Image OCR as text or a row with confidence. |
| `image_barcodes` | Scalar | Barcodes and QR codes in an image, through Apple Vision (macOS). |
| `pdf_ocr` | Table | Persist searchable OCR layers. |
| `poppler_version` | Scalar | Linked Poppler version. |

`COPY ... TO ... (FORMAT pdf)` remains available in addition to these names; with
`LAYOUT 'table'` it writes a query result as a typeset table.

## Reading

`read_pdf(files, grain := 'page', ...)` accepts a path, a glob or a list of them, through
DuckDB filesystems and secrets, as every function here that takes `files` does. The default page schema and `first_page`/`last_page`
contract remain intact. Existing grain-specific column names are preserved;
this consolidation does not silently rename `file` to `filename` or
`page_number` to `page`.

| Selection | Columns |
|---|---|
| `page` | `filename` VARCHAR, `page` INTEGER, `page_count` INTEGER, `text` VARCHAR, `width` DOUBLE, `height` DOUBLE, `has_text_layer` BOOLEAN, `used_ocr` BOOLEAN, `ocr_confidence` DOUBLE, `label` VARCHAR, `ocr_dpi_used` INTEGER, `layer_agreement` DOUBLE |
| `line` | `filename` VARCHAR, `page` INTEGER, `line` INTEGER, `text` VARCHAR, `label` VARCHAR |
| `element` | `file` VARCHAR, `page_number` INTEGER, `element_idx` INTEGER, `element_type` VARCHAR, `text` VARCHAR, `font_size` DOUBLE, `bbox_x0` DOUBLE, `bbox_y0` DOUBLE, `bbox_x1` DOUBLE, `bbox_y1` DOUBLE, `font_name` VARCHAR |
| `table` | `filename` VARCHAR, `page` INTEGER, `table_index` INTEGER, `row_index` INTEGER, `cells` VARCHAR[] |
| `chunk` | `file` VARCHAR, `chunk_idx` INTEGER, `text` VARCHAR, `page_start` INTEGER, `page_end` INTEGER, `n_chars` INTEGER, `heading` VARCHAR |
| `words` | `filename` VARCHAR, `page` INTEGER, `word` VARCHAR, `x0` DOUBLE, `y0` DOUBLE, `x1` DOUBLE, `y1` DOUBLE, `font_name` VARCHAR, `font_size` DOUBLE, `source` VARCHAR, `confidence` DOUBLE, `line` INTEGER, `column_index` INTEGER, `page_width` DOUBLE, `page_height` DOUBLE, `label` VARCHAR |

The `words` row above belongs to the separate `read_pdf_words(files, ...)`
function. Its boxes use displayed-page points with a top-left origin; its
`line` and `column_index` fields group words geometrically. `label` is a
printed page label, which can be NULL.

### Reading order with `layout := 'auto'`

The default layout reads a page the way a person does, from its geometry:

- **Columns.** It finds the whitespace gutters a page actually has, assigns each
  word a `column_index`, and reads each column top to bottom before the next.
  A line that spans the gutter, such as a title, is one line and divides the
  columns above it from those below.
- **Full-width figures and captions.** Figure labels and captions that cross
  the gutter do not turn a two-column page into one. When 20–50% of the
  page's words sit on lines crossing a candidate gutter, it still splits there
  if both sides look like reading columns: similar width (narrower ≥ 0.8 of
  wider), dense lines on both sides (median ≥ 5 words per line), both sides
  filled (the side with fewer lines has at least half the other's), and words
  rather than figures on both sides (at least half of each side's words are
  alphabetic). Tables with a narrow name column and a wide description column,
  and loss-run style tables of policy numbers, dates and amounts, stay one
  column, so each row reads across.
- **Rotated text.** Words set sideways, such as arXiv's vertical margin stamp
  or a rotated axis title, form their own lines. They are read in the direction
  the text runs and come after the page's upright text, so they never merge
  with the lines beside them.

Ordering a rotated line's words by `x0` does not give its reading order. Use
`read_pdf(..., grain := 'line')` for the text of such lines.

| Parameter | Type | Default | Description |
|---|---|---|---|
| `password` | VARCHAR | — | Password for encrypted files. |
| `first_page` / `last_page` | INTEGER | full document | 1-based inclusive page range. |
| `layout` | VARCHAR | `'auto'` | page/line grains only: geometry-based `'auto'`, or Poppler `'reading'`, `'physical'` (column-preserving), or `'raw'` (content-stream order). |
| `parse_tables` | BOOLEAN | false | On `read_pdf`, select physical layout. Accepted for compatibility but ignored by other readers. Use `read_pdf(..., grain := 'table')` for table cells. |
| `force` | BOOLEAN | false | table grain only: return whitespace grids that fail its confidence gate. |
| `ocr` | BOOLEAN | false | Force OCR on every page, even pages with a text layer. |
| `auto_ocr` | BOOLEAN | true | OCR pages that have no extractable text layer. |
| `ocr_language` | VARCHAR | `'eng'` | Tesseract model or `+`-separated model combination, such as `'eng+fra'`; all selected models must exist in the resolved model directory. |
| `ocr_dpi` | INTEGER or INTEGER[] | 300 | Render DPI for the OCR raster (1–2400). A list of 1–5 resolutions runs OCR at each and keeps the highest-confidence result; ties keep the first. `ocr_retry` is skipped when a list is supplied. |
| `ocr_verify_layer` | BOOLEAN | false | Also OCR text layers with at least 10 alphanumeric tokens of 3 or more characters; replace the layer when its token agreement with OCR is below `ocr_layer_agreement`. |
| `ocr_layer_agreement` | DOUBLE | 0.5 | Minimum share of layer tokens (lower-case alphanumeric tokens of at least 3 characters) that must also occur in OCR to retain the layer; range 0–1. |
| `ocr_psm` / `ocr_oem` | INTEGER | 3 / 3 | Page segmentation mode (automatic) / OCR engine mode (default). |
| `ocr_smooth` | DOUBLE | 0 | Before thresholding, smooth halftone screens with a block convolution. Units are tenths of a block-convolution radius pixel at 300 DPI (10 = 1 px radius at 300 DPI); scales with DPI and must be 0–50. Radius rounds to the nearest pixel, so the smallest effective value is 1500 / DPI (5 at 300 DPI, about 20.83 at 72 DPI). Only applies when preprocessing is enabled. |
| `ocr_backend` | VARCHAR | `'tesseract'` | `'tesseract'`, `'vision'` (Apple Vision, macOS only; see [OCR](#ocr)) or `'external'`; external requires a plugin. Persisted `pdf_ocr` requires Tesseract. |
| `ocr_plugin` | VARCHAR | — | External OCR shared library implementing the C ABI in `src/include/ocr_ops.hpp`. |
| `ocr_endpoint` | VARCHAR | — | Reserved; does not send HTTP requests. |
| `ocr_preprocess` | BOOLEAN | true | Run the Leptonica preprocessing pipeline (grayscale → deskew → clear the paper between the letters) on the rendered page before OCR. |
| `ocr_retry` | BOOLEAN | true | Re-render low-confidence pages (mean confidence < 55) at 2× DPI when the render was below 400 DPI, keeping whichever pass scores higher. |
| `tessdata_dir` | VARCHAR | auto-detected | Explicit Tesseract model directory (see [OCR](#ocr)). |
| `ocr_vars` | MAP(VARCHAR, VARCHAR) | — | Tess `SetVariable` key/values for this OCR call (same surface as CLI `-c name=value`). Tesseract `classify` and `textord` parameters can be process-global; those calls are serialized and prior values restored before returning. |
| `ocr_config` | VARCHAR | — | Path or tessdata config name. Settings apply for one OCR call, before `ocr_vars`. |
| `ignore_errors` | BOOLEAN | false | page grain, basic census, outline and structure kinds: skip files that fail their reader's guarded load/extraction stage. |

Element and chunk grains accept the OCR options above, plus `password`, `first_page`, and `last_page` (chunk grain also has `chunk_size` / `overlap`).

An argument or option that is NULL is an error; leave the option out for its default.
The arguments of a table function are constants, so files that a query finds go through
a variable:

```sql
SET VARIABLE papers = (SELECT list(file) FROM glob('docs/*.pdf') WHERE NOT contains(file, 'draft'));
SELECT filename, page, text FROM read_pdf(getvariable('papers'));
```

Every grain reads pages without a text layer through OCR by default; `auto_ocr := false`
reads only the text layer.
`chunk_size` (default 1200) and `overlap` (default 150) are byte budgets;
`n_chars` counts UTF-8 codepoints. Table extraction combines ruling-line and
word-spacing heuristics; `force` bypasses its whitespace-table confidence gate.
Element types are heading, paragraph, list_item and other.

The DuckDB 2.0 native multi-file scan opens and reads files through async
read-ahead, then decodes on query workers. Every text grain reads the pages of
one file on all threads and returns them in document order. Projection on the
page and word readers and the basic census skips unnecessary work. `async_threads = 0` or
`read_ahead_depth = 0` selects synchronous reading. Interrupted reads check the
native deadline between bounded byte reads; an in-flight HTTP request follows
its transport timeout and retries. Windows serializes Poppler critical sections.

## Inspection

`pdf_info(files, detail := 'basic', password := '', ignore_errors := false)`
returns the 33-column census. Missing metadata is NULL, and basic projection
only inspects requested fields:

```text
file, title, author, subject, keywords, creator, producer, creation_date, mod_date,
page_count, is_encrypted, is_linearized, pdf_version, width, height, file_size,
pdfa_part, pdfa_conformance, is_locked, perm_print, perm_print_high_resolution,
perm_change, perm_copy, perm_add_notes, perm_fill_forms, perm_accessibility,
perm_assemble, has_javascript, form_type, page_mode, page_layout, permanent_id, update_id
```

`detail := 'qpdf'` returns qpdf's document statistics: page/object/xref counts,
encryption methods and permission flags, password match flags, linearization
checks and warning count. It accepts `password`; it rejects `ignore_errors`,
which this implementation does not support.

The qpdf schema is:

```text
file VARCHAR, is_linearized BOOLEAN, linearized_ok BOOLEAN, page_count INTEGER,
object_count BIGINT, xref_total BIGINT, xref_free BIGINT, xref_uncompressed BIGINT,
xref_compressed BIGINT, is_encrypted BOOLEAN, enc_R INTEGER, enc_P INTEGER, enc_V INTEGER,
stream_method VARCHAR, string_method VARCHAR, file_method VARCHAR, owner_password_matched BOOLEAN, user_password_matched BOOLEAN,
allow_accessibility BOOLEAN, allow_extract BOOLEAN, allow_print_low BOOLEAN,
allow_print_high BOOLEAN, allow_modify_assembly BOOLEAN, allow_modify_form BOOLEAN,
allow_modify_annotation BOOLEAN, allow_modify_other BOOLEAN, allow_modify_all BOOLEAN,
warning_count BIGINT
```

`pdf_objects(files, kind := ...)` requires one of the following kinds.
All use native file scheduling and retain the prior object-specific schema:

| Selection | Columns |
|---|---|
| `outline` | `file` VARCHAR, `ord` INTEGER, `depth` INTEGER, `title` VARCHAR, `page` INTEGER |
| `structure` | `file` VARCHAR, `ord` INTEGER, `depth` INTEGER, `parent_ord` INTEGER, `tag` VARCHAR, `role` VARCHAR, `page` INTEGER, `alt` VARCHAR, `actual_text` VARCHAR, `lang` VARCHAR, `mcids` INTEGER[] |
| `destinations` | `file` VARCHAR, `name` VARCHAR, `type` VARCHAR, `page` INTEGER, `left` DOUBLE, `bottom` DOUBLE, `right` DOUBLE, `top` DOUBLE, `zoom` DOUBLE, `change_left` BOOLEAN, `change_top` BOOLEAN, `change_zoom` BOOLEAN |
| `fonts` | `file` VARCHAR, `page` INTEGER, `name` VARCHAR, `type` VARCHAR, `embedded` BOOLEAN, `subset` BOOLEAN, `font_file` VARCHAR |
| `form_fields` | `file` VARCHAR, `page` INTEGER, `field_name` VARCHAR, `field_type` VARCHAR, `value` VARCHAR, `is_required` BOOLEAN |
| `annotations` | `file` VARCHAR, `page` INTEGER, `subtype` VARCHAR, `contents` VARCHAR, `uri` VARCHAR, `rect_x0` DOUBLE, `rect_y0` DOUBLE, `rect_x1` DOUBLE, `rect_y1` DOUBLE |
| `attachments` | `file` VARCHAR, `name` VARCHAR, `description` VARCHAR, `size` BIGINT, `mime_type` VARCHAR, `data` BLOB |
| `images` | `file` VARCHAR, `page` INTEGER, `image_index` INTEGER, `name` VARCHAR, `width` INTEGER, `height` INTEGER, `bits_per_component` INTEGER, `colorspace` VARCHAR, `format` VARCHAR, `data` BLOB |
| `signatures` | `file` VARCHAR, `field_name` VARCHAR, `subfilter` VARCHAR, `signing_time` TIMESTAMP, `signer_name` VARCHAR, `reason` VARCHAR, `location` VARCHAR, `covers_whole_file` BOOLEAN, `verified` BOOLEAN |
| `revisions` | `revision_index` INTEGER, `startxref_offset` BIGINT, `eof_offset` BIGINT, `size_bytes` BIGINT, `is_incremental` BOOLEAN, `filename` VARCHAR |
| `pages` | `file` VARCHAR, `page` INTEGER, `page_count` INTEGER, `width` DOUBLE, `height` DOUBLE, `media_width` DOUBLE, `media_height` DOUBLE, `crop_width` DOUBLE, `crop_height` DOUBLE, `rotation` INTEGER, `orientation` VARCHAR, `label` VARCHAR, `duration` DOUBLE |

Every kind accepts `password`. Outline and structure accept `ignore_errors`;
structure also accepts page bounds. A missing form value or widget page is NULL. Form fields come one
row per field in form order; the value of a check box or radio group is its state, such
as `Yes` or `Off`, and that of a choice is its export value.
`verified` checks CMS integrity, not certificate trust; whole-file coverage is
reported separately. Revisions run oldest first. Image `format` describes the
encoded or raw `data`; page rendering is a different operation.

`pdf_check(files, standard := 'pdfa', password := '')` checks files against PDF/A, the
archive format (ISO 19005). It returns one row per broken requirement, page and object,
and none for a file without findings:

```sql
SELECT file, clause, requirement, page, detail
FROM pdf_check('archive/*.pdf', standard := 'pdfa-2b');
```

| Column | Meaning |
|---|---|
| `file`, `standard` | The file, and the level it was checked against, such as `PDF/A-2b`. |
| `clause`, `requirement` | The clause of the standard, and what it asks for in a few words. |
| `page`, `object_id` | Where, NULL when it concerns the file as a whole. |
| `detail` | What was found there. |

`standard` is `pdfa-1b`, `pdfa-2b`, `pdfa-2u`, `pdfa-3b` or `pdfa-3u`. The default `pdfa`
takes the level that the file's metadata says, and 2b when it says none. Level A is level
U (level B in part 1) plus tags; the tags are not checked, so a file that claims level A
is checked as the lower level. PDF/A-4 is not covered.

It agrees with every one of the 1,878 public test files for these levels (veraPDF,
Isartor and TWG, `bench/pdfa.py`): no rows for the 704 good files and at least one for
each of the 1,174 broken ones. The rules were written with those files at hand; on the 85
TWG files, which came last, 78 were right before any change. No rows is therefore strong
evidence and not a certificate.

## Scalar conversion and rendering

```sql
SELECT pdf_text('document.pdf');
SELECT pdf_text(content, {format: 'text', layout: 'physical'}) FROM read_blob('document.pdf');
SELECT pdf_text('document.pdf', {format: 'markdown'});
SELECT pdf_text('document.pdf', {format: 'json', password: 'secret'});
SELECT pdf_render('document.pdf', 1, {dpi: 200});
SELECT decode(pdf_render('document.pdf', 1, {format: 'svg'}));
```

`pdf_text(input [, options]) -> VARCHAR` accepts paths and BLOBs. The default
format is text, with layout auto. Text layout accepts auto, reading, physical
or raw. Every format accepts password; layout is text-only. Markdown also takes
`first_page`, `last_page` and `auto_ocr` (default true: a page without a text layer is
read through OCR, else it is left out).

Markdown output is GitHub-flavored, in reading order: headings by type size, then
by bold type; paragraphs with hyphenated line ends joined; bold, italic and nested
lists; tables with a header row where they stand on the page; and code in
typewriter type. Links keep their text without the address, and pictures are left
out. Characters that Markdown gives a meaning, such as `*` and `<`, are not
escaped outside tables, so sanitize the output before rendering it as HTML when the
document is not trusted.

`pdf_render(input, page [, options]) -> BLOB` accepts paths or BLOBs. Pages are
one-based; options are `format` (png or svg, default png), `dpi` (1–2400,
default 150) and `password`. Both formats return encoded bytes. SVG embeds a raster PNG rather
than vector page operators; `decode(...)` turns those UTF-8 SVG bytes into text.

The table form uses the same public name:

```sql
SELECT page, png FROM pdf_render('docs/*.pdf', dpi := 150);
SELECT page, svg FROM pdf_render('document.pdf', format := 'svg');
SELECT * FROM pdf_render(['a.pdf', 'b.pdf'], output_dir := 'previews', format := 'png');
```

In-memory rows contain `file, page, page_count, dpi, width, height, png`
(`png BLOB`), or a final `svg VARCHAR` column for SVG. Page bounds and
password are supported. Projection skips rendering if only page metadata is
selected, and rendered rows stream one page at a time. A page with more pixels than
fit in 2 GB, four bytes each, is an error: use a lower `dpi` for a poster.

With `output_dir`, rows are `file, page, out_path, width, height, bytes`. All pages
are written, on all threads, also when a LIMIT takes only some of the rows.
Output is written beneath `output_dir/<stem>/pN.png` or `pN.svg`; missing
directories are created and duplicate input stems are rejected. Export side effects run during execution, so
EXPLAIN does not write files. Width/height report raster pixels.

## Document operations

Files read by the table functions and the page pictures of `pdf_render` count against
`memory_limit`. A cancelled query stops between pages or objects and removes the
output it was writing; pages that `pdf_split` or `pdf_render` finished before stay.

Writers act on local paths, check external-access permissions and publish each
output atomically for text and COPY authoring, qpdf document operations, redaction, signing and persisted
OCR. Required NULL scalar arguments propagate NULL. A scalar
option field set to NULL also propagates NULL after its name/mode is checked,
except image OCR optional NULL fields retain their default behavior.

```sql
SELECT pdf_merge(['a.pdf', 'b.pdf'], 'merged.pdf');
SELECT pdf_pages('merged.pdf', 'excerpt.pdf', '1-3,7');
SELECT pdf_pages('document.pdf', 'rotated.pdf', {rotate: 90});
SELECT pdf_pages('document.pdf', 'part.pdf', '1-3', {rotate: 90, rotate_pages: '1'});
SELECT * FROM pdf_split('document.pdf', 'pages');
SELECT * FROM pdf_split('batch.pdf', 'parts', mode := 'blank', blank_threshold := 0.995);
SELECT pdf_stamp('document.pdf', 'draft.pdf', {mode: 'watermark', text: 'DRAFT', opacity: 0.3});
SELECT pdf_stamp('document.pdf', 'numbered.pdf', {mode: 'bates', prefix: 'DOC-', start: 1});
SELECT pdf_rewrite('document.pdf', 'small.pdf', {mode: 'compress'});
SELECT pdf_rewrite('document.pdf', 'locked.pdf', {mode: 'encrypt', password: 'reader', owner_password: 'owner'});
SELECT pdf_rewrite('locked.pdf', 'plain.pdf', {mode: 'decrypt', password: 'reader'});
SELECT pdf_rewrite('damaged.pdf', 'repaired.pdf', {mode: 'repair'});
SELECT pdf_pages('locked.pdf', 'first.pdf', '1', {password: 'reader'});
```

Each of them takes a `password` for an encrypted input: as an option field, for `pdf_split`
as a named argument, and for `pdf_merge` as `{password: ...}` for all its inputs. The
output is encrypted like the input (a merged file like the first encrypted one), except after
`decrypt`, `repair` and redaction.

`pdf_fill_form(input, output, fields [, options])` fills an AcroForm from a STRUCT or a
MAP of field name to value and returns the output path:

```sql
SELECT pdf_fill_form('form.pdf', 'filled.pdf', {name: 'Ada', born: DATE '1815-12-10', subscribe: true});
SELECT pdf_fill_form('form.pdf', 'final.pdf', MAP {'applicant.name': 'Ada', 'size': 'Large'}, {flatten: true});
SELECT pdf_fill_form('form.pdf', 'letters/' || id || '.pdf', {name: name, city: city}) FROM customers;
```

Names are the full names that `pdf_objects(..., kind := 'form_fields')` lists. A check box
takes true, false or its state name, a radio group one of its state names, and a choice an
export or display value. NULL or an empty string clears a field; fields that are not named
stay as they are. An unknown name or value is an error that lists the valid ones, and a
signed document is refused. The function draws each value into the page, with alignment,
wrapping, comb fields and automatic font size, so viewers that do not draw forms show it
too. Text prints in the field's own font when that has the letters and its widths are known,
and otherwise in Helvetica, which has Latin, Greek and Cyrillic letters. Scripts in the form do not run, so calculated fields have
to be filled as well. `flatten` (default false) turns all fields into page content, and
keeps links and comments. `password` opens an encrypted input; the output stays encrypted.

`pdf_merge`, `pdf_pages` with ranges and `pdf_split` keep what belongs to the pages they
take: bookmarks, links, page labels, form fields, tags, layers and named destinations. A
bookmark or link to a page that is left out goes with it; a heading above bookmarks that
stay leads to the first of them. Two documents can use the same field name, which would make
them one field, so the second becomes `name+1`. Title, author, language and viewer settings come
from the first document, and the attachments of every document are kept, except by `pdf_split`.
The result is a new document, so a signature stays visible on its page but no longer counts
as one, and a merged file does not claim PDF/A.

Whole-document `pdf_pages(input, output, {rotate: ...})` preserves the original
document catalog, metadata and bookmarks. Optional `rotate_pages` defaults to
all. The ranges overload extracts/reorders pages and then applies any rotation
in the extracted output's page coordinates. Rotation must be a multiple of 90.
Ranges use qpdf syntax, including `z` for the last page and `r2` for the
second-to-last page.

Page splitting returns `page, file`; blank splitting omits separators and
returns `document, first_page, last_page, page_count, file`. The output
directory must exist. Blank threshold must be in (0, 1].
Compression is structural, without image downsampling. Encryption uses AES-256.
Watermark opacity defaults to 0.30 and must
be in (0, 1]. Bates identifiers use a prefix and at least six decimal digits. Stamps are
placed on the page as it is shown, so a rotated or cropped page gets them upright and in
view, and they print Latin, Greek and Cyrillic letters.

`pdf_redact(input, output, redactions, dpi := 200, password := '', method := 'image')`
accepts a list of `{page, x, y, w, h}` boxes in original PDF user-space points with a
bottom-left origin. This differs from word-reader coordinates. With `method := 'image'`
every page with a box becomes a picture with the boxes painted black. With
`method := 'text'` the glyphs under the boxes are taken out of the page, and the rest
stays sharp and searchable. The written page is read back to check that nothing is left
under a box and that no other glyph moved. A page where that fails, or that has a
picture, a drawing or hidden text under or beside the box, becomes a picture after
all; the `method` column says which. The gap keeps the width of the words taken out.
Any redaction also drops forms, annotations, attachments, encryption and document
metadata. `pdf_redact_lateral` supports per-row inputs with fixed dpi 200, method
`image` and empty password. Both return per-page rows. Their columns are `page
INTEGER, redacted BOOLEAN, boxes_applied INTEGER, method VARCHAR`.

`pdf_sign(input, output, certificate, key, ...)` uses PEM files and supports
`key_password, reason, location, signer_name, field_name, password`. Further certificates
in the certificate file, up to the issuer, go into the signature. An empty signature field
called `field_name` (default `Signature1`) is signed and shows signer, date, reason and
location; without one the signature is invisible. The output of an encrypted input stays
encrypted. Existing
signed documents are rejected because incremental signing is not implemented.
It returns `output VARCHAR, field_name VARCHAR`.

`write_pdf(content [, output_path])` typesets text in the process;
without a path it returns a temporary file path. It and `COPY` print Latin, Greek and
Cyrillic letters in Helvetica, and embed those that not every viewer has. Any other
character, such as an emoji, is an error that names it. The same input gives the same file.

`COPY (query) TO 'file.pdf' (FORMAT pdf, ...)` writes query rows, each option as below.

| Option | Default | Meaning |
|---|---|---|
| `LAYOUT` | `'text'` | `'text'` writes one line of text per row, `'table'` a ruled table. |
| `PAGE_SIZE` | `'letter'` | `'letter'`, `'a4'` or `'legal'`. |
| `ORIENTATION` | `'portrait'` | `'portrait'` or `'landscape'`. |
| `MARGIN` | 54 | Points, 0 to 216; at least 24 with a header or footer. |
| `FONT_SIZE` | 10 | Points, 4 to 72. A table that is too wide shrinks below it. |
| `HEADER`, `FOOTER` | none | One centered line on every page; `{page}` in the footer is the page number. |
| `TITLE`, `AUTHOR` | none | Document properties; they are not printed on the page. |

```sql
COPY (FROM orders ORDER BY id) TO 'orders.pdf'
(FORMAT pdf, LAYOUT 'table', HEADER 'Orders', FOOTER 'page {page}', ORIENTATION 'landscape');
```

The table layout repeats the column names on every page, fits the columns to their
content, aligns numbers right and wraps long text. NULL prints as an empty cell. When
the table is too wide, long text wraps first, then the font shrinks, down to 5 points;
a table that still does not fit is an error. A row stays on one page unless it is taller
than a page. `read_pdf(..., grain := 'table')` reads the cells back. Widths depend on
every row, so rows are collected first; DuckDB spills them to disk when memory is short,
and the finished pages stay in memory until the file is written.

`to_pdf(input_path [, output_path])` converts through installed applications,
without a shell. On macOS it tries Excel → Numbers → LibreOffice for spreadsheets,
Word → Pages → LibreOffice for documents, and PowerPoint → Keynote → LibreOffice
for presentations. Native `.numbers`, `.pages` and `.key` inputs go directly to
their Apple application before LibreOffice; other formats and other platforms use
LibreOffice. Missing applications and failed exports advance to the next backend.
If all attempts fail, the error retains each backend's failure.

macOS discovers apps by bundle identifier through Launch Services. Desktop export
uses AppleScript and may require Automation permission and an interactive login.
It opens a private input copy, closes only that copy, and never quits the app.
Each native export has a 110-second AppleScript timeout and the converter process
has a 120-second timeout. A valid PDF header is required before atomic publication.
Omitted output replaces the input suffix with .pdf. PDF reading, rendering and
native PDF writing do not require an Office application.

## OCR

`ocr_image(image_blob [, options]) -> VARCHAR` is the scalar form for per-row
OCR. Options are language (eng), psm, oem, tessdata_dir, preprocess (true), vars
(a MAP(VARCHAR,VARCHAR)), config, dpi (300), format (text, hocr or tsv), and
backend (tesseract or vision).
The table form `ocr_image(image_blob, language := 'eng', ...)` returns one row
`text, confidence, format` and accepts named options, including its existing
lang/ocr_language and ocr_* spellings. Its input must be foldable; use the scalar
form when the BLOB comes from a row.

```sql
SELECT ocr_image(content, {language: 'eng', psm: 6}) FROM read_blob('scan.png');
SELECT * FROM pdf_ocr('scan.pdf', 'searchable.pdf', first_page := 2, last_page := 5);
```

### Apple Vision (macOS)

`ocr_backend := 'vision'` on the readers, and `backend: 'vision'` on
`ocr_image`, use Apple's on-device text recognizer (`VNRecognizeTextRequest`,
accurate level, language correction on) instead of Tesseract. It needs no model
files. Vision picks its own compute device (CPU, GPU or Neural Engine), so
there is no device option.

Speed depends on threads. Vision handles one page at a time per machine, so it
runs at about 210 ms per page (300 dpi, render included) whatever `threads` is.
Tesseract is about five times slower per page but scales with threads: in one
137-page run it took 1,060 ms per page on 1 thread, 329 on 4 and 218 on 15,
level with Vision. Choose Vision for fast OCR on a few threads, for languages
without installed Tesseract models, or to leave the cores free for other work.
Accuracy was similar: Vision found more words (97% against 96%) with slightly
more character errors (9.5% against 8.5%).

```sql
SELECT page, text FROM read_pdf('scan.pdf', ocr := true, ocr_backend := 'vision');
SELECT word, x0, y0, x1, y1, confidence
FROM read_pdf_words('scan.pdf', ocr := true, ocr_backend := 'vision');
SELECT ocr_image(content, {backend: 'vision'}) FROM read_blob('photo.jpg');
```

- `ocr_language` takes Tesseract codes (`eng`, `fra`, `deu`, `chi_sim`, ...),
  which map to Vision's languages, or Vision's own names (`en-US`, `fr-FR`);
  `+` selects several, and `'auto'` lets Vision detect the language (macOS 13+).
  An unsupported language is an error that lists the ones this system supports.
- `ocr_vars` (`vars` on `ocr_image`) sets Vision's request options. Any other
  key is an error:

  | Key | Values | Effect |
  |---|---|---|
  | `recognition_level` | `accurate` (default), `fast` | Apple's lighter recognizer. On the 137-page run it was not reliably faster through `read_pdf` (208–256 ms per page against 246–258, run back to back) and found fewer words (93% against 97%), so `accurate` stays the default. |
  | `language_correction` | `true` (default), `false` | Off returns raw recognition, without dictionary correction. It is 3 to 4 times faster and as accurate on clean pages (both 99% of characters), so it suits tables of numbers and clean scans; on poor scans it loses 5 to 6 points and can add lines of nonsense. |
  | `custom_words` | comma-separated words | Domain vocabulary preferred over the standard lexicon. |
  | `minimum_text_height` | 0–1, fraction of image height (default 0) | A speed and memory hint: Vision downscales the image, so smaller text may be misread and word boxes get coarser. It is not a filter. |

  ```sql
  SELECT text FROM read_pdf('claims.pdf', ocr := true, ocr_backend := 'vision',
                            ocr_vars := MAP {'custom_words': 'subrogation, deductible'});
  ```
- Confidence is the mean of Vision's per-line confidence on a 0–100 scale. It is
  not comparable with Tesseract's, so `ocr_retry` does not re-render Vision pages.
- `psm`, `oem`, `tessdata_dir`, `ocr_preprocess`, `ocr_smooth` and `ocr_config` are
  Tesseract settings and have no effect. `format` must be `text`, and
  `pdf_ocr` (the searchable-PDF writer) needs Tesseract.
- Image BLOBs are decoded by ImageIO (PNG, JPEG, TIFF, HEIC, ...), and EXIF
  orientation is honored.
- On other platforms, choosing `vision` is an error.

English tessdata is bundled. Resolution is explicit tessdata_dir, then
TESSDATA_PREFIX, package-manager paths, and bundled English. An invalid explicit
directory does not fall back. Combined languages such as eng+fra need every
selected model. Explicit OCR fails when its model is missing; implicit reader
auto-OCR is best-effort. Other languages need installed models.

Reader OCR uses preprocessing and a low-confidence retry. Positioned-word and
persisted text layers avoid deskew so coordinates remain aligned with the page.
`ocr_smooth` is available on PDF reader functions that accept `ocr_preprocess`,
on `pdf_ocr`, and on `ocr_image`; it descreens halftone bands before thresholding
when preprocessing is enabled. Since radius rounds to whole pixels, values below
`1500 / dpi` have no effect at that DPI. `ocr_vars` takes precedence over
`ocr_config`. Some Tesseract parameters are process-global, so calls with either
option are serialized and their prior values
restored before returning. Unknown variables remain ignored. `ocr_endpoint` is
reserved and sends no HTTP request.

`pdf_ocr` honors page bounds but returns one status row per document page.
Existing text pages are skipped unless force is true. Force adds another layer
alongside original text and can produce duplicated extracted text. It requires
Tesseract; reader compatibility knobs ocr, auto_ocr and parse_tables do not
control this writer. Its output is a rewrite, not an incremental byte update.
Its status schema is `page INTEGER, had_text_layer BOOLEAN, ocr_applied BOOLEAN,
words INTEGER, mean_confidence DOUBLE, seconds DOUBLE, out_path VARCHAR`.

## Barcodes (Apple Vision, macOS)

`image_barcodes(image_blob [, options])` finds barcodes and 2D codes in an
encoded image BLOB with Apple's on-device detector (`VNDetectBarcodesRequest`,
the newest revision the OS offers). It returns one list per image, empty when
there is no code:

```
STRUCT(symbology VARCHAR, payload VARCHAR, raw_payload BLOB,
       supplemental_payload VARCHAR, is_gs1 BOOLEAN, color_inverted BOOLEAN,
       confidence DOUBLE, x0 DOUBLE, y0 DOUBLE, x1 DOUBLE, y1 DOUBLE)[]
```

```sql
SELECT filename, b.symbology, b.payload
FROM read_blob('shelf/*.jpg') CROSS JOIN UNNEST(image_barcodes(content)) AS t(b);
-- Retail codes only, with the label text from the same image.
SELECT image_barcodes(content, {symbologies: 'EAN13,EAN8,UPCE'}),
       ocr_image(content, {backend: 'vision'})
FROM read_blob('label.jpg');
SELECT image_barcodes(pdf_render('packing-slip.pdf', 1, {dpi: 200}));
```

- `symbology` drops Vision's `VNBarcodeSymbology` prefix: `EAN13`, `EAN8`,
  `UPCE`, `QR`, `Code128`, `DataMatrix`, `ITF14`, `GS1DataBar`, `PDF417`, ...
  Vision reports UPC-A as `EAN13` with a leading zero.
- `payload` is Vision's decoded string, NULL when it has none. `raw_payload` is
  the symbol data as Vision returns it, not the decoded text: one byte per digit
  for EAN/UPC, the data codewords (mode, length and padding bits) for QR.
  `supplemental_payload` carries add-on codes such as EAN-5. These three and
  `is_gs1` / `color_inverted` need macOS 14.
- `confidence` is Vision's observation confidence on a 0–100 scale.
- `x0, y0, x1, y1` are pixels of the upright image (EXIF orientation applied)
  with a top-left origin. Boxes can extend past the image edge.
- The only option is `symbologies`, a comma-separated, case-insensitive list
  that restricts the search. An unknown name is an error listing the
  symbologies this system supports.
- A NULL image or options gives NULL; a BLOB ImageIO cannot decode is an error.
  On other platforms the function is an error.

## Migration from 48 names

`read_pdf_elements(files, ...)` and `pdf_to_text(input [, layout])` are deprecated
compatibility aliases. The former preserves the element schema, streaming file
reader, password, page bounds and OCR options; the latter preserves all four
path/BLOB overloads, the optional layout string and NULL propagation. Both share
the canonical implementations. Prefer `read_pdf(files, grain := 'element', ...)`
and `pdf_text(input [, {layout: ...}])` in new code.

These two aliases remain throughout 0.9.x. Removal is planned no earlier than
1.0, after downstream releases have migrated, and will be announced in that
release's migration notes. Catalog descriptions mark every overload deprecated.

| Previous names | Replacement |
|---|---|
| `read_pdf_lines`, `read_pdf_elements`, `read_pdf_tables`, `pdf_chunks` | `read_pdf(..., grain := 'line'/'element'/'table'/'chunk')` |
| `pdf_qpdf_info` | `pdf_info(..., detail := 'qpdf')` |
| `pdf_outline`, `pdf_structure`, `pdf_destinations`, `pdf_fonts`, `pdf_form_fields`, `pdf_annotations`, `pdf_attachments`, `pdf_images`, `pdf_signatures`, `pdf_revisions`, `pdf_pages_info` | `pdf_objects(..., kind := ...)`; see the kind/schema table. |
| `pdf_to_text`, `pdf_to_markdown`, `pdf_to_html`, `pdf_to_xml`, `pdf_json` | `pdf_text(input, {format: ...})`; BLOB support retained; Markdown gained it. |
| `pdf_to_png`, `pdf_to_svg` | Scalar `pdf_render(input, page, {format: ... , dpi: ...})`; SVG now returns BLOB bytes, so use decode for VARCHAR. |
| `pdf_page_images`, `pdf_write_page_images` | Table `pdf_render(files, ...)`; export directory is now the named output_dir option. |
| `pdf_rotate` | `pdf_pages(input, output, {rotate: degrees, rotate_pages: range})` |
| `pdf_split_blank` | `pdf_split(..., mode := 'blank')` |
| `pdf_watermark`, `pdf_bates` | `pdf_stamp(input, output, {mode: ... , ...})` |
| `pdf_compress`, `pdf_repair`, `pdf_encrypt`, `pdf_decrypt` | `pdf_rewrite(input, output, {mode: ... , ...})` |
| `tesseract_ocr` | Scalar `ocr_image(blob, {language: ... , ...})` |

The preceding 52-to-48 change also removed read_pdf_layout (use read_pdf_words),
poppler_render_page (use scalar pdf_render), and read_pdf_meta/pdf_permissions
(use pdf_info). For read_pdf_meta callers: filename became file, pages became
page_count, encrypted became is_encrypted, and absent metadata became NULL.

No sniff_pdf or pdf_help was added. Queryable help is already in the catalog:

```sql
SELECT function_name, function_type, parameters, parameter_types,
       return_type, description, examples
FROM duckdb_functions()
WHERE function_name IN ('read_pdf', 'read_pdf_words', 'pdf_info', 'pdf_objects', 'pdf_check', 'pdf_text', 'pdf_render', 'pdf_merge', 'pdf_pages', 'pdf_split', 'pdf_stamp', 'pdf_fill_form', 'pdf_rewrite', 'pdf_redact', 'pdf_redact_lateral', 'pdf_sign', 'write_pdf', 'to_pdf', 'ocr_image', 'image_barcodes', 'pdf_ocr', 'poppler_version')
ORDER BY function_name, function_type, len(parameters);
```

Each registered overload has named positional parameters, descriptions and
examples. Table options are typed catalog parameters. Scalar STRUCT fields are
validated but are not expanded into individual catalog parameters.

## Installation and building

Build this tree with **DuckDB v2.0.0**. Signed community artifacts depend on the
registry's published version and can expose an older API. Unsigned source builds:

```bash
git clone --recurse-submodules https://github.com/asubbarao/duckdb-pdf.git
cd duckdb-pdf
make release
make test
```

The built CLI links `pdf` into the process. When using a separate matching
DuckDB CLI, enable unsigned extensions at startup and load the build explicitly:

```bash
duckdb -unsigned
```

```sql
LOAD 'build/release/extension/pdf/pdf.duckdb_extension';
```

macOS dependencies: poppler, tesseract, leptonica, qpdf, openssl.
Linux packages: libpoppler-dev, libpoppler-cpp-dev, libtesseract-dev,
libleptonica-dev, libqpdf-dev, libssl-dev. CI distribution builds
use vcpkg for native dependencies and static linking. Supported build targets
are linux_amd64/arm64, osx_amd64/arm64 and windows_amd64 (MSVC).
WebAssembly, mingw/rtools and Windows ARM64 are not supported targets.

## Scope and license

This extension provides deterministic extraction, rendering, OCR and document
operations. It does not provide ML layout understanding, reliable merged-cell or
complex borderless-table reconstruction, checks of PDF/A tags (level A) or PDF/A-4, or
redaction inside pictures. `pdfa_part` in `pdf_info` is what the file claims; use
`pdf_check` to see whether that is true.

GPL-2.0-or-later. Distribution of binaries linked with Poppler must provide the
corresponding source. See [LICENSE](LICENSE).
