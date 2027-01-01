// The program behind image_document, image_objects, image_embedding and image_straighten.
// It is built with the extension, embedded in it and started by vision_helper.mm, because
// Vision can hang while it compiles its models, and only another process can be stopped.
// RecognizeDocumentsRequest exists in Swift only.
//
// Messages both ways are a length in 12 digits and that many bytes: a JSON query and the
// picture come in, a JSON reply and a picture (often empty) go out.
import CoreImage
import Foundation
import ImageIO
import Vision
#if compiler(>=6.2)
import DataDetection
#endif

struct Failure: Error { let reason: String }

let input = FileHandle.standardInput, output = FileHandle.standardOutput

func read() -> Data? {
	guard let digits = try? input.read(upToCount: 12), digits.count == 12,
		let length = Int(String(decoding: digits, as: UTF8.self))
	else { return nil }
	if length == 0 { return Data() }
	guard let bytes = try? input.read(upToCount: length), bytes.count == length else { return nil }
	return bytes
}

func write(_ bytes: Data) {
	output.write(Data(String(format: "%012d", bytes.count).utf8))
	output.write(bytes)
}

// The picture upright, as its EXIF orientation says.
func decode(_ bytes: Data) throws -> CGImage {
	guard let source = CGImageSourceCreateWithData(bytes as CFData, nil),
		let image = CGImageSourceCreateImageAtIndex(source, 0, nil)
	else { throw Failure(reason: "could not decode image BLOB (expected a format ImageIO reads, e.g. PNG or JPEG)") }
	let properties = CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any]
	guard let orientation = properties?[kCGImagePropertyOrientation] as? Int32, orientation != 1 else { return image }
	let upright = CIImage(cgImage: image).oriented(forExifOrientation: orientation)
	return CIContext().createCGImage(upright, from: upright.extent) ?? image
}

// A picture and how its normalized positions, from the bottom left, lie on the one given.
struct Page {
	var image: CGImage
	let width: Double, height: Double
	var turned = 0.0  // radians, counterclockwise around the middle

	init(_ image: CGImage) {
		self.image = image
		width = Double(image.width)
		height = Double(image.height)
	}

	// A copy that is turned clockwise on white paper.
	func straightened(by degrees: Double) -> Page {
		guard degrees != 0,
			let canvas = CGContext(
				data: nil, width: image.width, height: image.height, bitsPerComponent: 8, bytesPerRow: 0,
				space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue)
		else { return self }
		var page = self
		page.turned = -degrees * .pi / 180
		let area = CGRect(x: 0, y: 0, width: width, height: height)
		canvas.setFillColor(CGColor(red: 1, green: 1, blue: 1, alpha: 1))
		canvas.fill(area)
		canvas.interpolationQuality = .high
		canvas.translateBy(x: width / 2, y: height / 2)
		canvas.rotate(by: page.turned)
		canvas.translateBy(x: -width / 2, y: -height / 2)
		canvas.draw(image, in: area)
		page.image = canvas.makeImage() ?? image
		return page
	}

	// x0, y0, x1, y1 in pixels of the picture given, from its top left.
	func box(_ rect: CGRect) -> [Double] {
		var xs = [Double](), ys = [Double]()
		for (x, y) in [(rect.minX, rect.minY), (rect.maxX, rect.minY), (rect.minX, rect.maxY), (rect.maxX, rect.maxY)] {
			let right = (x - 0.5) * width, up = (y - 0.5) * height
			xs.append(width / 2 + right * cos(turned) + up * sin(turned))
			ys.append(height / 2 - (up * cos(turned) - right * sin(turned)))
		}
		return [xs.min()!, ys.min()!, xs.max()!, ys.max()!]
	}
}

func perform(_ request: VNImageBasedRequest, on image: CGImage) throws {
	try VNImageRequestHandler(cgImage: image).perform([request])
}

