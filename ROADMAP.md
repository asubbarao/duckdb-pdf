# Roadmap

What this extension should do next, in order, with the measurement or the reason
behind each item. Update an item's row in the pull request that changes it.
Rejected ideas stay in "Not doing" with the reason, so nobody has to rediscover
them. [README.md](README.md) describes what the extension does today.

Status: **done**, **open** (in an open pull request), **next**, **planned**,
**waiting** (on something named in the row).

## Where it stands

Measured 2026-12-23 to 2026-12-25 on a 4-core cloud machine. The scripts are in `bench/` and
print these lines again.

Text of the 117-page GeoTopo book, native text only. Times are the median of 100
runs, except pdftotext (20), pypdf and pdfplumber (5). Accuracy is the share of
characters that match the hand-corrected text from
[py-pdf/benchmarks](https://github.com/py-pdf/benchmarks).

| Tool | Median time | Accuracy |
|---|---:|---:|
| duckdb-pdf, 4 threads | 0.15 s (0.73 s before) | 0.961 (0.901 before) |
| pypdfium2 | 0.18 s | 0.967 |
| PyMuPDF | 0.20 s | 0.955 |
| duckdb-pdf, 1 thread | 0.43 s (2.76 s before) | 0.961 |
| pdftotext | 0.78 s | 0.921 |
| pypdf | 1.80 s | 0.952 |
| pdfplumber | 11.03 s | 0.755 |

Lines, elements and chunks went from 2.8 s to 0.2 s on 4 threads, since they used
only one before.

Text of 81 generated documents in 18 kinds of writing and layout, whose right text is known
(`bench/make_corpus.py`). Mean over the kinds of the share of characters that survive in
order, and of words found. No tool beats duckdb-pdf on characters in any kind.
These documents also showed what to fix, so they are not a held-back set.

| Tool | Characters | Words | Weakest kinds, characters |
|---|---:|---:|---|
| duckdb-pdf | 0.999 (0.754 before) | 0.995 (0.825 before) | Korean 0.986, which is the same for every tool |
| PyMuPDF | 0.949 | 0.961 | Hebrew 0.469, Arabic script 0.836, columns 0.855 |
| pypdfium2 | 0.929 | 0.907 | Arabic script 0.636, turned pages 0.665, Thai 0.769 |
| pdftotext | 0.881 | 0.942 | vertical 0.114, turned pages 0.570, Arabic script 0.805 |
| pypdf | 0.876 | 0.870 | Arabic script 0.396, Hebrew 0.469, vertical 0.621 |
| pdfplumber | 0.710 | 0.795 | vertical 0.101, Arabic script 0.154, Hebrew 0.202 |

Tables, as cell-adjacency F1, mean over documents. ICDAR 2013 is the competition set of 67
government PDFs. Of the other sets, only the tables whose published answer matches the page
count.

| Set | duckdb-pdf | PyMuPDF | pdfplumber | Camelot, lattice | Camelot, stream |
|---|---:|---:|---:|---:|---:|
| ICDAR 2013 (67) | 0.979 (0.637 at first) | 0.715 | 0.585 | 0.573 | 0.630 |
| opendataloader-bench (42) | 0.852 (0.750 before) | 0.725 | 0.515 | 0.465 | 0.492 |
| Camelot's own test files (16) | 0.972 (0.594 before) | 0.635 | 0.453 | 0.532 | 0.806 |
| tabula-java's own test files (8) | 0.971 (0.964 before) | 0.966 | 0.832 | 0.854 | 0.833 |
| Generated tables, held-back half (195) | 0.963 (0.917 before) | 0.896 | 0.299 | 0.289 | 0.773 |
| False tables on 55 generated pages without one | 5 (13 before) | 7 | 5 | 2 | 55 |

The generated tables come from `bench/make_tables.py --seeds 10`, in some forty styles. Fixes
were developed on the odd seeds, where duckdb-pdf scores 0.977. The five false tables are all
slides whose short texts stand in even columns.

The ICDAR set takes duckdb-pdf 0.3 s, PyMuPDF 96 s, Camelot 16 s (stream) and 82 s
(lattice), pdfplumber 31 s.

Markdown of the 200 documents of
[opendataloader-bench](https://github.com/opendataloader-project/opendataloader-bench), scored
by its own evaluator; the other rows are the scores it publishes.

| Engine | Overall | Reading order | Tables | Headings |
|---|---:|---:|---:|---:|
| opendataloader, hybrid (machine-learned) | 0.907 | 0.934 | 0.928 | 0.821 |
| duckdb-pdf | 0.906 (0.844 before) | 0.934 | 0.839 | 0.852 |
| duckdb-pdf, the 100 documents held back | 0.899 (0.863 before) | 0.930 | 0.798 | 0.837 |
| nutrient (commercial) | 0.885 | 0.925 | 0.708 | 0.819 |
| docling (machine-learned) | 0.882 | 0.898 | 0.887 | 0.824 |
| marker (machine-learned) | 0.861 | 0.890 | 0.808 | 0.796 |
| pymupdf4llm | 0.732 | 0.885 | 0.401 | 0.412 |
| markitdown | 0.589 | 0.844 | 0.273 | 0.000 |

OCR of 9 pages, each scanned in 22 ways (`bench/ocr.py --conditions all`): duckdb-pdf finds
more words than pytesseract in all 22, 0.976 against 0.927 on a plain 200 dpi scan and 0.921
against 0.890 on a fax. It keeps more characters in order in 21, and on the fax both keep
0.865. On 16 other pages it finds 0.929 of the words against 0.871, and keeps 0.735 of the
characters in order against 0.712.

US documents of ICDAR and odd-numbered documents of opendataloader-bench are the development
set; EU documents and even numbers are held back, so a gain has to show on files nobody
tuned against. The 0.006 to pypdfium2 on GeoTopo is mostly signs that we read correctly and
the reference text does not: it has `6=` for ≠ and `7→` for ↦. The rest is mostly spacing
inside formulas and labels in figures.

## 1. Fixes that were finished but never merged

| ID | Item | Status |
|---|---|---|
| F1 | `write_pdf` breaks a word that is wider than the line instead of running off the page | done |
| F2 | `write_pdf` and `pdf_stamp` refuse NUL and control characters instead of silently cutting the text there | done |
| F3 | `write_pdf` refuses a header or footer that is wider than the page instead of running it off the edge | done |
| F4 | A page turned by 90, 180 or 270 degrees reads the same as upright, at every grain | done |
| F5 | Benchmarks for text and tables against the Python tools, in `bench/` | done |
| F6 | No file crashes DuckDB: `pdf_pages` crashed on a document whose pages are all unreadable, and a NULL or a column as a file argument stopped the database. Tried on 1,652 damaged and 3,142 other files | done |
| F7 | Every function opens encrypted files with `password`, and writers keep the encryption | done |
| F8 | Every table function takes a list of files, and every grain reads scanned pages by default | done |
| F9 | `pdf_merge`, `pdf_pages` and `pdf_split` keep bookmarks, links, page labels, form fields, tags, layers and attachments. They kept the pages only | done |
| F10 | Stamps are upright and in view on rotated and cropped pages; `pdf_sign` keeps encryption, uses an empty signature field and stores the certificate chain | done |
| F11 | A cancelled query stops within a page or object in every function, also inside qpdf and Tesseract, and leaves no half-written file | done |
| F12 | `ignore_errors` works in every reader, an unknown option or value names the accepted ones, and a missing file is reported before anything runs | done |
| F13 | `pdf_rewrite` compress and repair could make a file larger. 40.7 MB of sample files now become 35.2 and 39.3 MB | done |
| F14 | A small file that unpacks to gigabytes, or nests 100,000 deep, can no longer end the process or fill the memory. The worst took 6 GB and now 1.3; a patch in `vcpkg_ports/poppler` bounds Poppler's part | done |
| F15 | `pdf_redact` keeps links, comments, form fields and tags on pages without a box, and those that no box touches where `method := 'text'` keeps the page | done |
| F16 | `pdf_sign` signs a file that is signed already, by appending to it, so the first signature stays valid | done |
| F18 | Files that Poppler cannot open are repaired in memory with qpdf first. Of 1,652 damaged files, 126 more give their text | done |
| F19 | `pdf_objects` lists form fields that stand on a page but not in the form, as PyMuPDF does, and `pdf_fill_form` fills them. The value is that of the field, not an old copy in a widget | done |
| F20 | `pdf_check` reports a stream that cannot be decoded and goes on, instead of failing for the whole file | done |
| F21 | A page with more than 10,000 annotations keeps its text (Poppler gave up the page) | done |
| F22 | Recognition of a single page can be cancelled while it runs, not only between pages | done |
| F23 | A page whose content is packed as a picture (JBIG2) with giant dimensions no longer keeps a thread busy: pdf.js `bomb_giant.pdf` took 80 s, now 0.05 s. A time limit also stops the drawing of every picture | done |
| F24 | A JPEG 2000 picture with more parts than its table names wrote past the end of a buffer in OpenJPEG 2.5.4 (found with pdf.js `bug_jpx.pdf`). Fixed in our port, then 100,000 damaged pictures tried without a finding | done |
| F25 | Patterns with steps far smaller than their tile end (pdf.js `tiling-pattern-tiny-steps.pdf`: over 2 minutes, now 1 s), and a time limit stops them and the decoding of JPEG 2000 pictures. One that claims a giant size with next to no data is refused | done |
| F17 | Flattening 20,000 fields on one page takes 2.2 s instead of over 30 s and can be cancelled | done |

## 2. Speed

| ID | Item | Why | Status |
|---|---|---|---|
| S1 | One page reader of our own on Poppler's private API that returns the words and their fonts from a single pass | More than half of the time on GeoTopo was spent decompressing. `text_list` with fonts builds every font of a page twice, and Poppler rebuilds each embedded font on every page. Ruling lines join this pass with T1 | done |
| S2 | Decompress each embedded font once per document | Same profile; the second half of the same cost | done |
| S3 | Read words, lines, elements, chunks and tables on all threads, with rows in document order | Only the page grain used more than one thread, and it returned pages out of order. The others held one global lock, even across files | done |
| S4 | Do only the work the query asks for | Page labels were parsed with qpdf, a second parse of the whole file under a lock, even when `label` was not selected | done |
| S5 | Remove the quadratic parts of the layout engine | Column detection tried every pair of edges against every word, and the line sort recomputed its key in every comparison | done |
| S6 | Read thousands of files without work that grows with the square of their number | Listing and lane set-up copied the file list for every file. Page count of 5,000 files: 1.29 s to 0.24 s on 4 threads | done |
| S7 | Draw, OCR and split pages on all threads | `pdf_render`, `pdf_ocr` and `pdf_split` used one. 40 pages drawn: 17.2 s to 1.24 s, half of it from writing the PNG ourselves instead of through a temporary file | done |
| S8 | Hold one picture or attachment in memory, not all of a file, and count files against `memory_limit` | `pdf_objects` collected every row first | done |

## 3. Accuracy

| ID | Item | Why | Status |
|---|---|---|---|
| A1 | Do not insert a space where the PDF has none | 2,900 of the 14,200 wrong characters on GeoTopo are spaces inside `x1` or `R2`, set as subscripts | done (accuracy 0.901 to 0.937 with A2) |
| A2 | Keep two lines apart when a superscript stretches the first | Words of the next line are read into the middle of the line above | done |
| A3 | Read columns that stand close together, and three of them, one by one | LaTeX sets two columns 10 pt apart, which was too narrow to count; the lines of both were read as one | done |
| A4 | Read signs, formulas and wrapped cells the way they were typed | TeX fonts name their signs in a way Poppler does not know, so a prime came out as `0`. The parts of a fraction, or the two lines of a table cell, were lines of their own before and after the text beside them | done (accuracy 0.937 to 0.961) |
| A5 | Read a short page from its text, not by OCR | Any page of fewer than ten words went to OCR, which took up to seconds and could replace right text with wrong: `ééé` became `Ms.`. Now OCR needs a picture, a drawing or letters that the font does not name | done |
| A6 | Read poor scans like good ones | `bench/ocr.py` now spoils each page in 22 ways. On dark paper nothing was read, white print on black or a shadow across the page each lost a fifth of the words, a page tilted by 10 degrees read as empty, and a page scanned upside down took four readings. The paper is now evened out first, the letters show which way up a page is before it is read, and blurred or small print is sharpened or enlarged | done (more words than pytesseract in all 22) |
| A7 | Read right-to-left, Chinese, Japanese and Korean text in the order it is typed | Hebrew and Arabic came out in the order they are drawn, and Asian text whose encoding a PDF only names came out empty. The encodings are now built in (0.33 MB) | done (Arabic script 0.216 to 1.000, Hebrew 0.204 to 1.000, Japanese 0.482 to 1.000) |
| A8 | Tell headings from other bold or large text in Markdown | Bold LaTeX titles, numbered titles and titles ending in a colon were missed; captions, author lists and form heads were taken for headings | done (headings 0.668 to 0.840) |
| A9 | Read text whose font or page is damaged | 956 real PDFs, mostly the test files of pdf.js, pdfplumber, Camelot and Docling, on which pypdfium2 and PyMuPDF agree. We dropped the rest of a page after one bad operator or checksum, and characters whose font has an empty character map, or none beside a font file | done (0.992 to 0.996 of the letters both tools read) |
| A10 | Read the tables of a scan through Vision row by row | Its text went out as Vision gives it, one column of a table after the other: of the 249 rows of 12 scanned tables and invoices, 3 came out whole, now 149 (on the half that nobody tuned on, 0 and now 74 of 144). Columns stay Vision's: a page counts as a table only when its lines are level across and none of them is running text. All 64 pages of prose, lists, figures and tables side by side stay as they were. Through Tesseract, 173 rows became 179, all on one page that was tuned on | open |
| T1 | Read ruling lines the way they are painted | The current reader ignores saved graphics states, form XObjects, the crop box and page rotation, and counts clip paths as lines | done |
| T2 | One grid per table, not per page | All rules on a page are pooled, so two ruled tables on one page break each other | done |
| T3 | Keep merged cells whole, and split rows and columns that the page leaves unruled | Common in government tables; costs both precision and recall. A merged cell stands in its first column and the others are empty, as in the Python tools | done |
| T4 | Use horizontal-only rules to find where a table starts and ends | Journal-style tables have no vertical lines: headings over groups of columns were lost, and notes or prose beside the table got in. Labels of two lines beside one line of values, and labels left outside the ruled values, are read too. F1 0.924 to 0.948; on 237 other PDFs it finds 358 tables where it found 356 | done |
| T5 | Do not read a bullet list, or a chart beside prose, as a table | The largest sources of false cells in the competition set: a bullet from a symbol font was not known as one, and prose lined up like a last column. Precision 0.944 to 0.959, recall unchanged | done |
| T6 | Read the lines of a tall ruled cell as rows when the cells beside it show them | A box drawn round many rows was one row when only blank lines part them, or when the bullets of a symbol font are boxed three lines tall. The two documents at fault went from 0.11 and 0.62 to 1.00 and 0.98, F1 from 0.956 to 0.974, and no EU document changed | done |
| T7 | Read tables that are turned, nested, small, empty or labelled beside their rules | They were missed or cut wrongly on the test files of Camelot, tabula-java and opendataloader-bench | done (see the table of sets above) |
| T8 | Read cells that wrap or stand close together, and report fewer false tables | Printed tables with known cells showed what the published sets do not: rows with wrapped lines in several columns, names of several lines, columns no wider apart than words. Letterheads, chart axes, formulas and lists of references were read as tables | done (held-back generated tables 0.917 to 0.963) |
| T9 | Part two tables with only a line of text between them, when neither has rules | `test/data/markdown_two_tables.pdf` comes out as one table whose middle row is that line. Prose level with the rows of such a table becomes its first column (`markdown_prose_table.pdf`) | planned |

## 4. Smaller and simpler code

| ID | Item | Why | Status |
|---|---|---|---|
| R1 | Split `src/pdf_extension.cpp` into modules | 11,600 lines in one file; any edit recompiled all of it | done |
| R2 | One page scan for every text grain (`src/page_scan.cpp`) | Each grain had its own copy of the open, scan and state code | done |
| R3 | One word type | The same box existed as six structs, converted field by field. Three are left, each with a reason: a word of the PDF, a word OCR read, and a word as the layout and table code places it. Output is the same on 237 PDFs | done |
| R4 | Markdown from the shared layout and table code | It is a separate 430-line engine that takes no BLOB, password or page range | done (five-word runs in order 0.736 to 0.875, table F1 0.480 to 0.920; pymupdf4llm 0.808 and 0.899) |
| R5 | Remove stale files and names | `pr.md` described a merged pull request and is gone; some errors still name retired functions | done |
| R6 | Build without downloading from GitLab | Poppler and FreeType come from gitlab.freedesktop.org and libtiff from gitlab.com. Each answers 429 (too many requests) to GitHub's machines now and then, which fails a build that has nothing wrong. `vcpkg_ports` holds the three ports with other addresses: the release archives of Poppler and libtiff, and FreeType's GitHub mirror, whose archive has the same SHA512 | done |
| R7 | One writer for pages | libharu wrote Western European letters only and qpdf did the rest. qpdf now writes all pages, with Latin, Greek and Cyrillic letters, and libharu is gone | done |
| R8 | One row reader for the kinds of `pdf_objects` and one bind for `pdf_render` | Each kind had its own copy of the file loop, and only some had `ignore_errors` | done |
| R9 | Delete tests that cannot fail, and write each shared piece of code once | `test/GARDENING.md` holds the rules and the log of deletions. SQL tests from 15,253 to 9,427 lines, `src/` from 42,964 to 41,292, with the same answers on 1,255 PDFs | done |

## 5. Features

| ID | Item | Why | Status |
|---|---|---|---|
| N1 | `COPY ... TO 'x.pdf' (FORMAT pdf, LAYOUT 'table')`: a query result as a typeset PDF table | [Issue 19](https://github.com/asubbarao/duckdb-pdf/issues/19) asked for `write_pdf_table`; `COPY` already takes any query, so it needed a layout and not a new name | done |
| N2 | Markdown for BLOBs, passwords and page ranges | Every other text format has them | done |
| N3 | `pdf_fill_form`: fill form fields, and flatten them | They could be read but not written | done |
| N4 | Redact by removing text from the page instead of replacing the page with a picture | Keeps the rest of the page searchable and sharp | done: `pdf_redact(..., method := 'text')`. Of 583 pages of 200 sample PDFs, one random word each, 539 stay text and 44 become pictures; PyMuPDF finds nothing left under a box |
| N5 | PDF/A checks beyond reading the claimed level | `pdf_check`: every rule of levels 1b, 2b, 2u, 3b and 3u that the public test files cover. 704 good files give no rows, 1,174 broken ones all do (`bench/pdfa.py`); 78 of the 85 files that were kept for last were right at first. Tags (level A) and PDF/A-4 are not checked | done |
| N6 | OCR benchmark, and better OCR | `bench/ocr.py`: 22 pages drawn as scans, share of words found. At 300 dpi 98.7% became 99.0% (pytesseract 98.1%), at 200 dpi 97.4% became 98.6% (98.0%), at 150 dpi 91.6% became 97.0%. Tesseract now gets the grey picture with clean paper, not a black-and-white one, which costs 10% more time | done |
| N7 | Apple Vision OCR loses the end of the last word on a line | [Issue 47](https://github.com/asubbarao/duckdb-pdf/issues/47). Shows on macOS 27.2 with a scan of 1973 (`test/data/scan_last_words.pdf`), which also loses last lines of one word. Both places are read again, cut out and at other sizes | done; `tsv` from Vision is open |
| N8 | PDFium as an optional, permissively licensed backend | [Issue 46](https://github.com/asubbarao/duckdb-pdf/issues/46). Also the fastest and most accurate text above. A second engine doubles what must be tested, so S1 and A1 come first The reporter's company offered to write it, with the build, and the offer was accepted: the work is theirs. The license can become MIT once Poppler is gone | waiting on their pull request |
| N9 | `FROM 'file.pdf'` and `FROM 'docs/*.pdf'` | CSV, Parquet and JSON files are read by name; a PDF gave "No extension found that is capable of reading the file" | done |
| N10 | More of Apple Vision: `image_document`, `image_objects`, `image_embedding`, `image_straighten` | Vision read text and barcodes only. Its document reader finds tables, lists, amounts and dates in 0.2 to 1 s a page. Turned by -5 to 5 degrees in steps of a half, our tilted table came out right in 6 of 21 positions and with the amounts shifted by a row in others, so pages are straightened first | done |
| N11 | An audit trail: what each save changed, going back to an earlier one, who issued a certificate, trust, time stamps and certifying signatures | `verified` said that bytes were unchanged, not whose certificate it was or what came after | done |
| N12 | PAdES signatures with stored revocation data (levels B-T to B-LTA), and checking for revoked certificates | European rules ask for them. OpenSSL adds a signing time that PAdES forbids, so the signature has to be put together by hand | planned |

## Apple Vision

What macOS 27 offers, and what becomes of it here. "Measured" names what was tried on our test pages.

| Vision | Here |
|---|---|
| Text (`RecognizeText`): languages, custom words, correction, levels | used: `ocr_backend := 'vision'`. Two faults of macOS 27 are mended by reading parts again ([issue 47](https://github.com/asubbarao/duckdb-pdf/issues/47)) |
| Text rectangles | used to find lines that were left out |
| Documents (`RecognizeDocuments`): paragraphs, tables, lists, dates, amounts, addresses, phone numbers | used: `image_document` |
| Barcodes, 24 kinds | used: `image_barcodes`, with what the code says in `kind` and `fields` |
| Document outline | used: `image_straighten`, and `image_document` for photos without a table at first. OCR of photos uses a finder of its own, on every platform |
| Classification, rectangles, animals | used: `image_objects` |
| Faces and people | used, as boxes only |
| Feature print | used: `image_embedding` |
| Handwriting | part of the text reader; the label `handwriting` of `image_objects` finds such pages |
| Comparing two pictures of one form (image registration) | worth adding: what was filled in, as the difference from the empty form |
| Lens smudge | no. Measured: 0.00 for a photographed page that was blurred until nothing could be read. `image_quality` measures blur itself, on every platform |
| Aesthetics | no. Measured: eight pages scored about the same sharp and blurred beyond reading |
| Horizon | no. Measured: no angle for three of eight pages. The tilt of the lines of text is what counts, and `image_quality` gives it |
| Saliency, subject masks, contours | no. They find what stands out in a photo; on a page everything does. Drawn lines are found without them |
| Face landmarks and capture quality, poses of bodies, hands and animals | no. Nothing in a document needs them, and nobody is to be recognized |
| Object tracking, trajectories, optical flow | no. They follow movement in video |
| Interactive segmentation, person masks, Core ML requests | no. They need a person who points, or a model of your own |

## Not doing

| Idea | Why not |
|---|---|
| Machine-learned layout or entity extraction | Needs a model download and a runtime; DuckDB has other extensions for that |
| Aliases for retired function names | They were removed on purpose; the README has the migration table |
| A Rust rewrite of hot paths | The time is spent decompressing and re-reading fonts, which is work to avoid and not work to translate |
| A separate OCR extension | Two binaries would each carry Tesseract and its English model |
| Announcing source changes as released | A change counts as released only once the community build carries it |

## Done

- 48 public functions became 20 (`README.md`, Migration from 48 names).
- Apple Vision as a second OCR backend and `image_barcodes` on macOS.
