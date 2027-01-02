//===--------------------------------------------------------------------===//
// vision_ocr.mm — Apple Vision implementation (macOS only, compiled with ARC).
// See vision_ocr.hpp for the contract. No duckdb, poppler or tesseract
// headers here.
//
// Nothing throws inside an @autoreleasepool or while a CGImage is held:
// ReadOnce and DetectBarcodes report failure as a message and the
// public functions throw after releasing everything.
//===--------------------------------------------------------------------===//
#include "vision_ocr.hpp"
#include "vision_helper.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pdf_ocr {
namespace {

std::string FromNSString(NSString *s) {
	const char *utf8 = s ? [s UTF8String] : nullptr;
	return utf8 ? std::string(utf8) : std::string();
}

// Tesseract language codes -> Vision BCP-47 identifiers.
const std::map<std::string, std::string> &TesseractToVision() {
	static const std::map<std::string, std::string> table = {
	    {"eng", "en-US"}, {"fra", "fr-FR"}, {"ita", "it-IT"}, {"deu", "de-DE"}, {"spa", "es-ES"},
	    {"por", "pt-BR"}, {"chi_sim", "zh-Hans"}, {"chi_tra", "zh-Hant"}, {"jpn", "ja-JP"}, {"kor", "ko-KR"},
	    {"rus", "ru-RU"}, {"ukr", "uk-UA"}, {"tha", "th-TH"}, {"vie", "vi-VT"}, {"ara", "ar-SA"},
	    {"tur", "tr-TR"}, {"ind", "id-ID"}, {"ces", "cs-CZ"}, {"dan", "da-DK"}, {"nld", "nl-NL"},
	    {"nor", "no-NO"}, {"nob", "nb-NO"}, {"nno", "nn-NO"}, {"msa", "ms-MY"}, {"pol", "pl-PL"},
	    {"ron", "ro-RO"}, {"swe", "sv-SE"},
	};
	return table;
}

struct Token {
	std::string text;
	CGRect box; // normalized, origin bottom-left
};

struct Line {
	std::string text;
	double confidence = 0;            // 0..1
	double along_x = 1, along_y = 0; // the way it runs, normalized like the boxes
	CGRect box = CGRectNull;
	std::vector<Token> tokens;
};

NSArray<NSString *> *SupportedLanguages(VNRecognizeTextRequest *request) API_AVAILABLE(macos(10.15)) {
	NSError *error = nil;
	NSArray<NSString *> *supported = nil;
	if (@available(macOS 12.0, *)) {
		supported = [request supportedRecognitionLanguagesAndReturnError:&error];
	} else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		supported = [VNRecognizeTextRequest supportedRecognitionLanguagesForTextRecognitionLevel:request.recognitionLevel
		                                                                                revision:request.revision
		                                                                                   error:&error];
#pragma clang diagnostic pop
	}
	return supported ? supported : @[];
}

// "eng+fra" -> @[@"en-US", @"fr-FR"]; BCP-47 names pass through. Every entry
// must be one Vision supports. '~name' (Tesseract's exclusion) is skipped.
// Returns nil and sets `error` when a language is unsupported.
NSArray<NSString *> *VisionLanguages(VNRecognizeTextRequest *request, const std::string &language, std::string &error)
    API_AVAILABLE(macos(10.15)) {
	NSArray<NSString *> *supported = SupportedLanguages(request);
	NSMutableArray<NSString *> *out = [NSMutableArray array];
	const std::string spec = language.empty() ? "eng" : language;
	size_t start = 0;
	while (start <= spec.size()) {
		size_t end = spec.find('+', start);
		if (end == std::string::npos) {
			end = spec.size();
		}
		const std::string name = spec.substr(start, end - start);
		start = end + 1;
		if (name.empty() || name[0] == '~') {
			continue;
		}
		auto mapped = TesseractToVision().find(name);
		const std::string wanted = mapped == TesseractToVision().end() ? name : mapped->second;
		NSString *candidate = [NSString stringWithUTF8String:wanted.c_str()];
		NSString *match = nil;
		for (NSString *s in supported) {
			if ([s caseInsensitiveCompare:candidate] == NSOrderedSame) {
				match = s;
				break;
			}
		}
		if (!match) {
			error = "language '" + name + "' is not supported by Vision on this system; supported: " +
			        FromNSString([supported componentsJoinedByString:@", "]);
			return nil;
		}
		[out addObject:match];
	}
	if (out.count == 0) {
		error = "no language selected in '" + language + "'";
		return nil;
	}
	return out;
}

// Vision request settings, from Options::vars (the same MAP that carries
// Tesseract variables). Unknown keys are errors: unlike Tesseract's
// SetVariable, there is no long tail of engine variables to pass through.
struct Settings {
	bool fast = false;
	bool language_correction = true;
	double minimum_text_height = 0;
	std::vector<std::string> custom_words;
};

bool ParseBool(const std::string &value, bool &out) {
	if (value == "true" || value == "1") {
		out = true;
		return true;
	}
	if (value == "false" || value == "0") {
		out = false;
		return true;
	}
	return false;
}

// Returns an error message, or an empty string when every key is valid.
std::string ParseSettings(const Options &opt, Settings &settings) {
	for (auto &kv : opt.vars) {
		const std::string &key = kv.first;
		const std::string &value = kv.second;
		if (key == "recognition_level") {
			if (value != "accurate" && value != "fast") {
				return "recognition_level must be 'accurate' or 'fast' (got '" + value + "')";
			}
			settings.fast = value == "fast";
		} else if (key == "language_correction") {
			if (!ParseBool(value, settings.language_correction)) {
				return "language_correction must be true or false (got '" + value + "')";
			}
		} else if (key == "minimum_text_height") {
			char *end = nullptr;
			settings.minimum_text_height = std::strtod(value.c_str(), &end);
			if (value.empty() || *end != '\0' || settings.minimum_text_height < 0 || settings.minimum_text_height > 1) {
				return "minimum_text_height must be a fraction of the image height from 0 to 1 (got '" + value + "')";
			}
		} else if (key == "custom_words") {
			size_t start = 0;
			while (start <= value.size()) {
				size_t end = value.find(',', start);
				if (end == std::string::npos) {
					end = value.size();
				}
				std::string word = value.substr(start, end - start);
				start = end + 1;
				const size_t first = word.find_first_not_of(' ');
				if (first != std::string::npos) {
					settings.custom_words.push_back(word.substr(first, word.find_last_not_of(' ') - first + 1));
				}
			}
		} else {
			return "unknown ocr_vars key '" + key +
			       "' (Vision accepts recognition_level, language_correction, minimum_text_height, custom_words)";
		}
	}
	return std::string();
}

