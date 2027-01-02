# Changelog

What changed for people who use the extension, newest first.

## Not released yet

- **A page whose headings are drawn as shapes says so.** Some programs write bold type as shapes, and the text of the page lacks
  it. `ocr_unread` now gives the share of such letters, also on pages that were not read from a picture.
- With `layout := 'physical'` a raised footnote mark no longer breaks its table row in two.

## 0.12.0

### Reading scans

- **Scans in other scripts are read without `ocr_language`.** Russian is built in; for others the installed Tesseract model is
  used. `read_pdf` has a new last column `ocr_missing_language`, which names the model that a page needs and that is not
  there. Such a page no longer comes back as Latin letters that look alike. The download is about 6 MB larger.
- **Small print, notes askew and stained parts of a scan are read better.** What the first reading leaves in doubt is cut out, set
  straight, and read by every engine several times, and the readings are put together word by word. Scraps that only
  one of them has are no longer printed as text. Pages that read well take no longer than before.
- **`read_pdf` has a new last column `ocr_unsure`**: the share of the text on the page that may be wrong. In `read_pdf_words` these
  are the words with a `confidence` of 50 or less.

### Defaults that changed

- **`ocr_backend` is `'auto'`**, in `read_pdf`, `read_pdf_words`, `ocr_image` and everything else that reads scans. On a Mac Apple Vision
  reads first and Tesseract helps; on Linux and Windows Tesseract reads, as before. For the text of earlier versions on a
  Mac, give `ocr_backend := 'tesseract'`. `ocr_confidence` then is Tesseract's again: Vision's is higher.
- **`ocr_retry` does more.** What no word covers is read again in parts, by the other engine, and turned. `false` turns it off.
- `read_pdf` has two more columns at the end: `ocr_engine`, and `ocr_unread`, the share of the marks on the page that were not read.

### Fixed

- Pages that came out empty although there is writing on them: cards on the black bed of a scanner, text on its side below
  an upright stamp, a small stamp beside an empty sheet.
- Apple Vision lost lines for the rest of the session once it had taken more than a minute for a page, such as the first page on a busy Mac.

What else is new in this version is in the [description](packaging/description.yml).
