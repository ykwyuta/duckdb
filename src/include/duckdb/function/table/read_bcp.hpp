//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/table/read_bcp.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/table_function.hpp"
#include "duckdb/function/built_in_functions.hpp"

namespace duckdb {

//! Reads data files written by the SQL Server bcp utility in native (-n) or unicode native (-N) format
struct ReadBCPTableFunction {
	//! The function that reads a single bcp data file
	static TableFunction GetSingleFileFunction();
	//! read_bcp: the single-file function wrapped into a multi-file function
	static TableFunction GetFunction();
	static void RegisterFunction(BuiltinFunctions &set);
};

//! COPY ... FROM ... (FORMAT bcp)
struct BCPCopyFunction {
	static void RegisterFunction(BuiltinFunctions &set);
};

} // namespace duckdb