NSData *EncodeTiff(CGImageRef image) {
	NSMutableData *encoded = [NSMutableData data];
	CGImageDestinationRef destination =
	    CGImageDestinationCreateWithData((__bridge CFMutableDataRef)encoded, CFSTR("public.tiff"), 1, nullptr);
	bool written = false;
	if (destination) {
		CGImageDestinationAddImage(destination, image, nullptr);
		written = CGImageDestinationFinalize(destination);
		CFRelease(destination);
	}
	return written ? encoded : nil;
}

// Where the helper process sees text; none when it fails.
std::vector<CGRect> PlacesInHelper(CGImageRef image) {
	std::vector<CGRect> places;
	std::string error;
	NSData *encoded = EncodeTiff(image);
	NSArray *found = encoded ? RecognizeInVisionHelper(encoded, @{@"places" : @YES}, error) : nil;
	for (NSArray *box in found) {
		places.push_back(CGRectMake([box[0] doubleValue], [box[1] doubleValue], [box[2] doubleValue],
		                            [box[3] doubleValue]));
	}
	return places;
}

// The accurate request, performed by the helper process.
std::string RecognizeLinesInHelper(CGImageRef image, CGImagePropertyOrientation orientation,
                                   VNRecognizeTextRequest *request, bool detect_language, std::vector<Line> &lines)
    API_AVAILABLE(macos(10.15)) {
	NSData *encoded = EncodeTiff(image);
	if (!encoded) {
		return "recognition failed: could not hand the image to the helper process";
	}
	NSMutableDictionary *query = [@{
		@"correction" : @(request.usesLanguageCorrection),
		@"height" : @(request.minimumTextHeight),
		@"orientation" : @(orientation),
	} mutableCopy];
	if (request.customWords.count > 0) {
		query[@"words"] = request.customWords;
	}
	if (!detect_language) {
		query[@"languages"] = request.recognitionLanguages;
	}
	std::string error;
	NSArray<NSDictionary *> *found = RecognizeInVisionHelper(encoded, query, error);
	if (!found) {
		return "recognition failed: " + error;
	}
	for (NSDictionary *entry in found) {
		Line line;
		line.text = FromNSString(entry[@"text"]);
		line.confidence = [entry[@"confidence"] doubleValue];
		line.along_x = [entry[@"along"][0] doubleValue];
		line.along_y = [entry[@"along"][1] doubleValue];
		for (NSArray *token in entry[@"tokens"]) {
			line.tokens.push_back({FromNSString(token[0]), CGRectMake([token[1] doubleValue], [token[2] doubleValue],
			                                                          [token[3] doubleValue], [token[4] doubleValue])});
			line.box = CGRectUnion(line.box, line.tokens.back().box);
		}
		lines.push_back(std::move(line));
	}
	return std::string();
}

// Vision does the requests of one kind one after the other, whatever number it is given, and released
// versions hung with six threads waiting for the text recognizer. So each kind gets one at a time.
// Vision can also wait without an end for a part of macOS that is busy or has died, and then keeps the
// thread that asked. So it is asked on a thread of its own, and given up after this time; the helper
// process, which can be stopped, reads the page instead, and the later ones until Vision answers.
constexpr int64_t LONGEST_WAIT_SECONDS = 20;
// What is still asked of a Vision that hung, such as a page that was already waiting.
constexpr int64_t LONGEST_WAIT_SECONDS_WHEN_STUCK = 5;
// For a part of a page that other readings have too.
constexpr int64_t LONGEST_WAIT_SECONDS_FOR_PART = 10;
std::atomic<bool> vision_is_stuck {false};
std::mutex reading, finding_text, finding_barcodes;

// Performs the request, when it is its turn. Returns an error message, or an empty string on success.
std::string PerformInTime(VNImageRequestHandler *handler, VNRequest *request, std::mutex &one_of_its_kind,
                          int64_t longest = LONGEST_WAIT_SECONDS) {
	const std::lock_guard<std::mutex> turn(one_of_its_kind);
	const int64_t seconds = vision_is_stuck ? LONGEST_WAIT_SECONDS_WHEN_STUCK : longest;
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block BOOL performed = NO;
	__block NSError *failure = nil;
	const auto is_late = std::make_shared<std::atomic<bool>>(false);
	// The block holds on to the picture, which has its own copy of the pixels.
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
	  NSError *reason = nil;
	  performed = [handler performRequests:@[ request ] error:&reason];
	  failure = reason;
	  dispatch_semaphore_signal(done);
	  if (*is_late) {
		  vision_is_stuck = false; // it was slow, such as on a busy Mac that had to compile the models
	  }
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC)) != 0) {
		*is_late = true;
		vision_is_stuck = true;
		if (dispatch_semaphore_wait(done, DISPATCH_TIME_NOW) == 0) {
			vision_is_stuck = false; // it ended just now
		}
		[request cancel];
		return "Vision gave no answer in " + std::to_string(seconds) + " seconds";
	}
	return performed ? std::string() : "Vision failed: " + FromNSString(failure.localizedDescription);
}

