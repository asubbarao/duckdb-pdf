// See signature_details.hpp.
#include "signature_details.hpp"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ts.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

#include <algorithm>
#include <ctime>
#include <memory>
#include <stdexcept>
#include <vector>

namespace pdf_qpdf {

namespace {

template <class T>
using Owned = std::unique_ptr<T, void (*)(T *)>;

void FreeStack(STACK_OF(X509) * certificates) {
	sk_X509_pop_free(certificates, X509_free);
}
void FreeBio(BIO *bio) {
	BIO_free(bio);
}

// OpenSSL keeps errors in a queue of the thread, where later calls would find them.
struct ClearErrors {
	~ClearErrors() {
		ERR_clear_error();
	}
};

Owned<BIO> Reader(const std::string &bytes) {
	return Owned<BIO>(BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size())), FreeBio);
}

Owned<CMS_ContentInfo> ParseCms(const std::string &der) {
	auto *p = reinterpret_cast<const unsigned char *>(der.data());
	return Owned<CMS_ContentInfo>(d2i_CMS_ContentInfo(nullptr, &p, static_cast<long>(der.size())),
	                              CMS_ContentInfo_free);
}

std::string Hex(const unsigned char *bytes, size_t size) {
	static const char DIGITS[] = "0123456789abcdef";
	std::string hex;
	for (size_t i = 0; i < size; i++) {
		hex += DIGITS[bytes[i] >> 4];
		hex += DIGITS[bytes[i] & 15];
	}
	return hex;
}

// Days since 1970 of a date in the Gregorian calendar (Howard Hinnant's days_from_civil).
int64_t DaysSince1970(int64_t year, int month, int day) {
	year -= month <= 2;
	const int64_t era = (year >= 0 ? year : year - 399) / 400;
	const int64_t year_of_era = year - era * 400;
	const int64_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	return era * 146097 + year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year - 719468;
}

bool Seconds(const ASN1_TIME *time, int64_t &seconds) {
	std::tm utc {};
	if (!time || ASN1_TIME_to_tm(time, &utc) != 1) {
		return false;
	}
	seconds = DaysSince1970(utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday) * 86400 + utc.tm_hour * 3600 +
	          utc.tm_min * 60 + utc.tm_sec;
	return true;
}