func objects(_ kind: String, on page: Page) throws -> [[String: Any]] {
	func entry(_ label: String?, _ confidence: Float, _ box: CGRect?) -> [String: Any] {
		var found: [String: Any] = ["confidence": Double(confidence) * 100]
		if let label { found["label"] = label }
		if let box { found["box"] = page.box(box) }
		return found
	}
	func boxes(_ request: VNImageBasedRequest) throws -> [[String: Any]] {
		try perform(request, on: page.image)
		return (request.results as? [VNDetectedObjectObservation] ?? []).map { entry(nil, $0.confidence, $0.boundingBox) }
	}
	switch kind {
	case "labels":
		let request = VNClassifyImageRequest()
		try perform(request, on: page.image)
		return (request.results ?? []).filter { $0.confidence >= 0.1 }.sorted { $0.confidence > $1.confidence }
			.map { entry($0.identifier, $0.confidence, nil) }
	case "animals":
		let request = VNRecognizeAnimalsRequest()
		try perform(request, on: page.image)
		return (request.results ?? []).map { entry($0.labels.first?.identifier, $0.confidence, $0.boundingBox) }
	case "faces": return try boxes(VNDetectFaceRectanglesRequest())
	case "people":
		let request = VNDetectHumanRectanglesRequest()
		request.upperBodyOnly = false
		return try boxes(request)
	case "rectangles":
		let request = VNDetectRectanglesRequest()
		request.maximumObservations = 0
		request.minimumSize = 0.05
		request.minimumAspectRatio = 0.05
		return try boxes(request)
	default: throw Failure(reason: "unknown kind '\(kind)'")
	}
}

func embedding(of image: CGImage) throws -> [Double] {
	let request = VNGenerateImageFeaturePrintRequest()
	try perform(request, on: image)
	guard let print = request.results?.first as? VNFeaturePrintObservation, print.elementType == .float else {
		throw Failure(reason: "Vision gave no embedding")
	}
	return print.data.withUnsafeBytes { $0.bindMemory(to: Float.self).prefix(print.elementCount).map(Double.init) }
}

// The page in a photo, cut out and seen from straight above, as a PNG; empty without one.
func straightenedPage(in image: CGImage) throws -> Data {
	let request = VNDetectDocumentSegmentationRequest()
	try perform(request, on: image)
	guard let page = request.results?.first, page.confidence >= 0.5 else { return Data() }
	func corner(_ point: CGPoint) -> CIVector {
		CIVector(x: point.x * CGFloat(image.width), y: point.y * CGFloat(image.height))
	}
	let flat = CIImage(cgImage: image).applyingFilter(
		"CIPerspectiveCorrection",
		parameters: [
			"inputTopLeft": corner(page.topLeft), "inputTopRight": corner(page.topRight),
			"inputBottomLeft": corner(page.bottomLeft), "inputBottomRight": corner(page.bottomRight),
		])
	guard let png = CIContext().pngRepresentation(of: flat, format: .RGBA8, colorSpace: CGColorSpace(name: CGColorSpace.sRGB)!)
	else { throw Failure(reason: "could not write the page as a PNG") }
	return png
}

#if compiler(>=6.2)
@available(macOS 26.0, *)
func described(_ details: DataDetector.Match.SemanticDetails) -> (kind: String, value: String, unit: String?)? {
	switch details {
	case .moneyAmount(let money): return ("money", "\(money.amount)", money.currency.identifier)
	case .calendarEvent(let event):
		guard let date = event.startDate else { return nil }
		let format = DateFormatter()
		format.locale = Locale(identifier: "en_US_POSIX")
		format.timeZone = event.startTimeZone ?? .current
		format.dateFormat = event.allDay ? "yyyy-MM-dd" : "yyyy-MM-dd HH:mm:ss"
		return ("date", format.string(from: date), nil)
	case .emailAddress(let email): return ("email", email.emailAddress, nil)
	case .phoneNumber(let phone): return ("phone", phone.phoneNumber, nil)
	case .postalAddress(let address): return ("address", address.fullAddress, nil)
	case .link(let link): return ("link", link.url.absoluteString, nil)
	case .shipmentTrackingNumber(let parcel): return ("tracking_number", parcel.trackingNumber, parcel.carrier)
	case .flightNumber(let flight): return ("flight", "\(flight.airlineCode)\(flight.flightNumber)", nil)
	case .measurement(let measure): return ("measurement", "\(measure.value)", measure.possibleDimensions.first?.symbol)
	case .paymentIdentifier(let payment): return ("payment", payment.identifier, nil)
	@unknown default: return nil
	}
}

