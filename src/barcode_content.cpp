#include "barcode_content.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace pdf_ocr {
namespace {

using Fields = std::vector<std::pair<std::string, std::string>>;

std::string Upper(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::toupper(c); });
	return text;
}

bool StartsWith(const std::string &text, const std::string &start) {
	return Upper(text.substr(0, start.size())) == Upper(start);
}

bool AllDigits(const std::string &text) {
	return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c); });
}

void Add(Fields &fields, const std::string &name, const std::string &value) {
	if (value.empty()) {
		return;
	}
	// A second phone number is phone_2.
	std::string free = name;
	for (int n = 2; std::any_of(fields.begin(), fields.end(),
	                            [&](const Fields::value_type &field) { return field.first == free; });
	     n++) {
		free = name + "_" + std::to_string(n);
	}
	fields.emplace_back(free, value);
}

std::vector<std::string> Lines(const std::string &text) {
	std::vector<std::string> lines(1);
	for (const char c : text) {
		if (c == '\n') {
			lines.emplace_back();
		} else if (c != '\r') {
			lines.back() += c;
		}
	}
	return lines;
}

std::string PercentDecoded(const std::string &text) {
	std::string out;
	for (size_t i = 0; i < text.size(); i++) {
		if (text[i] == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
		    std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
			out += static_cast<char>(std::strtol(text.substr(i + 1, 2).c_str(), nullptr, 16));
			i += 2;
		} else {
			out += text[i];
		}
	}
	return out;
}

// The value of `name` in the part of an address after '?'.
std::string QueryValue(const std::string &address, const std::string &name) {
	size_t at = address.find('?');
	while (at != std::string::npos) {
		const size_t end = address.find('&', at + 1);
		const std::string pair = address.substr(at + 1, end == std::string::npos ? end : end - at - 1);
		if (StartsWith(pair, name + "=")) {
			return PercentDecoded(pair.substr(name.size() + 1));
		}
		at = end;
	}
	return std::string();
}

// The part of `tel:123?x=y` between the colon and the question mark.
std::string Address(const std::string &text) {
	const size_t start = text.find(':') + 1;
	return PercentDecoded(text.substr(start, text.find('?') == std::string::npos ? text.npos : text.find('?') - start));
}

// 12.50 from 1250 and two digits after the point.
std::string WithPoint(std::string digits, size_t decimals) {
	if (decimals > 0) {
		digits.insert(0, digits.size() <= decimals ? decimals + 1 - digits.size() : 0, '0');
		digits.insert(digits.size() - decimals, ".");
	}
	const size_t first = digits.find_first_not_of('0');
	return digits.substr(first == std::string::npos ? digits.size() - 1 : digits[first] == '.' ? first - 1 : first);
}

int DaysInMonth(int year, int month) {
	return month == 2 ? 28 + (year % 4 == 0) : 30 + ((month + month / 8) % 2);
}

// YYMMDD as 2027-12-31; day 00 is the last day of the month. Empty for what is no date. A year
// more than 50 ahead belongs to the century before, one 50 or more behind to the next.
std::string Gs1Date(const std::string &digits, int this_year) {
	if (digits.size() < 6 || !AllDigits(digits)) {
		return std::string();
	}
	int year = this_year / 100 * 100 + std::atoi(digits.substr(0, 2).c_str());
	year += year - this_year > 50 ? -100 : this_year - year >= 50 ? 100 : 0;
	const int month = std::atoi(digits.substr(2, 2).c_str());
	int day = std::atoi(digits.substr(4, 2).c_str());
	if (month < 1 || month > 12 || day > DaysInMonth(year, month)) {
		return std::string();
	}
	day = day == 0 ? DaysInMonth(year, month) : day;
	char text[24];
	std::snprintf(text, sizeof text, "%04d-%02d-%02d", year, month, day);
	return text;
}

// The last digit of a GTIN or SSCC checks the others.
bool CheckDigitFits(const std::string &digits) {
	int sum = 0;
	for (size_t i = 0; i < digits.size(); i++) {
		sum += (digits[digits.size() - 1 - i] - '0') * (i % 2 ? 3 : 1);
	}
	return AllDigits(digits) && sum % 10 == 0;
}

enum class Gs1Type { TEXT, DIGITS, CHECKED, DATE, DECIMAL, CURRENCY };

