// Signatures: reading and verifying them, and signing. Only the standard library, qpdf and OpenSSL; see qpdf_ops.hpp.
#include "qpdf_internal.hpp"
#include "qpdf_ops.hpp"
#include "qpdf_text.hpp"

#include <qpdf/Buffer.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFAcroFormDocumentHelper.hh>
#include <qpdf/QPDFFormFieldObjectHelper.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/QUtil.hh>

#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace pdf_qpdf {

//===--------------------------------------------------------------------===//
// pdf_objects(kind := 'signatures') — detect + cryptographically verify existing PDF signatures.
//
// One SignatureInfo per filled AcroForm /Sig field. Tier 1: parse the signature
// dictionary (/SubFilter, /M, /Name, /Reason, /Location, /ByteRange) and compute
// covers_whole_file (ByteRange starts at 0 and ends at EOF — the cheap "nothing
// was appended after signing" tamper signal). Tier 2: rebuild the signed message
// from the ByteRange spans and CMS_verify the /Contents PKCS#7/CMS blob with
// OpenSSL.
//===--------------------------------------------------------------------===//

// Read a PDF-string value from a dict key as UTF-8; empty string means absent
// (the caller maps empty to SQL NULL).
static std::string DictStringOrEmpty(QPDFObjectHandle dict, const char *key) {
	if (!dict.isDictionary()) {
		return std::string();
	}
	auto v = dict.getKey(key);
	if (!v.isString()) {
		return std::string();
	}
	return v.getUTF8Value();
}

// Extract CN= from an X509 subject name; empty if none.
static std::string X509CommonName(X509 *cert) {
	if (!cert) {
		return std::string();
	}
	// const: OpenSSL 4 returns a const name; OpenSSL 3 accepts one below.
	const X509_NAME *name = X509_get_subject_name(cert);
	if (!name) {
		return std::string();
	}
	const int at = X509_NAME_get_index_by_NID(name, NID_commonName, -1);
	if (at < 0) {
		return std::string();
	}
	// The certificate may hold it in one of several encodings.
	unsigned char *utf8 = nullptr;
	const int length = ASN1_STRING_to_UTF8(&utf8, X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, at)));
	const std::string result = length > 0 ? std::string(reinterpret_cast<char *>(utf8), length) : std::string();
	OPENSSL_free(utf8);
	return result;
}

// Tier 2: verify a detached (or attached) CMS/PKCS#7 signature over the
// ByteRange-covered bytes. Returns true only when CMS_verify succeeds.
static bool CmsVerify(const std::string &message, const std::string &cms_der) {
	if (cms_der.empty() || message.empty()) {
		return false;
	}
	const unsigned char *p = reinterpret_cast<const unsigned char *>(cms_der.data());
	CMS_ContentInfo *cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(cms_der.size()));
	if (!cms) {
		ERR_clear_error();
		return false;
	}
	BIO *data_bio = BIO_new_mem_buf(message.data(), static_cast<int>(message.size()));
	if (!data_bio) {
		CMS_ContentInfo_free(cms);
		return false;
	}
	// CMS_NO_SIGNER_CERT_VERIFY: do not require a trusted CA chain — we only
	// check that the digest over ByteRange matches the SignedData (integrity).
	// CMS_BINARY: PDF bytes are raw, not canonicalized text.
	// CMS_DETACHED: eContent is absent; message is the ByteRange concatenation.
	unsigned flags = CMS_NO_SIGNER_CERT_VERIFY | CMS_BINARY | CMS_DETACHED;
	int rc = CMS_verify(cms, nullptr, nullptr, data_bio, nullptr, flags);
	if (rc != 1) {
		// Some writers embed content (non-detached). Retry without DETACHED.
		ERR_clear_error();
		BIO_reset(data_bio);
		flags = CMS_NO_SIGNER_CERT_VERIFY | CMS_BINARY;
		rc = CMS_verify(cms, nullptr, nullptr, data_bio, nullptr, flags);
	}
	BIO_free(data_bio);
	CMS_ContentInfo_free(cms);
	ERR_clear_error();
	return rc == 1;
}

