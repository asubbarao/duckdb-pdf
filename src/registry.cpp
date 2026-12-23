// Registration: one public name per family of functions.
#include "registry.hpp"
#include "pdf_function_docs.hpp"
#include "pdf_options.hpp"

namespace duckdb {
namespace pdf {

static unique_ptr<FunctionData> PdfTableFamilyBind(ClientContext &context, TableFunctionBindInput &input,
                                                   vector<LogicalType> &types, vector<Identifier> &names) {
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
			if (selected->second.IsNull())
				throw BinderException("%s: %s must not be NULL", info.name, info.selector);
			mode = StringUtil::Lower(StringValue::Get(selected->second));
			parameters.erase(selected);
		}
	}
	if (info.name == "pdf_render") {
		auto directory = parameters.find(Identifier("output_dir"));
		if (directory != parameters.end()) {
			if (directory->second.IsNull())
				throw BinderException("pdf_render: output_dir must not be NULL");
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
				throw BinderException("%s: option '%s' is not supported for %s '%s'", info.name,
				                      parameter.first.GetIdentifierName(),
				                      info.selector.empty() ? "mode" : info.selector, mode);
			if (parameter.second.IsNull())
				throw BinderException("%s: option '%s' must not be NULL", info.name,
				                      parameter.first.GetIdentifierName());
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
	throw BinderException("%s: unsupported %s '%s' for input type %s", info.name,
	                      info.selector.empty() ? "mode" : info.selector, mode, inputs[0].type().ToString());
}

TableFunction PdfTableFamily::Function(const vector<LogicalType> &arguments) const {
	TableFunction function(Identifier(info->name), arguments, nullptr, PdfTableFamilyBind);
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

// DuckDB 2.0 turns an exception from a scalar that is not marked fallible into an INTERNAL
// error. Every pdf scalar reads a path or blob that can be bad, so all of them are fallible.
void PdfRegistry::RegisterFunction(ScalarFunction function) {
	if (function.GetSignature().GetParameterCount() > 0 &&
	    function.GetSignature().GetParameter(0).GetType() == LogicalType::VARCHAR &&
	    function.name.GetIdentifierName().compare(0, 7, "pdf_to_") == 0) {
		function.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	}
	function.SetFallible();
	CreateScalarFunctionInfo info(std::move(function));
	info.functions.ApplyToFunctions([&](ScalarFunction &overload) { AddPdfFunctionDocs(overload, info); });
	loader.RegisterFunction(std::move(info));
}

void PdfRegistry::RegisterFunction(ScalarFunctionSet functions) {
	const bool path_converter = functions.name.GetIdentifierName().compare(0, 7, "pdf_to_") == 0;
	functions.ApplyToFunctions([path_converter](ScalarFunction &function) {
		if (path_converter && function.GetSignature().GetParameterCount() > 0 &&
		    function.GetSignature().GetParameter(0).GetType() == LogicalType::VARCHAR) {
			function.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
		}
	});
	functions.SetFallible();
	CreateScalarFunctionInfo info(std::move(functions));
	info.functions.ApplyToFunctions([&](ScalarFunction &overload) { AddPdfFunctionDocs(overload, info); });
	loader.RegisterFunction(std::move(info));
}

void PdfRegistry::RegisterFunction(TableFunction function) {
	CreateTableFunctionInfo info(std::move(function));
	info.functions.ApplyToFunctions([&](TableFunction &overload) { AddPdfFunctionDocs(overload, info); });
	loader.RegisterFunction(std::move(info));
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
	RegisterFunction(readers.Function({LogicalType::VARCHAR}));
	RegisterFunction(census.Function({LogicalType::VARCHAR}));
	RegisterFunction(objects.Function({LogicalType::VARCHAR}));
	RegisterFunction(split.Function({LogicalType::VARCHAR, LogicalType::VARCHAR}));
	TableFunctionSet render_set("pdf_render");
	render_set.AddFunction(render.Function({LogicalType::VARCHAR}));
	render_set.AddFunction(render.Function({LogicalType::LIST(LogicalType::VARCHAR)}));
	RegisterFunction(std::move(render_set));
}

} // namespace pdf
} // namespace duckdb