// The application identifiers that packages, medicines, medical devices, shipments and bills
// carry (GS1 General Specifications, section 3). `length` is fixed, or 0 up to a separator.
// DECIMAL and CURRENCY: one more digit follows the identifier and says how many decimals.
struct Gs1Identifier {
	const char *code;
	size_t length;
	Gs1Type type;
	const char *name;
};
const Gs1Identifier GS1_IDENTIFIERS[] = {
    {"00", 18, Gs1Type::CHECKED, "sscc"},
    {"01", 14, Gs1Type::CHECKED, "gtin"},
    {"02", 14, Gs1Type::CHECKED, "content_gtin"},
    {"10", 0, Gs1Type::TEXT, "batch"},
    {"11", 6, Gs1Type::DATE, "production_date"},
    {"12", 6, Gs1Type::DATE, "due_date"},
    {"13", 6, Gs1Type::DATE, "packaging_date"},
    {"15", 6, Gs1Type::DATE, "best_before"},
    {"16", 6, Gs1Type::DATE, "sell_by"},
    {"17", 6, Gs1Type::DATE, "expiry"},
    {"20", 2, Gs1Type::DIGITS, "variant"},
    {"21", 0, Gs1Type::TEXT, "serial"},
    {"22", 0, Gs1Type::TEXT, "consumer_variant"},
    {"30", 0, Gs1Type::DIGITS, "count"},
    {"37", 0, Gs1Type::DIGITS, "content_count"},
    {"240", 0, Gs1Type::TEXT, "additional_id"},
    {"241", 0, Gs1Type::TEXT, "customer_part"},
    {"250", 0, Gs1Type::TEXT, "secondary_serial"},
    {"310", 6, Gs1Type::DECIMAL, "net_weight_kg"},
    {"320", 6, Gs1Type::DECIMAL, "net_weight_lb"},
    {"330", 6, Gs1Type::DECIMAL, "gross_weight_kg"},
    {"340", 6, Gs1Type::DECIMAL, "gross_weight_lb"},
    {"390", 0, Gs1Type::DECIMAL, "amount"},
    {"391", 0, Gs1Type::CURRENCY, "amount"},
    {"392", 0, Gs1Type::DECIMAL, "price"},
    {"393", 0, Gs1Type::CURRENCY, "price"},
    {"400", 0, Gs1Type::TEXT, "order_number"},
    {"401", 0, Gs1Type::TEXT, "consignment"},
    {"402", 17, Gs1Type::DIGITS, "shipment"},
    {"410", 13, Gs1Type::CHECKED, "ship_to"},
    {"411", 13, Gs1Type::CHECKED, "bill_to"},
    {"412", 13, Gs1Type::CHECKED, "purchased_from"},
    {"414", 13, Gs1Type::CHECKED, "location"},
    {"415", 13, Gs1Type::CHECKED, "pay_to"},
    {"420", 0, Gs1Type::TEXT, "postal_code"},
    {"421", 0, Gs1Type::TEXT, "country_and_postal_code"},
    {"710", 0, Gs1Type::TEXT, "german_medicine_number"},
    {"711", 0, Gs1Type::TEXT, "french_medicine_number"},
    {"712", 0, Gs1Type::TEXT, "spanish_medicine_number"},
    {"8004", 0, Gs1Type::TEXT, "asset"},
    {"8008", 0, Gs1Type::DIGITS, "production_time"},
    {"8012", 0, Gs1Type::TEXT, "software_version"},
    {"8020", 0, Gs1Type::TEXT, "payment_reference"},
    {"8200", 0, Gs1Type::TEXT, "url"},
};

// False when the payload holds an identifier that is not in the list, or a value that breaks
// its rule: a guess at the rest would put digits in the wrong fields.
bool ReadGs1(const std::string &payload, int this_year, Fields &fields) {
	const char separator = '\x1d';
	size_t at = payload.empty() || payload[0] != separator ? 0 : 1;
	while (at < payload.size()) {
		const auto known =
		    std::find_if(std::begin(GS1_IDENTIFIERS), std::end(GS1_IDENTIFIERS), [&](const Gs1Identifier &id) {
			    return payload.compare(at, std::string(id.code).size(), id.code) == 0;
		    });
		if (known == std::end(GS1_IDENTIFIERS)) {
			return false;
		}
		at += std::string(known->code).size();
		size_t decimals = 0;
		if (known->type == Gs1Type::DECIMAL || known->type == Gs1Type::CURRENCY) {
			if (at >= payload.size() || payload[at] < '0' || payload[at] > '9') {
				return false;
			}
			decimals = payload[at++] - '0';
		}
		const size_t end = std::min(payload.find(separator, at), payload.size());
		std::string value = payload.substr(at, known->length ? std::min(known->length, end - at) : end - at);
		at += value.size();
		at += at < payload.size() && payload[at] == separator;
		if (value.empty() || (known->length && value.size() != known->length) ||
		    (known->type != Gs1Type::TEXT && !AllDigits(value)) ||
		    (known->type == Gs1Type::CHECKED && !CheckDigitFits(value))) {
			return false;
		}
		if (known->type == Gs1Type::DATE) {
			value = Gs1Date(value, this_year);
			if (value.empty()) {
				return false;
			}
		} else if (known->type == Gs1Type::CURRENCY) {
			if (value.size() < 4) {
				return false;
			}
			Add(fields, "currency_number", value.substr(0, 3));
			value = WithPoint(value.substr(3), decimals);
		} else if (known->type == Gs1Type::DECIMAL) {
			value = WithPoint(value, decimals);
		}
		Add(fields, known->name, value);
	}
	return !fields.empty();
}

