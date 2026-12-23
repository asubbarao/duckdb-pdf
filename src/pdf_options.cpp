// Named parameters shared by the readers.
#include "pdf_options.hpp"
#include "pdf_input.hpp"

namespace duckdb {
namespace pdf {

// MAP(VARCHAR,VARCHAR) → ordered (key,value) pairs for Tess SetVariable.
static void ParseStringMapValue(const Value &v, vector<pair<string, string>> &out, const char *param_name) {
	if (v.IsNull()) {
		return;
	}
	if (v.type().id() != LogicalTypeId::MAP) {
		throw InvalidInputException("%s must be MAP(VARCHAR, VARCHAR)", param_name);
	}
	for (auto &entry : MapValue::GetChildren(v)) {
		auto &kv = StructValue::GetChildren(entry);
		if (kv.size() < 2 || kv[0].IsNull()) {
			continue;
		}
		string key = StringValue::Get(kv[0]);
		string val = kv[1].IsNull() ? string() : kv[1].ToString();
		out.emplace_back(std::move(key), std::move(val));
	}
}

void ParseStringMapValueStd(const Value &v, std::vector<std::pair<std::string, std::string>> &out,
                            const char *param_name) {
	vector<pair<string, string>> tmp;
	ParseStringMapValue(v, tmp, param_name);
	out.clear();
	out.reserve(tmp.size());
	for (auto &p : tmp) {
		out.emplace_back(std::string(p.first), std::string(p.second));
	}
}

void PdfCheckOcrPaths(ClientContext &context, const PdfOptions &opt) {
	if (!opt.ocr_plugin.empty()) {
		PdfCheckProcessAccess(context);
		PdfCheckAccess(context, opt.ocr_plugin);
	}
	if (!opt.ocr_config.empty())
		PdfCheckAccess(context, opt.ocr_config);
	if (!opt.tessdata_dir.empty())
		PdfCheckAccess(context, opt.tessdata_dir, FileType::FILE_TYPE_DIR);
}

void ValidatePageRange(const PdfOptions &o) {
	if (o.first_page < 1) {
		throw InvalidInputException("%s: first_page must be >= 1 (got %d)", o.function, o.first_page);
	}
	if (o.last_page == 0 || o.last_page < -1) {
		throw InvalidInputException("%s: last_page must be >= 1 (got %d)", o.function, o.last_page);
	}
	if (o.last_page > 0 && o.last_page < o.first_page) {
		throw InvalidInputException("%s: last_page (%d) must be >= first_page (%d)", o.function, o.last_page,
		                            o.first_page);
	}
}

void ParseNamed(const TableFunctionBindInput &input, PdfOptions &o) {
	o.function = input.table_function.GetName().GetIdentifierName();
	bool ocr_explicitly_disabled = false;
	bool auto_ocr_explicitly_enabled = false;
	for (auto &kv : input.named_parameters) {
		auto key = StringUtil::Lower(kv.first.GetIdentifierName());
		if (key == "ocr") {
			o.force_ocr = BooleanValue::Get(kv.second);
			ocr_explicitly_disabled = !o.force_ocr;
		} else if (key == "auto_ocr") {
			o.auto_ocr = BooleanValue::Get(kv.second);
			auto_ocr_explicitly_enabled = o.auto_ocr;
		} else if (key == "ocr_language") {
			o.ocr_language = StringValue::Get(kv.second);
		} else if (key == "ocr_dpi") {
			if (kv.second.type().id() == LogicalTypeId::LIST) {
				o.ocr_dpi_was_list = true;
				o.ocr_dpis.clear();
				for (const auto &value : ListValue::GetChildren(kv.second)) {
					if (value.IsNull()) {
						throw InvalidInputException(
						    "%s: ocr_dpi list must not contain NULL; expected INTEGER or LIST(INTEGER)", o.function);
					}
					try {
						auto converted = value.DefaultCastAs(LogicalType::INTEGER);
						if (DoubleValue::Get(value.DefaultCastAs(LogicalType::DOUBLE)) !=
						    IntegerValue::Get(converted)) {
							throw InvalidInputException("ocr_dpi must contain whole-number resolutions");
						}
						o.ocr_dpis.push_back(IntegerValue::Get(converted));
					} catch (const std::exception &) {
						throw InvalidInputException(
						    "%s: ocr_dpi must be an INTEGER or LIST(INTEGER) that can be cast to whole numbers",
						    o.function);
					}
				}
			} else {
				o.ocr_dpi_was_list = false;
				if (kv.second.IsNull()) {
					throw InvalidInputException("%s: ocr_dpi must not be NULL; expected INTEGER or LIST(INTEGER)",
					                            o.function);
				}
				try {
					auto converted = kv.second.DefaultCastAs(LogicalType::INTEGER);
					if (DoubleValue::Get(kv.second.DefaultCastAs(LogicalType::DOUBLE)) !=
					    IntegerValue::Get(converted)) {
						throw InvalidInputException("ocr_dpi must be a whole-number resolution");
					}
					o.ocr_dpi = IntegerValue::Get(converted);
				} catch (const std::exception &) {
					throw InvalidInputException(
					    "%s: ocr_dpi must be an INTEGER or LIST(INTEGER) that can be cast to a whole number",
					    o.function);
				}
				o.ocr_dpis.clear();
			}
		} else if (key == "ocr_verify_layer") {
			o.ocr_verify_layer = BooleanValue::Get(kv.second);
		} else if (key == "ocr_layer_agreement") {
			o.ocr_layer_agreement = DoubleValue::Get(kv.second);
		} else if (key == "ocr_smooth") {
			o.ocr_smooth = DoubleValue::Get(kv.second);
		} else if (key == "ocr_psm") {
			o.ocr_psm = IntegerValue::Get(kv.second);
		} else if (key == "ocr_oem") {
			o.ocr_oem = IntegerValue::Get(kv.second);
		} else if (key == "ocr_preprocess") {
			o.ocr_preprocess = BooleanValue::Get(kv.second);
		} else if (key == "ocr_retry") {
			o.ocr_retry = BooleanValue::Get(kv.second);
		} else if (key == "tessdata_dir") {
			o.tessdata_dir = StringValue::Get(kv.second);
		} else if (key == "layout") {
			o.layout = StringValue::Get(kv.second);
		} else if (key == "parse_tables") {
			o.parse_tables = BooleanValue::Get(kv.second);
		} else if (key == "force") {
			o.force_tables = BooleanValue::Get(kv.second);
		} else if (key == "password") {
			o.password = StringValue::Get(kv.second);
		} else if (key == "first_page") {
			o.first_page = IntegerValue::Get(kv.second);
		} else if (key == "last_page") {
			o.last_page = IntegerValue::Get(kv.second);
		} else if (key == "ignore_errors") {
			o.ignore_errors = BooleanValue::Get(kv.second);
		} else if (key == "ocr_backend") {
			o.ocr_backend = StringValue::Get(kv.second);
		} else if (key == "ocr_plugin") {
			o.ocr_plugin = StringValue::Get(kv.second);
		} else if (key == "ocr_endpoint") {
			o.ocr_endpoint = StringValue::Get(kv.second);
		} else if (key == "ocr_vars") {
			o.ocr_vars.clear();
			ParseStringMapValue(kv.second, o.ocr_vars, (o.function + ": ocr_vars").c_str());
		} else if (key == "ocr_config") {
			o.ocr_config = StringValue::Get(kv.second);
		}
	}
	if (ocr_explicitly_disabled && !auto_ocr_explicitly_enabled) {
		o.auto_ocr = false;
	}

	// Validate up front so bad input fails with a clear message instead of
	// silently returning zero rows or feeding out-of-range values to the
	// rendering / OCR engines (a huge dpi can OOM; an out-of-range psm/oem is
	// cast into an undefined enum).
	if (o.ocr_dpi_was_list && o.ocr_dpis.empty()) {
		throw InvalidInputException("%s: ocr_dpi list must not be empty", o.function);
	}
	if (!o.ocr_dpi_was_list && (o.ocr_dpi < 1 || o.ocr_dpi > 2400)) {
		throw InvalidInputException("%s: ocr_dpi must be between 1 and 2400 (got %d)", o.function, o.ocr_dpi);
	}
	if (!o.ocr_dpis.empty() && o.ocr_dpis.size() > 5) {
		throw InvalidInputException("%s: ocr_dpi list must contain at most 5 resolutions", o.function);
	}
	for (auto dpi : o.ocr_dpis) {
		if (dpi < 1 || dpi > 2400) {
			throw InvalidInputException("%s: every ocr_dpi resolution must be between 1 and 2400 (got %d)", o.function,
			                            dpi);
		}
	}
	if (o.ocr_layer_agreement < 0.0 || o.ocr_layer_agreement > 1.0) {
		throw InvalidInputException("%s: ocr_layer_agreement must be between 0 and 1", o.function);
	}
	if (o.ocr_psm < 0 || o.ocr_psm > 13) {
		throw InvalidInputException("%s: ocr_psm must be between 0 and 13 (got %d)", o.function, o.ocr_psm);
	}
	if (o.ocr_oem < 0 || o.ocr_oem > 3) {
		throw InvalidInputException("%s: ocr_oem must be between 0 and 3 (got %d)", o.function, o.ocr_oem);
	}
	if (o.ocr_smooth < 0.0 || o.ocr_smooth > 50.0) {
		throw InvalidInputException(
		    "ocr_smooth must be between 0 and 50 (tenths of a pixel at 300 DPI; maximum 5 pixels)");
	}
	ValidateLayout(o.layout, o.function);
	ValidatePageRange(o);
	// ocr_backend name is validated via BackendFromString so typos fail fast.
	try {
		(void)pdf_ocr::BackendFromString(o.ocr_backend, o.function.c_str());
	} catch (const std::exception &e) {
		throw InvalidInputException("%s", string(e.what()));
	}
}

void AddNamedParameter(TableFunction &fn, const char *name, const LogicalType &type) {
	auto &signature = fn.GetSignature();
	auto add = [&](TypedKwargs &options) {
		options.Add(name, type);
	};
	if (signature.GetTypedKwargs()) {
		signature.ExtendTypedKwargs(add);
	} else {
		signature.WithTypedKwargs("options", add);
	}
}

void AddOcrNamedParams(TableFunction &fn) {
	AddNamedParameter(fn, "ocr", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "auto_ocr", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "ocr_language", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_dpi", LogicalType::ANY);
	AddNamedParameter(fn, "ocr_verify_layer", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "ocr_layer_agreement", LogicalType::DOUBLE);
	AddNamedParameter(fn, "ocr_smooth", LogicalType::DOUBLE);
	AddNamedParameter(fn, "ocr_psm", LogicalType::INTEGER);
	AddNamedParameter(fn, "ocr_oem", LogicalType::INTEGER);
	AddNamedParameter(fn, "ocr_preprocess", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "ocr_retry", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "tessdata_dir", LogicalType::VARCHAR);
	AddNamedParameter(fn, "parse_tables", LogicalType::BOOLEAN);
	AddNamedParameter(fn, "password", LogicalType::VARCHAR);
	AddNamedParameter(fn, "first_page", LogicalType::INTEGER);
	AddNamedParameter(fn, "last_page", LogicalType::INTEGER);
	AddNamedParameter(fn, "ocr_backend", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_plugin", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_endpoint", LogicalType::VARCHAR);
	AddNamedParameter(fn, "ocr_vars", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	AddNamedParameter(fn, "ocr_config", LogicalType::VARCHAR);
}

void AddCommonNamedParams(TableFunction &fn) {
	AddOcrNamedParams(fn);
}

} // namespace pdf
} // namespace duckdb
