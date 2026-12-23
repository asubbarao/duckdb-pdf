#!/usr/bin/env python3
"""Writes grey_scan.pdf: one small paragraph as a 150 dpi grey scan, with noise and no text layer.

Its thin strokes are lost when the scan is made black and white before OCR.
Needs pymupdf, pillow and numpy: python test/data/gen_grey_scan.py
"""

import io
import pathlib

import numpy
import pymupdf
from PIL import Image, ImageFilter

DPI = 150
TEXT = """Travel and other unallowable costs of the fiscal year
according to the analysis of income for all affiliates.
The office differs in 25 of 40 filings, requiring an
independent review of the 2011 total for the state."""

page = pymupdf.open().new_page(width=260, height=70)
page.insert_text((12, 18), TEXT.split("\n"), fontname="tiro", fontsize=9, lineheight=1.3)
pixels = page.get_pixmap(dpi=DPI, colorspace=pymupdf.csGRAY)
scan = Image.frombytes("L", (pixels.width, pixels.height), pixels.samples).filter(ImageFilter.GaussianBlur(0.35))
noise = numpy.random.default_rng(1).normal(0, 8, (scan.height, scan.width))
scan = Image.fromarray(numpy.clip(numpy.asarray(scan) * 0.92 + noise, 0, 255).astype("uint8"))
picture = io.BytesIO()
scan.save(picture, "PNG")
pdf = pymupdf.open()
sheet = pdf.new_page(width=260, height=70)
sheet.insert_image(sheet.rect, stream=picture.getvalue())
pdf.save(pathlib.Path(__file__).with_name("grey_scan.pdf"), deflate=True, garbage=3, no_new_id=True)