std::string NamePart(const X509_NAME *name, int part) {
	const int at = name ? X509_NAME_get_index_by_NID(name, part, -1) : -1;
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

// The common name, or the organization when there is none, as with some authorities.
std::string NameOf(const X509_NAME *name) {
	const auto common_name = NamePart(name, NID_commonName);
	return common_name.empty() ? NamePart(name, NID_organizationName) : common_name;
}

CMS_SignerInfo *SignerOf(CMS_ContentInfo *cms) {
	auto *signers = cms ? CMS_get0_SignerInfos(cms) : nullptr;
	return signers && sk_CMS_SignerInfo_num(signers) > 0 ? sk_CMS_SignerInfo_value(signers, 0) : nullptr;
}

// The certificate among `certificates` that made the signature; they come in any order.
X509 *CertificateOf(CMS_SignerInfo *signer, STACK_OF(X509) * certificates) {
	for (int i = 0; signer && certificates && i < sk_X509_num(certificates); i++) {
		if (CMS_SignerInfo_cert_cmp(signer, sk_X509_value(certificates, i)) == 0) {
			return sk_X509_value(certificates, i);
		}
	}
	return nullptr;
}

std::vector<Owned<X509>> ParseCertificates(const std::string &pem) {
	std::vector<Owned<X509>> certificates;
	auto reader = Reader(pem);
	while (auto *next = PEM_read_bio_X509(reader.get(), nullptr, nullptr, nullptr)) {
		certificates.emplace_back(next, X509_free);
	}
	ERR_clear_error();
	return certificates;
}

// Why the certificate does not lead to a trusted one, or nothing when it does.
std::string TrustProblem(X509 *certificate, STACK_OF(X509) * others, X509_STORE *trusted, int purpose, int64_t when) {
	Owned<X509_STORE_CTX> check(X509_STORE_CTX_new(), X509_STORE_CTX_free);
	if (!certificate || !check || X509_STORE_CTX_init(check.get(), trusted, certificate, others) != 1) {
		return "the signature does not hold its certificate";
	}
	auto *rules = X509_STORE_CTX_get0_param(check.get());
	X509_VERIFY_PARAM_set_time(rules, static_cast<time_t>(when));
	X509_VERIFY_PARAM_set_purpose(rules, purpose);
	// A certificate that is listed itself is trusted, also when its issuer is not known.
	X509_VERIFY_PARAM_set_flags(rules, X509_V_FLAG_PARTIAL_CHAIN);
	if (X509_verify_cert(check.get()) == 1) {
		return std::string();
	}
	return X509_verify_cert_error_string(X509_STORE_CTX_get_error(check.get()));
}

struct Timestamp {
	bool verified = false;
	int64_t time = 0;
	std::string authority;
	std::string nonce;
};

bool Matches(const TS_TST_INFO *info, const std::string &signature) {
	auto *imprint = TS_TST_INFO_get_msg_imprint(const_cast<TS_TST_INFO *>(info));
	const ASN1_OBJECT *algorithm = nullptr;
	X509_ALGOR_get0(&algorithm, nullptr, nullptr, TS_MSG_IMPRINT_get_algo(imprint));
	const auto *kind = EVP_get_digestbyobj(algorithm);
	const ASN1_OCTET_STRING *stamped = TS_MSG_IMPRINT_get_msg(imprint);
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned size = 0;
	return kind && EVP_Digest(signature.data(), signature.size(), digest, &size, kind, nullptr) == 1 &&
	       size == static_cast<unsigned>(ASN1_STRING_length(stamped)) &&
	       std::equal(digest, digest + size, ASN1_STRING_get0_data(stamped));
}

std::string Number(const ASN1_INTEGER *number) {
	return number ? Hex(ASN1_STRING_get0_data(number), static_cast<size_t>(ASN1_STRING_length(number))) : std::string();
}

// `trusted` is null to leave the authority unchecked.
bool ReadTimestamp(const std::string &token, const std::string &signature, X509_STORE *trusted, Timestamp &stamp,
                   bool &is_trusted) {
	auto cms = ParseCms(token);
	Owned<BIO> content(BIO_new(BIO_s_mem()), FreeBio);
	if (!cms || !content) {
		return false;
	}
	const bool intact =
	    CMS_verify(cms.get(), nullptr, nullptr, nullptr, content.get(), CMS_NO_SIGNER_CERT_VERIFY | CMS_BINARY) == 1;
	auto **held = CMS_get0_content(cms.get());
	if (!held || !*held) {
		return false;
	}
	const unsigned char *p = ASN1_STRING_get0_data(*held);
	Owned<TS_TST_INFO> info(d2i_TS_TST_INFO(nullptr, &p, ASN1_STRING_length(*held)), TS_TST_INFO_free);
	if (!info || !Seconds(TS_TST_INFO_get_time(info.get()), stamp.time)) {
		return false;
	}
	stamp.verified = intact && Matches(info.get(), signature);
	stamp.nonce = Number(TS_TST_INFO_get_nonce(info.get()));
	Owned<STACK_OF(X509)> certificates(CMS_get1_certs(cms.get()), FreeStack);
	auto *certificate = CertificateOf(SignerOf(cms.get()), certificates.get());
	stamp.authority = certificate ? NameOf(X509_get_subject_name(certificate)) : std::string();
	is_trusted = trusted && stamp.verified &&
	             TrustProblem(certificate, certificates.get(), trusted, X509_PURPOSE_TIMESTAMP_SIGN,
	                          static_cast<int64_t>(std::time(nullptr)))
	                 .empty();
	return true;
}

std::string SignatureValue(CMS_SignerInfo *signer) {
	const auto *value = CMS_SignerInfo_get0_signature(signer);
	return std::string(reinterpret_cast<const char *>(ASN1_STRING_get0_data(value)),
	                   static_cast<size_t>(ASN1_STRING_length(value)));
}

} // namespace

std::string CommonName(const X509 *certificate) {
	return NamePart(X509_get_subject_name(certificate), NID_commonName);
}

void CheckTrustedCertificates(const std::string &pem) {
	if (ParseCertificates(pem).empty()) {
		throw std::runtime_error("the file of trusted certificates holds no certificate in PEM");
	}
}

SignatureDetails ReadSignatureDetails(const std::string &cms_der, const std::string &trust) {
	ClearErrors clear;
	SignatureDetails details;
	auto cms = ParseCms(cms_der);
	auto *signer = SignerOf(cms.get());
	if (!signer) {
		return details;
	}
	Owned<STACK_OF(X509)> certificates(CMS_get1_certs(cms.get()), FreeStack);
	auto *certificate = CertificateOf(signer, certificates.get());
	if (certificate) {
		details.signer_name = NameOf(X509_get_subject_name(certificate));
		details.issuer = NameOf(X509_get_issuer_name(certificate));
		details.serial_number = Number(X509_get0_serialNumber(certificate));
		unsigned char digest[EVP_MAX_MD_SIZE];
		unsigned size = 0;
		if (X509_digest(certificate, EVP_sha256(), digest, &size) == 1) {
			details.certificate_sha256 = Hex(digest, size);
		}
		details.has_validity = Seconds(X509_get0_notBefore(certificate), details.valid_from) &&
		                       Seconds(X509_get0_notAfter(certificate), details.valid_until);
	}
	X509_ALGOR *digest_algorithm = nullptr;
	CMS_SignerInfo_get0_algs(signer, nullptr, nullptr, &digest_algorithm, nullptr);
	if (digest_algorithm) {
		const ASN1_OBJECT *object = nullptr;
		X509_ALGOR_get0(&object, nullptr, nullptr, digest_algorithm);
		const int known = OBJ_obj2nid(object);
		details.digest_algorithm = known == NID_undef ? std::string() : OBJ_nid2sn(known);
	}

	Owned<X509_STORE> trusted(trust.empty() ? nullptr : X509_STORE_new(), X509_STORE_free);
	for (auto &root : ParseCertificates(trust)) {
		X509_STORE_add_cert(trusted.get(), root.get());
	}
	Timestamp stamp;
	bool stamp_trusted = false;
	const int at = CMS_unsigned_get_attr_by_NID(signer, NID_id_smime_aa_timeStampToken, -1);
	auto *attribute = at >= 0 ? CMS_unsigned_get_attr(signer, at) : nullptr;
	const auto *value = attribute ? X509_ATTRIBUTE_get0_type(attribute, 0) : nullptr;
	if (value && value->type == V_ASN1_SEQUENCE) {
		const std::string token(reinterpret_cast<const char *>(ASN1_STRING_get0_data(value->value.sequence)),
		                        static_cast<size_t>(ASN1_STRING_length(value->value.sequence)));
		details.has_timestamp = ReadTimestamp(token, SignatureValue(signer), trusted.get(), stamp, stamp_trusted);
		details.timestamp_verified = stamp.verified;
		details.timestamp_time = stamp.time;
		details.timestamp_authority = stamp.authority;
	}
	if (trusted) {
		details.checked_trust = true;
		details.trust_problem = TrustProblem(certificate, certificates.get(), trusted.get(), X509_PURPOSE_ANY,
		                                     stamp_trusted ? stamp.time : static_cast<int64_t>(std::time(nullptr)));
		details.trusted = details.trust_problem.empty();
	}
	return details;
}

