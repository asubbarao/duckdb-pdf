#pragma once

#include <type_traits>
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

namespace duckdb {

enum class PdfFunctionForm { SCALAR, TABLE };

// What duckdb_functions() says about a function. A function whose forms or overloads take
// different arguments has a row for each.
struct PdfFunctionDoc {
	const char *name;
	PdfFunctionForm form;
	// Names of the positional arguments; an overload can leave out the last ones.
	const char *parameters;
	const char *description;
	const char *example;
};

static const PdfFunctionDoc PDF_FUNCTION_DOCS[] = {
    {"read_pdf", PdfFunctionForm::TABLE, "files",
     "Read the text of PDF files, one row per page. grain selects other rows: page (default), line, element "
     "(headings, paragraphs and list items), chunk (pieces of text for search, chunk_size bytes with overlap) "
     "or table (one row per table row, with a list of cells). files is a path, a glob or a list of them; FROM "
     "'file.pdf' is short for FROM read_pdf('file.pdf'). Pages without a text layer are read through OCR "
     "(auto_ocr, default true); ocr := true reads every page that way. ignore_errors skips files that cannot be "
     "read. An option that does not belong to the grain is an error.",
     "SELECT page, text FROM read_pdf('document.pdf');"},
    {"read_pdf_words", PdfFunctionForm::TABLE, "files",
     "Read the words of PDF files with their box, font, line and column, one row per word. Boxes are in points "
     "from the top left corner of the page as displayed. source is text, or ocr with a confidence of 0 to 100. "
     "Pages without a text layer are read through OCR (auto_ocr, default true); ocr := true reads every page "
     "that way.",
     "SELECT page, word, x0, y0, x1, y1 FROM read_pdf_words('document.pdf');"},
    {"pdf_info", PdfFunctionForm::TABLE, "files",
     "Read the properties of PDF files, one row per file: title, author, dates, page count, size of the first "
     "page, PDF version, encryption and what the file permits. detail := 'qpdf' returns other columns: object "
     "counts, encryption methods and warnings about the structure.",
     "SELECT file, title, page_count FROM pdf_info('document.pdf');"},
    {"pdf_check", PdfFunctionForm::TABLE, "files",
     "List what breaks PDF/A, the archive format (ISO 19005): one row per broken requirement, none for a file "
     "without findings. standard is pdfa (default, the level that the file says it has), pdfa-1b, pdfa-2b, "
     "pdfa-2u, pdfa-3b or pdfa-3u.",
     "SELECT * FROM pdf_check('document.pdf', standard := 'pdfa-2b');"},
    {"pdf_objects", PdfFunctionForm::TABLE, "files",
     "List the objects of one kind in PDF files. kind is required: outline (bookmarks), structure (tags), "
     "destinations, fonts, form_fields, annotations (links and comments), attachments, images, signatures, "
     "revisions, changes (what each revision added, changed or removed) or pages. Each kind has its own columns. "
     "verified, for signatures, says that the signed bytes are unchanged; trust := 'roots.pem' also checks in "
     "trusted that the certificate leads to one in that file.",
     "SELECT * FROM pdf_objects('document.pdf', kind := 'outline');"},
    {"pdf_text", PdfFunctionForm::SCALAR, "input,options",
     "Return a whole PDF, given as a path or a BLOB, as one VARCHAR. Options: format is text (default), "
     "markdown, html, xml or json (the structure of the file, by qpdf); first_page and last_page, not for "
     "json; layout, for text only, is auto (default), reading, physical or raw; auto_ocr, for markdown only, "
     "reads pages without a text layer through OCR (default true); password. The other formats do not use OCR: "
     "a scan gives no text.",
     "SELECT pdf_text('document.pdf', {format: 'markdown'});"},
    {"pdf_render", PdfFunctionForm::SCALAR, "input,page,options",
     "Draw one page of a PDF, given as a path or a BLOB, and return the picture as a BLOB. Pages count from 1. "
     "Options: format is png (default) or svg (a PNG inside an SVG; use decode for its text), dpi is 1 to 2400 "
     "(default 150), password.",
     "SELECT pdf_render('document.pdf', 1, {dpi: 150});"},
    {"pdf_render", PdfFunctionForm::TABLE, "files",
     "Draw the pages of PDF files, one row per page with the picture in the column png, or svg with format := "
     "'svg'. With output_dir the pictures are written to output_dir/<file name>/p1.png and so on, and the rows "
     "say where. dpi is 1 to 2400 (default 150).",
     "SELECT page, png FROM pdf_render('document.pdf', dpi := 150);"},
    {"pdf_merge", PdfFunctionForm::SCALAR, "inputs,output,options",
     "Join PDFs into one, in the order of the list, and return the output path. Bookmarks, links, page labels, "
     "form fields and attachments of all inputs are kept. Option: password opens the encrypted inputs; the "
     "output is then encrypted like the first of them.",
     "SELECT pdf_merge(['first.pdf', 'second.pdf'], 'merged.pdf');"},
    {"pdf_pages", PdfFunctionForm::SCALAR, "input,output,options",
     "Turn pages of a PDF and keep all pages, bookmarks and metadata. Return the output path. Options: rotate "
     "is a multiple of 90 degrees; rotate_pages says which pages, such as '1-3' (default all); password opens "
     "an encrypted input, and the output stays encrypted.",
     "SELECT pdf_pages('document.pdf', 'rotated.pdf', {rotate: 90});"},
    {"pdf_pages", PdfFunctionForm::SCALAR, "input,output,ranges,options",
     "Copy the pages in ranges to a new PDF, in the order given, and return the output path. ranges is like "
     "'1-3,7': z is the last page, r2 the last but one, and 'z-1' reverses the document. Options: rotate turns "
     "the copied pages by a multiple of 90 degrees; rotate_pages says which of them, counted in the output "
     "(default all); password opens an encrypted input, and the output stays encrypted.",
     "SELECT pdf_pages('document.pdf', 'selected.pdf', '1-3');"},
    {"pdf_split", PdfFunctionForm::TABLE, "input,output_dir",
     "Split a PDF into files in a directory that exists, one row per file. mode is page (default, one file per "
     "page) or blank (a new file after each blank page, for scanned batches; the blank pages are left out). "
     "blank_threshold, 0 to 1 (default 0.995), is how white a blank page has to be. password opens an "
     "encrypted input, and the output stays encrypted.",
     "SELECT * FROM pdf_split('document.pdf', 'parts');"},
    {"pdf_stamp", PdfFunctionForm::SCALAR, "input,output,options",
     "Print text on every page of a PDF and return the output path. mode is required: watermark prints text "
     "across the page (opacity, default 0.3); bates numbers the pages with prefix and start, such as "
     "DOC-000001. Latin, Greek and Cyrillic letters print. password opens an encrypted input, and the output "
     "stays encrypted.",
     "SELECT pdf_stamp('document.pdf', 'marked.pdf', {mode: 'watermark', text: 'DRAFT'});"},
    {"pdf_fill_form", PdfFunctionForm::SCALAR, "input,output,fields,options",
     "Fill the form fields of a PDF and return the output path. fields is a STRUCT or a MAP from field name to "
     "value; pdf_objects kind form_fields lists the names. Check boxes take true, false or a state name; radio "
     "groups and choices take one of their values; NULL clears a field. An unknown name or value is an error "
     "that lists the valid ones. Latin, Greek and Cyrillic letters print. Options: flatten (default false) "
     "turns the fields into page content; password opens an encrypted input.",
     "SELECT pdf_fill_form('form.pdf', 'filled.pdf', {notes: 'Call first', terms: true});"},
    {"pdf_rewrite", PdfFunctionForm::SCALAR, "input,output,options",
     "Write a changed copy of a PDF and return the output path. mode is required: compress (smaller, without "
     "loss), repair (rebuild a damaged file), encrypt, decrypt or revision (the file as it was after the save with "
     "that revision_index in pdf_objects kind revisions). password opens an encrypted input; for "
     "encrypt it is the new password, and owner_password a second one that lifts all restrictions. compress "
     "keeps the encryption of its input, repair drops it.",
     "SELECT pdf_rewrite('document.pdf', 'small.pdf', {mode: 'compress'});"},
    {"pdf_redact", PdfFunctionForm::TABLE, "input,output,redactions",
     "Remove what lies under boxes and write a new PDF, one row per page. Boxes are in points from the bottom "
     "left corner of the page, unlike the boxes of read_pdf_words. method is image (default, a page with a box "
     "becomes a picture of dpi, default 200) or text (only the characters under the boxes are removed; the "
     "column method says where a page had to become a picture after all). Links, comments and form fields stay on "
     "pages without a box, and with text also where no box touches them. Bookmarks, attachments, metadata, scripts "
     "and encryption are removed. password opens an encrypted input.",
     "SELECT * FROM pdf_redact('document.pdf', 'redacted.pdf', [{page: 1, x: 50, y: 700, w: 200, h: 20}]);"},
    {"pdf_redact_lateral", PdfFunctionForm::TABLE, "input,output,redactions",
     "Like pdf_redact with method image and dpi 200, and without options. Its arguments can be columns of a "
     "table before it in FROM.",
     "SELECT * FROM pdf_redact_lateral('document.pdf', 'redacted.pdf', [{page: 1, x: 50, y: 700, w: 200, h: "
     "20}]);"},
    {"pdf_sign", PdfFunctionForm::TABLE, "input,output,certificate,key",
     "Sign a PDF with a certificate and a key, both PEM files, and write a new PDF. key_password opens the "
     "key; reason, location and signer_name are stored in the signature. An empty signature field called "
     "field_name is signed visibly; without one the signature is invisible. A PDF that is signed already keeps its "
     "signatures valid: the new one is appended. certify, for the first signature, says what may still change: "
     "no_changes, form_filling or comments. timestamp_url names a time stamp authority (RFC 3161) that confirms "
     "when the PDF was signed. pdf_objects kind signatures reads signatures.",
     "SELECT * FROM pdf_sign('document.pdf', 'signed.pdf', 'cert.pem', 'key.pem');"},
    {"write_pdf", PdfFunctionForm::SCALAR, "content,output_path",
     "Write text, a picture or a list of pictures to a new PDF and return its path. Each picture (BLOB of a JPEG, PNG "
     "or TIFF) fills a page of its own. Without output_path the PDF is a temporary file. Text "
     "prints in Helvetica with Latin, Greek and Cyrillic letters; any other character is an error. To write a query "
     "result, use COPY ... TO 'file.pdf' (FORMAT pdf).",
     "SELECT write_pdf('Hello', 'hello.pdf');"},
    {"to_pdf", PdfFunctionForm::SCALAR, "input_path,output_path",
     "Convert an Office document to PDF and return its path. Without output_path the ending of the input "
     "changes to .pdf. Needs an Office application: LibreOffice, or on macOS also Microsoft Office or Numbers, "
     "Pages and Keynote.",
     "SELECT to_pdf('document.docx', 'converted.pdf');"},
    {"ocr_image", PdfFunctionForm::SCALAR, "image_blob,options",
     "Read the text in a picture (PNG, JPEG or TIFF) through OCR. Options: language (default eng), format is "
     "text (default), hocr or tsv, psm (page segmentation mode, default 3), oem (engine mode, default 3), dpi "
     "(default 300), preprocess (default true), smooth (0 to 50, for printed halftones), tessdata_dir, vars (a "
     "MAP of Tesseract variables), config, backend (tesseract, or vision on macOS). The names of the reader "
     "options, such as ocr_psm, work too.",
     "SELECT ocr_image(pdf_render('document.pdf', 1), {language: 'eng'});"},
    {"ocr_image", PdfFunctionForm::TABLE, "image_blob",
     "Read the text in one picture (PNG, JPEG or TIFF) through OCR. One row: text, confidence (0 to 100) and "
     "format. The picture must be a constant; for a column of pictures use the scalar ocr_image, which takes "
     "the same options.",
     "SELECT text, confidence FROM ocr_image(pdf_render('document.pdf', 1), language := 'eng');"},
    {"pdf_page_count", PdfFunctionForm::SCALAR, "input,options",
     "Count the pages of a PDF, given as a path or as a BLOB. Option: password. With it, pdf_text and pdf_render read "
     "the PDFs of a table page by page.",
     "SELECT pdf_page_count('document.pdf');"},
    {"image_barcodes", PdfFunctionForm::SCALAR, "image_blob,options",
     "Find barcodes and QR codes in a picture with Apple Vision (macOS only). Returns a list of structs: "
     "symbology, payload, raw_payload, supplemental_payload, is_gs1, color_inverted, confidence (0 to 100), "
     "the box x0, y0, x1, y1 in pixels from the top left corner, kind (product, payment, link, contact, wifi, "
     "email, phone, sms, location, event or text) and fields, a MAP of what the code says, such as gtin, expiry "
     "and batch. Option: symbologies, such as 'EAN13,UPCE', restricts the search.",
     "SELECT unnest(image_barcodes(content), recursive := true) FROM read_blob('shelf.jpg');"},
    {"image_document", PdfFunctionForm::SCALAR, "image_blob,options",
     "Read the picture of a page with its structure through Apple Vision (macOS 26 or later). Returns a struct: "
     "title, text, paragraphs, tables (cells is a list of rows), lists, and data: the amounts, dates, addresses, "
     "phone numbers and links on the page with a value to compute with. Boxes are in pixels from the top left "
     "corner. A tilted page is straightened first. Options: language (default eng; auto finds it) and "
     "custom_words, such as 'subrogation, deductible'.",
     "SELECT image_document(pdf_render('document.pdf', 1, {dpi: 200})).tables;"},
    {"image_objects", PdfFunctionForm::SCALAR, "image_blob,options",
     "Find what a picture shows with Apple Vision (macOS only). Returns a list of structs: label, confidence (0 to "
     "100) and the box x0, y0, x1, y1 in pixels from the top left corner. Option: kind is labels (default, words "
     "for the whole picture, without boxes), faces, people, animals or rectangles.",
     "SELECT unnest(image_objects(content, {kind: 'faces'}), recursive := true) FROM read_blob('photo.jpg');"},
    {"image_quality", PdfFunctionForm::SCALAR, "image_blob",
     "Measure whether the picture of a page can be read, before OCR: width and height in pixels, sharpness from 0 to "
     "1 (below 0.45 most words are lost to blur) and tilt, the clockwise degrees that straighten it. Works on every "
     "platform.",
     "SELECT image_quality(pdf_render('document.pdf', 1)).sharpness;"},
    {"image_embedding", PdfFunctionForm::SCALAR, "image_blob",
     "Turn a picture into a list of numbers with Apple Vision (macOS only). Pictures that look alike have a small "
     "list_distance, which finds copies and pages of the same form.",
     "SELECT list_distance(image_embedding(pdf_render('document.pdf', 1)), image_embedding(pdf_render("
     "'document.pdf', 2)));"},
    {"image_straighten", PdfFunctionForm::SCALAR, "image_blob",
     "Find the page in a photo (with Apple Vision on macOS), cut it out and show it from straight above. Returns "
     "a PNG, or NULL when the picture shows no page.",
     "SELECT ocr_image(image_straighten(content)) FROM read_blob('photo.jpg');"},
    {"pdf_ocr", PdfFunctionForm::TABLE, "input,output",
     "Read a scanned PDF through OCR and write a copy with a text layer that can be searched, one row per "
     "page. Pages that have text are left as they are; force := true reads them too, which can give their text "
     "twice. first_page and last_page limit the pages. Uses Tesseract; the options ocr, auto_ocr and "
     "parse_tables have no effect here.",
     "SELECT * FROM pdf_ocr('document.pdf', 'searchable.pdf');"},
    {"poppler_version", PdfFunctionForm::SCALAR, "", "Return the version of Poppler, the library that reads PDFs.",
     "SELECT poppler_version();"},
    {"pdf_licenses", PdfFunctionForm::SCALAR, "",
     "Return the copyright notices and licenses of the fonts, the OCR model and the character maps that are built into "
     "the extension.",
     "SELECT pdf_licenses();"},
    {"read_pdf_elements", PdfFunctionForm::TABLE, "files",
     "Deprecated compatibility alias: use read_pdf(files, grain := 'element'), which returns the same rows. "
     "Will be removed no earlier than 1.0.",
     "SELECT * FROM read_pdf('document.pdf', grain := 'element');"},
    {"pdf_to_text", PdfFunctionForm::SCALAR, "input,layout",
     "Deprecated compatibility alias: use pdf_text(input) or pdf_text(input, {layout: 'physical'}), which "
     "return the same text. Will be removed no earlier than 1.0.",
     "SELECT pdf_text('document.pdf', {layout: 'physical'});"},
};

// The types of the arguments that are given by position.
template <class FUNCTION>
static vector<LogicalType> PdfPositionalTypes(const FUNCTION &function) {
	vector<LogicalType> types;
	auto &signature = function.GetSignature();
	for (idx_t i = 0; i < signature.GetParameterCount(); ++i) {
		if (signature.GetParameter(i).AcceptsPosition()) {
			types.push_back(signature.GetParameter(i).GetType());
		}
	}
	return types;
}

// An options STRUCT is declared as ANY, which tells pdf_pages(input, output, options) from
// pdf_pages(input, output, ranges).
static bool PdfParametersFit(const vector<string> &names, const vector<LogicalType> &types) {
	if (types.size() > names.size()) {
		return false;
	}
	for (idx_t i = 0; i < types.size(); ++i) {
		if (names[i] == "options" && types[i] != LogicalType::ANY) {
			return false;
		}
	}
	return true;
}

template <class FUNCTION, class INFO>
static void AddPdfFunctionDocs(FUNCTION &function, INFO &info) {
	const auto form = std::is_same<FUNCTION, TableFunction>::value ? PdfFunctionForm::TABLE : PdfFunctionForm::SCALAR;
	const auto types = PdfPositionalTypes(function);
	for (const auto &doc : PDF_FUNCTION_DOCS) {
		const auto names = StringUtil::Split(doc.parameters, ',');
		if (function.name != Identifier(doc.name) || doc.form != form || !PdfParametersFit(names, types)) {
			continue;
		}
		FunctionDescription description;
		auto &signature = function.GetSignature();
		for (idx_t i = 0; i < types.size(); ++i) {
			signature.GetParameter(i).SetName(Identifier(names[i]));
			description.parameter_names.push_back(names[i]);
			description.parameter_types.push_back(types[i]);
		}
		description.description = doc.description;
		description.examples = {doc.example};
		info.descriptions.push_back(std::move(description));
		return;
	}
	throw InternalException("Missing PDF function documentation for %s", function.name);
}

} // namespace duckdb
