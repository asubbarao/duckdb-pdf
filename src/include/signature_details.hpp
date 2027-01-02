// What the CMS blob of a PDF signature says besides "the bytes are unchanged": whose certificate it is, who issued it,
// whether it leads to a trusted root, and when a time stamp authority saw the signature. OpenSSL only.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

struct CMS_ContentInfo_st;
struct x509_st;

namespace pdf_qpdf {

// Times are seconds since 1970, UTC.
struct SignatureDetails {
	std::string signer_name; // the common name in the certificate
	std::string issuer;
	std::string serial_number;      // hexadecimal
	std::string certificate_sha256; // hexadecimal
	std::string digest_algorithm;
	bool has_validity = false;
	int64_t valid_from = 0;
	int64_t valid_until = 0;
	bool has_timestamp = false;
	bool timestamp_verified = false; // it is intact and belongs to this signature
	int64_t timestamp_time = 0;
	std::string timestamp_authority;
	bool checked_trust = false;
	bool trusted = false;
	std::string trust_problem; // why not
};

// `trust` holds the trusted certificates in PEM, or is empty to leave trust unchecked. Trust is judged at the time of a
// time stamp whose authority is trusted as well, and otherwise now. Revocation is not checked.
SignatureDetails ReadSignatureDetails(const std::string &cms_der, const std::string &trust);

// Sends a request in DER to a time stamp authority (RFC 3161) and returns its reply.
using TimestampRequest = std::function<std::string(const std::string &request)>;

// Adds a time stamp of the signature to the only signer of `cms`. Throws when the reply is not a valid one.
void AddTimestamp(CMS_ContentInfo_st *cms, const TimestampRequest &ask);

// The common name of the one it was issued to; empty when it has none.
std::string CommonName(const x509_st *certificate);

// Throws unless `pem` holds a certificate.
void CheckTrustedCertificates(const std::string &pem);

} // namespace pdf_qpdf
