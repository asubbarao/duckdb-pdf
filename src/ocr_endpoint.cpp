// A vision model behind an HTTP endpoint as an OCR backend.
#include "ocr_endpoint.hpp"
#include "chat_reply.hpp"

#include "duckdb/common/http_util.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {
namespace pdf {

// A small computer can take minutes for a dense page, and pages wait for each other.
static constexpr uint64_t ENDPOINT_TIMEOUT_SECONDS = 1800;

std::function<std::string(const std::string &png)> OcrThroughEndpoint(ClientContext &context, const PdfOptions &opt) {
	const string url = opt.ocr_endpoint, function = opt.function;
	if (!Settings::Get<EnableExternalAccessSetting>(DBConfig::GetConfig(context))) {
		throw PermissionException("%s: ocr_endpoint needs enable_external_access", function);
	}
	string prompt, settings;
	for (auto &entry : opt.ocr_vars) {
		if (entry.first == "prompt") {
			prompt = entry.second;
		} else if (entry.first == "model") {
			settings += ", \"model\": " + pdf_ocr::JsonText(entry.second);
		} else if (entry.first == "max_tokens") {
			settings += ", \"max_tokens\": " + to_string(Value(entry.second).GetValue<uint32_t>());
		} else if (StringUtil::Lower(opt.ocr_backend) == "external") {
			throw InvalidInputException(
			    "%s: unknown ocr_vars key '%s' (an endpoint takes prompt, model and max_tokens)", function,
			    entry.first);
		}
	}
	const string start = string("{\"temperature\": 0, \"seed\": 0, \"stream\": false") + settings +
	                     ", \"messages\": [{\"role\": \"user\", \"content\": [" +
	                     (prompt.empty() ? "" : "{\"type\": \"text\", \"text\": " + pdf_ocr::JsonText(prompt) + "}, ") +
	                     "{\"type\": \"image_url\", \"image_url\": {\"url\": \"data:image/png;base64,";
	return [&context, url, function, start](const std::string &png) {
		const string body =
		    start + Blob::ToBase64(string_t(png.data(), static_cast<uint32_t>(png.size()))) + "\"}}]}]}";
		ExtensionHelper::TryAutoLoadExtension(context, "httpfs");
		auto &db = DatabaseInstance::GetDatabase(context);
		auto &http = HTTPUtil::Get(db);
		auto params = http.InitializeParameters(context, url);
		params->timeout = ENDPOINT_TIMEOUT_SECONDS;
		params->retries = 0;
		HTTPHeaders headers(db);
		headers.Insert("Content-Type", "application/json");
		PostRequestInfo post(url, headers, *params, const_data_ptr_cast(body.data()), body.size());
		post.try_request = true;
		unique_ptr<HTTPResponse> response;
		try {
			response = http.Request(post);
		} catch (const NotImplementedException &) {
			throw InvalidInputException("%s: ocr_endpoint needs the httpfs extension: INSTALL httpfs; LOAD httpfs;",
			                            function);
		}
		const string reply = !response ? string() : post.buffer_out.empty() ? response->body : post.buffer_out;
		if (!response || !response->Success()) {
			throw IOException("%s: ocr_endpoint '%s' did not read the page: %s %s", function, url,
			                  response ? response->GetError() : string("no response"), reply.substr(0, 300));
		}
		bool is_cut = false;
		string text;
		try {
			text = pdf_ocr::TextOfChatReply(reply, is_cut);
		} catch (const std::runtime_error &e) {
			throw IOException("%s: ocr_endpoint '%s': %s", function, url, string(e.what()));
		}
		if (is_cut) {
			throw IOException("%s: ocr_endpoint '%s' ran out of tokens before the end of the page; raise max_tokens in "
			                  "ocr_vars, or the context of the server",
			                  function, url);
		}
		return text;
	};
}

} // namespace pdf
} // namespace duckdb
