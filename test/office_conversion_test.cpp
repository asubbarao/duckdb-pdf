#include "pdf_office_conversion.hpp"
#include <iostream>

static void Require(bool pass, const char *message) {
	if (!pass)
		throw std::runtime_error(message);
}

static void TestOfficeConversion() {
	using namespace pdf_office;
	Require(Applications(".XLSX").at(0).name == "Microsoft Excel", "the case of the extension does not matter");
	for (const auto &ext : {".numbers", ".pages", ".key"}) {
		auto apps = Applications(ext);
		Require(apps.size() == 1 && apps[0].name.find("Microsoft") == std::string::npos, "native iWork routing");
	}

	const auto apps = Applications(".docx");
	std::vector<std::string> calls;
	Convert(
	    apps,
	    [&](const Application &a) {
		    calls.push_back(a.name);
		    return true;
	    },
	    [&] { calls.push_back("LibreOffice"); });
	Require(calls == std::vector<std::string> {"Microsoft Word"}, "successful primary stops fallback");
	calls.clear();
	Convert(
	    apps,
	    [&](const Application &a) {
		    calls.push_back(a.name);
		    return a.name == "Pages";
	    },
	    [&] { calls.push_back("LibreOffice"); });
	Require(calls == std::vector<std::string> {"Microsoft Word", "Pages"}, "missing Microsoft uses Apple");
	calls.clear();
	Convert(
	    apps,
	    [&](const Application &a) -> bool {
		    calls.push_back(a.name);
		    throw std::runtime_error("export rejected");
	    },
	    [&] { calls.push_back("LibreOffice"); });
	Require(calls == std::vector<std::string> {"Microsoft Word", "Pages", "LibreOffice"},
	        "native failures use LibreOffice");
	std::string message;
	try {
		Convert(
		    apps, [](const Application &) -> bool { throw std::runtime_error("denied"); },
		    [] { throw std::runtime_error("converter absent"); });
	} catch (const std::runtime_error &error) {
		message = error.what();
	}
	Require(message == "Microsoft Word: denied; Pages: denied; LibreOffice: converter absent", "all failures retained");

	bool libreoffice_ran = false;
	Convert(
	    Applications(".html"), [](const Application &) { return false; }, [&] { libreoffice_ran = true; });
	Require(libreoffice_ran, "LibreOffice handles other formats");
	std::cout << "Office routing, fallback and error retention passed\n";
}

int main() {
	try {
		TestOfficeConversion();
		return 0;
	} catch (const std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
