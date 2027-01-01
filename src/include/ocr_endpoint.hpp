// A vision model behind an HTTP endpoint as an OCR backend: ocr_backend := 'external' with
// ocr_endpoint := 'http://127.0.0.1:8080/v1/chat/completions', such as a local llama-server.
#pragma once

#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

// Takes the PNG of a page and returns what the model reads in it. The request has OpenAI's chat format,
// which local servers share, with temperature 0. ocr_vars can hold prompt, model and max_tokens. Throws
// when the server cannot be reached, refuses, or stops before the end of the page.
std::function<std::string(const std::string &png)> OcrThroughEndpoint(ClientContext &context, const PdfOptions &opt);

} // namespace pdf
} // namespace duckdb
