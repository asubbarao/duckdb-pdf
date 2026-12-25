// poppler_private_ops.cpp — Poppler's messages + missing-font flag (C++20 TU).
//
// MUST NOT include duckdb.hpp (ODR with C++11 libduckdb_static). Only poppler
// private headers + std. Poppler private-api headers need C++20 (std::span).
// See base14_fonts.hpp for the public surface.

#include "base14_fonts.hpp"

#include "Error.h"
#ifndef _WIN32
#include "GlobalParams.h"
#include "Stream.h"
#endif
#include "pdf_interrupt.hpp"
#include <poppler-global.h>
#include <poppler-version.h>
#if POPPLER_VERSION_MAJOR < 25
#include "PDFDoc.h"
#include "Catalog.h"
#include "Stream.h"
#include "goo/GooString.h"
#include <optional>
#endif

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace duckdb {

static thread_local bool g_poppler_missing_display_font = false;

// Poppler's messages are noise next to the errors that the functions throw, so they
// reach stderr only with PDF_POPPLER_LOG=1. Equality check only (no regex).
static bool PopplerLogToStderr() {
	const char *e = std::getenv("PDF_POPPLER_LOG");
	return e && std::strcmp(e, "1") == 0;
}

static void OnPopplerMessage(const std::string &message, void *) {
	if (PopplerLogToStderr()) {
		std::fprintf(stderr, "%s\n", message.c_str());
	}
	// Case-insensitive substring — do not invent a full error taxonomy.
	std::string lower;
	lower.reserve(message.size());
	for (char c : message) {
		lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
	}
	if (lower.find("no display font") != std::string::npos || lower.find("couldn't find a font") != std::string::npos) {
		g_poppler_missing_display_font = true;
	}
}

#ifndef _WIN32
static void OnPopplerError(ErrorCategory, Goffset pos, const char *message) {
	OnPopplerMessage("poppler/error (" + std::to_string(pos) + "): " + (message ? message : ""), nullptr);
}
#endif

#ifdef POPPLER_HAS_INTERRUPT
// Poppler asks this while it draws a page and unpacks a stream. An exception must not pass through it.
static bool IsQueryCancelled() {
	try {
		pdf_interrupt::Check();
		return false;
	} catch (...) {
		return true;
	}
}
#endif

void HandlePopplerMessages() {
#ifdef POPPLER_HAS_INTERRUPT
	// From vcpkg_ports/poppler/limit-hostile-files.patch.
	isInterrupted = IsQueryCancelled;
#endif
	// poppler-cpp installs its own error callback whenever it opens a document
	// while none is open, and that callback calls this function.
	poppler::set_debug_error_function(OnPopplerMessage, nullptr);
}

void ResetPopplerMissingDisplayFont() {
	g_poppler_missing_display_font = false;
}

void PreparePopplerForRendering() {
#ifdef _WIN32
	EnsurePdfBase14Fonts();
#else
	// poppler-cpp releases globalParams when its last document closes. Hold
	// one reference so registration survives gaps between worker documents.
	static GlobalParamsIniter lifetime(OnPopplerError);
	static std::once_flag initialized;
	std::call_once(initialized, [] { EnsurePdfBase14Fonts(); });
#endif
}

bool PopplerMissingDisplayFont() {
	return g_poppler_missing_display_font;
}

bool PopplerLegacyDocumentFeatures(const std::string &bytes, const std::string &password, bool &javascript,
                                   int &form_type) {
#if POPPLER_VERSION_MAJOR < 25
	std::optional<GooString> pw;
	if (!password.empty())
		pw.emplace(password);
	auto stream = new MemStream(bytes.data(), 0, static_cast<Goffset>(bytes.size()), Object(objNull));
	PDFDoc doc(stream, pw, pw);
	if (!doc.isOk() || !doc.getCatalog())
		return false;
	javascript = doc.hasJavascript();
	form_type = static_cast<int>(doc.getCatalog()->getFormType());
	return true;
#else
	(void)bytes;
	(void)password;
	(void)javascript;
	(void)form_type;
	return false;
#endif
}

} // namespace duckdb
