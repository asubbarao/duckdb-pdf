// Registration: one public name per family of functions.
#include "registry.hpp"
#include "pdf_function_docs.hpp"
#include "pdf_input.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

// The modes of a family, or those that take an option.
static vector<string> ModesWith(const PdfTableFamilyInfo &info, const Identifier *option) {
	vector<string> modes;
	for (auto &variant : info.variants) {
		auto options = variant.second.GetSignature().GetTypedKwargs();
		if (option && (!options || !options->Find(*option)))
			continue;
		if (std::find(modes.begin(), modes.end(), variant.first) == modes.end()) // once for a path, once for a list
			modes.push_back(variant.first);
	}
	return modes;
}

static unique_ptr<FunctionData> PdfTableFamilyBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &types, vector<Identifier> &names) {
	CheckNoNullArguments(input);
	// Replacing the bound function also replaces function_info. Retain ownership
	// of the descriptor until the delegated binder has finished using it.
	auto owner = input.table_function.function_info;
	auto &info = owner->Cast<PdfTableFamilyInfo>();
	auto parameters = input.named_parameters;
	auto inputs = input.inputs;
	auto mode = info.default_mode;
	if (!info.selector.empty()) {
		auto selected = parameters.find(Identifier(info.selector));
		if (selected != parameters.end()) {
			mode = StringUtil::Lower(StringValue::Get(selected->second));
			parameters.erase(selected);
		}
	}
	if (info.name == "pdf_render") {
		auto directory = parameters.find(Identifier("output_dir"));
		if (directory != parameters.end()) {
			mode = "write";
			inputs.push_back(directory->second);
			parameters.erase(directory);
		}
	}
	for (auto &variant : info.variants) {
		if (variant.first != mode || variant.second.GetSignature().GetParameter(0).GetType() != inputs[0].type())
			continue;
		auto function = variant.second;
		auto options = function.GetSignature().GetTypedKwargs();
		for (auto &parameter : parameters) {
			if (!options || !options->Find(parameter.first))
				throw BinderException("%s: option '%s' is not supported for %s '%s', only for %s", info.name,
				                      parameter.first.GetIdentifierName(), info.selector, mode,
				                      QuotedList(ModesWith(info, &parameter.first)));
		}
		function.name = Identifier(info.name);
		input.table_function = BoundTableFunction(function);
		input.table_function.SetCallArguments(inputs, parameters);
		TableFunctionBindInput delegated(inputs, parameters, input.input_table_types, input.input_table_names,
		                                 function.function_info.get(), input.binder, input.table_function, input.ref,
		                                 input.input_plan);
		delegated.multi_file_input = input.multi_file_input;
		return function.bind(context, delegated, types, names);
	}
	const auto modes = QuotedList(ModesWith(info, nullptr));
	if (mode.empty()) {
		throw BinderException("%s: option '%s' is required: %s", info.name, info.selector, modes);
	}
	// Words have more columns than the grains and a function of their own.
	const bool words = info.name == "read_pdf" && (mode == "word" || mode == "words");
	throw BinderException("%s: unsupported %s '%s'; it must be one of %s%s", info.name, info.selector, mode, modes,
	                      words ? ". For words, use read_pdf_words" : "");
}

TableFunction WithFileList(TableFunction function) {
	function.GetSignature().GetParameter(0).SetType(LogicalType::LIST(LogicalType::VARCHAR));
	return function;
}

// PdfTableFamilyBind puts a variant in the place of the family, so this never runs. Without
// a scan function DuckDB raises an internal error for a subquery or a column as argument.
static void PdfTableFamilyScan(ClientContext &, TableFunctionInput &, DataChunk &) {
	throw InternalException("A family of PDF functions was scanned");
}

TableFunction PdfTableFamily::Function(const vector<LogicalType> &arguments) const {
	TableFunction function(Identifier(info->name), arguments, PdfTableFamilyScan, PdfTableFamilyBind);
	function.function_info = info;
	if (!info->selector.empty())
		AddNamedParameter(function, info->selector.c_str(), LogicalType::VARCHAR);
	if (info->name == "pdf_render")
		AddNamedParameter(function, "output_dir", LogicalType::VARCHAR);
	std::set<string> added;
	for (auto &variant : info->variants) {
		auto options = variant.second.GetSignature().GetTypedKwargs();
		if (!options)
			continue;
		for (auto &name : options->GetNames()) {
			if (added.insert(name.GetIdentifierName()).second)
				AddNamedParameter(function, name.GetIdentifierName().c_str(), options->Find(name)->type);
		}
	}
	return function;
}

// Every pdf scalar works through whole documents, so it stops when the query is cancelled.
static void MakeInterruptible(ScalarFunction &function) {
	auto call = function.GetFunctionCallback();
	function.SetFunctionCallback([call](DataChunk &args, ExpressionState &state, Vector &result) {
		InterruptScope interrupt(state.GetContext());
		call(args, state, result);
		// Poppler ends early when it is stopped, without an error.
		pdf_interrupt::Check();
	});
}

// DuckDB 2.0 turns an exception from a scalar that is not marked fallible into an INTERNAL
// error. Every pdf scalar reads a path or blob that can be bad, so all of them are fallible.
void PdfRegistry::RegisterFunction(ScalarFunction function) {
	function.SetFallible();
	CreateScalarFunctionInfo info(std::move(function));
	info.functions.ApplyToFunctions([&](ScalarFunction &overload) {
		MakeInterruptible(overload);
		AddPdfFunctionDocs(overload, info);
	});
	loader.RegisterFunction(std::move(info));
}

void PdfRegistry::RegisterFunction(ScalarFunctionSet functions) {
	functions.SetFallible();
	CreateScalarFunctionInfo info(std::move(functions));
	info.functions.ApplyToFunctions([&](ScalarFunction &overload) {
		MakeInterruptible(overload);
		AddPdfFunctionDocs(overload, info);
	});
	loader.RegisterFunction(std::move(info));
}

void PdfRegistry::RegisterFunction(TableFunction function) {
	CreateTableFunctionInfo info(std::move(function));
	info.functions.ApplyToFunctions([&](TableFunction &overload) { AddPdfFunctionDocs(overload, info); });
	loader.RegisterFunction(std::move(info));
}

void PdfRegistry::RegisterReader(TableFunction function) {
	TableFunctionSet functions(function.name);
	functions.AddFunction(WithFileList(function));
	functions.AddFunction(std::move(function));
	RegisterFunction(std::move(functions));
}

void PdfRegistry::RegisterFunction(TableFunctionSet functions) {
	CreateTableFunctionInfo info(std::move(functions));
	info.functions.ApplyToFunctions([&](TableFunction &overload) { AddPdfFunctionDocs(overload, info); });
	loader.RegisterFunction(std::move(info));
}

void PdfRegistry::RegisterFunction(CopyFunction function) {
	loader.RegisterFunction(std::move(function));
}

void PdfRegistry::RegisterVolatile(ScalarFunction function) {
	function.SetVolatile();
	RegisterFunction(std::move(function));
}

void PdfRegistry::RegisterVolatile(ScalarFunctionSet functions) {
	functions.ApplyToFunctions([](ScalarFunction &function) { function.SetVolatile(); });
	RegisterFunction(std::move(functions));
}

void PdfRegistry::RegisterFamilies() {
	for (auto *family : {&readers, &census, &objects, &render}) {
		RegisterReader(family->Function({LogicalType::VARCHAR}));
	}
	RegisterFunction(split.Function({LogicalType::VARCHAR, LogicalType::VARCHAR}));
}

} // namespace pdf
} // namespace duckdb
