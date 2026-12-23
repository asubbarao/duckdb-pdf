#include "pdfa_check.hpp"

#include "pdfa_internal.hpp"
#include "pdfa_xmp.hpp"
#include "qpdf_internal.hpp"

#include <qpdf/QPDFExc.hh>

#include <mutex>
#include <stdexcept>

namespace pdf_pdfa {

int ObjectId(QPDFObjectHandle object) {
	return object.isInitialized() && object.isIndirect() ? object.getObjectID() : 0;
}

void Checker::Broken(const Rule &rule, const std::string &detail, QPDFObjectHandle where, int page) {
	Broken(rule, detail, ObjectId(where), page);
}

void Checker::Broken(const Rule &rule, const std::string &detail, int object_id, int page) {
	const char *clause = part == 1 ? rule.part1 : rule.part2;
	if (!clause || !reported.emplace(clause, rule.text, object_id, page).second) {
		return;
	}
	Finding finding;
	finding.clause = clause;
	finding.requirement = rule.text;
	finding.page = page;
	finding.object_id = object_id;
	finding.detail = detail;
	findings.push_back(finding);
}

static Report CheckBytes(const std::string &pdf_bytes, const std::string &password, std::string level, bool embedded) {
	QPDF doc;
	doc.setSuppressWarnings(true);
	pdf_qpdf::OpenQpdfBytes(doc, pdf_bytes, password);
	if (level.empty()) {
		level = ClaimedLevel(doc);
	}
	if (level.size() != 2 || level[0] < '1' || level[0] > '3' ||
	    std::string("bua").find(level[1]) == std::string::npos) {
		throw std::runtime_error("cannot check against PDF/A level '" + level +
		                         "' (1b, 2b, 2u, 3b and 3u are supported)");
	}
	Checker checker(doc, pdf_bytes, level[0] - '0', level[1], embedded);
	CheckFileStructure(checker);
	CheckObjects(checker);
	CheckOutputIntents(checker);
	CheckDocument(checker);
	CheckPages(checker);
	CheckMetadata(checker);
	Report report;
	report.level = level;
	report.findings = std::move(checker.findings);
	return report;
}

Report Check(const std::string &pdf_bytes, const std::string &password, const std::string &level) {
	std::lock_guard<std::recursive_mutex> guard(pdf_qpdf::QpdfMutex());
	return CheckBytes(pdf_bytes, password, level, false);
}

Report CheckAttachedPdf(const std::string &pdf_bytes) {
	try {
		return CheckBytes(pdf_bytes, "", "", true);
	} catch (const std::exception &error) {
		Report report;
		report.findings.emplace_back();
		report.findings.back().requirement = error.what();
		return report;
	}
}

} // namespace pdf_pdfa
