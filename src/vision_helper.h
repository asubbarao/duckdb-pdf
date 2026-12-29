//===--------------------------------------------------------------------===//
// vision_helper.h — accurate Vision OCR in a process of its own.
//
// Vision compiles its text models on first use, which takes about half a minute, and
// macOS keeps the result in a cache folder per program that it empties when the disk
// runs low. On macOS 27 compiling them can fail (CRImageReaderError 1) or hang, and
// from then on every accurate request in that process fails: not even a retry, another
// revision or another compute device helps. A new process does. So where the models
// are missing, or Vision has failed, a helper reads the image, and one that fails or
// hangs is replaced. The helper is /usr/bin/osascript, which every Mac has.
//===--------------------------------------------------------------------===//
#pragma once

#import <Foundation/Foundation.h>

#include <string>

namespace pdf_ocr {

// Whether this process would have to compile Vision's models itself.
bool VisionModelsMissing();

// Reads an encoded image. `request` holds `languages` (absent to detect them),
// `correction`, `height`, `words` and `orientation`, named after the properties of
// VNRecognizeTextRequest. Returns a dictionary per line: `text`, `confidence`,
// `along`, the way it runs as x and y, and `tokens`, each token an array of its text and
// its box as x, y, width and height.
// Returns nil and sets `error` when no helper could read it.
NSArray<NSDictionary *> *RecognizeInVisionHelper(NSData *image, NSDictionary *request, std::string &error);

// Asks the program of vision_tool.swift, which the extension carries with it, about an
// encoded image. It runs until it has had nothing to do for a while, and is replaced when it
// fails or hangs. Returns its reply, with a picture under `picture` when there is one, or nil
// with `error` set.
NSDictionary *AskVisionTool(NSData *image, NSDictionary *query, std::string &error);

} // namespace pdf_ocr
