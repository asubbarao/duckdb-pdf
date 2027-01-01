// The JSON of ocr_endpoint (src/chat_reply.cpp).
#include "chat_reply.hpp"

#include <iostream>
#include <stdexcept>

static int failures = 0;

static void Expect(const std::string &what, const std::string &got, const std::string &wanted) {
	if (got != wanted) {
		std::cerr << "FAIL: " << what << "\n  got    " << got << "\n  wanted " << wanted << "\n";
		failures++;
	}
}

static std::string Read(const std::string &reply, bool wanted_cut = false) {
	bool is_cut = !wanted_cut;
	try {
		const auto text = pdf_ocr::TextOfChatReply(reply, is_cut);
		return is_cut == wanted_cut ? text : "is_cut is wrong: " + text;
	} catch (const std::runtime_error &) {
		return "ERROR";
	}
}

int main() {
	Expect("a request", pdf_ocr::JsonText("say \"a\\b\"\n\xC3\xA9"), "\"say \\\"a\\\\b\\\"\\u000a\xC3\xA9\"");
	Expect(
	    "a reply",
	    Read(
	        R"({"choices":[{"finish_reason":"stop","index":0,"message":{"role":"assistant","content":"Total\n\t\"$5\" \u00e9 \ud83d\ude00 \/"}}],"usage":{}})"),
	    "Total\n\t\"$5\" \xC3\xA9 \xF0\x9F\x98\x80 /");
	Expect(
	    "another order, and thoughts before the answer",
	    Read(
	        R"({"id":"x", "choices" : [ {"message" : {"reasoning_content":"hm", "content" : "a"}, "finish_reason" : "stop"} ]})"),
	    "a");
	Expect(
	    "a page that shows such a key",
	    Read(
	        R"({"choices":[{"message":{"content":"{\"content\": \"b\"} \"finish_reason\": \"length\""},"finish_reason":"stop"}]})"),
	    "{\"content\": \"b\"} \"finish_reason\": \"length\"");
	Expect("a page that was cut",
	       Read(R"({"choices":[{"finish_reason":"length","message":{"content":"half"}}]})", true), "half");
	Expect("an empty page", Read(R"({"choices":[{"finish_reason":"stop","message":{"content":""}}]})"), "");
	Expect("no text", Read(R"({"choices":[{"message":{"content":null}}]})"), "ERROR");
	Expect("an error", Read(R"({"error":{"message":"no such model"}})"), "ERROR");
	Expect("no JSON", Read("not found"), "ERROR");
	Expect("a reply that breaks off", Read(R"({"choices":[{"message":{"content":"abc\)"), "ERROR");
	if (failures == 0) {
		std::cout << "PASS: the JSON of ocr_endpoint\n";
	}
	return failures > 0;
}
