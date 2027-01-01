// The parts of the PDF/A page checks: colours, fonts, and the content streams that use them.
#pragma once

#include "pdfa_internal.hpp"

#include <map>
#include <memory>
#include <string>

namespace pdf_pdfa {

struct IccHeader {
	bool valid = false;
	int version = 0;
	std::string device_class; // "mntr"
	std::string color;        // "RGB "
};

// Colour spaces as they are used for painting.
class ColorChecker {
public:
	explicit ColorChecker(Checker &checker) : checker(checker) {
	}

	struct Overprint {
		bool on = false; // for the kind of painting at hand, stroke or fill
		long long mode = 0;
	};

	// `space` is a name or an array. `resources` can replace the device colour spaces by default ones.
	void Use(QPDFObjectHandle space, QPDFObjectHandle resources, int page, const Overprint &overprint, int depth = 0);

private:
	void UseDevice(const std::string &name, QPDFObjectHandle resources, int page, int depth);
	void CheckProfile(QPDFObjectHandle profile, int page, const Overprint &overprint);
	void CheckSeparation(QPDFObjectHandle space, int page);
	void CheckColorants(QPDFObjectHandle space, int page);

	Checker &checker;
	std::map<std::string, std::string> separations; // colorant name to how it is made
	// A page can paint thousands of times with the same colour space.
	std::map<QPDFObjGen, IccHeader> headers;
	std::set<QPDFObjGen> checked_separations; // tint functions already compared
};

// Fonts as they are used for showing text.
class FontChecker {
public:
	explicit FontChecker(Checker &checker);
	~FontChecker();

	// `invisible` is text rendering mode 3. Returns true when it is the first use of the font.
	bool Show(QPDFObjectHandle font, const std::string &text, bool invisible, int page);

	class Font; // a font's dictionary and its embedded program

private:
	struct FreeType; // one for each check: files are checked side by side, and a library is for one thread

	Checker &checker;
	std::unique_ptr<FreeType> freetype; // outlives the fonts
	std::map<QPDFObjGen, std::unique_ptr<Font>> fonts;
};

// Whether a glyph name is in the Adobe Glyph List, or of the form uni20AC.
bool IsAdobeGlyphName(const std::string &name);

} // namespace pdf_pdfa