// One recognition pass with the request configured from `opt`. Returns an
// error message, or an empty string on success.
std::string ReadOnce(CGImageRef image, CGImagePropertyOrientation orientation, const Options &opt,
                           bool want_tokens, std::vector<Line> &lines) {
	if (@available(macOS 10.15, *)) {
		Settings settings;
		std::string error = ParseSettings(opt, settings);
		if (!error.empty()) {
			return error;
		}
		@autoreleasepool {
			VNRecognizeTextRequest *request = [[VNRecognizeTextRequest alloc] init];
			// The level comes first: the two levels support different languages.
			request.recognitionLevel =
			    settings.fast ? VNRequestTextRecognitionLevelFast : VNRequestTextRecognitionLevelAccurate;
			request.usesLanguageCorrection = settings.language_correction ? YES : NO;
			request.minimumTextHeight = static_cast<float>(settings.minimum_text_height);
			if (!settings.custom_words.empty()) {
				NSMutableArray<NSString *> *words = [NSMutableArray array];
				for (auto &word : settings.custom_words) {
					[words addObject:[NSString stringWithUTF8String:word.c_str()]];
				}
				request.customWords = words;
			}
			if (opt.language == "auto") {
				if (@available(macOS 13.0, *)) {
					request.automaticallyDetectsLanguage = YES;
				} else {
					return std::string("ocr_language 'auto' requires macOS 13 or later");
				}
			} else {
				NSArray<NSString *> *languages = VisionLanguages(request, opt.language, error);
				if (!languages) {
					return error;
				}
				request.recognitionLanguages = languages;
			}
			// The fast level has no models to compile.
			bool in_helper = false;
			if (@available(macOS 27.0, *)) {
				in_helper = !settings.fast && VisionModelsMissing();
			}
			in_helper = in_helper || (!settings.fast && vision_is_stuck);
			if (!in_helper) {
				VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image
				                                                                    orientation:orientation
				                                                                        options:@{}];
				const std::string failure = PerformInTime(
				    handler, request, reading, opt.one_pass ? LONGEST_WAIT_SECONDS_FOR_PART : LONGEST_WAIT_SECONDS);
				if (!failure.empty()) {
					if (settings.fast || opt.one_pass) {
						return "recognition failed: " + failure;
					}
					in_helper = true;
				}
			}
			if (in_helper) {
				return RecognizeLinesInHelper(image, orientation, request, opt.language == "auto", lines);
			}
			NSCharacterSet *space = [NSCharacterSet whitespaceAndNewlineCharacterSet];
			for (VNRecognizedTextObservation *observation in request.results) {
				VNRecognizedText *top = [[observation topCandidates:1] firstObject];
				if (!top) {
					continue;
				}
				Line line;
				line.text = FromNSString(top.string);
				line.confidence = top.confidence;
				line.box = observation.boundingBox;
				line.along_x = observation.topRight.x - observation.topLeft.x;
				line.along_y = observation.topRight.y - observation.topLeft.y;
				if (want_tokens) {
					NSString *s = top.string;
					const NSUInteger length = s.length;
					NSUInteger i = 0;
					while (i < length) {
						while (i < length && [space characterIsMember:[s characterAtIndex:i]]) {
							i++;
						}
						const NSUInteger begin = i;
						while (i < length && ![space characterIsMember:[s characterAtIndex:i]]) {
							i++;
						}
						if (i == begin) {
							continue;
						}
						const NSRange range = NSMakeRange(begin, i - begin);
						VNRectangleObservation *box = [top boundingBoxForRange:range error:nil];
						line.tokens.push_back(
						    {FromNSString([s substringWithRange:range]), box ? box.boundingBox : observation.boundingBox});
					}
				}
				lines.push_back(std::move(line));
			}
		}
		return error;
	}
	return "requires macOS 10.15 or later";
}

//===--------------------------------------------------------------------===//
// What the accurate level gets wrong on macOS 26 and 27, mended by reading a part of the
// page again. A last line of one word can be missing without a sign, and the last word of a
// line can lose its end to Polish, Romanian or Cyrillic letters that are not there: "$130,081.42" as
// "$130,081.4ąśą" (https://github.com/asubbarao/duckdb-pdf/issues/47). Neither language, language
// correction nor an older revision prevents it, but a cut-out at another size reads well.
//===--------------------------------------------------------------------===//

// The letters that Vision puts where they do not belong: those of Latin Extended-A, as in Polish and
// Czech, some of Romanian and Cyrillic ones. In UTF-8 each has two bytes.
bool IsStrayLetter(unsigned char first, unsigned char second) {
	const unsigned letter = (first & 0x1F) << 6 | (second & 0x3F);
	return (first & 0xE0) == 0xC0 && (second & 0xC0) == 0x80 &&
	       ((letter >= 0x100 && letter < 0x180) || (letter >= 0x218 && letter < 0x21C) ||
	        (letter >= 0x400 && letter < 0x500) || letter == 0xC2 || letter == 0xCE || letter == 0xE2 || letter == 0xEE);
}

// How many bytes at the end of `text` are such letters.
size_t StrayEnding(const std::string &text) {
	size_t ending = 0;
	while (ending + 2 <= text.size() && IsStrayLetter(static_cast<unsigned char>(text[text.size() - ending - 2]),
	                                                  static_cast<unsigned char>(text[text.size() - ending - 1]))) {
		ending += 2;
	}
	return ending;
}

// Whether the page may be in a language with Cyrillic letters.
bool ExpectsCyrillic(const std::string &language) {
	for (const char *name : {"auto", "rus", "ukr", "ru-", "uk-"}) {
		if (language.find(name) != std::string::npos) {
			return true;
		}
	}
	return false;
}

// Such letters after a number, or after its comma.
bool EndsInDigitAndStray(const std::string &word) {
	const size_t ending = StrayEnding(word);
	size_t end = word.size() - ending;
	end -= end >= 2 && (word[end - 1] == ',' || word[end - 1] == '.');
	return ending > 0 && end > 0 && std::isdigit(static_cast<unsigned char>(word[end - 1]));
}

std::string LastWord(const std::string &text) {
	return text.substr(text.find_last_of(' ') + 1);
}

// A part of the picture with some paper around it, `scale` times as large. `part` is in
// normalized units and becomes the part that was cut out. Null when there is nothing to cut.
CGImageRef CreateCutout(CGImageRef image, CGRect &part, double margin, double scale) {
	const double width = CGImageGetWidth(image), height = CGImageGetHeight(image);
	const double paper = margin * std::min(part.size.width * width, part.size.height * height);
	CGRect pixels = CGRectMake(part.origin.x * width, (1.0 - CGRectGetMaxY(part)) * height, part.size.width * width,
	                           part.size.height * height);
	pixels = CGRectIntersection(CGRectIntegral(CGRectInset(pixels, -paper, -paper / 2)), CGRectMake(0, 0, width, height));
	CGImageRef cut = CGRectIsEmpty(pixels) ? nullptr : CGImageCreateWithImageInRect(image, pixels);
	if (!cut) {
		return nullptr;
	}
	part = CGRectMake(pixels.origin.x / width, 1.0 - CGRectGetMaxY(pixels) / height, pixels.size.width / width,
	                  pixels.size.height / height);
	if (scale == 1.0) {
		return cut;
	}
	const size_t wide = std::max<size_t>(1, std::lround(pixels.size.width * scale));
	const size_t high = std::max<size_t>(1, std::lround(pixels.size.height * scale));
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef canvas =
	    CGBitmapContextCreate(nullptr, wide, high, 8, 0, space, static_cast<uint32_t>(kCGImageAlphaNoneSkipLast));
	CGColorSpaceRelease(space);
	CGImageRef scaled = nullptr;
	if (canvas) {
		CGContextSetInterpolationQuality(canvas, kCGInterpolationHigh);
		CGContextDrawImage(canvas, CGRectMake(0, 0, wide, high), cut);
		scaled = CGBitmapContextCreateImage(canvas);
		CGContextRelease(canvas);
	}
	CGImageRelease(cut);
	return scaled;
}