@available(macOS 26.0, *)
func document(on page: Page, languages: [String]?, words: [String]) async throws -> [String: Any] {
	var request = RecognizeDocumentsRequest()
	if let languages {
		request.textRecognitionOptions.recognitionLanguages = languages.map { Locale.Language(identifier: $0) }
	} else {
		request.textRecognitionOptions.automaticallyDetectLanguage = true
	}
	request.textRecognitionOptions.customWords = words
	guard let found = try await request.perform(on: page.image).first?.document else { return ["text": ""] }
	func box(_ region: NormalizedRegion) -> [Double] { page.box(region.boundingBox.cgRect) }
	var reply: [String: Any] = ["text": found.text.transcript]
	if let title = found.title?.transcript { reply["title"] = title }
	reply["paragraphs"] = found.paragraphs.map { ["text": $0.transcript, "box": box($0.boundingRegion)] }
	reply["tables"] = found.tables.map { table in
		// A merged cell stands in the first of the cells it covers, as in read_pdf.
		let cells = table.rows.joined()
		let columns = (cells.map { $0.columnRange.upperBound }.max() ?? -1) + 1
		var rows = Array(repeating: Array(repeating: "", count: columns), count: table.rows.count)
		for cell in cells where cell.rowRange.lowerBound < rows.count {
			rows[cell.rowRange.lowerBound][cell.columnRange.lowerBound] = cell.content.text.transcript
		}
		return ["rows": rows, "box": box(table.boundingRegion)]
	}
	reply["lists"] = found.lists.map { list in
		["rows": list.items.map { [$0.markerString, $0.itemString] }, "box": box(list.boundingRegion)]
	}
	reply["data"] = found.text.detectedData.compactMap { data -> [String: Any]? in
		guard let known = described(data.match.details) else { return nil }
		var entry: [String: Any] = ["kind": known.kind, "value": known.value, "box": box(data.boundingRegion)]
		if let unit = known.unit { entry["unit"] = unit }
		// Vision gives no range for what stands at the very end of the page; the line there is it.
		let area = data.boundingRegion.boundingBox.cgRect
		let line = found.text.lines.first { $0.boundingBox.cgRect.contains(CGPoint(x: area.midX, y: area.midY)) }
		if let text = data.match.range.map({ String(found.text.transcript[$0]) }) ?? line?.transcript {
			entry["text"] = text
		}
		return entry
	}
	return reply
}
#endif

func answer(_ query: [String: Any], _ bytes: Data) async throws -> ([String: Any], Data) {
	let image = try decode(bytes)
	switch query["task"] as? String {
	case "objects": return (["objects": try objects(query["kind"] as? String ?? "", on: Page(image))], Data())
	case "embedding": return (["embedding": try embedding(of: image)], Data())
	case "straighten": return ([:], try straightenedPage(in: image))
	case "document":
		#if compiler(>=6.2)
		if #available(macOS 26.0, *) {
			let page = Page(image).straightened(by: query["tilt"] as? Double ?? 0)
			let words = query["words"] as? [String] ?? []
			return (try await document(on: page, languages: query["languages"] as? [String], words: words), Data())
		}
		throw Failure(reason: "reading a document needs macOS 26 or later")
		#else
		throw Failure(reason: "this build was made without the macOS 26 SDK, which reading a document needs")
		#endif
	default: throw Failure(reason: "unknown task")
	}
}

@main
struct Tool {
	static func main() async {
		while true {
			alarm(300)  // the models take memory; the next request starts another process
			guard let query = read(), let image = read() else { return }
			alarm(0)
			var reply: [String: Any] = [:], picture = Data()
			do {
				let fields = try JSONSerialization.jsonObject(with: query) as? [String: Any]
				(reply, picture) = try await answer(fields ?? [:], image)
			} catch let failure as Failure {
				reply = ["refused": failure.reason]
			} catch {
				reply = ["error": error.localizedDescription]
			}
			write((try? JSONSerialization.data(withJSONObject: reply)) ?? Data("{}".utf8))
			write(picture)
		}
	}
}