void AddTimestamp(CMS_ContentInfo *cms, const TimestampRequest &ask) {
	ClearErrors clear;
	auto *signer = SignerOf(cms);
	const auto signature = SignatureValue(signer);
	auto failed = [](const char *step) {
		return std::runtime_error(std::string("could not get a time stamp: ") + step);
	};

	// The authority sees a digest of the signature, not the document.
	unsigned char digest[EVP_MAX_MD_SIZE], random[8];
	unsigned size = 0;
	Owned<TS_REQ> request(TS_REQ_new(), TS_REQ_free);
	Owned<TS_MSG_IMPRINT> imprint(TS_MSG_IMPRINT_new(), TS_MSG_IMPRINT_free);
	Owned<X509_ALGOR> algorithm(X509_ALGOR_new(), X509_ALGOR_free);
	Owned<ASN1_INTEGER> nonce(ASN1_INTEGER_new(), ASN1_INTEGER_free);
	if (EVP_Digest(signature.data(), signature.size(), digest, &size, EVP_sha256(), nullptr) != 1 ||
	    RAND_bytes(random, sizeof(random)) != 1) {
		throw failed("OpenSSL failed");
	}
	random[0] = static_cast<unsigned char>((random[0] & 0x7F) | 0x40); // a positive number of full length
	X509_ALGOR_set0(algorithm.get(), OBJ_nid2obj(NID_sha256), V_ASN1_NULL, nullptr);
	if (ASN1_STRING_set(nonce.get(), random, sizeof(random)) != 1 || TS_REQ_set_version(request.get(), 1) != 1 ||
	    TS_MSG_IMPRINT_set_algo(imprint.get(), algorithm.get()) != 1 ||
	    TS_MSG_IMPRINT_set_msg(imprint.get(), digest, static_cast<int>(size)) != 1 ||
	    TS_REQ_set_msg_imprint(request.get(), imprint.get()) != 1 ||
	    TS_REQ_set_nonce(request.get(), nonce.get()) != 1 || TS_REQ_set_cert_req(request.get(), 1) != 1) {
		throw failed("OpenSSL failed");
	}
	unsigned char *der = nullptr;
	int length = i2d_TS_REQ(request.get(), &der);
	const std::string query(reinterpret_cast<char *>(der), static_cast<size_t>(std::max(length, 0)));
	OPENSSL_free(der);

	const auto reply = ask(query);
	auto *p = reinterpret_cast<const unsigned char *>(reply.data());
	Owned<TS_RESP> response(d2i_TS_RESP(nullptr, &p, static_cast<long>(reply.size())), TS_RESP_free);
	if (!response) {
		throw failed("the reply is not one of a time stamp authority");
	}
	auto *token = TS_RESP_get_token(response.get());
	if (!token) {
		throw failed("the authority refused the request");
	}
	der = nullptr;
	length = i2d_PKCS7(token, &der);
	const std::string bytes(reinterpret_cast<char *>(der), static_cast<size_t>(std::max(length, 0)));
	OPENSSL_free(der);
	Timestamp stamp;
	bool is_trusted = false;
	if (!ReadTimestamp(bytes, signature, nullptr, stamp, is_trusted) || !stamp.verified ||
	    stamp.nonce != Number(nonce.get())) {
		throw failed("the reply does not belong to this signature");
	}
	if (CMS_unsigned_add1_attr_by_NID(signer, NID_id_smime_aa_timeStampToken, V_ASN1_SEQUENCE, bytes.data(),
	                                  static_cast<int>(bytes.size())) != 1) {
		throw failed("OpenSSL failed");
	}
}

} // namespace pdf_qpdf
