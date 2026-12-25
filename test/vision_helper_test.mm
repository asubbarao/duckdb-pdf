// Vision reads text when its models are gone, and when the helper process that reads
// in their absence dies.
//
// Emptying this program's own model cache is what macOS does when the disk runs low;
// on macOS 27 Vision then fails in this process for good. Run from the repository root
// (`make test` does), after the build.
#include "vision_helper.h"
#include "vision_ocr.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>

static bool failed = false;

static void Expect(bool ok, const std::string &what, const std::string &detail) {
	std::cout << (ok ? "ok   " : "FAIL ") << what << (ok ? "" : ": " + detail) << std::endl;
	failed = failed || !ok;
}

static std::string Digits(const std::string &text) {
	std::string digits;
	for (char c : text) {
		if (c >= '0' && c <= '9') {
			digits += c;
		}
	}
	return digits;
}

static NSString *const PICTURE = @"test/data/barcode_ean13.png"; // the number is printed below the bars
static const char *const NUMBER = "4006381333931";

static void ReadWithHelper(NSData *image, const std::string &what) {
	std::string error;
	std::string text;
	size_t tokens = 0;
	NSDictionary *request =
	    @{@"correction" : @YES, @"height" : @0, @"orientation" : @1, @"languages" : @[ @"en-US" ]};
	for (NSDictionary *line in pdf_ocr::RecognizeInVisionHelper(image, request, error)) {
		text += [line[@"text"] UTF8String];
		tokens += [line[@"tokens"] count];
	}
	Expect(Digits(text) == NUMBER && tokens > 0, what, error.empty() ? "read '" + text + "'" : error);
}

static void ReadWithBackend(NSData *image, const std::string &what) {
	pdf_ocr::Options options;
	options.backend = pdf_ocr::Backend::Vision;
	try {
		auto read = pdf_ocr::RecognizeVisionImageBlob(static_cast<const unsigned char *>(image.bytes), image.length,
		                                              options);
		Expect(Digits(read.text) == NUMBER, what, "read '" + read.text + "'");
	} catch (const std::exception &error) {
		Expect(false, what, error.what());
	}
}

int main() {
	@autoreleasepool {
		NSData *image = [NSData dataWithContentsOfFile:PICTURE];
		if (!image) {
			std::cout << "FAIL run this from the repository root\n";
			return 1;
		}
		ReadWithHelper(image, "a helper process reads an image");
		ReadWithHelper(image, "it reads the next one");
		const std::string kill = "pkill -9 -P " + std::to_string(getpid()) + " osascript";
		Expect(std::system(kill.c_str()) == 0, "the helper was running", "no such process");
		ReadWithHelper(image, "another takes over when it dies");

		ReadWithBackend(image, "Vision reads the image");
		NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
		NSString *mine = [caches stringByAppendingPathComponent:NSProcessInfo.processInfo.processName];
		const bool deleted = [NSFileManager.defaultManager removeItemAtPath:mine error:nil];
		ReadWithBackend(image, deleted ? "Vision reads it after its models were deleted"
		                               : "Vision reads it again (this macOS keeps no models to delete)");
		ReadWithBackend(image, "and goes on reading");
	}
	return failed ? 1 : 0;
}