// Reads the part of the picture in `part` again. Boxes come back in units of the whole picture.
std::vector<Line> ReadPart(CGImageRef image, CGRect part, double margin, double scale, const Options &opt) {
	std::vector<Line> lines;
	CGImageRef cut = CreateCutout(image, part, margin, scale);
	if (!cut) {
		return lines;
	}
	const std::string error = ReadOnce(cut, kCGImagePropertyOrientationUp, opt, true, lines);
	CGImageRelease(cut);
	if (!error.empty()) {
		lines.clear();
	}
	auto whole = [&](CGRect &box) {
		box = CGRectMake(part.origin.x + box.origin.x * part.size.width, part.origin.y + box.origin.y * part.size.height,
		                 box.size.width * part.size.width, box.size.height * part.size.height);
	};
	for (auto &line : lines) {
		whole(line.box);
		for (auto &token : line.tokens) {
			whole(token.box);
		}
	}
	return lines;
}

std::string WithoutSpaces(std::string text) {
	text.erase(std::remove(text.begin(), text.end(), ' '), text.end());
	return text;
}

// Whether a word of the text is nothing but such letters, as where a plus sign was read as a letter.
bool HasStrayWord(const std::string &text) {
	size_t from = 0;
	while (from < text.size()) {
		const size_t end = std::min(text.find(' ', from), text.size());
		if (end > from && StrayEnding(text.substr(from, end - from)) == end - from) {
			return true;
		}
		from = end + 1;
	}
	return false;
}

// A line with such letters, and what other readings of it say: of its last word when that ends with
// them, otherwise of the whole line.
struct FalseLetters {
	Line &line;
	bool is_whole;
	std::string word;   // as it was first read
	std::string before; // the line before that word, without spaces
	std::string start;  // what is right in the word: all before those letters, but for the last character
	size_t spaces;      // in the line
	std::map<std::string, int> votes;
	std::map<std::string, std::vector<Token>> tokens; // of whole lines

	FalseLetters(Line &garbled, bool whole)
	    : line(garbled), is_whole(whole), word(whole ? garbled.text : LastWord(garbled.text)) {
		before = WithoutSpaces(line.text.substr(0, line.text.size() - word.size()));
		if (!is_whole) {
			start = word.substr(0, word.size() - StrayEnding(word));
			while (!start.empty() && (static_cast<unsigned char>(start.back()) & 0xC0) == 0x80) {
				start.pop_back();
			}
			start = start.substr(0, start.empty() ? 0 : start.size() - 1);
		}
		spaces = std::count(line.text.begin(), line.text.end(), ' ');
		// After a digit such letters are never right. Elsewhere what was first read counts too: a real
		// "Poznań" is read the same way again.
		if (!EndsInDigitAndStray(word)) {
			votes[word]++;
		}
	}

	// Counts the same line in another reading, which can hold parts of its neighbours too.
	void Count(const std::vector<Line> &reading) {
		for (const auto &other : reading) {
			if (!CGRectContainsPoint(line.box, CGPointMake(CGRectGetMidX(other.box), CGRectGetMidY(other.box)))) {
				continue;
			}
			const std::string squeezed = WithoutSpaces(other.text);
			std::string again;
			if (is_whole) {
				again = other.text;
				tokens[again] = other.tokens;
			} else if (squeezed.size() > before.size() && squeezed.compare(0, before.size(), before) == 0) {
				again = squeezed.substr(before.size());
			} else if (static_cast<size_t>(std::count(other.text.begin(), other.text.end(), ' ')) == spaces) {
				again = LastWord(other.text);
			}
			// The comma of a number is easily taken for a point, and the reverse.
			const bool is_same_start = again.size() > start.size() &&
			                           std::equal(start.begin(), start.end(), again.begin(), [](char a, char b) {
				                           return a == b || ((a == ',' || a == '.') && (b == ',' || b == '.'));
			                           });
			if (is_same_start && !EndsInDigitAndStray(again)) {
				votes[again]++;
			}
		}
	}

	// Takes what at least `least` readings agree on, more than on anything else. With
	// `or_first` a tie goes to one of them, where what was first read cannot be right.
	bool Settle(int least, bool or_first = false) {
		const std::pair<const std::string, int> *best = nullptr;
		int second = 0;
		for (const auto &vote : votes) {
			if (!best || vote.second > best->second) {
				second = best ? best->second : 0;
				best = &vote;
			} else {
				second = std::max(second, vote.second);
			}
		}
		if (!best || best->second < least || (best->second == second && !or_first)) {
			return false;
		}
		line.text = line.text.substr(0, line.text.size() - word.size()) + best->first;
		if (is_whole && best->first != word) {
			line.tokens = tokens[best->first];
		} else if (!is_whole && !line.tokens.empty()) {
			line.tokens.back().text = best->first;
		}
		return true;
	}
};

// Reads the lines again that hold letters Vision adds. Where there are many, as in a table of
// numbers, the whole page at two other sizes settles most of them at once.
void MendEndings(CGImageRef image, const Options &opt, std::vector<Line> &lines) {
	std::vector<FalseLetters> open;
	const bool may_be_cyrillic = ExpectsCyrillic(opt.language);
	for (auto &line : lines) {
		const std::string word = LastWord(line.text);
		const size_t ending = StrayEnding(word);
		const bool is_cyrillic = ending > 0 && (static_cast<unsigned char>(word[word.size() - 2]) & 0xFC) == 0xD0;
		// A page in Russian ends most of its words with Russian letters.
		if (ending > 0 && ending < word.size() && !(may_be_cyrillic && is_cyrillic && !EndsInDigitAndStray(word))) {
			open.emplace_back(line, false);
		} else if (!may_be_cyrillic && HasStrayWord(line.text)) {
			open.emplace_back(line, true);
		}
	}
	const auto count = [&](const std::vector<Line> &reading) {
		std::vector<FalseLetters> left;
		for (auto &ending : open) {
			ending.Count(reading);
			if (!ending.Settle(2)) {
				left.push_back(ending);
			}
		}
		std::vector<FalseLetters>().swap(open);
		for (auto &ending : left) {
			open.push_back(ending);
		}
	};
	for (const double scale : {0.5, 0.7, 0.6}) {
		if (open.size() > 3) {
			count(ReadPart(image, CGRectMake(0, 0, 1, 1), 0, scale, opt));
		}
	}
	// Most are settled by the second cut-out. The limit keeps a page full of them from taking minutes.
	constexpr size_t MOST_CUTOUTS = 40;
	static const double CUTOUTS[][2] = {{0.5, 1.0}, {0.5, 0.5}, {1.0, 1.0}, {0.5, 2.0}, {1.0, 0.5}, {2.0, 1.0}};
	size_t cutouts = 0;
	for (auto &ending : open) {
		bool is_settled = false;
		for (const auto &cutout : CUTOUTS) {
			if (!is_settled && cutouts < MOST_CUTOUTS) {
				cutouts++;
				ending.Count(ReadPart(image, ending.line.box, cutout[1], cutout[0], opt));
				is_settled = ending.Settle(2);
			}
		}
		if (!is_settled && EndsInDigitAndStray(ending.word)) {
			ending.Settle(1, true);
		}
	}
}