// Best-effort CN from the CMS signer certificate (for signer_name fallback).
static std::string CmsSignerCN(const std::string &cms_der) {
	if (cms_der.empty()) {
		return std::string();
	}
	const unsigned char *p = reinterpret_cast<const unsigned char *>(cms_der.data());
	CMS_ContentInfo *cms = d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(cms_der.size()));
	if (!cms) {
		ERR_clear_error();
		return std::string();
	}
	std::string cn;
	STACK_OF(X509) *signers = CMS_get0_signers(cms);
	if (signers && sk_X509_num(signers) > 0) {
		cn = X509CommonName(sk_X509_value(signers, 0));
	}
	// CMS_get0_signers may be empty until verify; fall back to embedded certs.
	if (cn.empty()) {
		STACK_OF(X509) *certs = CMS_get1_certs(cms);
		if (certs) {
			if (sk_X509_num(certs) > 0) {
				cn = X509CommonName(sk_X509_value(certs, 0));
			}
			sk_X509_pop_free(certs, X509_free);
		}
	}
	CMS_ContentInfo_free(cms);
	ERR_clear_error();
	return cn;
}

// Whether the bytes that the ranges leave out are the signature itself and nothing else. A wider gap could hold
// content that is not signed.
static bool GapIsSignature(const std::string &file, const std::vector<int64_t> &ranges) {
	if (ranges.size() != 4 || ranges[1] < 0 || ranges[2] <= ranges[1] ||
	    ranges[2] > static_cast<int64_t>(file.size())) {
		return false;
	}
	const auto gap = file.substr(static_cast<size_t>(ranges[1]), static_cast<size_t>(ranges[2] - ranges[1]));
	return gap.front() == '<' && gap.back() == '>' &&
	       gap.find_first_not_of("0123456789abcdefABCDEF \r\n\t", 1) == gap.size() - 1;
}

