
ObjC.import('Foundation');
ObjC.import('Vision');

function recognize(query, image) {
	const request = $.VNRecognizeTextRequest.alloc.init;
	request.recognitionLevel = 0;
	request.usesLanguageCorrection = query.correction;
	request.minimumTextHeight = query.height;
	if (query.words) request.customWords = $(query.words);
	if (query.languages) request.recognitionLanguages = $(query.languages);
	else request.automaticallyDetectsLanguage = true;
	const handler = $.VNImageRequestHandler.alloc.initWithDataOrientationOptions(image, query.orientation, $({}));
	const failure = Ref();
	if (!handler.performRequestsError($([request]), failure)) {
		return {error: failure[0] ? ObjC.unwrap(failure[0].localizedDescription) : 'no reason given'};
	}
	const lines = [];
	for (let i = 0; i < request.results.count; i++) {
		const observation = request.results.objectAtIndex(i);
		const candidates = observation.topCandidates(1);
		if (candidates.count == 0) continue;
		const top = candidates.objectAtIndex(0);
		const text = ObjC.unwrap(top.string);
		const tokens = [];
		for (const match of text.matchAll(/\S+/g)) {
			const found = top.boundingBoxForRangeError($.NSMakeRange(match.index, match[0].length), null);
			const box = (found.isNil() ? observation : found).boundingBox;
			tokens.push([match[0], box.origin.x, box.origin.y, box.size.width, box.size.height]);
		}
		const from = observation.topLeft, to = observation.topRight;
		lines.push({text: text, confidence: top.confidence, tokens: tokens, along: [to.x - from.x, to.y - from.y]});
	}
	return {lines: lines};
}

function run() {
	const input = $.NSFileHandle.fileHandleWithStandardInput;
	const output = $.NSFileHandle.fileHandleWithStandardOutput;
	ObjC.bindFunction('objc_autoreleasePoolPush', ['void *', []]);
	ObjC.bindFunction('objc_autoreleasePoolPop', ['void', ['void *']]);
	const utf8 = $.NSUTF8StringEncoding;
	const string = data => ObjC.unwrap($.NSString.alloc.initWithDataEncoding(data, utf8));
	const read = () => {
		const length = parseInt(string(input.readDataOfLength(12)), 10);
		return isNaN(length) ? null : input.readDataOfLength(length);
	};
	for (;;) {
		const pool = $.objc_autoreleasePoolPush();
		const query = read();
		if (!query) return;
		let reply;
		try {
			reply = recognize(JSON.parse(string(query)), read());
		} catch (error) {
			reply = {error: String(error)};
		}
		const bytes = $(JSON.stringify(reply)).dataUsingEncoding(utf8);
		output.writeData($(String(bytes.length).padStart(12, '0')).dataUsingEncoding(utf8));
		output.writeData(bytes);
		$.objc_autoreleasePoolPop(pool);
	}
}
