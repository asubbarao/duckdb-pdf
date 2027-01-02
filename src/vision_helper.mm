//===--------------------------------------------------------------------===//
// vision_helper.mm — see vision_helper.h. Compiled with ARC, macOS only.
//
// Messages both ways are a length in 12 digits and that many bytes: a JSON request and
// the image go in, a JSON reply comes out. The helper ends when its input closes, which
// also happens when this process goes away, or when it has had nothing to do for a while.
//===--------------------------------------------------------------------===//
#include "vision_helper.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace pdf_ocr {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int LENGTH_DIGITS = 12;
constexpr int ATTEMPTS = 3;
// Compiling the models takes about 40 seconds on a small Mac, more on a busy one.
constexpr int FIRST_TIMEOUT_SECONDS = 120;

const char *const SCRIPT = R"JS(
ObjC.import('Foundation');
ObjC.import('Vision');

const IDLE_SECONDS = 300; // it holds a few hundred megabytes; the next request starts another

function places(image) {
	const request = $.VNDetectTextRectanglesRequest.alloc.init;
	const handler = $.VNImageRequestHandler.alloc.initWithDataOptions(image, $({}));
	if (!handler.performRequestsError($([request]), null)) return {error: 'no reason given'};
	const lines = [];
	for (let i = 0; i < request.results.count; i++) {
		const box = request.results.objectAtIndex(i).boundingBox;
		lines.push([box.origin.x, box.origin.y, box.size.width, box.size.height]);
	}
	return {lines: lines};
}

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
	ObjC.bindFunction('alarm', ['unsigned int', ['unsigned int']]);
	const input = $.NSFileHandle.fileHandleWithStandardInput;
	const output = $.NSFileHandle.fileHandleWithStandardOutput;
	const utf8 = $.NSUTF8StringEncoding;
	const string = data => ObjC.unwrap($.NSString.alloc.initWithDataEncoding(data, utf8));
	const read = () => {
		const length = parseInt(string(input.readDataOfLength(12)), 10);
		return isNaN(length) ? null : input.readDataOfLength(length);
	};
	for (;;) {
		$.alarm(IDLE_SECONDS);
		const query = read();
		$.alarm(0);
		if (!query) return;
		let reply;
		try {
			const asked = JSON.parse(string(query));
			reply = asked.places ? places(read()) : recognize(asked, read());
		} catch (error) {
			reply = {error: String(error)};
		}
		const bytes = $(JSON.stringify(reply)).dataUsingEncoding(utf8);
		output.writeData($(String(bytes.length).padStart(12, '0')).dataUsingEncoding(utf8));
		output.writeData(bytes);
	}
}
)JS";

bool WriteAll(int fd, const void *data, size_t size) {
	auto *p = static_cast<const char *>(data);
	while (size > 0) {
		const ssize_t n = write(fd, p, size);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			return false;
		}
		p += n;
		size -= static_cast<size_t>(n);
	}
	return true;
}

bool WriteMessage(int fd, NSData *message) {
	char length[LENGTH_DIGITS + 1];
	snprintf(length, sizeof(length), "%0*lu", LENGTH_DIGITS, static_cast<unsigned long>(message.length));
	return WriteAll(fd, length, LENGTH_DIGITS) && WriteAll(fd, message.bytes, message.length);
}

bool ReadAll(int fd, void *data, size_t size, Clock::time_point deadline) {
	auto *p = static_cast<char *>(data);
	while (size > 0) {
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
		pollfd ready {fd, POLLIN, 0};
		const int polled = left > 0 ? poll(&ready, 1, static_cast<int>(left)) : 0;
		if (polled < 0 && errno == EINTR) {
			continue;
		}
		const ssize_t n = polled > 0 ? read(fd, p, size) : 0;
		if (n <= 0) {
			return false;
		}
		p += n;
		size -= static_cast<size_t>(n);
	}
	return true;
}

// Helpers of several programs share one cache folder, and compiling into it at the same
// time is what fails most. The first request of each holds this lock.
class FirstRequestLock {
public:
	explicit FirstRequestLock(Clock::time_point deadline) {
		NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"duckdb_pdf_vision.lock"];
		fd = open(path.fileSystemRepresentation, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
		while (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0 && Clock::now() < deadline) {
			usleep(100 * 1000);
		}
	}
	~FirstRequestLock() {
		if (fd >= 0) {
			close(fd);
		}
	}
	FirstRequestLock(const FirstRequestLock &) = delete;
	FirstRequestLock &operator=(const FirstRequestLock &) = delete;

private:
	int fd;
};

