# Gardening the tests

What the tests of this extension are for, what each area guards, and a log of what was deleted and why.
Read it before adding or deleting a test, and add to the log when you delete one.

## What a test must do

1. **Fail when the code is wrong.** Break the code that the test names; if the test still passes, it is no test.
   `length(text) > 0`, `count(*) >= 1`, `IS NOT NULL`, and `bool_and(...)` over what may be no rows pass for
   almost any result.
2. **Expect the exact result**: the text, the rows, the boxes. Work the expected value out from the fixture, its generator
   or another tool (pdftotext, openssl, the raw objects), not by pasting what the code printed.
3. **Test this extension**, not DuckDB (CSV, variables, prepared statements), and not the fixture.
4. **Be the only one.** One behaviour, one place. Two functions that share a code path need one test of that path.
5. **Not compare the code with itself.** `SELECT a` against `SELECT *`, or an alias against its function, agree also when
   both are wrong. Comparing a parallel run with a serial one is fine: those are different paths.
6. **Name the error that the user sees.** An empty expected error, or just the function's name, matches every error.
7. **Say which bug it guards** when it looks odd, in a comment or in the last section here.
8. **Do what its name says.** A concurrency test runs things at once.

## What each area guards

| Area | What must stay true | Files |
|---|---|---|
| Arguments and errors | A wrong option, a NULL, an empty list or a wrong path gives an error that names the function and the way out; nothing is read or written | `argument_errors`, `error_names`, `reader_arguments`, `read_pdf_validation`, `writer_errors`, `read_pdf_by_name`, `pdf_compatibility_aliases` |
| Files that cannot be read | Damaged, hostile, locked or empty files give an error or the readable part, in bounded time and memory, and never take DuckDB down | `unusable_documents`, `pdf_damaged`, `pdf_hostile`, `pdf_limits`, `pdf_interrupt`, `pdf_odd_names`, `reader_ignore_errors`, `read_pdf_ignore_errors` |
| Text and its order | Each grain gives the exact text in reading order, with columns, turned pages, hyphens, formulas and scripts other than Latin | `read_pdf_basic`, `read_pdf_words`, `pdf_scalars`, `read_pdf_columns*`, `read_pdf_reading_order`, `pdf_text_*`, `read_pdf_scripts`, `read_pdf_hyphen`, `read_pdf_formula_*`, `pdf_ligature` |
| Structure | Headings, lists, running headers, chunks and Markdown are what the page shows | `read_pdf_elements`, `pdf_chunks`, `markdown_*`, `pdf_to_markdown`, `read_pdf_labels`, `read_pdf_wide_spacing_elements` |
| Tables | Every cell is in its row and column, and prose, lists and diagrams are not tables | `read_pdf_tables`, `read_pdf_table_shapes`, `read_pdf_invoice_tables`, `read_pdf_horizontal_rules`, `read_pdf_box_diagram`, `ocr_tight_table` |
| Parallel reading | Any number of threads gives the same rows in the same order, and functions do not disturb each other | `read_pdf_row_order`, `read_pdf_parallel_scan`, `pdf_concurrent_functions`, `pdf_render_parallel`, `pdf_native_async`, `read_pdf_scan_threads` |
| OCR | Scans that are tilted, turned, faint, small or stamped are read; a bad text layer is replaced and a good one is not; settings do not leak into the next call | `read_pdf_ocr*`, `pdf_ocr*`, `ocr_*`, `read_photo`, `read_pdf_reads_everything`, `read_pdf_scan_*`, `read_pdf_text_layer`, `read_pdf_short_page`, `image_quality`, `image_*_vision` (macOS) |
| Pictures of pages | The right page at the right size, in the right file | `pdf_to_png`, `pdf_write_page_images`, `pdf_images` |
| Facts about a file | Metadata, rights, encryption, outline, fields and tags as they are in the objects of the file | `pdf_info`, `pdf_info_qpdf`, `pdf_inspect`, `pdf_structure`, `pdf_page_count`, `pdf_blob` |
| Changing files | Merging, splitting, turning, stamping, encrypting and filling keep everything else, and a failed call leaves the target as it was | `pdf_assemble`, `qpdf_ops`, `pdf_repair`, `pdf_split_blank`, `pdf_stamp_text`, `pdf_fill_form` |
| Writing PDFs | The text, tables and pictures that go in come out again, on the pages and at the places the options say | `write_pdf*`, `copy_pdf_*`, `pdf_to_pdf` (LibreOffice), `readme_quick_start` |
| Redaction | What was under a box is gone from text, pictures, fields, bookmarks, metadata and older versions; the rest stays | `pdf_redact*`, `redact_contents_test.cpp` |
| Signatures and changes | A signature is checked for real, changes after it are found, and signing keeps earlier ones valid | `pdf_sign`, `pdf_sign_unicode`, `pdf_signatures`, `pdf_signature_trust`, `pdf_changes` |
| PDF/A | Good files give no findings, broken ones name the clause | `pdf_check` |
| The build | The suite tests the build in this tree; each documented example runs; nothing outside is touched | `zz_build_guard`, `pdf_catalog_examples`, `pdf_licenses`, `pdf_external_access`, `process_env_test.cpp`, `output_permissions_test.cpp` |
| Other programs | Office apps, model servers and barcode readers are asked and answered correctly | `office_conversion_test.cpp`, `chat_reply_test.cpp`, `barcode_content_test.cpp`, `vision_helper_test.mm` (macOS) |

