// What the payload of a barcode says (src/barcode_content.cpp). Needs no Vision, so it runs on
// every platform; test/sql/image_barcodes_vision.test reads real pictures.
#include "barcode_content.hpp"

#include <iostream>

static int failures = 0;

static void Expect(const std::string &payload, const std::string &symbology, bool gs1, const std::string &wanted) {
	const auto content = pdf_ocr::ReadBarcodeContent(payload, symbology, gs1, 2026);
	std::string got = content.kind;
	for (const auto &field : content.fields) {
		got += " | " + field.first + "=" + field.second;
	}
	if (got != wanted) {
		std::cerr << "FAIL: " << payload << "\n  got    " << got << "\n  wanted " << wanted << "\n";
		failures++;
	}
}

int main() {
	// A medical device: GTIN, expiry, batch and serial number.
	Expect("01095060001343521727123110LOT42A\x1d"
	       "21SN-0099",
	       "DataMatrix", true, "product | gtin=09506000134352 | expiry=2027-12-31 | batch=LOT42A | serial=SN-0099");
	// A day of 00 is the end of the month, also in a leap year. Years are near this one.
	Expect("17280200", "Code128", true, "product | expiry=2028-02-29");
	Expect("11770401", "Code128", true, "product | production_date=1977-04-01");
	Expect("11760401", "Code128", true, "product | production_date=2076-04-01");
	Expect("3102000750", "Code128", true, "product | net_weight_kg=7.50");
	Expect("3922001299", "Code128", true, "product | price=12.99");
	Expect("3932840999", "Code128", true, "product | currency_number=840 | price=9.99");
	Expect("3920007", "Code128", true, "product | price=7");
	// Not guessed at: a wrong check digit, an unknown identifier, a month 13, a value cut short.
	Expect("0109506000134353", "DataMatrix", true, "text");
	Expect("9912", "DataMatrix", true, "text");
	Expect("17271301", "DataMatrix", true, "text");
	Expect("010950600013", "DataMatrix", true, "text");
	Expect("", "QR", true, "text");
	Expect("392", "QR", true, "text");
	// Retail codes.
	Expect("4006381333931", "EAN13", false, "product | gtin=4006381333931");
	Expect("9780306406157", "EAN13", false, "product | gtin=9780306406157 | isbn=9780306406157");
	Expect("09506000134352", "I2of5", false, "product | gtin=09506000134352");
	Expect("09506000134352", "Code128", false, "text");
	// Payments.
	Expect("BCD\n002\n1\nSCT\nBFSWDE33BER\nWikimedia\nDE33100205000001194700\nEUR12.50\n\n\nInvoice 2026-117", "QR",
	       false,
	       "payment | bic=BFSWDE33BER | name=Wikimedia | iban=DE33100205000001194700 | currency=EUR | amount=12.50 | "
	       "message=Invoice 2026-117");
	Expect("SPC\r\n0200\r\n1\r\nCH4431999123000889012\r\nS\r\nMax Muster "
	       "AG\r\nWeg\r\n1\r\n8000\r\nBern\r\nCH\r\n\r\n\r\n\r\n\r"
	       "\n\r\n\r\n\r\n1949.75\r\nCHF\r\nS\r\nAnn Example\r\nWeg\r\n2\r\n8000\r\nBern\r\nCH\r\nQRR\r\n"
	       "210000000003139471430009017\r\nOrder 15\r\nEPD",
	       "QR", false,
	       "payment | iban=CH4431999123000889012 | name=Max Muster AG | amount=1949.75 | currency=CHF | payer=Ann "
	       "Example | "
	       "reference=210000000003139471430009017 | message=Order 15");
	Expect("upi://pay?pa=shop@bank&pn=Tea%20Shop&am=40.00&cu=INR", "QR", false,
	       "payment | account=shop@bank | name=Tea Shop | amount=40.00 | currency=INR");
	// Links, people and places.
	Expect("https://example.com/a?b=1", "QR", false, "link | url=https://example.com/a?b=1");
	Expect("WIFI:T:WPA;S:Front\\;Desk;P:a\\:b;;", "QR", false,
	       "wifi | security=WPA | network=Front;Desk | password=a:b");
	Expect("BEGIN:VCARD\r\nFN:Ann Example\r\nORG:Example Ltd\r\nTEL;TYPE=WORK:+1 555 0100\r\nTEL:+1 555 0101\r\n"
	       "ADR:;;1 Long\r\n  Road;Town;;12345;\r\nEND:VCARD",
	       "QR", false,
	       "contact | name=Ann Example | organization=Example Ltd | phone=+1 555 0100 | phone_2=+1 555 0101 | "
	       "address=1 Long "
	       "Road, Town, 12345");
	Expect("MECARD:N:Example,Ann;TEL:5550100;;", "QR", false, "contact | name=Example,Ann | phone=5550100");
	Expect("BEGIN:VEVENT\nSUMMARY:Hearing\nDTSTART:20270301T090000Z\nEND:VEVENT", "QR", false,
	       "event | title=Hearing | start=20270301T090000Z");
	Expect("mailto:a@example.com?subject=Claim%207", "QR", false, "email | email=a@example.com | subject=Claim 7");
	Expect("tel:+15550100", "QR", false, "phone | phone=+15550100");
	Expect("SMSTO:5550100:yes", "QR", false, "sms | phone=5550100 | body=yes");
	Expect("geo:40.7,-74.0,12", "QR", false, "location | latitude=40.7 | longitude=-74.0");
	Expect("WIFI:", "QR", false, "wifi");
	Expect("ticket 42", "Aztec", false, "text");
	if (failures == 0) {
		std::cout << "PASS: what the payload of a barcode says\n";
	}
	return failures > 0;
}