// Vision names the kind of code; the number of a retail code checks itself.
bool ReadRetail(const std::string &payload, const std::string &symbology, Fields &fields) {
	const bool is_case = payload.size() == 14 && (symbology == "ITF14" || StartsWith(symbology, "I2of5"));
	if (!is_case && symbology != "EAN13" && symbology != "EAN8" && symbology != "UPCE") {
		return false;
	}
	if (symbology == "UPCE" ? !AllDigits(payload) : !CheckDigitFits(payload)) {
		return false;
	}
	Add(fields, "gtin", payload);
	if (payload.size() == 13 && (StartsWith(payload, "978") || StartsWith(payload, "979"))) {
		Add(fields, "isbn", payload);
	}
	return true;
}

// KEY:value;KEY:value;; with a backslash before a sign that is meant as such.
std::vector<std::pair<std::string, std::string>> Semicolons(const std::string &text) {
	std::vector<std::pair<std::string, std::string>> pairs;
	std::string key, value;
	bool in_value = false;
	for (size_t i = text.find(':') + 1; i <= text.size(); i++) {
		if (i == text.size() || text[i] == ';') {
			if (in_value) {
				pairs.emplace_back(Upper(key), value);
			}
			key.clear();
			value.clear();
			in_value = false;
		} else if (text[i] == ':' && !in_value) {
			in_value = true;
		} else {
			i += text[i] == '\\' && i + 1 < text.size();
			(in_value ? value : key) += text[i];
		}
	}
	return pairs;
}

void AddNamed(Fields &fields, const std::vector<std::pair<std::string, std::string>> &pairs,
              const std::vector<std::pair<std::string, std::string>> &names) {
	for (const auto &pair : pairs) {
		for (const auto &name : names) {
			if (pair.first == name.first) {
				Add(fields, name.second, pair.second);
			}
		}
	}
}

// The properties of a vCard or iCalendar text: folded lines joined, parameters left out.
std::vector<std::pair<std::string, std::string>> CardLines(const std::string &text) {
	std::vector<std::string> lines;
	for (const auto &line : Lines(text)) {
		if (!lines.empty() && !line.empty() && (line[0] == ' ' || line[0] == '\t')) {
			lines.back() += line.substr(1);
		} else {
			lines.push_back(line);
		}
	}
	std::vector<std::pair<std::string, std::string>> pairs;
	for (const auto &line : lines) {
		const size_t colon = line.find(':');
		if (colon == std::string::npos) {
			continue;
		}
		std::string name = Upper(line.substr(0, std::min(colon, line.find(';'))));
		name = name.substr(name.find('.') == std::string::npos ? 0 : name.find('.') + 1); // item1.TEL
		std::string value;
		for (size_t i = colon + 1; i < line.size(); i++) {
			if (line[i] == '\\' && i + 1 < line.size()) {
				i++;
				value += line[i] == 'n' || line[i] == 'N' ? '\n' : line[i];
			} else if (line[i] == ';') { // the parts of an address, some of them empty
				value += value.empty() || value.back() == ' ' ? "" : ", ";
			} else {
				value += line[i];
			}
		}
		while (!value.empty() && (value.back() == ' ' || value.back() == ',')) {
			value.pop_back();
		}
		pairs.emplace_back(name, value);
	}
	return pairs;
}

