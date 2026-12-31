# Bundled PDF base-14 substitute fonts

These are freely licensed substitutes for PDF's standard 14 fonts
(Helvetica, Times, Courier, Symbol, ZapfDingbats families). They are embedded
into the extension binary and extracted at runtime so `pdf_redact` / page
rasterization works on community-extension builds against vcpkg poppler
**without** system display fonts.

## Why binary PFB + legacy filenames

vcpkg poppler often has no useful system fonts. `GlobalParams::setupBaseFonts(dir)`
looks for Ghostscript-era URW filenames (`n019003l.pfb`, …), whatever is in them. Files here are
**real binary PFB** (0x80 0x01
segments) — plain PFA text mislabeled as `.pfb` failed FreeType on community
Linux CI. At load we also write a minimal `fonts.conf` when fontconfig is
linked.

## Source

- Helvetica, Times and Courier: [Liberation](https://github.com/liberationfonts/liberation-fonts) Sans, Serif and
  Mono 2.1.5, renamed PdfSans, PdfSerif and PdfMono because the license keeps the name "Liberation".
- Symbol and ZapfDingbats: `FoxitSymbol` and `FoxitDingbats` of
  [PDFium](https://pdfium.googlesource.com/pdfium/+/refs/heads/main/core/fxge/fontdata/chromefontdata/).
- Made by `scripts/make_base14_fonts.py`. Every glyph that Adobe's metrics of the 14 fonts name is there, and as wide as
  Adobe says: `adobe_metrics.csv` has them, and the build stops where a font differs. The outlines have no hints.

## Mapping (PDF name → file on disk)

| PDF base-14 name        | File (poppler setupBaseFonts) |
|-------------------------|-------------------------------|
| Helvetica               | `n019003l.pfb`                |
| Helvetica-Bold          | `n019004l.pfb`                |
| Helvetica-Oblique       | `n019023l.pfb`                |
| Helvetica-BoldOblique   | `n019024l.pfb`                |
| Times-Roman             | `n021003l.pfb`                |
| Times-Bold              | `n021004l.pfb`                |
| Times-Italic            | `n021023l.pfb`                |
| Times-BoldItalic        | `n021024l.pfb`                |
| Courier                 | `n022003l.pfb`                |
| Courier-Bold            | `n022004l.pfb`                |
| Courier-Oblique         | `n022023l.pfb`                |
| Courier-BoldOblique     | `n022024l.pfb`                |
| Symbol                  | `s050000l.pfb`                |
| ZapfDingbats            | `d050000l.pfb`                |

## License

SIL Open Font License 1.1 and BSD, both in `LICENSE`, which `pdf_licenses()` prints. The fonts may be put into documents of any license.