## How to check a test

Break the code and see the test fail. By hand: turn an `if` of the code that the test names around, build, run the test
(`build/release/test/unittest test/sql/X.test`), and take the change back.

For many tests at once, `test/mutants/` puts all the breakages into one build: it wraps every `if`, simple statement and
`return true/false` in a switch read from an environment variable, so nothing is compiled again between tries.

```bash
make release
test/mutants/build.sh                                  # 2 minutes; writes to build/mutants
test/mutants/mt cov  pdf_chunks.test read_chunks       # the breakages that the test reaches in src/read_chunks.cpp
test/mutants/mt kill pdf_chunks.test read_chunks       # try each of them, and list the ones that the test lets through
test/mutants/mt run  pdf_chunks.test 1234              # one of them, with the output
```

A breakage that no test notices is not always a gap: some change nothing that can be seen, such as a shortcut for speed.
After a round of deletions, every line that the old tests reached must still be reached, and a sample of breakages that
the old tests noticed must still be noticed.

After trimming the code, `scripts/compare_builds.sh` shows each answer that differs between the old and the new build over
any set of PDFs.

## When the next round is due

When 3,000 lines of code were added in `src/` and `test/` since the last round, not by the calendar. This prints how many
there are, and the number of files; `COMMIT` is where main stood after the last round, the newest entry in the log below:

```sh
gh api "repos/asubbarao/duckdb-pdf/compare/COMMIT...main" --jq '[([.files[]|select(.filename|test("^(src|test)/.*[.](cpp|hpp|test|py|sql|sh)$"))|.additions]|add // 0), (.files|length)]'
```

GitHub lists at most 300 files, so 300 means due as well.

## Log

Newest round first.

### 2027-01-02, first round

Every block of 136 SQL files and 7 C++ tests was attacked. The suite went from 15,253 to 9,427 lines and from
136 to 112 files. The files that stay unmentioned were read and left as they were. Afterwards the tests were compared on a
build with 8,284 breakages: the new tests reach all 6,919 places that the old ones reached and 66 more. Of 808 breakages
drawn at random from what the changed tests reach (tests longer than 12 seconds left out), the new tests notice 559, the
old ones noticed none that the new ones miss, and 249 go unnoticed by both. The tests that need a Mac, LibreOffice or the
network could not run there; in those, only blocks that say nothing were deleted.