// Payment codes. EPC069-12 (girocode) and the Swiss QR-bill name their lines by position.
bool ReadPayment(const std::string &payload, Fields &fields) {
	const auto lines = Lines(payload);
	auto line = [&](size_t number) {
		return number < lines.size() ? lines[number] : std::string();
	};
	if (line(0) == "BCD" && line(3) == "SCT") {
		Add(fields, "bic", line(4));
		Add(fields, "name", line(5));
		Add(fields, "iban", line(6));
		if (line(7).size() > 3) {
			Add(fields, "currency", line(7).substr(0, 3));
			Add(fields, "amount", line(7).substr(3));
		}
		Add(fields, "purpose", line(8));
		Add(fields, "reference", line(9));
		Add(fields, "message", line(10));
		return !line(6).empty();
	}
	if (line(0) == "SPC" && lines.size() >= 30) {
		Add(fields, "iban", line(3));
		Add(fields, "name", line(5));
		Add(fields, "amount", line(18));
		Add(fields, "currency", line(19));
		Add(fields, "payer", line(21));
		Add(fields, "reference", line(28));
		Add(fields, "message", line(29));
		return !line(3).empty();
	}
	if (StartsWith(payload, "upi://pay")) {
		for (const auto &name : Fields {{"pa", "account"},
		                                {"pn", "name"},
		                                {"am", "amount"},
		                                {"cu", "currency"},
		                                {"tr", "reference"},
		                                {"tn", "message"}}) {
			Add(fields, name.second, QueryValue(payload, name.first));
		}
		return !fields.empty();
	}
	return false;
}

} // namespace

BarcodeContent ReadBarcodeContent(const std::string &payload, const std::string &symbology, bool gs1, int this_year) {
	BarcodeContent content;
	Fields &fields = content.fields;
	auto is = [&](const char *kind) {
		content.kind = kind;
		return content;
	};
	if (gs1 ? ReadGs1(payload, this_year, fields) : ReadRetail(payload, symbology, fields)) {
		return is("product");
	}
	fields.clear();
	if (ReadPayment(payload, fields)) {
		return is("payment");
	}
	fields.clear();
	if (StartsWith(payload, "http://") || StartsWith(payload, "https://")) {
		Add(fields, "url", payload);
		return is("link");
	}
	if (StartsWith(payload, "WIFI:")) {
		AddNamed(fields, Semicolons(payload), {{"S", "network"}, {"T", "security"}, {"P", "password"}});
		return is("wifi");
	}
	if (StartsWith(payload, "BEGIN:VCARD")) {
		AddNamed(fields, CardLines(payload),
		         {{"FN", "name"},
		          {"ORG", "organization"},
		          {"TITLE", "title"},
		          {"TEL", "phone"},
		          {"EMAIL", "email"},
		          {"ADR", "address"},
		          {"URL", "url"}});
		return is("contact");
	}
	if (StartsWith(payload, "MECARD:")) {
		AddNamed(fields, Semicolons(payload),
		         {{"N", "name"},
		          {"ORG", "organization"},
		          {"TEL", "phone"},
		          {"EMAIL", "email"},
		          {"ADR", "address"},
		          {"URL", "url"}});
		return is("contact");
	}
	if (StartsWith(payload, "BEGIN:VEVENT") || StartsWith(payload, "BEGIN:VCALENDAR")) {
		AddNamed(fields, CardLines(payload),
		         {{"SUMMARY", "title"}, {"DTSTART", "start"}, {"DTEND", "end"}, {"LOCATION", "location"}});
		return is("event");
	}
	if (StartsWith(payload, "mailto:")) {
		Add(fields, "email", Address(payload));
		Add(fields, "subject", QueryValue(payload, "subject"));
		Add(fields, "body", QueryValue(payload, "body"));
		return is("email");
	}
	if (StartsWith(payload, "tel:")) {
		Add(fields, "phone", Address(payload));
		return is("phone");
	}
	if (StartsWith(payload, "sms:") || StartsWith(payload, "smsto:")) {
		const std::string rest = Address(payload);
		const size_t colon = rest.find(':');
		Add(fields, "phone", rest.substr(0, colon));
		Add(fields, "body", colon == std::string::npos ? QueryValue(payload, "body") : rest.substr(colon + 1));
		return is("sms");
	}
	if (StartsWith(payload, "geo:")) {
		const std::string place = Address(payload);
		const size_t comma = place.find(',');
		if (comma != std::string::npos) {
			Add(fields, "latitude", place.substr(0, comma));
			Add(fields, "longitude", place.substr(comma + 1, place.find_first_of(",;", comma + 1) - comma - 1));
			return is("location");
		}
	}
	return content;
}

} // namespace pdf_ocr
