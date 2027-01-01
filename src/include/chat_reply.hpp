// The few things of JSON that a chat with a vision model needs. Plain std types.
#pragma once

#include <string>

namespace pdf_ocr {

// UTF-8 text as a JSON string, with its quotes.
std::string JsonText(const std::string &text);

// The text of a reply in OpenAI's chat format. `is_cut` says that the model ran out of tokens.
// Throws std::runtime_error when there is none.
std::string TextOfChatReply(const std::string &reply, bool &is_cut);

} // namespace pdf_ocr