std::vector<SignatureInfo> ReadSignatures(const std::string &pdf_bytes, const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	std::vector<SignatureInfo> sigs;

	// The same bytes serve the ByteRange coverage check and the CMS message rebuild.
	const std::string &file_bytes = pdf_bytes;
	const int64_t file_size = static_cast<int64_t>(file_bytes.size());

	QPDF doc;
	OpenQpdfBytes(doc, pdf_bytes, password);
	QPDFAcroFormDocumentHelper acroform(doc);
	if (!acroform.hasAcroForm()) {
		return sigs;
	}
	for (auto &field : acroform.getFormFields()) {
		if (field.getFieldType() != "/Sig") {
			continue;
		}
		auto value = field.getValue();
		// Empty / unsigned signature field: skip (no signature dictionary).
		if (!value.isDictionary()) {
			continue;
		}
		SignatureInfo out;
		out.field_name = field.getFullyQualifiedName();

		// /SubFilter is a name (/adbe.pkcs7.detached); strip the leading slash.
		auto sf = value.getKey("/SubFilter");
		if (sf.isName()) {
			std::string n = sf.getName();
			out.subfilter = (!n.empty() && n[0] == '/') ? n.substr(1) : n;
		} else if (sf.isString()) {
			out.subfilter = sf.getUTF8Value();
		}

		out.signing_time_raw = DictStringOrEmpty(value, "/M");
		// Prefer dictionary /Name; fall back to CMS cert CN after parsing Contents.
		out.signer_name = DictStringOrEmpty(value, "/Name");
		out.reason = DictStringOrEmpty(value, "/Reason");
		out.location = DictStringOrEmpty(value, "/Location");

		// /ByteRange: array of integers [off0 len0 off1 len1 ...]
		std::vector<int64_t> byte_range;
		auto br = value.getKey("/ByteRange");
		if (br.isArray()) {
			int n = br.getArrayNItems();
			for (int i = 0; i < n; i++) {
				auto item = br.getArrayItem(i);
				if (item.isInteger()) {
					byte_range.push_back(item.getIntValue());
				}
			}
		}

		std::string message; // concatenation of ByteRange spans
		if (byte_range.size() >= 2 && byte_range.size() % 2 == 0) {
			out.covers_whole_file = byte_range[0] == 0 && GapIsSignature(file_bytes, byte_range);
			int64_t last_off = byte_range[byte_range.size() - 2];
			int64_t last_len = byte_range[byte_range.size() - 1];
			if (last_off < 0 || last_len < 0 || last_off > file_size || last_len > file_size - last_off) {
				out.covers_whole_file = false;
			} else if (last_off + last_len != file_size) {
				out.covers_whole_file = false;
			}
			// Build the signed message; also validates each span.
			bool spans_ok = true;
			for (size_t i = 0; i + 1 < byte_range.size(); i += 2) {
				int64_t off = byte_range[i];
				int64_t len = byte_range[i + 1];
				if (off < 0 || len < 0 || off > file_size || len > file_size - off) {
					spans_ok = false;
					break;
				}
				message.append(file_bytes.data() + off, static_cast<size_t>(len));
			}
			if (!spans_ok) {
				out.covers_whole_file = false;
				message.clear();
			}
		}

		// /Contents: hex (or binary) string holding the CMS/PKCS#7 blob.
		std::string cms_der;
		auto contents = value.getKey("/Contents");
		if (contents.isString()) {
			// qpdf returns the decoded string bytes (hex already unhexed).
			cms_der = contents.getStringValue();
			// Writers pad the fixed-width hole with NULs after the DER. The DER
			// itself can end in 0x00 — its last bytes are the signature value —
			// so stripping NULs would truncate one signature in 256. d2i takes
			// the length from the DER header and ignores the padding; only an
			// all-NUL hole (an unfilled placeholder) means there is no blob.
			if (cms_der.find_first_not_of('\0') == std::string::npos) {
				cms_der.clear();
			}
		}

		// Tier 2 cryptographic verification.
		if (!cms_der.empty() && !message.empty()) {
			out.has_verified = true;
			out.verified = CmsVerify(message, cms_der);
		} else if (!cms_der.empty() && message.empty()) {
			// Have a signature blob but an unusable ByteRange → not verified.
			out.has_verified = true;
			out.verified = false;
		}
		// else: no Contents → leave verified NULL (empty/incomplete sig dict).

		if (out.signer_name.empty() && !cms_der.empty()) {
			std::string cn = CmsSignerCN(cms_der);
			if (!cn.empty()) {
				out.signer_name = cn;
			}
		}

		sigs.push_back(std::move(out));
	}
	return sigs;
}

//===--------------------------------------------------------------------===//
// pdf_sign: an adbe.pkcs7.detached signature. See qpdf_ops.hpp for the contract.
//
// qpdf writes the document with placeholders of fixed width for /ByteRange and /Contents. The offsets then go into
// the first, and the signature of everything outside the second into the second.
//===--------------------------------------------------------------------===//

// pem_password_cb: hands the (possibly empty) key password to OpenSSL's PEM
// reader. An empty password on an encrypted key surfaces as a decrypt failure,
// which the caller reports as a wrong-password error.
static int SignPemPasswordCb(char *buf, int size, int /*rwflag*/, void *user) {
	const std::string *pw = static_cast<const std::string *>(user);
	if (!pw) {
		return 0;
	}
	int len = static_cast<int>(pw->size());
	if (len > size) {
		len = size;
	}
	if (len > 0) {
		std::memcpy(buf, pw->data(), static_cast<size_t>(len));
	}
	return len;
}