// The program of vision_tool.swift, embedded by scripts/embed_vision_tool.py; no bytes when it
// could not be built.
} // namespace
} // namespace pdf_ocr
extern const unsigned char PDF_VISION_TOOL[];
extern const size_t PDF_VISION_TOOL_SIZE;
namespace pdf_ocr {
namespace {

// A process that answers requests: the script above, or the embedded program.
class Helper {
public:
	explicit Helper(bool is_tool = false) : is_tool(is_tool) {
	}

	// The reply to one request, or nil when the helper failed or took too long; it is
	// gone then, and the next call starts another.
	NSDictionary *Ask(NSData *request, NSData *image, int timeout_seconds) {
		const auto timeout = std::chrono::seconds(timeout_seconds);
		std::unique_ptr<FirstRequestLock> lock;
		if (pid > 0 && waitpid(pid, nullptr, WNOHANG) != 0) {
			pid = -1; // it has ended
			Stop();
		}
		if (pid <= 0) {
			lock.reset(new FirstRequestLock(Clock::now() + timeout));
			if (!Start()) {
				return nil;
			}
		}
		NSDictionary *reply = Exchange(request, image, Clock::now() + timeout);
		if (!reply || reply[@"error"]) {
			Stop();
		}
		RemoveProgram(); // it is loaded by now
		return reply;
	}

private:
	// Writes the embedded program to a folder of its own. Its name stays the same, since macOS
	// keeps the models that Vision compiles by the name of the program.
	bool WriteProgram() {
		NSString *pattern = [NSTemporaryDirectory() stringByAppendingPathComponent:@"duckdb_pdf_XXXXXX"];
		std::string made = pattern.fileSystemRepresentation;
		if (!mkdtemp(&made[0])) {
			return false;
		}
		folder = made;
		const int file = open(Program().c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0700);
		if (file < 0) {
			return false;
		}
		const bool written = WriteAll(file, PDF_VISION_TOOL, PDF_VISION_TOOL_SIZE);
		return close(file) == 0 && written;
	}

	std::string Program() const {
		return folder + "/duckdb_pdf_vision";
	}

	void RemoveProgram() {
		if (!folder.empty()) {
			unlink(Program().c_str());
			rmdir(folder.c_str());
			folder.clear();
		}
	}

	bool Start() {
		if (is_tool && !WriteProgram()) {
			RemoveProgram();
			return false;
		}
		int in[2], out[2];
		if (pipe(in) != 0) {
			return false;
		}
		if (pipe(out) != 0) {
			close(in[0]);
			close(in[1]);
			return false;
		}
		posix_spawn_file_actions_t files;
		posix_spawn_file_actions_init(&files);
		posix_spawn_file_actions_adddup2(&files, in[0], STDIN_FILENO);
		posix_spawn_file_actions_adddup2(&files, out[1], STDOUT_FILENO);
		posix_spawn_file_actions_addopen(&files, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
		posix_spawnattr_t attributes;
		posix_spawnattr_init(&attributes);
		// Its own group keeps Ctrl-C in a shell for the program that asked. No other
		// descriptor is passed on.
		posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETPGROUP);
		const std::string program = Program();
		const char *script[] = {"/usr/bin/osascript", "-l", "JavaScript", "-e", SCRIPT, nullptr};
		const char *tool[] = {program.c_str(), nullptr};
		const char **arguments = is_tool ? tool : script;
		const int failed = posix_spawn(&pid, arguments[0], &files, &attributes,
		                               const_cast<char *const *>(arguments), environ);
		posix_spawnattr_destroy(&attributes);
		posix_spawn_file_actions_destroy(&files);
		close(in[0]);
		close(out[1]);
		to = in[1];
		from = out[0];
		// Neither end may reach a process started elsewhere, or the helper would not see
		// its input close; and a helper that died must not raise SIGPIPE here.
		fcntl(to, F_SETFD, FD_CLOEXEC);
		fcntl(from, F_SETFD, FD_CLOEXEC);
		fcntl(to, F_SETNOSIGPIPE, 1);
		if (failed != 0) {
			pid = -1;
			Stop();
			return false;
		}
		return true;
	}