| Test | | Why | What covers it now |
|---|---|---|---|
| `torture_concurrency` | deleted | Ran nothing at once; only asked whether there was any text | `pdf_concurrent_functions`, `read_pdf_parallel_scan` |
| `torture_copy_pdf` | deleted | Tested DuckDB's CSV writer with literals such as `repeat('W', 500)` | nothing, and nothing needs to |
| `torture_idempotency` | deleted | The same call 50 times, and only the number of rows was looked at | `pdf_scalars` |
| `torture_markdown` | deleted | `length(...) >= 0`; no Markdown in it | `markdown_*`, `pdf_to_markdown` |
| `torture_roundtrip` | deleted | Called a stress test of `write_pdf`, which it never called | `write_pdf`, `read_pdf_basic` |
| `torture_malformed` | deleted | Four bad files and a missing one through each reader: one code path, 30 times | `unusable_documents`, `argument_errors`, `reader_ignore_errors`; the file of zero bytes moved to `read_pdf_validation` |
| `torture_named_params` | deleted | `count(*) >= 0`, and repeats | typos of `layout`, limits of `ocr_dpi` and ranges past the end moved to `read_pdf_validation` |
| `pdf_full_api` | deleted | `object_count > 0`, fonts `>= 1`, statements whose result nobody read | exact values in `pdf_info_qpdf`, `pdf_repair` and `ocr_external` (new), `pdf_inspect` |
| `pdf_consolidated_api` | deleted | One check of the selector repeated for each function; `len(list(text)) > 0` | `argument_errors`, `reader_arguments`, `pdf_to_png` |
| `pdf_lowlevel_api` | deleted | `length(ocr) > 0` for each set of options, `poppler_version() IS NOT NULL` | `ocr_image` (new), `argument_errors` |
| `pdf_catalog` | deleted | A copy of the list of functions; loading already fails when one has no description | `pdf_catalog_examples` runs every example |
| `pdf_compatibility_aliases` | rewritten | Compared a function with itself under another name | exact rows and text |
| `pdf_scalars` | rewritten | `contains(...)` and errors with an empty expectation | exact text, XML, HTML and sizes; escaping is new |
| `error_names` | rewritten | Passed when the function's name was anywhere in the message | needs "name: could not open"; 11 kinds are in `reader_ignore_errors` |
| `argument_errors, pdf_licenses, pdf_limits` | blocks deleted | Repeats, `IS NOT NULL`, and the size of a fixture | the rest of each file |
| `read_pdf_validation` | rewritten | Values far outside the limits instead of at them; expectations that match any error | the limits themselves |
| `reader_arguments` | rewritten | `count(*) > 0` with a list of one file, so a list that lost a file passed | two files, by name and page |
| `reader_ignore_errors` | rewritten | `statement ok` on a count that nobody read | names or counts for each reader |
| `writer_errors` | blocks deleted | 15 path errors from the same two checks | one for each place that calls them |
| `read_pdf_url` | blocks deleted | Counted tags in a page that is made anew with each release | the other network tests |
| `read_pdf_basic` | rewritten | 14 queries of counts and `width > 0` | one exact query for each of pages and lines |
| `read_pdf_lines` | deleted | `count(*) > 0`; "line 1 exists" | `read_pdf_basic` |
| `read_pdf_words` | rewritten | `x1 > x0`, `font_size > 0` | every column, with the boxes that `pdftotext -bbox` gives |
| `read_pdf_tables` | rewritten | About 30 times `count(*) > 0` or "one cell contains" | whole tables, from the generator of the fixture |
| `pdf_to_markdown` | rewritten | `contains(..., '\|')` | the whole output |
| `pdf_chunks` | rewritten | Invariants such as "more than one chunk" | exact chunks, worked out by a second program from the rules |
| `read_pdf_elements` | rewritten | Counts of types, "the heading is larger than the text" | exact rows; running headers at 0, 90, 180 and 270 degrees |
| `read_pdf_page_parallel` | deleted | Compared 8 pages read in parallel and in turn | `read_pdf_row_order`: 2,000 rows, every grain, 1 and 4 threads |
| `read_pdf_row_order` | rewritten | Looked at the order only, not at the text | each row has its own text |
| `read_pdf_ignore_errors, read_pdf_labels, read_pdf_text_layer, read_pdf_projection` | rewritten | Many counts for one fact | a few exact queries each |
| `read_pdf_hyphen, pdf_ligature, read_pdf_formula_text` | blocks deleted | The page's text comes from the same function as the lines above it | the lines |
| `read_pdf_unicode_layout` | deleted | One assertion in a file of its own | moved to `read_pdf_columns_offline` |
| `read_pdf_columns, read_pdf_columns_offline` | blocks deleted | Implied by the exact order in the next query; checks of the fixture | the exact order |
| `pdf_text_auto_layout, pdf_text_page_range` | blocks deleted | `pdf_text` against `read_pdf`, which call the same function | exact text; `pdf_page_count` |
| `pdf_text_rotated_pages` | rewritten | 15 set-up statements, and some comparisons of counts | one loop, 5 pages in 3 turns: text, lines, words and elements equal the upright page |
| `read_pdf_wide_spacing_elements` | block deleted | The total of two numbers that the next query gives | the next query |
| `read_pdf_reads_everything` | rewritten | Read the same four pages twice; one case tested only half of its condition | once, into a table |
| `pdf_ocr_backend` | deleted | Three names of a wrong backend through one check | `read_pdf_ocr` |
| `pdf_ocr_bundled_eng` | deleted | "Apples or Bananas or Price", `source = 'ocr' OR source = 'text'` | `read_pdf_ocr`; the missing model moved to `pdf_ocr_missing_model` |
| `pdf_ocr_languages` | deleted | The "missing language" was looked for in a directory without any language, so it failed for another reason | `pdf_ocr_missing_model`, now with a directory that has English |
| `pdf_ocr_preprocess` | deleted | The same words were found with and without preprocessing | `read_pdf_ocr_askew_tables`, `read_pdf_ocr_poor_scans` |
| `read_pdf_ocr_words` | deleted | 18 counts; "just assert source column exists" | `read_pdf_ocr`: 12 words with place and confidence; the whitelist is now tested |
| `read_pdf_ocr` | rewritten | Contains "apples" | exact text, lines, table and word boxes |
| `pdf_ocr_missing_model` | rewritten | Blank pages, which read the same with or without a model | a page of text and a scan |
| `pdf_ocr_descreen_vars` | rewritten | Compared the default with itself | the smoothing at which the numbers can be read; settings that leaked |
| `pdf_ocr` | rewritten | `words > 0`, and a join that was empty when the text was wrong | exact words, places within 10 points, and the password of the copy |
| `read_pdf_ocr_candidate_dpi` | rewritten | Either resolution passed | the better one must win in both orders |
| `read_pdf_ocr_layer_verification` | rewritten | `layer_agreement >= 0.0` | 0.0 and 1.0 |
| `read_pdf_ocr_unreadable_text_layer, read_pdf_ocr_askew_tables, read_pdf_ocr_scan_orientation` | blocks deleted or tightened | The same detector again; `count(*) > 0` | the other blocks of these files |
| `image_quality` | rewritten | Passed when the tilt had the wrong sign | -3.0 |
| `pdf_images` | rewritten | Three times `count = 2` | both pictures with format and size |
| `pdf_to_png` | rewritten | "300 dpi is bigger than 50 dpi" | pixel sizes, and the right page |
| `pdf_write_page_images` | rewritten | `width > 0`, and the first bytes of a PNG five times | names, sizes, bytes on disk, and each file shows its own page |
| `pdf_native_async` | rewritten | Tested DuckDB's VARIANT and triggers | exact rows with read-ahead on and off |
| `pdf_native_protocol` | deleted | Sent a VARIANT through DuckDB's own protocol; no PDF was involved | nothing, and nothing needs to |
| `read_pdf_parallel_scan` | rewritten | Counts, and the same scan again for "stability" | each of 8 files has its own three markers |
| `image_barcodes_vision, image_document_vision, pdf_ocr_vision` | blocks deleted | Passed when the option was ignored, or repeats | the payload, the other Vision blocks (these run on a Mac only). Nothing tests what `custom_words` and `minimum_text_height` do |
| `qpdf_suite` | deleted | `ends_with(path)`, and `bool_and` over a join that could be empty | `qpdf_ops`, `pdf_assemble`, `writer_errors` |
| `qpdf_ops` | rewritten | A rotation was checked by the number of pages, so one that did nothing passed | `/Rotate` of each page, encryption, both passwords, no file after a failure |
| `pdf_assemble` | rewritten | The file names of a split were said to be padded, and were not tested | 10 pages give `p09` and `p10`; merge errors moved here |
| `pdf_info_projection` | deleted | Each column alone against `SELECT *`: the same function on both sides | `pdf_info` (new): values from the objects of the files |
| `pdf_info_metadata, pdf_info_consolidated` | deleted | The same two columns of four files; 33 columns counted | `pdf_info` |
| `pdf_inspect` | rewritten | `statement ok` on listings, `starts_with(version, '1.')` | exact outline, fields and annotations |
| `pdf_watermark` | deleted | Nothing showed that the opacity does anything; special characters were checked by the number of pages | `pdf_stamp_text`: three different pictures for no stamp, 0.1 and 0.9 |
| `pdf_stamp_text` | rewritten | took over the useful part of the watermark tests | itself |
| `copy_to_pdf` | deleted | `page_count >= 1` | `copy_pdf_options`: all 200 rows in order |
| `pdf_copy_finite` | deleted | Two assertions in a file of their own | moved to `copy_pdf_options` |
| `copy_pdf_options, write_pdf` | rewritten | "more pages than", and only two markers | sizes, margins, header and footer places; word for word over 4 pages |
| `pdf_blob` | rewritten | The "leak" test never looked for a file | whole output from a BLOB equals that from a path |
| `pdf_page_count` | rewritten | "A wrong file between two good ones" had no wrong file | the last opened file is not used for the next |
| `pdf_split_blank, pdf_fill_form, pdf_to_pdf, unusable_documents` | blocks deleted or tightened | The same error twice; `count(*) > 0` | the rest of each file |
| `pdf_redact` | rewritten | The cropped page could not fail: OCR reads the word as "SECRET98/65" before the redaction too | pages turned by 90, 180 and 270, cropped, and with another unit, with OCR of the input as control |
| `pdf_redact_lateral` | blocks deleted | A second join with other names, `SECRET` gone twice | `pdf_redact`, which runs the same code |
| `pdf_redact_text, pdf_redact_traces` | tightened | A signature that was invisible from the start "stays as a stamp" | a visible one must still be read |
| `pdf_revisions` | deleted | Counts that follow from the exact rows, and `SELECT 42` | the exact rows moved to `pdf_changes` |
| `pdf_pdfa` | deleted | Each value asserted twice | `pdf_check` |
| `pdf_check` | tightened | `count > 0`, and an error expectation that is just the function's name | exact rows |
| `pdf_sign` | rewritten | `signing_time IS NOT NULL`, and a look at a file that was not the signed one | one exact row, and the text of the signature on the page |
| `pdf_signatures` | rewritten | No test expected a signature to be false | one changed letter in `signed.pdf` must make it so |
| `pdf_signature_trust` | rewritten | `length(serial) > 0` | serial, fingerprint and dates as `openssl x509` gives them |
| `office_conversion_test.cpp` | rewritten | Looked for pieces of the script's own source; one routing run for three file types | the calls in order, and the whole error |
| `process_env_test.cpp` | rewritten | Four checks of two variables | the whole environment of a child process |
| `scripts/test_font_starved_redact.sh` | deleted | Nothing ran it, and its proof read a page that is never drawn | nothing |