static std::string ReadWholeFile(const std::string &path) {
	std::ifstream f(path, std::ios::binary);
	if (!f) {
		throw std::runtime_error("could not read '" + path + "'");
	}
	std::ostringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

template <class T, void (*FREE)(T *)>
struct OpenSslFree {
	void operator()(T *object) const {
		FREE(object);
	}
};
static void FreeBio(BIO *bio) {
	BIO_free(bio);
}
static void FreeCertificates(STACK_OF(X509) * certificates) {
	sk_X509_pop_free(certificates, X509_free);
}
using BioPtr = std::unique_ptr<BIO, OpenSslFree<BIO, FreeBio>>;
using CertificatePtr = std::unique_ptr<X509, OpenSslFree<X509, X509_free>>;
using CertificatesPtr = std::unique_ptr<STACK_OF(X509), OpenSslFree<STACK_OF(X509), FreeCertificates>>;
using KeyPtr = std::unique_ptr<EVP_PKEY, OpenSslFree<EVP_PKEY, EVP_PKEY_free>>;
using CmsPtr = std::unique_ptr<CMS_ContentInfo, OpenSslFree<CMS_ContentInfo, CMS_ContentInfo_free>>;

static BioPtr Reader(const std::string &bytes) {
	BioPtr bio(BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size())));
	if (!bio) {
		throw std::runtime_error("out of memory");
	}
	return bio;
}

// A certificate and its key. The certificates after the first one in the file are the chain up to its issuer, which
// goes into the signature, so that a reader who trusts the root can check it.
class Signer {
public:
	Signer(const std::string &certificate_path, const std::string &key_path, std::string key_password)
	    : chain(sk_X509_new_null()) {
		const auto certificate_pem = ReadWholeFile(certificate_path);
		auto certificates = Reader(certificate_pem);
		certificate.reset(PEM_read_bio_X509(certificates.get(), nullptr, nullptr, nullptr));
		if (!certificate) {
			ERR_clear_error();
			throw std::runtime_error("could not parse certificate PEM (expected an X.509 certificate)");
		}
		while (auto *next = PEM_read_bio_X509(certificates.get(), nullptr, nullptr, nullptr)) {
			sk_X509_push(chain.get(), next);
		}
		const auto key_pem = ReadWholeFile(key_path);
		key.reset(PEM_read_bio_PrivateKey(Reader(key_pem).get(), nullptr, SignPemPasswordCb, &key_password));
		ERR_clear_error();
		if (!key) {
			throw std::runtime_error("could not read private key (wrong key_password, or unsupported PEM)");
		}
		if (X509_check_private_key(certificate.get(), key.get()) != 1) {
			ERR_clear_error();
			throw std::runtime_error("the private key does not belong to the certificate");
		}
	}

	// The signature of `message`, without the message, in DER.
	std::string Sign(const std::string &message) const {
		// Binary: the bytes of a PDF are not text whose line ends may change.
		const unsigned flags = CMS_DETACHED | CMS_BINARY | CMS_NOSMIMECAP;
		CmsPtr cms(CMS_sign(certificate.get(), key.get(), chain.get(), Reader(message).get(), flags));
		const int length = cms ? i2d_CMS_ContentInfo(cms.get(), nullptr) : 0;
		std::string der(static_cast<size_t>(std::max(length, 0)), '\0');
		auto *end = reinterpret_cast<unsigned char *>(&der[0]);
		if (length <= 0 || i2d_CMS_ContentInfo(cms.get(), &end) != length) {
			ERR_clear_error();
			throw std::runtime_error("CMS signing failed");
		}
		return der;
	}

	std::string Name() const {
		return X509CommonName(certificate.get());
	}

private:
	CertificatePtr certificate;
	CertificatesPtr chain;
	KeyPtr key;
};

static std::string UtcNow(const char *format) {
	const std::time_t now = std::time(nullptr);
	std::tm utc {};
#if defined(_WIN32)
	gmtime_s(&utc, &now);
#else
	gmtime_r(&now, &utc);
#endif
	char out[64];
	std::strftime(out, sizeof(out), format, &utc);
	return out;
}