	NSDictionary *Exchange(NSData *request, NSData *image, Clock::time_point deadline) {
		if (!WriteMessage(to, request) || !WriteMessage(to, image)) {
			return nil;
		}
		NSData *reply = ReadMessage(deadline);
		NSData *picture = reply && is_tool ? ReadMessage(deadline) : nil;
		if (!reply || (is_tool && !picture)) {
			return nil;
		}
		id parsed = [NSJSONSerialization JSONObjectWithData:reply options:0 error:nil];
		if (![parsed isKindOfClass:[NSDictionary class]]) {
			return nil;
		}
		if (picture.length == 0) {
			return parsed;
		}
		NSMutableDictionary *with_picture = [parsed mutableCopy];
		with_picture[@"picture"] = picture;
		return with_picture;
	}

	NSData *ReadMessage(Clock::time_point deadline) {
		char length[LENGTH_DIGITS + 1] = {0};
		if (!ReadAll(from, length, LENGTH_DIGITS, deadline)) {
			return nil;
		}
		NSMutableData *message = [NSMutableData dataWithLength:std::strtoul(length, nullptr, 10)];
		return ReadAll(from, message.mutableBytes, message.length, deadline) ? message : nil;
	}

	void Stop() {
		if (pid > 0) {
			kill(pid, SIGKILL);
			while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
			}
		}
		if (to >= 0) {
			close(to);
			close(from);
		}
		pid = to = from = -1;
		RemoveProgram();
	}

	const bool is_tool;
	std::string folder; // where the program is until the first reply
	pid_t pid = -1;
	int to = -1;
	int from = -1;
};

} // namespace

bool VisionModelsMissing() {
	static std::atomic<bool> are_there {false}; // listing the folder takes longer than some requests
	if (are_there) {
		return false;
	}
	NSString *program = NSBundle.mainBundle.bundleIdentifier;
	if (!program) {
		program = NSProcessInfo.processInfo.processName;
	}
	NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
	NSString *models = [[caches stringByAppendingPathComponent:program]
	    stringByAppendingPathComponent:@"com.apple.e5rt.e5bundlecache"];
	// macOS removes the files and leaves the folders.
	NSDirectoryEnumerator<NSString *> *entries = [NSFileManager.defaultManager enumeratorAtPath:models];
	while ([entries nextObject]) {
		if ([entries.fileAttributes.fileType isEqualToString:NSFileTypeRegular]) {
			are_there = true;
			return false;
		}
	}
	return true;
}

NSArray<NSDictionary *> *RecognizeInVisionHelper(NSData *image, NSDictionary *request, std::string &error) {
	static std::mutex lock;
	// Never destroyed: the helper sees its input close when this process ends.
	static Helper &helper = *new Helper();
	NSData *query = [NSJSONSerialization dataWithJSONObject:request options:0 error:nil];
	std::lock_guard<std::mutex> guard(lock);
	error = "the helper process did not answer";
	for (int attempt = 1; query && attempt <= ATTEMPTS; attempt++) {
		NSDictionary *reply = helper.Ask(query, image, attempt * FIRST_TIMEOUT_SECONDS);
		NSArray *lines = reply[@"lines"];
		if ([lines isKindOfClass:[NSArray class]]) {
			error.clear();
			return lines;
		}
		NSString *reason = reply[@"error"];
		if ([reason isKindOfClass:[NSString class]]) {
			error = reason.UTF8String;
		}
	}
	return nil;
}

NSDictionary *AskVisionTool(NSData *image, NSDictionary *query, std::string &error) {
	static std::mutex lock;
	static Helper &tool = *new Helper(true);
	if (PDF_VISION_TOOL_SIZE == 0) {
		error = "this build of the extension was made without a Swift compiler, which this function needs";
		return nil;
	}
	NSData *request = [NSJSONSerialization dataWithJSONObject:query options:0 error:nil];
	std::lock_guard<std::mutex> guard(lock);
	error = "Vision did not answer";
	for (int attempt = 1; request && attempt <= ATTEMPTS; attempt++) {
		NSDictionary *reply = tool.Ask(request, image, attempt * FIRST_TIMEOUT_SECONDS);
		NSString *refused = reply[@"refused"]; // another try would not change that
		if (refused) {
			error = refused.UTF8String;
			return nil;
		}
		if (reply && !reply[@"error"]) {
			error.clear();
			return reply;
		}
		NSString *reason = reply[@"error"];
		if (reason) {
			error = reason.UTF8String;
		}
	}
	return nil;
}

} // namespace pdf_ocr