// Vision now and then reads a few lines once more as a single slanted one, much taller than the
// others, whose words are mostly theirs. Takes it out.
void DropSlantedDoubles(std::vector<Line> &lines) {
	std::vector<double> heights;
	for (const auto &line : lines) {
		heights.push_back(line.box.size.height);
	}
	if (heights.size() < 5) {
		return;
	}
	std::nth_element(heights.begin(), heights.begin() + static_cast<std::ptrdiff_t>(heights.size() / 2), heights.end());
	const double usual = heights[heights.size() / 2];
	const std::vector<Line> all = lines;
	const auto is_double = [&](const Line &line) {
		std::string covered = " ";
		size_t inside = 0;
		for (const auto &other : all) {
			if (other.box.size.height < 0.7 * line.box.size.height && other.box.size.width > 0.5 * line.box.size.width &&
			    CGRectGetMidY(other.box) > CGRectGetMinY(line.box) && CGRectGetMidY(other.box) < CGRectGetMaxY(line.box) &&
			    CGRectGetMinX(other.box) < CGRectGetMidX(line.box) && CGRectGetMaxX(other.box) > CGRectGetMidX(line.box)) {
				inside++;
				covered += other.text + " ";
			}
		}
		if (line.box.size.height <= 2 * usual || inside < 2) {
			return false;
		}
		// A stamp is slanted and tall too, but its words are its own.
		size_t words = 0, known = 0;
		for (size_t from = 0; from < line.text.size();) {
			const size_t end = std::min(line.text.find(' ', from), line.text.size());
			words++;
			known += covered.find(" " + line.text.substr(from, end - from)) != std::string::npos; // or its start
			from = end + 1;
		}
		return 2 * known >= words;
	};
	lines.erase(std::remove_if(lines.begin(), lines.end(), is_double), lines.end());
}

// Adds the lines that Vision sees on the page but did not read.
void AddMissedLines(CGImageRef image, const Options &opt, std::vector<Line> &lines) API_AVAILABLE(macos(10.15)) {
	size_t upright = 0;
	for (const auto &line : lines) {
		upright += line.along_x > std::fabs(line.along_y);
	}
	if (lines.empty() || 2 * upright <= lines.size()) {
		return; // the finder expects upright text
	}
	std::vector<CGRect> places;
	bool is_found = false;
	if (!vision_is_stuck) {
		VNDetectTextRectanglesRequest *finder = [[VNDetectTextRectanglesRequest alloc] init];
		VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
		is_found = PerformInTime(handler, finder, finding_text).empty();
		for (VNTextObservation *seen in finder.results) {
			places.push_back(seen.boundingBox);
		}
	}
	if (!is_found) {
		places = PlacesInHelper(image);
	}
	size_t tries = 0;
	for (const CGRect box : places) {
		double covered = 0;
		for (const auto &line : lines) {
			const CGRect shared = CGRectIntersection(box, line.box);
			covered += CGRectIsNull(shared) ? 0 : shared.size.width * shared.size.height;
		}
		if (covered >= 0.3 * box.size.width * box.size.height || ++tries > 25) {
			continue;
		}
		for (auto &line : ReadPart(image, box, 1.0, 1.0, opt)) {
			const CGPoint middle = CGPointMake(CGRectGetMidX(line.box), CGRectGetMidY(line.box));
			if (line.confidence < 0.5 || !CGRectContainsPoint(box, middle) ||
			    std::any_of(lines.begin(), lines.end(),
			                [&](const Line &other) { return CGRectContainsPoint(other.box, middle); })) {
				continue;
			}
			// It follows the nearest line above it, or beside it on the left.
			size_t place = 0;
			double nearest = 0;
			for (size_t i = 0; i < lines.size(); i++) {
				const CGRect &other = lines[i].box;
				const double height = line.box.size.height;
				const bool is_beside = std::fabs(CGRectGetMidY(other) - middle.y) < height / 2 &&
				                       CGRectGetMaxX(other) <= CGRectGetMinX(line.box) + height;
				const bool is_above = CGRectGetMidY(other) > middle.y + height / 2 &&
				                      CGRectGetMinX(other) < CGRectGetMaxX(line.box) &&
				                      CGRectGetMaxX(other) > CGRectGetMinX(line.box);
				const double distance = is_beside ? 0 : CGRectGetMidY(other) - middle.y;
				if ((is_beside || is_above) && (place == 0 || distance <= nearest)) {
					place = i + 1;
					nearest = distance;
				}
			}
			lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(place), std::move(line));
		}
	}
}

// Reads a picture and mends what Vision is known to get wrong. Errors as in ReadOnce.
std::string RecognizeLines(CGImageRef image, const Options &opt, bool want_tokens, std::vector<Line> &lines) {
	const std::string error = ReadOnce(image, kCGImagePropertyOrientationUp, opt, want_tokens, lines);
	Settings settings;
	if (!error.empty() || opt.one_pass || !ParseSettings(opt, settings).empty() || settings.fast) {
		return error;
	}
	if (@available(macOS 10.15, *)) {
		@autoreleasepool {
			DropSlantedDoubles(lines);
			MendEndings(image, opt, lines);
			// Small text that the caller wants to skip is not missing.
			if (settings.minimum_text_height == 0 && opt.find_missed) {
				AddMissedLines(image, opt, lines);
			}
		}
	}
	return error;
}