// The empty signature field of this name, or a new invisible one on the first page.
static QPDFObjectHandle SignatureField(QPDF &doc, const std::string &name, QPDFObjectHandle first_page) {
	QPDFAcroFormDocumentHelper form(doc);
	if (form.hasAcroForm()) {
		QPDFObjectHandle empty;
		for (auto &field : form.getFormFields()) {
			const bool signature = field.getFieldType() == "/Sig";
			if (signature && field.getValue().isDictionary()) {
				throw std::runtime_error("signing an already-signed PDF requires incremental writing, which is not "
				                         "supported");
			}
			if (field.getFullyQualifiedName() == name) {
				if (!signature) {
					throw std::runtime_error("the field '" + name +
					                         "' is not a signature field; choose another "
					                         "field_name");
				}
				empty = field.getObjectHandle();
			}
		}
		if (empty) {
			return empty;
		}
	}
	auto widget = QPDFObjectHandle::parse("<< /Type /Annot /Subtype /Widget /FT /Sig /F 132 /Rect [0 0 0 0] >>");
	widget.replaceKey("/T", QPDFObjectHandle::newUnicodeString(name));
	widget.replaceKey("/P", first_page);
	widget = doc.makeIndirectObject(widget);
	auto append = [&](QPDFObjectHandle owner, const char *key) {
		auto old = owner.getKey(key);
		auto list = old.isArray() ? old.shallowCopy() : QPDFObjectHandle::newArray();
		list.appendItem(widget);
		owner.replaceKey(key, list);
	};
	append(first_page, "/Annots");
	auto root = doc.getRoot();
	if (!root.getKey("/AcroForm").isDictionary()) {
		root.replaceKey("/AcroForm", doc.makeIndirectObject(QPDFObjectHandle::newDictionary()));
	}
	append(root.getKey("/AcroForm"), "/Fields");
	return widget;
}

// What a visible signature field shows: who signed, when and why.
static void DrawSignature(QPDF &doc, QPDFObjectHandle widget, const std::vector<std::string> &lines) {
	if (!widget.getKey("/Rect").isRectangle()) {
		return;
	}
	const auto rect = widget.getKey("/Rect").getArrayAsRectangle();
	const double width = rect.urx - rect.llx, height = rect.ury - rect.lly;
	if (width < 8 || height < 8) {
		return;
	}
	double longest = 0;
	for (auto &line : lines) {
		longest = std::max(longest, pdf_text::TextFont::Regular().Of(line));
	}
	const double padding = 2;
	const double size = std::min(
	    {10.0, (width - 2 * padding) / longest, (height - 2 * padding) / (1.2 * static_cast<double>(lines.size()))});
	DocumentFonts fonts(doc);
	auto font_resources = QPDFObjectHandle::newDictionary();
	std::string drawing = "q 0 g BT\n";
	double y = height - padding - 0.9 * size;
	for (auto &line : lines) {
		drawing += fonts.Show(padding, y, line, size, false, font_resources);
		y -= 1.2 * size;
	}
	fonts.Finish();
	auto look = doc.newStream(drawing + "ET Q\n");
	auto dict = look.getDict();
	dict.replaceKey("/Type", QPDFObjectHandle::newName("/XObject"));
	dict.replaceKey("/Subtype", QPDFObjectHandle::newName("/Form"));
	dict.replaceKey("/BBox", QPDFObjectHandle::newArray(QPDFObjectHandle::Rectangle(0, 0, width, height)));
	dict.replaceKey("/Resources", QPDFObjectHandle::newDictionary());
	dict.getKey("/Resources").replaceKey("/Font", font_resources);
	auto appearance = QPDFObjectHandle::newDictionary();
	appearance.replaceKey("/N", look);
	widget.replaceKey("/AP", appearance);
}

// A line of the appearance, or nothing when the font lacks one of its letters: the signature holds the text anyway.
static void AddLine(std::vector<std::string> &lines, const char *label, const std::string &text) {
	std::string printable;
	if (!text.empty() && pdf_text::PrintableText(text, label, printable).empty()) {
		std::replace(printable.begin(), printable.end(), '\n', ' ');
		lines.push_back(label + printable);
	}
}

