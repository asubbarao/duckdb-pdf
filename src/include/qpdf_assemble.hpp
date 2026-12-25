// Building a document from the pages of others, for pdf_merge, pdf_pages and pdf_split. Only for files compiled as
// C++17 without duckdb headers; see qpdf_ops.hpp.
//
// qpdf copies a page with everything it refers to, and nothing else. What a reader sees around the pages lives in
// the catalog: bookmarks, page labels, form fields, layers, tags, attachments, named destinations. The classes here
// carry that over, for the pages that are kept.
#pragma once

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace pdf_qpdf {

// Where a link or a bookmark leads.
struct PageTarget {
	int page = -1;                      // 0-based; negative when it leads to no page of the document
	std::vector<QPDFObjectHandle> view; // what follows the page in the destination: /XYZ 0 700 0
};

struct Bookmark {
	QPDFObjectHandle item;
	PageTarget target;
	QPDFObjectHandle action; // anything but a jump within the document, else null
	std::vector<Bookmark> children;
};

// The tags of a document: a tree of elements over the marked pieces of its pages.
struct SourceTags {
	struct Element {
		QPDFObjectHandle object;
		size_t parent; // position in `elements`; the topmost are their own parent
	};
	std::vector<Element> elements;
	std::map<QPDFObjGen, std::vector<size_t>> on; // the elements with content on a page, annotation or picture
	std::map<long long, QPDFObjectHandle> parent_tree;

	void Read(QPDF &doc);
};

// An input document, and the parts of its catalog that are read once for all outputs.
class SourceDocument {
public:
	SourceDocument(const std::string &path, const std::string &password, bool keep_open = true);

	QPDF doc;
	std::vector<QPDFPageObjectHelper> pages;
	std::map<std::string, PageTarget> destinations; // by name
	std::vector<Bookmark> bookmarks;
	SourceTags tags;
	bool packs_objects = false; // in object streams, which makes files smaller

	// Follows a destination, which may be a name.
	PageTarget Resolve(QPDFObjectHandle destination) const;
	// The same for an annotation or a bookmark. `jumps` tells whether it has a destination in this document at all.
	PageTarget ResolveJump(QPDFObjectHandle item, bool &jumps) const;
	// Drops the fonts and pictures of other pages from pages that share one list of them.
	void DropUnusedResources(const std::vector<int> &page_numbers);

	// Throws where qpdf could not copy the object into `out` without exhausting the stack.
	void CheckCopied(QPDF &out, QPDFObjectHandle object);

private:
	std::vector<Bookmark> ReadBookmarks(QPDFObjectHandle first, int depth);

	const std::string path;
	QPDFObjGen::set copied; // into the document with this number
	unsigned long long copied_to = 0;

	std::map<QPDFObjGen, int> page_index;
	std::set<QPDFObjGen> seen_bookmarks;
	std::set<QPDFObjGen> cleaned_pages;
	bool shares_resources = false;
};

// The pages taken from one source, each with its copy. A page that is taken twice counts once here.
struct CopiedPages {
	struct Page {
		QPDFObjectHandle original;
		QPDFObjectHandle copy;
	};
	SourceDocument &source;
	std::vector<Page> pages;
	std::map<QPDFObjGen, QPDFObjectHandle> copy_of; // by original page
	bool whole = false;                             // every page of the source is taken
};

// A copy in `out` of any value of a source document, with the objects it refers to.
QPDFObjectHandle CopyValue(QPDF &out, SourceDocument &source, QPDFObjectHandle value);
// The same for an indirect object.
QPDFObjectHandle CopyObject(QPDF &out, SourceDocument &source, QPDFObjectHandle object);

// The widget, its field, and the groups above, topmost last.
std::vector<QPDFObjectHandle> Ancestry(QPDFObjectHandle widget);
void ForEachField(QPDFObjectHandle field, const std::function<void(QPDFObjectHandle)> &visit);
bool IsSigned(QPDFObjectHandle field);
// A new file is not the one that was signed. What a signature shows on the page stays, as a stamp, without the claim.
// False when it shows nothing.
bool BecomesStamp(QPDFObjectHandle signature);

// Collects the form fields of the copied pages into one form.
class FormAssembler {
public:
	explicit FormAssembler(QPDF &out) : out(out) {
	}
	void Add(const CopiedPages &copied);
	// Gives a second copy of a page its own annotations and fields.
	void Repeat(QPDFObjectHandle page, QPDFObjectHandle repeated);

private:
	QPDFObjectHandle Form();
	void AddField(QPDFObjectHandle field);
	void AddDefaults(const CopiedPages &copied, const std::vector<QPDFObjectHandle> &fields);

	QPDF &out;
	std::set<std::string> names; // of the topmost fields
	std::set<QPDFObjGen> topmost;
};

// Collects the tags (the logical structure that screen readers use) of the copied pages into one tree.
class TagAssembler {
public:
	explicit TagAssembler(QPDF &out) : out(out) {
	}
	void Add(const CopiedPages &copied);
	void Finish();

private:
	struct Copy;
	QPDFObjectHandle CopyElement(Copy &copy, QPDFObjectHandle element, QPDFObjectHandle parent, int depth);
	QPDFObjectHandle CopyChild(Copy &copy, QPDFObjectHandle child, QPDFObjectHandle page, QPDFObjectHandle parent,
	                           bool in_row, int depth);
	void Renumber(Copy &copy, QPDFObjectHandle original, QPDFObjectHandle copied);

	QPDF &out;
	QPDFObjectHandle root;
	std::vector<QPDFObjectHandle> numbers; // of the new parent tree
	std::map<std::string, QPDFObjectHandle> ids;
	int next_number = 0;
	bool all_tagged = true;
};

class DocumentAssembler {
public:
	explicit DocumentAssembler(bool with_attachments = true);
	// Appends pages by their 1-based numbers. A page may repeat. `source` must outlive the write.
	void Add(SourceDocument &source, const std::vector<int> &page_numbers);
	// Encrypted like the first source that is.
	void Write(const std::string &output);

private:
	void FixLinks(const CopiedPages &copied);
	void AddBookmarks(const CopiedPages &copied);
	int CopyBookmarks(const CopiedPages &copied, const std::vector<Bookmark> &bookmarks, QPDFObjectHandle parent,
	                  int depth);
	void AddLabels(SourceDocument &source, const std::vector<int> &page_numbers);
	void AddNames(const CopiedPages &copied);
	void AddLayers(const CopiedPages &copied);
	void AddProperties(const CopiedPages &copied);
	QPDFObjectHandle Destination(const CopiedPages &copied, const PageTarget &target);

	QPDF out;
	bool with_attachments;
	std::vector<SourceDocument *> sources;
	FormAssembler form;
	TagAssembler tags;
	QPDFObjectHandle outline;
	std::vector<QPDFObjectHandle> labels;
	bool any_labels = false;
	int page_count = 0;
};

} // namespace pdf_qpdf
