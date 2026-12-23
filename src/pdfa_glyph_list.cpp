// Which glyph names say what character they stand for, by the Adobe Glyph List that Poppler carries.
#include "pdfa_content.hpp"

#include <poppler/NameToUnicodeTable.h>

namespace pdf_pdfa {

bool IsAdobeGlyphName(const std::string &name) {
	static const std::set<std::string> *const names = [] {
		auto *known = new std::set<std::string>();
		for (auto &entry : nameToUnicodeTextTab) {
			if (entry.name) {
				known->insert(entry.name);
			}
		}
		return known;
	}();
	const bool unicode = name.size() >= 7 && name.compare(0, 3, "uni") == 0 &&
	                     name.find_first_not_of("0123456789ABCDEF", 3) == std::string::npos;
	return unicode || name == ".notdef" || names->count(name) > 0;
}

} // namespace pdf_pdfa
