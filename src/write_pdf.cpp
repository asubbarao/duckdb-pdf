// write_pdf: text to PDF with libharu.
#include "write_pdf.hpp"
#include "pdf_input.hpp"
#include "pdf_output.hpp"
#include "registry.hpp"
#include "pdf_platform.hpp"
#include <hpdf.h>
#include "winansi.hpp"

namespace duckdb {
namespace pdf {

//===--------------------------------------------------------------------===//
// write_pdf(content [, output_path]) — NATIVE in-process PDF author using libharu.
// Two overloads:
//   write_pdf(content) -> writes to temp .pdf (TempDir + UUID), returns path
//   write_pdf(content, output_path) -> writes to given path, returns it
// NULL (content or output_path) propagates to NULL result (via executor).
// Rendering: Letter (612x792), 0.75in=54pt margins, Helvetica 10pt in
// WinAnsiEncoding (text outside cp1252 raises InvalidInputException), \n-split +
// word-wrap + auto-paginate. Tabs expanded to 4 spaces. Empty content yields
// one blank (valid) page. On any libharu or I/O failure: IOException (no silent
// truncation).
//===--------------------------------------------------------------------===//

// libharu error context for the C callback.
struct HpdfError {
	HPDF_STATUS error_no = 0;
	HPDF_STATUS detail_no = 0;
};

static void HpdfErrorHandler(HPDF_STATUS error_no, HPDF_STATUS detail_no, void *user_data) {
	if (user_data) {
		auto *e = static_cast<HpdfError *>(user_data);
		e->error_no = error_no;
		e->detail_no = detail_no;
	}
}

// RAII: guarantee HPDF_Free even if we throw.
struct HpdfDocGuard {
	HPDF_Doc pdf = nullptr;
	explicit HpdfDocGuard(HPDF_Doc p) : pdf(p) {
	}
	~HpdfDocGuard() {
		if (pdf) {
			HPDF_Free(pdf);
		}
	}
	HpdfDocGuard(const HpdfDocGuard &) = delete;
	HpdfDocGuard &operator=(const HpdfDocGuard &) = delete;
};

static string ExpandTabs(const string &s) {
	string r;
	r.reserve(s.size() + (s.size() / 4));
	for (char c : s) {
		if (c == '\t') {
			r += "    ";
		} else {
			r.push_back(c);
		}
	}
	return r;
}

// Word-wrap a single logical line using the page's current font metrics.
static std::vector<string> WrapLine(HPDF_Page page, const string &line, double max_width) {
	std::vector<string> out;
	string l = line;
	// strip trailing CR from \r\n
	if (!l.empty() && l.back() == '\r') {
		l.pop_back();
	}
	if (l.empty()) {
		out.emplace_back();
		return out;
	}
	std::istringstream iss(l);
	std::vector<string> words;
	string w;
	while (iss >> w) {
		words.push_back(std::move(w));
	}
	if (words.empty()) {
		out.emplace_back();
		return out;
	}
	// A word wider than the page on its own: split it across lines at the width
	// boundary. Without this the word is emitted as one line that runs off the
	// page, and poppler clips the overflow on read-back, so the text is silently
	// lost (a 2000-character token round-tripped as 112 characters). The input
	// is WinAnsi by this point, so byte offsets are character offsets.
	auto split_wide_word = [&](const string &word) {
		string rest = word;
		while (HPDF_Page_TextWidth(page, rest.c_str()) > max_width) {
			// Largest prefix that fits; advances are positive so width grows with
			// the prefix and binary search applies. At least one byte per line.
			size_t lo = 1, hi = rest.size(), best = 1;
			while (lo <= hi) {
				size_t mid = lo + (hi - lo) / 2;
				if (HPDF_Page_TextWidth(page, rest.substr(0, mid).c_str()) <= max_width) {
					best = mid;
					lo = mid + 1;
				} else {
					hi = mid - 1;
				}
			}
			out.push_back(rest.substr(0, best));
			rest = rest.substr(best);
		}
		return rest;
	};
	string cur;
	for (const auto &word : words) {
		if (HPDF_Page_TextWidth(page, word.c_str()) > max_width) {
			if (!cur.empty()) {
				out.push_back(cur);
				cur.clear();
			}
			cur = split_wide_word(word);
			continue;
		}
		string trial = cur.empty() ? word : (cur + " " + word);
		double tw = HPDF_Page_TextWidth(page, trial.c_str());
		if (tw > max_width && !cur.empty()) {
			out.push_back(cur);
			cur = word;
		} else {
			cur = std::move(trial);
		}
	}
	if (!cur.empty()) {
		out.push_back(cur);
	}
	return out;
}

static string Utf8ToWinAnsi(const string &s, const char *field) {
	string out;
	auto error = pdf_winansi::Utf8ToWinAnsi(s, field, out);
	if (!error.empty()) {
		throw InvalidInputException("write_pdf: " + error);
	}
	return out;
}

void RenderTextToPdf(const string &content, const string &output_path, const PdfWriteOptions &opts) {
	HpdfError err_ctx;
	HPDF_Doc pdf = HPDF_New(HpdfErrorHandler, &err_ctx);
	if (!pdf) {
		throw IOException("write_pdf: HPDF_New failed to create document (libharu error %u:%u).", err_ctx.error_no,
		                  err_ctx.detail_no);
	}
	HpdfDocGuard guard(pdf);

	HPDF_STATUS st;

	// Title and author are PDF text strings, which hold any Unicode as UTF-16BE. libharu writes them that way
	// through its UTF-8 encoder, but only within the BMP: it turns anything above U+FFFF into a space, so that
	// raises instead.
	if (!opts.title.empty() || !opts.author.empty()) {
		if (HPDF_UseUTFEncodings(pdf) != HPDF_OK || HPDF_SetCurrentEncoder(pdf, "UTF-8") != HPDF_OK) {
			throw IOException("write_pdf: libharu could not select its UTF-8 encoder (error %u:%u).", err_ctx.error_no,
			                  err_ctx.detail_no);
		}
	}
	auto set_info = [&](HPDF_InfoType type, const string &value, const char *field) {
		if (value.empty()) {
			return;
		}
		for (idx_t pos = 0, char_index = 1; pos < value.size(); char_index++) {
			utf8proc_int32_t cp;
			const auto *bytes = reinterpret_cast<const utf8proc_uint8_t *>(value.data() + pos);
			const auto len = utf8proc_iterate(bytes, static_cast<utf8proc_ssize_t>(value.size() - pos), &cp);
			if (len <= 0) {
				throw InvalidInputException("write_pdf: %s is not valid UTF-8 at byte %llu.", field, pos);
			}
			if (cp > 0xFFFF) {
				throw InvalidInputException("write_pdf: %s character %llu, '%s' (U+%04X), is outside the Basic "
				                            "Multilingual Plane, which the PDF writer cannot store.",
				                            field, char_index, value.substr(pos, len), static_cast<uint32_t>(cp));
			}
			if (cp == 0) {
				// HPDF_SetInfoAttr takes a C string, so a NUL silently truncates the
				// title/author at that point on write.
				throw InvalidInputException("write_pdf: %s character %llu is NUL (U+0000), which cannot be "
				                            "stored in a PDF text string.",
				                            field, char_index);
			}
			pos += len;
		}
		if (HPDF_SetInfoAttr(pdf, type, value.c_str()) != HPDF_OK) {
			throw IOException("write_pdf: could not set the %s (libharu error %u:%u).", field, err_ctx.error_no,
			                  err_ctx.detail_no);
		}
	};
	set_info(HPDF_INFO_TITLE, opts.title, "title");
	set_info(HPDF_INFO_AUTHOR, opts.author, "author");

	// Resolve page size (support letter/a4/legal); use HPDF_* enums for SetSize, known dims for layout math
	string ps = StringUtil::Lower(opts.page_size);
	double PAGE_W;
	double PAGE_H;
	HPDF_PageSizes hpdf_size;
	if (ps == "letter") {
		PAGE_W = 612.0;
		PAGE_H = 792.0;
		hpdf_size = HPDF_PAGE_SIZE_LETTER;
	} else if (ps == "a4") {
		PAGE_W = 595.276;
		PAGE_H = 841.89;
		hpdf_size = HPDF_PAGE_SIZE_A4;
	} else if (ps == "legal") {
		PAGE_W = 612.0;
		PAGE_H = 1008.0;
		hpdf_size = HPDF_PAGE_SIZE_LEGAL;
	} else {
		// Should be validated upstream for COPY; for safety fall back (keeps BWC for write_pdf default)
		PAGE_W = 612.0;
		PAGE_H = 792.0;
		hpdf_size = HPDF_PAGE_SIZE_LETTER;
	}

	const double MARGIN = opts.margin;
	const double TEXT_W = PAGE_W - 2.0 * MARGIN;
	const double TOP = PAGE_H - MARGIN;
	const double BOTTOM = MARGIN;
	const double LINE_H = opts.font_size + 4.0; // preserve 14pt leading at default 10pt

	HPDF_Font font = HPDF_GetFont(pdf, "Helvetica", "WinAnsiEncoding");
	if (!font) {
		throw IOException("write_pdf: HPDF_GetFont('Helvetica', 'WinAnsiEncoding') failed.");
	}
	const string header = Utf8ToWinAnsi(opts.header, "header");
	const string footer = Utf8ToWinAnsi(opts.footer, "footer");

	// Header/footer font size (font_size-2, min 6) used inside margin bands
	auto draw_centered = [&](HPDF_Page p, const string &text, double y, double fs, const char *field) {
		if (text.empty())
			return;
		HPDF_Page_SetFontAndSize(p, font, fs);
		double tw = HPDF_Page_TextWidth(p, text.c_str());
		if (tw > PAGE_W) {
			// The band holds one centered line: over-wide text starts off the
			// left edge and poppler clips the overflow on read-back, silently
			// losing it (a 600-character header round-tripped as 106). The
			// band has no room to wrap into, so reject it like any other
			// unprintable input.
			throw InvalidInputException(
			    "write_pdf: %s text is wider than the page (%.0f points wide, page is %.0f); shorten it.", field, tw,
			    PAGE_W);
		}
		double x = (PAGE_W - tw) / 2.0;
		HPDF_STATUS bst = HPDF_Page_BeginText(p);
		if (bst != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_BeginText failed (status %u).", bst);
		}
		bst = HPDF_Page_TextOut(p, x, y, text.c_str());
		if (bst != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_TextOut failed (status %u).", bst);
		}
		bst = HPDF_Page_EndText(p);
		if (bst != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_EndText failed (status %u).", bst);
		}
	};

	int page_num = 0;

	auto create_page = [&](HPDF_Page &pg) {
		pg = HPDF_AddPage(pdf);
		page_num++;
		HPDF_STATUS st = HPDF_Page_SetSize(pg, hpdf_size, HPDF_PAGE_PORTRAIT);
		if (st != HPDF_OK) {
			throw IOException("write_pdf: HPDF_Page_SetSize on new page failed (status %u).", st);
		}
		HPDF_Page_SetFontAndSize(pg, font, opts.font_size);
		// draw header inside top margin band (if any)
		if (!header.empty()) {
			double hfsz = std::max(6.0, opts.font_size - 2.0);
			draw_centered(pg, header, PAGE_H - (MARGIN / 2.0), hfsz, "header");
			HPDF_Page_SetFontAndSize(pg, font, opts.font_size); // restore for body text
		}
	};

	auto draw_footer = [&](HPDF_Page pg) {
		if (footer.empty())
			return;
		double hfsz = std::max(6.0, opts.font_size - 2.0);
		string ftext = footer;
		// clean optional {page} placeholder support
		size_t pos = 0;
		while ((pos = ftext.find("{page}", pos)) != string::npos) {
			ftext.replace(pos, 6, std::to_string(page_num));
			pos += 1;
		}
		draw_centered(pg, ftext, MARGIN / 2.0, hfsz, "footer");
		HPDF_Page_SetFontAndSize(pg, font, opts.font_size); // restore (harmless if no body after)
	};

	HPDF_Page page = nullptr;
	create_page(page);

	double y = TOP;

	string expanded = ExpandTabs(Utf8ToWinAnsi(content, "content"));
	std::istringstream lines(expanded);
	string line;
	bool emitted_any = false;

	while (std::getline(lines, line)) {
		auto wrapped = WrapLine(page, line, TEXT_W);
		for (const auto &wline : wrapped) {
			emitted_any = true;
			if (y < BOTTOM + LINE_H * 0.5) {
				draw_footer(page);
				create_page(page);
				y = TOP;
			}
			st = HPDF_Page_BeginText(page);
			if (st != HPDF_OK) {
				throw IOException("write_pdf: HPDF_Page_BeginText failed (status %u).", st);
			}
			st = HPDF_Page_TextOut(page, MARGIN, y, wline.c_str());
			if (st != HPDF_OK) {
				throw IOException("write_pdf: HPDF_Page_TextOut failed (status %u).", st);
			}
			st = HPDF_Page_EndText(page);
			if (st != HPDF_OK) {
				throw IOException("write_pdf: HPDF_Page_EndText failed (status %u).", st);
			}
			y -= LINE_H;
		}
	}

	// always draw footer on the (last) page; header already drawn at creation
	draw_footer(page);

	if (!emitted_any) {
		// empty content: one blank page (with possible header/footer) is already present — valid PDF
	}

	st = HPDF_SaveToFile(pdf, output_path.c_str());
	if (st != HPDF_OK) {
		throw IOException("write_pdf: HPDF_SaveToFile('%s') failed (status %u) — check that the path is writable and "
		                  "the parent directory exists.",
		                  output_path.c_str(), st);
	}

	// guard ~ calls HPDF_Free
}

static string WritePdfImpl(const string &content, const string &output_path) {
	AtomicPdfOutput staged(output_path);
	RenderTextToPdf(content, staged.TempPath());
	staged.Commit();
	return output_path;
}

static void WritePdfFun(DataChunk &args, ExpressionState &state, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t content) {
#ifdef _WIN32
		const char sep = '\\';
#else
		const char sep = '/';
#endif
		string unique = BaseUUID::ToString(UUID::GenerateRandomUUID());
		string tmp_path = TempDir() + sep + "write_pdf_" + unique + ".pdf";
		PdfCheckAccess(state.GetContext(), tmp_path);
		return StringVector::AddString(result, WritePdfImpl(content.GetString(), tmp_path));
	});
}

static void WritePdfOutFun(DataChunk &args, ExpressionState &state, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t content, string_t outpath) {
		    PdfCheckAccess(state.GetContext(), outpath.GetString());
		    return StringVector::AddString(result, WritePdfImpl(content.GetString(), outpath.GetString()));
	    });
}

void RegisterWritePdf(PdfRegistry &registry) {
	ScalarFunctionSet write_pdf_set("write_pdf");
	write_pdf_set.AddFunction(ScalarFunction({LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfFun));
	write_pdf_set.AddFunction(
	    ScalarFunction({LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::VARCHAR, WritePdfOutFun));
	registry.RegisterVolatile(write_pdf_set);
}

} // namespace pdf
} // namespace duckdb