CGImageRef CreateImage(const unsigned char *data, int width, int height, int bytes_per_row, ImageFormat format) {
	const bool rgb24 = format == ImageFormat::RGB24;
	// A copy, since a request that hangs keeps the picture.
	CFDataRef pixels = CFDataCreate(nullptr, data, static_cast<CFIndex>(bytes_per_row) * height);
	CGDataProviderRef provider = pixels ? CGDataProviderCreateWithCFData(pixels) : nullptr;
	if (pixels) {
		CFRelease(pixels);
	}
	if (!provider) {
		return nullptr;
	}
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	// poppler ARGB32 is B,G,R,A in little-endian memory; rendered pages are opaque.
	const CGBitmapInfo info = rgb24 ? static_cast<CGBitmapInfo>(kCGImageAlphaNone)
	                                : static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
	CGImageRef image = CGImageCreate(static_cast<size_t>(width), static_cast<size_t>(height), 8, rgb24 ? 24 : 32,
	                                 static_cast<size_t>(bytes_per_row), space, info, provider, nullptr, false,
	                                 kCGRenderingIntentDefault);
	CGColorSpaceRelease(space);
	CGDataProviderRelease(provider);
	return image;
}

// Decodes with ImageIO and reads the EXIF orientation so photos come out upright.
CGImageRef DecodeImage(const unsigned char *data, size_t size, CGImagePropertyOrientation &orientation) {
	orientation = kCGImagePropertyOrientationUp;
	CFDataRef bytes = CFDataCreate(nullptr, data, static_cast<CFIndex>(size));
	CGImageSourceRef source = bytes ? CGImageSourceCreateWithData(bytes, nullptr) : nullptr;
	CGImageRef image = source ? CGImageSourceCreateImageAtIndex(source, 0, nullptr) : nullptr;
	if (image) {
		CFDictionaryRef properties = CGImageSourceCopyPropertiesAtIndex(source, 0, nullptr);
		if (properties) {
			auto value = static_cast<CFNumberRef>(CFDictionaryGetValue(properties, kCGImagePropertyOrientation));
			uint32_t raw = 0;
			if (value && CFNumberGetValue(value, kCFNumberSInt32Type, &raw) && raw >= 1 && raw <= 8) {
				orientation = static_cast<CGImagePropertyOrientation>(raw);
			}
			CFRelease(properties);
		}
	}
	if (source) {
		CFRelease(source);
	}
	if (bytes) {
		CFRelease(bytes);
	}
	return image;
}

// The picture turned the way its EXIF orientation says. Takes over `image`.
CGImageRef CreateUpright(CGImageRef image, CGImagePropertyOrientation orientation) {
	if (!image || orientation == kCGImagePropertyOrientationUp) {
		return image;
	}
	const double width = CGImageGetWidth(image), height = CGImageGetHeight(image);
	const bool on_its_side = orientation >= kCGImagePropertyOrientationLeftMirrored;
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGContextRef canvas = CGBitmapContextCreate(nullptr, static_cast<size_t>(on_its_side ? height : width),
	                                            static_cast<size_t>(on_its_side ? width : height), 8, 0, space,
	                                            static_cast<uint32_t>(kCGImageAlphaNoneSkipLast));
	CGColorSpaceRelease(space);
	if (!canvas) {
		return image;
	}
	// Where the axes of the stored picture run on the upright one; both have y going up.
	CGAffineTransform turn;
	switch (orientation) {
	case kCGImagePropertyOrientationUpMirrored:
		turn = CGAffineTransformMake(-1, 0, 0, 1, width, 0);
		break;
	case kCGImagePropertyOrientationDown:
		turn = CGAffineTransformMake(-1, 0, 0, -1, width, height);
		break;
	case kCGImagePropertyOrientationDownMirrored:
		turn = CGAffineTransformMake(1, 0, 0, -1, 0, height);
		break;
	case kCGImagePropertyOrientationLeftMirrored:
		turn = CGAffineTransformMake(0, -1, -1, 0, height, width);
		break;
	case kCGImagePropertyOrientationRight:
		turn = CGAffineTransformMake(0, -1, 1, 0, 0, width);
		break;
	case kCGImagePropertyOrientationRightMirrored:
		turn = CGAffineTransformMake(0, 1, 1, 0, 0, 0);
		break;
	default:
		turn = CGAffineTransformMake(0, 1, -1, 0, height, 0);
	}
	CGContextConcatCTM(canvas, turn);
	CGContextDrawImage(canvas, CGRectMake(0, 0, width, height), image);
	CGImageRef upright = CGBitmapContextCreateImage(canvas);
	CGContextRelease(canvas);
	if (!upright) {
		return image;
	}
	CGImageRelease(image);
	return upright;
}

int MeanConfidence(const std::vector<Line> &lines) {
	if (lines.empty()) {
		return 0;
	}
	double sum = 0;
	for (auto &line : lines) {
		sum += line.confidence;
	}
	return static_cast<int>(std::lround(100.0 * sum / lines.size()));
}

void FillText(const std::vector<Line> &lines, TextResult &out) {
	for (auto &line : lines) {
		out.text += line.text;
		out.text.push_back('\n');
	}
	out.confidence = MeanConfidence(lines);
}

// Clockwise degrees that set most of the words upright on an image of this size.
int TurnOfLines(const std::vector<Line> &lines, double width, double height) {
	size_t words[4] = {0, 0, 0, 0}; // by quarter turns
	for (auto &line : lines) {
		const double x = line.along_x * width, y = line.along_y * height; // y goes up
		const int turns = std::fabs(x) >= std::fabs(y) ? (x >= 0 ? 0 : 2) : (y > 0 ? 1 : 3);
		words[turns] += line.tokens.size();
	}
	return 90 * static_cast<int>(std::max_element(words, words + 4) - words);
}

// "VNBarcodeSymbologyEAN13" -> "EAN13".
NSString *ShortSymbology(NSString *symbology) {
	NSString *prefix = @"VNBarcodeSymbology";
	return [symbology hasPrefix:prefix] ? [symbology substringFromIndex:prefix.length] : symbology;
}

std::string SymbologyName(NSString *symbology) {
	return FromNSString(ShortSymbology(symbology));
}

NSArray<VNBarcodeSymbology> *SupportedSymbologies(VNDetectBarcodesRequest *request) API_AVAILABLE(macos(10.15)) {
	NSArray<VNBarcodeSymbology> *supported = nil;
	if (@available(macOS 12.0, *)) {
		NSError *error = nil;
		supported = [request supportedSymbologiesAndReturnError:&error];
	} else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		supported = [VNDetectBarcodesRequest supportedSymbologies];
#pragma clang diagnostic pop
	}
	return supported ? supported : @[];
}