void SignDetached(const std::string &input, const std::string &output, const std::string &cert_path,
                  const std::string &key_path, const std::string &key_password, const std::string &reason,
                  const std::string &location, const std::string &signer_name, const std::string &field_name,
                  const std::string &password) {
	std::lock_guard<std::recursive_mutex> qpdf_guard(QpdfMutex());
	const Signer signer(cert_path, key_path, key_password);
	// The size does not depend on what is signed, but some algorithms vary it by a few bytes.
	const size_t capacity = signer.Sign("size").size() + 64;

	QPDF doc;
	OpenQpdfFile(doc, input, password);
	auto field = SignatureField(doc, field_name, PagesOf(doc, input).front().getObjectHandle());

	auto signature = QPDFObjectHandle::parse("<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
	                                         "/ByteRange [0 9999999999 9999999999 9999999999] >>");
	const std::string empty_range = "/ByteRange [ 0 9999999999 9999999999 9999999999 ]";
	signature.replaceKey("/Contents", QPDFObjectHandle::newString(std::string(capacity, '\0')));
	signature.replaceKey("/M", QPDFObjectHandle::newString(UtcNow("D:%Y%m%d%H%M%S+00'00'")));
	auto set_text = [&](const char *key, const std::string &text) {
		if (!text.empty()) {
			signature.replaceKey(key, QPDFObjectHandle::newUnicodeString(text));
		}
	};
	set_text("/Name", signer_name);
	set_text("/Reason", reason);
	set_text("/Location", location);
	field.replaceKey("/V", doc.makeIndirectObject(signature));
	doc.getRoot().getKey("/AcroForm").replaceKey("/SigFlags", QPDFObjectHandle::newInteger(3)); // exists, append only

	std::vector<std::string> lines;
	AddLine(lines, "Signed by ", signer_name.empty() ? signer.Name() : signer_name);
	AddLine(lines, "Date: ", UtcNow("%Y-%m-%d %H:%M:%S UTC"));
	AddLine(lines, "Reason: ", reason);
	AddLine(lines, "Location: ", location);
	for (auto &widget : QPDFAcroFormDocumentHelper(doc).getAnnotationsForField(QPDFFormFieldObjectHelper(field))) {
		DrawSignature(doc, widget.getObjectHandle(), lines);
	}

	// qpdf keeps signature dictionaries out of object streams and does not encrypt their /Contents.
	QPDFWriter writer(doc);
	writer.setOutputMemory();
	writer.setNewlineBeforeEndstream(true);
	writer.write();
	auto buffer = writer.getBufferSharedPointer();
	std::string bytes(reinterpret_cast<const char *>(buffer->getBuffer()), buffer->getSize());

	const size_t range = bytes.find(empty_range);
	const size_t hole =
	    range == std::string::npos ? range : bytes.find("<" + std::string(2 * capacity, '0') + ">", range);
	if (hole == std::string::npos || bytes.find(empty_range, range + 1) != std::string::npos) {
		throw std::runtime_error("could not find the place of the signature in the written file");
	}
	const size_t after = hole + 2 * capacity + 2; // with the angle brackets
	auto offsets = "/ByteRange [ 0 " + std::to_string(hole) + " " + std::to_string(after) + " " +
	               std::to_string(bytes.size() - after);
	offsets.resize(empty_range.size() - 1, ' ');
	bytes.replace(range, empty_range.size(), offsets + "]");

	const auto der = signer.Sign(bytes.substr(0, hole) + bytes.substr(after));
	if (der.size() > capacity) {
		throw std::runtime_error("the signature is larger than the space for it");
	}
	const auto hex = QUtil::hex_encode(der);
	bytes.replace(hole + 1, hex.size(), hex);

	// Do not report success for a malformed or unverified signature.
	bool verified = false;
	for (const auto &written : ReadSignatures(bytes, password)) {
		verified = verified || (written.field_name == field_name && written.covers_whole_file && written.verified);
	}
	if (!verified) {
		throw std::runtime_error("generated signature failed verification");
	}
	std::ofstream out(output, std::ios::binary | std::ios::trunc);
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	out.close();
	if (!out) {
		throw std::runtime_error("could not write '" + output + "'");
	}
}

} // namespace pdf_qpdf