## Kept although it looks odd

| Test | What looks odd | The bug it guards |
|---|---|---|
| `argument_errors` | 14 options of `ocr_image` that only expect "Hello" | The function and the table function took different names (18c47ea) |
| `error_names` | The same error through many functions | Errors named retired or inner functions, or none (fafad7c) |
| `reader_arguments` | DuckDB's own messages for columns and subqueries | Without our scan function DuckDB raises an internal error (e5d4e36) |
| `reader_arguments` | Boxes of `pdf_redact` with a NULL | They were drawn at a random place (e5d4e36) |
| `pdf_repair` | Looks for `/Size` in the bytes | Written files lacked it when the input had none (b93e27a) |
| `ocr_external` | Errors matched from `^IO Error` | They came out as JSON (496be0a) |
| `read_pdf_validation` | `layout := true` | It became the string "true" and was read as the default (bef4b27) |
| `zz_build_guard` | Compares versions only | The suite passed against an old build (8252334) |
| `pdf_catalog_examples` | `count(*)` = 29 | It is the number of rounds of the loop below it |
| `pdf_hostile` | Bare `statement ok`, `count(*) > 0` | The process must survive: stack and memory ran out (b84869e) |
| `pdf_damaged` | One row under a time limit | Hostile pictures and patterns, a write past a buffer in OpenJPEG (c632998) |
| `pdf_damaged` | `count(*) > 3` on `bad_stream.pdf` | `pdf_check` stopped at the first damaged stream (9cd8c9a) |
| `unusable_documents` | The same message for each function and kind | Each opens files in its own way, and some dropped the password (e5d4e36) |
| `pdf_interrupt` | A limit of 1 ms | OCR ran on to the end of the page after a cancel (7c5e8b8) |
| `pdf_concurrent_functions` | `ends_with('.pdf')` in a loop | Those calls are the load; the checks are the sums and the files left over (641d11d) |
| `pdf_render_parallel` | Much like `pdf_concurrent_functions` | It is the scalar path, the other is the table path (b93c0d8) |
| `qpdf_ops` | `./source.pdf` as the output | Another spelling of the input cut it off (902ed3d) |
| `pdf_assemble` | A merge onto one of its inputs | It destroyed that input (f750086) |
| `pdf_ocr` | Three blank pages with 0 words | Each took many seconds to read as nothing (a8b0ecd) |
| `pdf_ocr` | Two scans with a stamp | The scan was skipped and only the stamp kept (aecce60, b4391c9) |
| `pdf_ocr_descreen_vars` | The same call repeated as separate statements | Tesseract's settings leaked into the next call (c7c1e84, 3622a05) |
| `pdf_ocr_missing_model` | Empty text without an error | A plain read failed on machines without a model (5eb29a8) |
| `read_pdf_ocr_auto_options` | `ocr := false` with `auto_ocr := true`; a layer of dashes | Opting out was ignored, and dashes counted as text (48c7248) |
| `read_pdf_ocr_candidate_dpi` | A page of 53 inches | It was blown up to 101 megapixels (cebc383) |
| `read_pdf_columns_offline` | One `column_index` of `unicode_columns.pdf` | Width was taken from bytes, not letters (f307cbc) |
| `pdf_text_rotated_pages` | Lines against the page's text on turned pages | Lines were measured before the page was turned (446ec38, 2aefd44) |
| `read_pdf_short_page` | `ééé` | OCR replaced the text of a short page (9ee5173) |
| `read_pdf_tables` | `force := true` with `> 0` | The grid forced on a page of cards is nonsense by nature; an exact result would freeze it |
| `read_pdf_reads_everything` | "read, or little of it unread" | Apple Vision differs from Mac to Mac (f0f0d52) |
| `pdf_check` | 600 files that give no rows | Good fonts "could not be read" when files shared one FreeType library (be88fdb) |
| `pdf_redact_lateral` | Constant arguments | It rewrote its output without end (b361364) |
| `pdf_redact` | Boxes with width 0 or height -1 | They were accepted and left the secret |
| `pdf_signatures` | `sig_der_trailing_nul.pdf` | One signature in 256 ends with a zero byte (2c96b7c) |
| `pdf_changes` | An error about a file without a header | A `%` in the message made the database unusable (d33b1f3) |
| `process_env_test.cpp` | Nothing in `src` sets a variable now | Our fonts leaked to LibreOffice and broke it (cef1c0b) |
| `output_permissions_test.cpp` | Modes of files | Written files were readable by the owner only (e27b45c) |
| `redact_contents_test.cpp` | Much like `pdf_redact_hiding_places` | The word stayed in a comment in a stream, which no SQL function shows (be9d9b8) |