// One detection pass. Returns an error message, or an empty string on success.
std::string DetectBarcodes(CGImageRef image, CGImagePropertyOrientation orientation,
                           const std::vector<std::string> &wanted, std::vector<Barcode> &barcodes) {
	if (@available(macOS 10.15, *)) {
		@autoreleasepool {
			VNDetectBarcodesRequest *request = [[VNDetectBarcodesRequest alloc] init];
			if (!wanted.empty()) {
				NSArray<VNBarcodeSymbology> *supported = SupportedSymbologies(request);
				NSMutableArray<VNBarcodeSymbology> *selected = [NSMutableArray array];
				for (auto &name : wanted) {
					NSString *candidate = [NSString stringWithUTF8String:name.c_str()];
					VNBarcodeSymbology match = nil;
					for (VNBarcodeSymbology s in supported) {
						if (candidate && [ShortSymbology(s) caseInsensitiveCompare:candidate] == NSOrderedSame) {
							match = s;
							break;
						}
					}
					if (!match) {
						std::string names;
						for (VNBarcodeSymbology s in supported) {
							names += (names.empty() ? "" : ", ") + SymbologyName(s);
						}
						return "symbology '" + name + "' is not supported by Vision on this system; supported: " + names;
					}
					[selected addObject:match];
				}
				request.symbologies = selected;
			}
			VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image
			                                                                    orientation:orientation
			                                                                        options:@{}];
			const std::string failure = PerformInTime(handler, request, finding_barcodes);
			if (!failure.empty()) {
				return "barcode detection failed: " + failure;
			}
			// Vision's boxes are normalized to the upright image, origin bottom-left.
			// EXIF orientations 5-8 turn the stored image a quarter turn.
			double width = static_cast<double>(CGImageGetWidth(image));
			double height = static_cast<double>(CGImageGetHeight(image));
			if (orientation >= kCGImagePropertyOrientationLeftMirrored) {
				std::swap(width, height);
			}
			for (VNBarcodeObservation *observation in request.results) {
				Barcode b;
				b.symbology = SymbologyName(observation.symbology);
				NSString *payload = observation.payloadStringValue;
				if (payload) {
					b.has_payload = true;
					b.payload = FromNSString(payload);
				}
				if (@available(macOS 14.0, *)) {
					NSData *bytes = observation.payloadData;
					if (bytes) {
						b.has_payload_bytes = true;
						b.payload_bytes.assign(static_cast<const char *>(bytes.bytes), bytes.length);
					}
					NSString *supplemental = observation.supplementalPayloadString;
					if (supplemental) {
						b.has_supplemental = true;
						b.supplemental = FromNSString(supplemental);
					}
					b.gs1 = observation.isGS1DataCarrier;
					b.color_inverted = observation.isColorInverted;
				}
				b.confidence = 100.0 * observation.confidence;
				const CGRect box = observation.boundingBox;
				b.x0 = CGRectGetMinX(box) * width;
				b.x1 = CGRectGetMaxX(box) * width;
				b.y0 = (1.0 - CGRectGetMaxY(box)) * height;
				b.y1 = (1.0 - CGRectGetMinY(box)) * height;
				barcodes.push_back(std::move(b));
			}
		}
		return std::string();
	}
	return "requires macOS 10.15 or later";
}

// Throws, unless best_effort asks for an empty result instead.
bool Failed(const std::string &error, const Options &opt) {
	if (error.empty()) {
		return false;
	}
	if (opt.best_effort) {
		return true;
	}
	throw std::runtime_error("ocr backend 'vision': " + error);
}

} // namespace

bool VisionReads(const std::string &language) {
	if (@available(macOS 13.0, *)) {
		static std::mutex lock;
		static std::map<std::string, bool> known;
		const std::lock_guard<std::mutex> guard(lock);
		const auto found = known.find(language);
		if (found != known.end()) {
			return found->second;
		}
		@autoreleasepool {
			std::string error;
			VNRecognizeTextRequest *request = [[VNRecognizeTextRequest alloc] init];
			const bool reads = language == "auto" || VisionLanguages(request, language, error) != nil;
			known[language] = reads;
			return reads;
		}
	}
	return false;
}

bool AreVisionSettings(const std::vector<std::pair<std::string, std::string>> &vars) {
	return std::all_of(vars.begin(), vars.end(), [](const std::pair<std::string, std::string> &setting) {
		for (const char *key : {"recognition_level", "language_correction", "custom_words", "minimum_text_height"}) {
			if (setting.first == key) {
				return true;
			}
		}
		return false;
	});
}

TextResult RecognizeVisionText(const unsigned char *data, int width, int height, int bytes_per_row,
                               ImageFormat format, const Options &opt) {
	TextResult out;
	out.backend_used = Backend::Vision;
	if (!data || width <= 0 || height <= 0) {
		return out;
	}
	std::vector<Line> lines;
	CGImageRef image = CreateImage(data, width, height, bytes_per_row, format);
	std::string error = image ? RecognizeLines(image, opt, false, lines)
	                          : "could not wrap the page bitmap as an image";
	if (image) {
		CGImageRelease(image);
	}
	if (!Failed(error, opt)) {
		FillText(lines, out);
	}
	return out;
}

WordsResult RecognizeVisionWords(const unsigned char *data, int width, int height, int bytes_per_row,
                                 ImageFormat format, const Options &opt) {
	WordsResult out;
	out.backend_used = Backend::Vision;
	if (!data || width <= 0 || height <= 0) {
		return out;
	}
	std::vector<Line> lines;
	CGImageRef image = CreateImage(data, width, height, bytes_per_row, format);
	std::string error = image ? RecognizeLines(image, opt, true, lines)
	                          : "could not wrap the page bitmap as an image";
	if (image) {
		CGImageRelease(image);
	}
	if (Failed(error, opt)) {
		return out;
	}
	// Vision's normalized boxes share PDF user space's bottom-left origin.
	const double dpi = opt.dpi > 0 ? opt.dpi : 300;
	const double page_w = width * 72.0 / dpi;
	const double page_h = height * 72.0 / dpi;
	out.rotation = TurnOfLines(lines, width, height);
	int number = 0;
	for (auto &line : lines) {
		const int line_number = number++;
		for (auto &token : line.tokens) {
			if (!HasGlyphs(token.text)) {
				continue;
			}
			Word w;
			w.text = token.text;
			w.line = line_number;
			w.x0 = CGRectGetMinX(token.box) * page_w;
			w.x1 = CGRectGetMaxX(token.box) * page_w;
			w.y0 = CGRectGetMinY(token.box) * page_h;
			w.y1 = CGRectGetMaxY(token.box) * page_h;
			w.confidence = static_cast<float>(100.0 * line.confidence);
			out.words.push_back(std::move(w));
		}
	}
	out.confidence = MeanConfidence(lines);
	return out;
}

TextResult RecognizeVisionImageBlob(const unsigned char *data, size_t size, const Options &opt) {
	TextResult out;
	out.backend_used = Backend::Vision;
	if (opt.format != "text") {
		throw std::runtime_error("ocr backend 'vision': format must be 'text' (hocr and tsv are Tesseract formats)");
	}
	CGImagePropertyOrientation orientation;
	CGImageRef image = DecodeImage(data, size, orientation);
	image = CreateUpright(image, orientation);
	std::vector<Line> lines;
	std::string error = image ? RecognizeLines(image, opt, false, lines)
	                          : "could not decode image BLOB (expected a format ImageIO reads, e.g. PNG or JPEG)";
	if (image) {
		CGImageRelease(image);
	}
	if (!Failed(error, opt)) {
		FillText(lines, out);
	}
	return out;
}

std::vector<Barcode> DetectVisionBarcodes(const unsigned char *data, size_t size,
                                          const std::vector<std::string> &symbologies) {
	std::vector<Barcode> barcodes;
	CGImagePropertyOrientation orientation = kCGImagePropertyOrientationUp;
	CGImageRef image = data && size > 0 ? DecodeImage(data, size, orientation) : nullptr;
	std::string error = image ? DetectBarcodes(image, orientation, symbologies, barcodes)
	                          : "could not decode image BLOB (expected a format ImageIO reads, e.g. PNG or JPEG)";
	if (image) {
		CGImageRelease(image);
	}
	if (!error.empty()) {
		throw std::runtime_error(error);
	}
	return barcodes;
}

namespace {

NSDictionary *AskTool(const unsigned char *data, size_t size, NSDictionary *query) {
	std::string error;
	NSData *image = [NSData dataWithBytesNoCopy:const_cast<unsigned char *>(data) length:size freeWhenDone:NO];
	NSDictionary *reply = AskVisionTool(image, query, error);
	if (!reply) {
		throw std::runtime_error(error);
	}
	return reply;
}

PixelBox BoxOf(NSArray<NSNumber *> *corners) {
	PixelBox box;
	if (corners.count == 4) {
		box.x0 = corners[0].doubleValue;
		box.y0 = corners[1].doubleValue;
		box.x1 = corners[2].doubleValue;
		box.y1 = corners[3].doubleValue;
	}
	return box;
}

std::vector<VisionDocument::Grid> GridsOf(NSArray<NSDictionary *> *found) {
	std::vector<VisionDocument::Grid> grids;
	for (NSDictionary *entry in found) {
		VisionDocument::Grid grid;
		for (NSArray<NSString *> *row in entry[@"rows"]) {
			std::vector<std::string> cells;
			for (NSString *cell in row) {
				cells.push_back(FromNSString(cell));
			}
			grid.rows.push_back(std::move(cells));
		}
		grid.box = BoxOf(entry[@"box"]);
		grids.push_back(std::move(grid));
	}
	return grids;
}

} // namespace

std::vector<VisionObject> DetectVisionObjects(const unsigned char *data, size_t size, const std::string &kind) {
	std::vector<VisionObject> objects;
	NSDictionary *query = @{@"task" : @"objects", @"kind" : [NSString stringWithUTF8String:kind.c_str()]};
	for (NSDictionary *entry in AskTool(data, size, query)[@"objects"]) {
		VisionObject object;
		object.has_label = entry[@"label"] != nil;
		object.label = FromNSString(entry[@"label"]);
		object.confidence = [entry[@"confidence"] doubleValue];
		object.has_box = entry[@"box"] != nil;
		object.box = BoxOf(entry[@"box"]);
		objects.push_back(std::move(object));
	}
	return objects;
}

std::vector<float> VisionEmbedding(const unsigned char *data, size_t size) {
	std::vector<float> embedding;
	for (NSNumber *number in AskTool(data, size, @{@"task" : @"embedding"})[@"embedding"]) {
		embedding.push_back(number.floatValue);
	}
	return embedding;
}

std::string StraightenVisionPage(const unsigned char *data, size_t size) {
	NSData *picture = AskTool(data, size, @{@"task" : @"straighten"})[@"picture"];
	return picture ? std::string(static_cast<const char *>(picture.bytes), picture.length) : std::string();
}

VisionDocument ReadVisionDocument(const unsigned char *data, size_t size, const std::string &language,
                                  const std::vector<std::string> &custom_words) {
	NSMutableDictionary *query = [@{@"task" : @"document", @"tilt" : @(ImageTilt(data, size))} mutableCopy];
	if (language != "auto") {
		std::string error;
		NSArray<NSString *> *languages = nil;
		if (@available(macOS 10.15, *)) {
			languages = VisionLanguages([[VNRecognizeTextRequest alloc] init], language, error);
		}
		if (!languages) {
			throw std::runtime_error(error);
		}
		query[@"languages"] = languages;
	}
	if (!custom_words.empty()) {
		NSMutableArray<NSString *> *words = [NSMutableArray array];
		for (auto &word : custom_words) {
			[words addObject:[NSString stringWithUTF8String:word.c_str()]];
		}
		query[@"words"] = words;
	}
	NSDictionary *reply = AskTool(data, size, query);
	VisionDocument document;
	document.title = FromNSString(reply[@"title"]);
	document.text = FromNSString(reply[@"text"]);
	for (NSDictionary *entry in reply[@"paragraphs"]) {
		document.paragraphs.push_back({FromNSString(entry[@"text"]), BoxOf(entry[@"box"])});
	}
	document.tables = GridsOf(reply[@"tables"]);
	document.lists = GridsOf(reply[@"lists"]);
	for (NSDictionary *entry in reply[@"data"]) {
		document.data.push_back({FromNSString(entry[@"kind"]), FromNSString(entry[@"text"]),
		                         FromNSString(entry[@"value"]), FromNSString(entry[@"unit"]), BoxOf(entry[@"box"])});
	}
	return document;
}

} // namespace pdf_ocr
