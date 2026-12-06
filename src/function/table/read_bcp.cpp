#include "duckdb/function/table/read_bcp.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/function/encoding_function.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "utf8proc_wrapper.hpp"

#include <algorithm>
#include <cmath>
#include <map>

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Layout of a bcp data file
//===--------------------------------------------------------------------===//
//! The SQL Server types a field can be stored as / a column can have
enum class BCPType : uint8_t {
	BIT,
	TINYINT,
	SMALLINT,
	INT,
	BIGINT,
	REAL,
	FLOAT,
	DECIMAL,
	MONEY,
	SMALLMONEY,
	DATETIME,
	SMALLDATETIME,
	DATE,
	TIME,
	DATETIME2,
	DATETIMEOFFSET,
	UNIQUEIDENTIFIER,
	CHAR,
	NCHAR,
	BINARY,
	VARIANT
};

//! A field of a record in the data file
struct BCPField {
	//! How the field is stored in the file
	BCPType type = BCPType::BINARY;
	//! The size of the length prefix in bytes (0, 1, 2, 4 or 8)
	uint8_t prefix_length = 0;
	//! The size of a field that has neither a prefix nor a terminator
	idx_t length = 0;
	//! The bytes that end the field (character format)
	string terminator;
	//! The column the field is read into - invalid for a field that is skipped
	optional_idx column;
};

//! A column produced by the reader
struct BCPColumn {
	string name;
	//! The SQL Server type of the column
	BCPType type = BCPType::BINARY;
	//! Precision and scale of a decimal - the scale is the fractional seconds precision for time types
	optional_idx precision;
	optional_idx scale;
	//! The field the column is read from
	idx_t field = 0;
};

struct BCPLayout {
	vector<BCPField> fields;
	vector<BCPColumn> columns;
};

struct BCPTypeName {
	const char *name;
	BCPType type;
};

//! The type names of format files ("host file data types")
constexpr BCPTypeName FORMAT_FILE_TYPES[] = {
    {"SQLBIT", BCPType::BIT},
    {"SQLTINYINT", BCPType::TINYINT},
    {"SQLSMALLINT", BCPType::SMALLINT},
    {"SQLINT", BCPType::INT},
    {"SQLBIGINT", BCPType::BIGINT},
    {"SQLFLT4", BCPType::REAL},
    {"SQLFLT8", BCPType::FLOAT},
    {"SQLDECIMAL", BCPType::DECIMAL},
    {"SQLNUMERIC", BCPType::DECIMAL},
    {"SQLMONEY", BCPType::MONEY},
    {"SQLMONEY4", BCPType::SMALLMONEY},
    {"SQLDATETIME", BCPType::DATETIME},
    {"SQLDATETIM4", BCPType::SMALLDATETIME},
    {"SQLDATE", BCPType::DATE},
    {"SQLTIME", BCPType::TIME},
    {"SQLDATETIME2", BCPType::DATETIME2},
    {"SQLDATETIM2", BCPType::DATETIME2},
    {"SQLDATETIMEOFFSET", BCPType::DATETIMEOFFSET},
    {"SQLUNIQUEID", BCPType::UNIQUEIDENTIFIER},
    {"SQLCHAR", BCPType::CHAR},
    {"SQLVARYCHAR", BCPType::CHAR},
    {"SQLTEXT", BCPType::CHAR},
    {"SQLNCHAR", BCPType::NCHAR},
    {"SQLNVARCHAR", BCPType::NCHAR},
    {"SQLNTEXT", BCPType::NCHAR},
    {"SQLXML", BCPType::NCHAR},
    {"SQLBINARY", BCPType::BINARY},
    {"SQLVARYBIN", BCPType::BINARY},
    {"SQLIMAGE", BCPType::BINARY},
    {"SQLUDT", BCPType::BINARY},
    {"SQLVARIANT", BCPType::VARIANT},
};

//! A SQL Server column type, with the prefix length bcp uses for it in native format
struct SQLServerTypeName {
	const char *name;
	BCPType type;
	uint8_t prefix_not_null;
	uint8_t prefix_nullable;
};

constexpr SQLServerTypeName SQL_SERVER_TYPES[] = {
    {"bit", BCPType::BIT, 1, 1},
    {"tinyint", BCPType::TINYINT, 0, 1},
    {"smallint", BCPType::SMALLINT, 0, 1},
    {"int", BCPType::INT, 0, 1},
    {"integer", BCPType::INT, 0, 1},
    {"bigint", BCPType::BIGINT, 0, 1},
    {"real", BCPType::REAL, 0, 1},
    {"float", BCPType::FLOAT, 0, 1},
    {"decimal", BCPType::DECIMAL, 1, 1},
    {"dec", BCPType::DECIMAL, 1, 1},
    {"numeric", BCPType::DECIMAL, 1, 1},
    {"money", BCPType::MONEY, 0, 1},
    {"smallmoney", BCPType::SMALLMONEY, 0, 1},
    {"datetime", BCPType::DATETIME, 0, 1},
    {"smalldatetime", BCPType::SMALLDATETIME, 0, 1},
    {"date", BCPType::DATE, 0, 1},
    {"time", BCPType::TIME, 0, 1},
    {"datetime2", BCPType::DATETIME2, 0, 1},
    {"datetimeoffset", BCPType::DATETIMEOFFSET, 0, 1},
    {"uniqueidentifier", BCPType::UNIQUEIDENTIFIER, 1, 1},
    {"char", BCPType::CHAR, 0, 2},
    {"varchar", BCPType::CHAR, 2, 2},
    {"text", BCPType::CHAR, 4, 4},
    {"nchar", BCPType::NCHAR, 0, 2},
    {"nvarchar", BCPType::NCHAR, 2, 2},
    {"sysname", BCPType::NCHAR, 2, 2},
    {"ntext", BCPType::NCHAR, 4, 4},
    {"xml", BCPType::NCHAR, 8, 8},
    {"binary", BCPType::BINARY, 0, 2},
    {"varbinary", BCPType::BINARY, 2, 2},
    {"image", BCPType::BINARY, 4, 4},
    {"timestamp", BCPType::BINARY, 2, 2},
    {"rowversion", BCPType::BINARY, 2, 2},
    {"hierarchyid", BCPType::BINARY, 8, 8},
    {"geometry", BCPType::BINARY, 8, 8},
    {"geography", BCPType::BINARY, 8, 8},
    {"sql_variant", BCPType::VARIANT, 4, 4},
};

constexpr idx_t SNIFF_ROW_LIMIT = 100000;
constexpr idx_t READ_BUFFER_SIZE = 1 << 20;

bool TryGetFormatFileType(const string &name, BCPType &result) {
	for (auto &entry : FORMAT_FILE_TYPES) {
		if (StringUtil::CIEquals(name, entry.name)) {
			result = entry.type;
			return true;
		}
	}
	return false;
}

BCPType GetFormatFileType(const string &name, const string &format_file) {
	BCPType result;
	if (!TryGetFormatFileType(name, result)) {
		throw InvalidInputException("read_bcp: unsupported data type \"%s\" in format file \"%s\"", name, format_file);
	}
	return result;
}

bool IsCharacterType(BCPType type) {
	return type == BCPType::CHAR || type == BCPType::NCHAR || type == BCPType::BINARY || type == BCPType::VARIANT;
}

//! The size of a value that is stored as a fixed number of bytes in native format - 0 for variable-size types
idx_t NativeLength(BCPType type) {
	switch (type) {
	case BCPType::BIT:
	case BCPType::TINYINT:
		return 1;
	case BCPType::SMALLINT:
		return 2;
	case BCPType::INT:
	case BCPType::REAL:
	case BCPType::SMALLMONEY:
	case BCPType::SMALLDATETIME:
		return 4;
	case BCPType::BIGINT:
	case BCPType::FLOAT:
	case BCPType::MONEY:
	case BCPType::DATETIME:
		return 8;
	case BCPType::DATE:
		return 3;
	// bcp always stores time values with 7 fractional digits
	case BCPType::TIME:
		return 5;
	case BCPType::DATETIME2:
		return 8;
	case BCPType::DATETIMEOFFSET:
		return 10;
	case BCPType::UNIQUEIDENTIFIER:
		return 16;
	case BCPType::DECIMAL:
		return 19;
	default:
		return 0;
	}
}

//! The type a column of the given SQL Server type is produced as
LogicalType GetColumnType(const BCPColumn &column) {
	switch (column.type) {
	case BCPType::BIT:
		return LogicalType::BOOLEAN;
	case BCPType::TINYINT:
		return LogicalType::UTINYINT;
	case BCPType::SMALLINT:
		return LogicalType::SMALLINT;
	case BCPType::INT:
		return LogicalType::INTEGER;
	case BCPType::BIGINT:
		return LogicalType::BIGINT;
	case BCPType::REAL:
		return LogicalType::FLOAT;
	case BCPType::FLOAT:
		return LogicalType::DOUBLE;
	case BCPType::DECIMAL: {
		auto width = column.precision.IsValid() ? column.precision.GetIndex() : 18;
		auto scale = column.scale.IsValid() ? column.scale.GetIndex() : 0;
		return LogicalType::DECIMAL(NumericCast<uint8_t>(width), NumericCast<uint8_t>(scale));
	}
	case BCPType::MONEY:
		return LogicalType::DECIMAL(19, 4);
	case BCPType::SMALLMONEY:
		return LogicalType::DECIMAL(10, 4);
	case BCPType::DATETIME:
	case BCPType::SMALLDATETIME:
	case BCPType::DATETIME2:
		return LogicalType::TIMESTAMP;
	case BCPType::DATE:
		return LogicalType::DATE;
	case BCPType::TIME:
		return LogicalType::TIME;
	case BCPType::DATETIMEOFFSET:
		return LogicalType::TIMESTAMP_TZ;
	case BCPType::UNIQUEIDENTIFIER:
		return LogicalType::UUID;
	case BCPType::CHAR:
	case BCPType::NCHAR:
		return LogicalType::VARCHAR;
	case BCPType::VARIANT:
		return LogicalType::VARCHAR;
	case BCPType::BINARY:
		return LogicalType::BLOB;
	default:
		throw InternalException("Unsupported BCPType");
	}
}

//! The type a field is decoded into, before it is converted to the type of its column
LogicalType GetReadType(const BCPField &field, const BCPColumn &column, bool utf8) {
	if ((field.type == BCPType::CHAR || field.type == BCPType::NCHAR) && column.type == BCPType::BINARY) {
		// binary values in character format are hexadecimal text
		return LogicalType::BLOB;
	}
	switch (field.type) {
	case BCPType::CHAR:
		// text in another encoding is collected as a blob and decoded afterwards
		return utf8 ? LogicalType::VARCHAR : LogicalType::BLOB;
	case BCPType::NCHAR:
	case BCPType::VARIANT:
		return LogicalType::VARCHAR;
	case BCPType::BINARY:
		return LogicalType::BLOB;
	default:
		return GetColumnType(column);
	}
}

//===--------------------------------------------------------------------===//
// Parsing of column specifications and format files
//===--------------------------------------------------------------------===//
//! Unescape a terminator as written in a format file (e.g. "\r\n")
string UnescapeTerminator(const string &input) {
	string result;
	for (idx_t i = 0; i < input.size(); i++) {
		if (input[i] != '\\' || i + 1 >= input.size()) {
			result += input[i];
			continue;
		}
		i++;
		switch (input[i]) {
		case 't':
			result += '\t';
			break;
		case 'n':
			result += '\n';
			break;
		case 'r':
			result += '\r';
			break;
		case '0':
			result += '\0';
			break;
		default:
			result += input[i];
			break;
		}
	}
	return result;
}

//! Terminators of unicode character fields are stored as UTF-16LE
string ToUTF16Terminator(const string &terminator) {
	bool is_utf16 = !terminator.empty() && terminator.size() % 2 == 0;
	for (idx_t i = 1; i < terminator.size(); i += 2) {
		is_utf16 = is_utf16 && terminator[i] == '\0';
	}
	if (is_utf16) {
		// format files written by bcp -w spell out the unicode terminator, e.g. "\t\0"
		return terminator;
	}
	string result;
	for (auto c : terminator) {
		result += c;
		result += '\0';
	}
	return result;
}

idx_t ParseIndex(const string &text, const string &what, const string &source) {
	auto trimmed = text;
	StringUtil::Trim(trimmed);
	idx_t result = 0;
	if (trimmed.empty() || trimmed.size() > 18) {
		throw InvalidInputException("read_bcp: invalid %s \"%s\" in %s", what, text, source);
	}
	for (auto c : trimmed) {
		if (!StringUtil::CharacterIsDigit(c)) {
			throw InvalidInputException("read_bcp: invalid %s \"%s\" in %s", what, text, source);
		}
		result = result * 10 + idx_t(c - '0');
	}
	return result;
}

void VerifyPrefixLength(idx_t prefix_length, const string &source) {
	if (prefix_length != 0 && prefix_length != 1 && prefix_length != 2 && prefix_length != 4 && prefix_length != 8) {
		throw InvalidInputException("read_bcp: invalid prefix length %llu in %s - expected 0, 1, 2, 4 or 8",
		                            prefix_length, source);
	}
}

void VerifyPrecisionAndScale(const BCPColumn &column, const string &source) {
	if (column.type == BCPType::DECIMAL && column.precision.IsValid()) {
		auto precision = column.precision.GetIndex();
		auto scale = column.scale.IsValid() ? column.scale.GetIndex() : 0;
		if (precision < 1 || precision > Decimal::MAX_WIDTH_DECIMAL || scale > precision) {
			throw InvalidInputException(
			    "read_bcp: invalid decimal precision/scale (%llu, %llu) for column \"%s\" in %s", precision, scale,
			    column.name, source);
		}
	}
	if ((column.type == BCPType::TIME || column.type == BCPType::DATETIME2 || column.type == BCPType::DATETIMEOFFSET) &&
	    column.scale.IsValid() && column.scale.GetIndex() > 7) {
		throw InvalidInputException("read_bcp: invalid fractional seconds precision %llu for column \"%s\" in %s",
		                            column.scale.GetIndex(), column.name, source);
	}
}

//! Parses a SQL Server column type, e.g. "int NOT NULL", "nvarchar(50)", "decimal(10, 2)" or "varbinary(max)"
void ParseSQLServerType(const string &spec, bool unicode, BCPField &field, BCPColumn &column) {
	auto source = StringUtil::Format("the type \"%s\" of column \"%s\"", spec, column.name);
	auto text = StringUtil::Lower(spec);
	StringUtil::Trim(text);
	bool nullable = true;
	if (StringUtil::EndsWith(text, "not null")) {
		nullable = false;
		text = text.substr(0, text.size() - 8);
	} else if (StringUtil::EndsWith(text, "null")) {
		text = text.substr(0, text.size() - 4);
	}
	StringUtil::Trim(text);
	string type_name;
	vector<string> arguments;
	auto paren = text.find('(');
	if (paren != string::npos) {
		if (text.back() != ')') {
			throw InvalidInputException("read_bcp: could not parse %s", source);
		}
		type_name = text.substr(0, paren);
		arguments = StringUtil::Split(text.substr(paren + 1, text.size() - paren - 2), ',');
		for (auto &argument : arguments) {
			StringUtil::Trim(argument);
		}
	} else {
		type_name = text;
	}
	StringUtil::Trim(type_name);
	if (type_name == "double precision") {
		type_name = "float";
	}
	optional_ptr<const SQLServerTypeName> type_info;
	for (auto &entry : SQL_SERVER_TYPES) {
		if (type_name == entry.name) {
			type_info = &entry;
			break;
		}
	}
	if (!type_info) {
		string candidates;
		for (auto &entry : SQL_SERVER_TYPES) {
			candidates += candidates.empty() ? "" : ", ";
			candidates += entry.name;
		}
		throw InvalidInputException("read_bcp: unsupported SQL Server type in %s - supported types are: %s", source,
		                            candidates);
	}
	column.type = type_info->type;
	field.prefix_length = nullable ? type_info->prefix_nullable : type_info->prefix_not_null;
	bool is_max = arguments.size() == 1 && arguments[0] == "max";
	switch (column.type) {
	case BCPType::DECIMAL:
		if (arguments.size() > 2) {
			throw InvalidInputException("read_bcp: could not parse %s", source);
		}
		// SQL Server defaults to decimal(18, 0)
		column.precision = arguments.empty() ? 18 : ParseIndex(arguments[0], "precision", source);
		column.scale = arguments.size() < 2 ? 0 : ParseIndex(arguments[1], "scale", source);
		break;
	case BCPType::FLOAT:
		if (arguments.size() == 1 && ParseIndex(arguments[0], "precision", source) <= 24) {
			column.type = BCPType::REAL;
		}
		break;
	case BCPType::TIME:
	case BCPType::DATETIME2:
	case BCPType::DATETIMEOFFSET:
		column.scale = arguments.empty() ? 7 : ParseIndex(arguments[0], "fractional seconds precision", source);
		break;
	case BCPType::CHAR:
	case BCPType::NCHAR:
	case BCPType::BINARY:
		if (is_max) {
			field.prefix_length = 8;
		} else if (arguments.size() > 1) {
			throw InvalidInputException("read_bcp: could not parse %s", source);
		} else if (field.prefix_length == 0) {
			// char(n), nchar(n) and binary(n) that are NOT NULL are stored as exactly n characters
			field.length = arguments.empty() ? 1 : ParseIndex(arguments[0], "length", source);
		}
		break;
	default:
		break;
	}
	if (unicode && column.type == BCPType::CHAR) {
		// unicode native format (-N) stores character data as unicode
		column.type = BCPType::NCHAR;
	}
	field.type = column.type;
	if (IsCharacterType(column.type)) {
		if (column.type == BCPType::NCHAR) {
			field.length *= 2;
		}
	} else {
		field.length = NativeLength(column.type);
	}
	VerifyPrecisionAndScale(column, source);
}

BCPLayout ParseColumns(const Value &columns, bool unicode) {
	BCPLayout layout;
	auto add_column = [&](const string &name, const Value &type) {
		if (type.IsNull() || type.type().id() != LogicalTypeId::VARCHAR) {
			throw BinderException("read_bcp: the type of column \"%s\" must be given as a VARCHAR, e.g. 'int NOT NULL'",
			                      name);
		}
		BCPField field;
		BCPColumn column;
		column.name = name;
		ParseSQLServerType(StringValue::Get(type), unicode, field, column);
		column.field = layout.fields.size();
		field.column = layout.columns.size();
		layout.fields.push_back(std::move(field));
		layout.columns.push_back(std::move(column));
	};
	auto &type = columns.type();
	if (columns.IsNull()) {
		throw BinderException("read_bcp: the \"columns\" option must not be NULL");
	}
	if (type.id() == LogicalTypeId::STRUCT) {
		auto &children = StructValue::GetChildren(columns);
		for (idx_t i = 0; i < children.size(); i++) {
			add_column(StructType::GetChildName(type, i).GetIdentifierName(), children[i]);
		}
	} else if (type.id() == LogicalTypeId::LIST) {
		auto &children = ListValue::GetChildren(columns);
		for (idx_t i = 0; i < children.size(); i++) {
			add_column("column" + to_string(i), children[i]);
		}
	} else if (type.id() == LogicalTypeId::VARCHAR) {
		add_column("column0", columns);
	} else {
		throw BinderException("read_bcp: the \"columns\" option must be a struct of column names and SQL Server "
		                      "types, e.g. {'id': 'int NOT NULL', 'name': 'nvarchar(50)'}, or a list of types");
	}
	if (layout.columns.empty()) {
		throw BinderException("read_bcp: the \"columns\" option must describe at least one column");
	}
	return layout;
}

//! Splits a line of a non-XML format file into tokens - quoted tokens keep their escapes
vector<string> TokenizeFormatLine(const string &line) {
	vector<string> result;
	idx_t i = 0;
	while (i < line.size()) {
		if (StringUtil::CharacterIsSpace(line[i])) {
			i++;
			continue;
		}
		string token;
		if (line[i] == '"') {
			i++;
			while (i < line.size() && line[i] != '"') {
				if (line[i] == '\\' && i + 1 < line.size()) {
					token += line[i++];
				}
				token += line[i++];
			}
			i++;
		} else {
			while (i < line.size() && !StringUtil::CharacterIsSpace(line[i])) {
				token += line[i++];
			}
		}
		result.push_back(std::move(token));
	}
	return result;
}

BCPLayout ParseNonXMLFormatFile(const string &content, const string &path) {
	auto source = StringUtil::Format("format file \"%s\"", path);
	vector<string> lines;
	for (auto &line : StringUtil::Split(content, '\n')) {
		auto trimmed = line;
		StringUtil::Trim(trimmed);
		if (!trimmed.empty()) {
			lines.push_back(trimmed);
		}
	}
	if (lines.size() < 2) {
		throw InvalidInputException("read_bcp: %s is not a valid format file", source);
	}
	auto field_count = ParseIndex(lines[1], "number of fields", source);
	if (lines.size() < field_count + 2) {
		throw InvalidInputException("read_bcp: %s declares %llu fields but describes only %llu", source, field_count,
		                            lines.size() - 2);
	}
	BCPLayout layout;
	vector<pair<idx_t, BCPColumn>> columns;
	for (idx_t i = 0; i < field_count; i++) {
		auto tokens = TokenizeFormatLine(lines[i + 2]);
		if (tokens.size() < 7) {
			throw InvalidInputException("read_bcp: could not parse line \"%s\" of %s", lines[i + 2], source);
		}
		BCPField field;
		field.type = GetFormatFileType(tokens[1], path);
		auto prefix_length = ParseIndex(tokens[2], "prefix length", source);
		VerifyPrefixLength(prefix_length, source);
		field.prefix_length = NumericCast<uint8_t>(prefix_length);
		field.length = ParseIndex(tokens[3], "field length", source);
		field.terminator = UnescapeTerminator(tokens[4]);
		if (field.type == BCPType::NCHAR) {
			field.terminator = ToUTF16Terminator(field.terminator);
		}
		auto server_order = ParseIndex(tokens[5], "server column order", source);
		// the collation is the last token - a column name could contain spaces
		string name = tokens[6];
		for (idx_t t = 7; t + 1 < tokens.size(); t++) {
			name += " " + tokens[t];
		}
		if (server_order != 0) {
			BCPColumn column;
			column.name = name;
			column.type = field.type;
			column.field = layout.fields.size();
			columns.emplace_back(server_order, std::move(column));
		}
		layout.fields.push_back(std::move(field));
	}
	std::stable_sort(
	    columns.begin(), columns.end(),
	    [](const pair<idx_t, BCPColumn> &a, const pair<idx_t, BCPColumn> &b) { return a.first < b.first; });
	for (idx_t i = 0; i < columns.size(); i++) {
		if (i > 0 && columns[i].first == columns[i - 1].first) {
			throw InvalidInputException("read_bcp: server column %llu is used by more than one field in %s",
			                            columns[i].first, source);
		}
		layout.fields[columns[i].second.field].column = i;
		layout.columns.push_back(std::move(columns[i].second));
	}
	return layout;
}

struct XMLElement {
	string name;
	case_insensitive_map_t<string> attributes;

	string Get(const string &key) const {
		auto entry = attributes.find(key);
		return entry == attributes.end() ? string() : entry->second;
	}
};

string StripNamespace(const string &name) {
	auto pos = name.find(':');
	return pos == string::npos ? name : name.substr(pos + 1);
}

string DecodeXMLEntities(const string &input) {
	string result;
	for (idx_t i = 0; i < input.size(); i++) {
		if (input[i] != '&') {
			result += input[i];
			continue;
		}
		auto end = input.find(';', i);
		if (end == string::npos) {
			result += input[i];
			continue;
		}
		auto entity = input.substr(i + 1, end - i - 1);
		if (entity == "amp") {
			result += '&';
		} else if (entity == "lt") {
			result += '<';
		} else if (entity == "gt") {
			result += '>';
		} else if (entity == "quot") {
			result += '"';
		} else if (entity == "apos") {
			result += '\'';
		} else if (!entity.empty() && entity[0] == '#') {
			auto hex = entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X');
			auto code = std::strtoul(entity.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10);
			if (code < 0x80) {
				result += char(code);
			}
		} else {
			result += input.substr(i, end - i + 1);
		}
		i = end;
	}
	return result;
}

//! A minimal XML scanner that collects the start tags of a document with their attributes
vector<XMLElement> ParseXMLElements(const string &text, const string &source) {
	vector<XMLElement> result;
	idx_t i = 0;
	while (true) {
		i = text.find('<', i);
		if (i == string::npos) {
			break;
		}
		if (text.compare(i, 4, "<!--") == 0) {
			auto end = text.find("-->", i);
			if (end == string::npos) {
				break;
			}
			i = end + 3;
			continue;
		}
		if (i + 1 < text.size() && (text[i + 1] == '?' || text[i + 1] == '!' || text[i + 1] == '/')) {
			i = text.find('>', i);
			if (i == string::npos) {
				break;
			}
			continue;
		}
		i++;
		XMLElement element;
		while (i < text.size() && !StringUtil::CharacterIsSpace(text[i]) && text[i] != '/' && text[i] != '>') {
			element.name += text[i++];
		}
		element.name = StripNamespace(element.name);
		while (true) {
			while (i < text.size() && StringUtil::CharacterIsSpace(text[i])) {
				i++;
			}
			if (i >= text.size()) {
				throw InvalidInputException("read_bcp: unexpected end of %s", source);
			}
			if (text[i] == '/' || text[i] == '>') {
				break;
			}
			string attribute;
			while (i < text.size() && text[i] != '=' && !StringUtil::CharacterIsSpace(text[i]) && text[i] != '>') {
				attribute += text[i++];
			}
			while (i < text.size() && StringUtil::CharacterIsSpace(text[i])) {
				i++;
			}
			if (i >= text.size() || text[i] != '=') {
				throw InvalidInputException("read_bcp: could not parse attribute \"%s\" in %s", attribute, source);
			}
			i++;
			while (i < text.size() && StringUtil::CharacterIsSpace(text[i])) {
				i++;
			}
			if (i >= text.size() || (text[i] != '"' && text[i] != '\'')) {
				throw InvalidInputException("read_bcp: could not parse attribute \"%s\" in %s", attribute, source);
			}
			auto quote = text[i++];
			auto end = text.find(quote, i);
			if (end == string::npos) {
				throw InvalidInputException("read_bcp: unexpected end of %s", source);
			}
			element.attributes[StripNamespace(attribute)] = DecodeXMLEntities(text.substr(i, end - i));
			i = end + 1;
		}
		result.push_back(std::move(element));
	}
	return result;
}

BCPLayout ParseXMLFormatFile(const string &content, const string &path) {
	auto source = StringUtil::Format("format file \"%s\"", path);
	auto elements = ParseXMLElements(content, source);
	struct XMLField {
		string kind;
		BCPField field;
		bool used = false;
	};
	vector<XMLField> fields;
	case_insensitive_map_t<idx_t> field_ids;
	BCPLayout layout;
	for (auto &element : elements) {
		if (StringUtil::CIEquals(element.name, "FIELD")) {
			XMLField entry;
			entry.kind = element.Get("type");
			auto &field = entry.field;
			auto prefix = element.Get("PREFIX_LENGTH");
			auto length = element.Get("LENGTH");
			if (StringUtil::CIEquals(entry.kind, "NativeFixed") || StringUtil::CIEquals(entry.kind, "CharFixed") ||
			    StringUtil::CIEquals(entry.kind, "NCharFixed")) {
				if (length.empty()) {
					throw InvalidInputException("read_bcp: field \"%s\" of type %s has no LENGTH in %s",
					                            element.Get("ID"), entry.kind, source);
				}
				field.length = ParseIndex(length, "LENGTH", source);
			} else if (StringUtil::CIEquals(entry.kind, "NativePrefix") ||
			           StringUtil::CIEquals(entry.kind, "CharPrefix") ||
			           StringUtil::CIEquals(entry.kind, "NCharPrefix")) {
				auto prefix_length = prefix.empty() ? (StringUtil::CIEquals(entry.kind, "NativePrefix") ? 1 : 2)
				                                    : ParseIndex(prefix, "PREFIX_LENGTH", source);
				VerifyPrefixLength(prefix_length, source);
				if (prefix_length == 0) {
					throw InvalidInputException("read_bcp: field \"%s\" of type %s has prefix length 0 in %s",
					                            element.Get("ID"), entry.kind, source);
				}
				field.prefix_length = NumericCast<uint8_t>(prefix_length);
			} else if (StringUtil::CIEquals(entry.kind, "CharTerm") || StringUtil::CIEquals(entry.kind, "NCharTerm")) {
				field.terminator = UnescapeTerminator(element.Get("TERMINATOR"));
				if (field.terminator.empty()) {
					throw InvalidInputException("read_bcp: field \"%s\" of type %s has no TERMINATOR in %s",
					                            element.Get("ID"), entry.kind, source);
				}
			} else {
				throw InvalidInputException("read_bcp: unsupported field type \"%s\" in %s", entry.kind, source);
			}
			if (StringUtil::StartsWith(StringUtil::Lower(entry.kind), "nchar")) {
				field.type = BCPType::NCHAR;
				field.terminator = ToUTF16Terminator(field.terminator);
			} else if (StringUtil::StartsWith(StringUtil::Lower(entry.kind), "char")) {
				field.type = BCPType::CHAR;
			}
			auto id = element.Get("ID");
			if (field_ids.find(id) != field_ids.end()) {
				throw InvalidInputException("read_bcp: field ID \"%s\" is used more than once in %s", id, source);
			}
			field_ids[id] = fields.size();
			fields.push_back(std::move(entry));
		} else if (StringUtil::CIEquals(element.name, "COLUMN")) {
			auto source_id = element.Get("SOURCE");
			auto entry = field_ids.find(source_id);
			if (entry == field_ids.end()) {
				throw InvalidInputException("read_bcp: column \"%s\" refers to unknown field \"%s\" in %s",
				                            element.Get("NAME"), source_id, source);
			}
			auto &xml_field = fields[entry->second];
			if (xml_field.used) {
				throw InvalidInputException("read_bcp: field \"%s\" is used by more than one column in %s", source_id,
				                            source);
			}
			xml_field.used = true;
			BCPColumn column;
			column.name = element.Get("NAME");
			if (column.name.empty()) {
				column.name = "column" + to_string(layout.columns.size());
			}
			auto column_type = element.Get("type");
			if (column_type.empty()) {
				// without a type the column takes the type of its field
				column.type = StringUtil::StartsWith(StringUtil::Lower(xml_field.kind), "native")
				                  ? BCPType::BINARY
				                  : xml_field.field.type;
			} else {
				column.type = GetFormatFileType(column_type, path);
			}
			auto precision = element.Get("PRECISION");
			auto scale = element.Get("SCALE");
			if (!precision.empty()) {
				column.precision = ParseIndex(precision, "PRECISION", source);
			}
			if (!scale.empty()) {
				column.scale = ParseIndex(scale, "SCALE", source);
			}
			if (column.type == BCPType::DECIMAL && column.precision.IsValid() && !column.scale.IsValid()) {
				column.scale = 0;
			}
			VerifyPrecisionAndScale(column, source);
			if (StringUtil::StartsWith(StringUtil::Lower(xml_field.kind), "native")) {
				// a native field stores the column in its own binary representation
				xml_field.field.type = column.type;
			}
			column.field = entry->second;
			xml_field.field.column = layout.columns.size();
			layout.columns.push_back(std::move(column));
		}
	}
	if (layout.columns.empty()) {
		throw InvalidInputException("read_bcp: %s does not describe any columns", source);
	}
	for (auto &entry : fields) {
		if (!entry.used && StringUtil::StartsWith(StringUtil::Lower(entry.kind), "native")) {
			// a skipped native field is read as raw bytes
			entry.field.type = BCPType::BINARY;
		}
		layout.fields.push_back(std::move(entry.field));
	}
	return layout;
}

BCPLayout ParseFormatFile(ClientContext &context, const string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	string content;
	char read_buffer[8192];
	while (true) {
		auto read = handle->Read(read_buffer, sizeof(read_buffer));
		if (read <= 0) {
			break;
		}
		content.append(read_buffer, NumericCast<idx_t>(read));
	}
	// format files written by bcp -w/-N may be stored as UTF-16 - only ASCII is used in practice
	if (content.size() >= 2 &&
	    ((uint8_t(content[0]) == 0xFF && uint8_t(content[1]) == 0xFE) || (content.size() > 1 && content[1] == '\0'))) {
		string narrowed;
		for (idx_t i = (uint8_t(content[0]) == 0xFF ? 2 : 0); i + 1 < content.size(); i += 2) {
			narrowed += content[i];
		}
		content = std::move(narrowed);
	}
	if (content.size() >= 3 && uint8_t(content[0]) == 0xEF && uint8_t(content[1]) == 0xBB &&
	    uint8_t(content[2]) == 0xBF) {
		content = content.substr(3);
	}
	auto trimmed = content;
	StringUtil::Trim(trimmed);
	if (!trimmed.empty() && trimmed[0] == '<') {
		return ParseXMLFormatFile(content, path);
	}
	return ParseNonXMLFormatFile(content, path);
}

void VerifyLayout(const BCPLayout &layout) {
	for (auto &field : layout.fields) {
		if (field.prefix_length == 0 && field.terminator.empty() && field.length == 0) {
			auto name = field.column.IsValid() ? layout.columns[field.column.GetIndex()].name : string("(skipped)");
			throw InvalidInputException("read_bcp: the field of column \"%s\" has no prefix, terminator or length - "
			                            "its size in the data file cannot be determined",
			                            name);
		}
		if (!field.terminator.empty() && !IsCharacterType(field.type)) {
			auto name = field.column.IsValid() ? layout.columns[field.column.GetIndex()].name : string("(skipped)");
			throw NotImplementedException(
			    "read_bcp: column \"%s\" is a terminated field in native format, which is not supported", name);
		}
	}
}

//===--------------------------------------------------------------------===//
// Reading of the data file
//===--------------------------------------------------------------------===//
class BCPFileReader {
public:
	BCPFileReader(ClientContext &context, const OpenFileInfo &file) : path(file.path) {
		auto &fs = FileSystem::GetFileSystem(context);
		handle = fs.OpenFile(file, FileFlags::FILE_FLAGS_READ | FileCompressionType::AUTO_DETECT);
		buffer.resize(READ_BUFFER_SIZE);
	}

	string path;
	//! The (zero-based) row that is being read
	idx_t row = 0;

public:
	bool AtEndOfFile() {
		return Ensure(1) == 0;
	}

	//! Reads the next field. Returns false if it is NULL - otherwise "data" points to its "length" bytes, which stay
	//! valid until the next field is read
	bool ReadField(const BCPField &field, const_data_ptr_t &data, idx_t &length) {
		if (field.prefix_length > 0) {
			return ReadPrefixedField(field, data, length);
		}
		if (!field.terminator.empty()) {
			return ReadTerminatedField(field, data, length);
		}
		Require(field.length);
		data = Ptr();
		length = field.length;
		Advance(field.length);
		return true;
	}

	//! Makes up to "count" bytes at the start of the file available without consuming them
	idx_t Peek(idx_t count, const_data_ptr_t &data) {
		auto available = Ensure(count);
		data = Ptr();
		return available;
	}

	//! Skips the byte order mark bcp -w writes at the start of a file in unicode character format
	void SkipByteOrderMark() {
		if (Ensure(2) == 2 && Ptr()[0] == 0xFF && Ptr()[1] == 0xFE) {
			Advance(2);
		}
	}

	string Location() const {
		return StringUtil::Format("in row %llu of file \"%s\" (at byte %llu)", row + 1, path, offset);
	}

private:
	const_data_ptr_t Ptr() const {
		return buffer.data() + position;
	}

	void Advance(idx_t count) {
		position += count;
		offset += count;
	}

	//! Makes the next "count" bytes available - returns how many are available, which is less only at the end
	idx_t Ensure(idx_t count) {
		if (end - position >= count) {
			return count;
		}
		if (position > 0) {
			memmove(buffer.data(), buffer.data() + position, end - position);
			end -= position;
			position = 0;
		}
		if (buffer.size() < count) {
			buffer.resize(MaxValue<idx_t>(count, buffer.size() * 2));
		}
		while (end < count && !finished) {
			auto read = handle->Read(buffer.data() + end, buffer.size() - end);
			if (read <= 0) {
				finished = true;
				break;
			}
			end += NumericCast<idx_t>(read);
		}
		return MinValue<idx_t>(count, end);
	}

	void Require(idx_t count) {
		if (Ensure(count) < count) {
			throw InvalidInputException("read_bcp: unexpected end of file %s - the columns or the format file do not "
			                            "match the layout of the data file",
			                            Location());
		}
	}

	bool ReadPrefixedField(const BCPField &field, const_data_ptr_t &data, idx_t &length) {
		Require(field.prefix_length);
		uint64_t prefix;
		bool is_null;
		bool chunked = false;
		switch (field.prefix_length) {
		case 1:
			prefix = Load<uint8_t>(Ptr());
			is_null = prefix == NumericLimits<uint8_t>::Maximum();
			break;
		case 2:
			prefix = Load<uint16_t>(Ptr());
			is_null = prefix == NumericLimits<uint16_t>::Maximum();
			break;
		case 4:
			prefix = Load<uint32_t>(Ptr());
			is_null = prefix == NumericLimits<uint32_t>::Maximum();
			break;
		default:
			prefix = Load<uint64_t>(Ptr());
			is_null = prefix == NumericLimits<uint64_t>::Maximum();
			// a (max) value of unknown length is stored as a sequence of chunks
			chunked = prefix == NumericLimits<uint64_t>::Maximum() - 1;
			break;
		}
		Advance(field.prefix_length);
		auto terminator_length = field.terminator.size();
		if (is_null) {
			SkipTerminator(field);
			return false;
		}
		if (chunked) {
			chunk_buffer.clear();
			while (true) {
				Require(sizeof(uint32_t));
				auto chunk_length = Load<uint32_t>(Ptr());
				Advance(sizeof(uint32_t));
				if (chunk_length == 0) {
					break;
				}
				Require(chunk_length);
				chunk_buffer.append(const_char_ptr_cast(Ptr()), chunk_length);
				Advance(chunk_length);
			}
			SkipTerminator(field);
			data = const_data_ptr_cast(chunk_buffer.data());
			length = chunk_buffer.size();
			return true;
		}
		if (prefix > NumericLimits<uint32_t>::Maximum()) {
			throw InvalidInputException("read_bcp: invalid length %llu %s - the columns or the format file do not "
			                            "match the layout of the data file",
			                            prefix, Location());
		}
		Require(prefix + terminator_length);
		data = Ptr();
		length = prefix;
		if (terminator_length > 0 && memcmp(Ptr() + prefix, field.terminator.data(), terminator_length) != 0) {
			throw InvalidInputException("read_bcp: missing field terminator %s", Location());
		}
		Advance(prefix + terminator_length);
		return true;
	}

	void SkipTerminator(const BCPField &field) {
		if (field.terminator.empty()) {
			return;
		}
		Require(field.terminator.size());
		if (memcmp(Ptr(), field.terminator.data(), field.terminator.size()) != 0) {
			throw InvalidInputException("read_bcp: missing field terminator %s", Location());
		}
		Advance(field.terminator.size());
	}

	bool ReadTerminatedField(const BCPField &field, const_data_ptr_t &data, idx_t &length) {
		auto &terminator = field.terminator;
		// unicode text is matched per character, so that a terminator is not found across two characters
		idx_t step = field.type == BCPType::NCHAR ? 2 : 1;
		idx_t field_length = 0;
		while (true) {
			Require(field_length + terminator.size());
			if (memcmp(Ptr() + field_length, terminator.data(), terminator.size()) == 0) {
				break;
			}
			field_length += step;
		}
		data = Ptr();
		length = field_length;
		Advance(field_length + terminator.size());
		// character format writes NULL as an empty field and an empty string as a single NUL character
		if (field_length == 0) {
			return false;
		}
		if (field_length == step && std::all_of(data, data + step, [](data_t c) { return c == 0; })) {
			length = 0;
		}
		return true;
	}

private:
	unique_ptr<FileHandle> handle;
	vector<data_t> buffer;
	idx_t position = 0;
	idx_t end = 0;
	//! The offset in the file of the current position
	idx_t offset = 0;
	bool finished = false;
	string chunk_buffer;
};

//===--------------------------------------------------------------------===//
// Decoding of values
//===--------------------------------------------------------------------===//
[[noreturn]] void ThrowLengthMismatch(const BCPColumn &column, idx_t expected, idx_t length,
                                      const BCPFileReader &reader) {
	throw InvalidInputException("read_bcp: column \"%s\" expects a value of %llu bytes, but found %llu bytes %s - the "
	                            "columns or the format file do not match the layout of the data file",
	                            column.name, expected, length, reader.Location());
}

void CheckLength(const BCPColumn &column, idx_t expected, idx_t length, const BCPFileReader &reader) {
	if (length != expected) {
		ThrowLengthMismatch(column, expected, length, reader);
	}
}

//! Reads a little-endian unsigned integer of up to 8 bytes
uint64_t LoadUnsigned(const_data_ptr_t data, idx_t length) {
	uint64_t result = 0;
	for (idx_t i = 0; i < length; i++) {
		result |= uint64_t(data[i]) << (8 * i);
	}
	return result;
}

//! The number of bytes a time value with the given fractional seconds precision is stored in
idx_t TimeLength(idx_t scale) {
	return scale <= 2 ? 3 : scale <= 4 ? 4 : 5;
}

//! The time of day of a time, datetime2 or datetimeoffset value in microseconds. Without a scale, the scale is the
//! largest one stored in "length" bytes - bcp always stores 7 digits, whatever the precision of the column is
int64_t DecodeTime(const_data_ptr_t data, idx_t length, optional_idx scale_p = optional_idx()) {
	D_ASSERT(length >= 3 && length <= 5);
	idx_t scale = scale_p.IsValid() ? scale_p.GetIndex() : length == 3 ? 2 : length == 4 ? 4 : 7;
	auto ticks = int64_t(LoadUnsigned(data, length));
	if (scale <= 6) {
		return ticks * Hugeint::Cast<int64_t>(Hugeint::POWERS_OF_TEN[6 - scale]);
	}
	return ticks / Hugeint::Cast<int64_t>(Hugeint::POWERS_OF_TEN[scale - 6]);
}

//! Days since 0001-01-01, as stored by date, datetime2 and datetimeoffset
date_t DecodeDate(const_data_ptr_t data) {
	return date_t(Date::FromDate(1, 1, 1).days + int32_t(LoadUnsigned(data, 3)));
}

//! A datetime2 or datetimeoffset value: the time of day followed by the date
timestamp_t DecodeDateTime2(const_data_ptr_t data, idx_t time_length, optional_idx scale = optional_idx()) {
	auto micros = DecodeTime(data, time_length, scale);
	auto date = DecodeDate(data + time_length);
	return timestamp_t(int64_t(date.days) * Interval::MICROS_PER_DAY + micros);
}

//! A datetime value: days since 1900-01-01 and 1/300 seconds since midnight
timestamp_t DecodeDateTime(const_data_ptr_t data) {
	int64_t days = Load<int32_t>(data);
	int64_t ticks = Load<uint32_t>(data + 4);
	int64_t micros = (ticks * 10000 + 1) / 3;
	return timestamp_t((Date::FromDate(1900, 1, 1).days + days) * Interval::MICROS_PER_DAY + micros);
}

//! A smalldatetime value: days since 1900-01-01 and minutes since midnight
timestamp_t DecodeSmallDateTime(const_data_ptr_t data) {
	int64_t days = Load<uint16_t>(data);
	int64_t minutes = Load<uint16_t>(data + 2);
	return timestamp_t((Date::FromDate(1900, 1, 1).days + days) * Interval::MICROS_PER_DAY +
	                   minutes * Interval::MICROS_PER_MINUTE);
}

//! A money value - the high 32 bits are stored first
int64_t DecodeMoney(const_data_ptr_t data) {
	uint64_t bits = (uint64_t(Load<uint32_t>(data)) << 32) | uint64_t(Load<uint32_t>(data + 4));
	int64_t value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

//! A uniqueidentifier - the first three groups are stored little-endian
hugeint_t DecodeUUID(const_data_ptr_t data) {
	data_t bytes[16];
	const idx_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
	for (idx_t i = 0; i < 16; i++) {
		bytes[i] = data[order[i]];
	}
	return UUID::FromBlob(bytes);
}

//! The sign (1 = positive) and the little-endian magnitude of a decimal, which must fit in an int128
bool TryDecodeDecimal(const_data_ptr_t data, idx_t length, hugeint_t &result) {
	if (length < 1 || length > 17) {
		return false;
	}
	uint8_t magnitude[16] = {};
	memcpy(magnitude, data + 1, length - 1);
	auto lower = Load<uint64_t>(magnitude);
	auto upper = Load<uint64_t>(magnitude + 8);
	if (upper > uint64_t(NumericLimits<int64_t>::Maximum())) {
		return false;
	}
	result = hugeint_t(int64_t(upper), lower);
	if (data[0] == 0) {
		result = -result;
	}
	return true;
}

string ToHexString(const_data_ptr_t data, idx_t length) {
	static constexpr const char *HEX = "0123456789ABCDEF";
	string result = "0x";
	for (idx_t i = 0; i < length; i++) {
		result += HEX[data[i] >> 4];
		result += HEX[data[i] & 0xF];
	}
	return result;
}

void ConvertUTF16(const_data_ptr_t data, idx_t length, string &result) {
	D_ASSERT(length % 2 == 0);
	result.clear();
	auto append = [&](uint32_t code_point) {
		if (code_point < 0x80) {
			result += char(code_point);
		} else if (code_point < 0x800) {
			result += char(0xC0 | (code_point >> 6));
			result += char(0x80 | (code_point & 0x3F));
		} else if (code_point < 0x10000) {
			result += char(0xE0 | (code_point >> 12));
			result += char(0x80 | ((code_point >> 6) & 0x3F));
			result += char(0x80 | (code_point & 0x3F));
		} else {
			result += char(0xF0 | (code_point >> 18));
			result += char(0x80 | ((code_point >> 12) & 0x3F));
			result += char(0x80 | ((code_point >> 6) & 0x3F));
			result += char(0x80 | (code_point & 0x3F));
		}
	};
	constexpr uint32_t REPLACEMENT_CHARACTER = 0xFFFD;
	for (idx_t i = 0; i + 1 < length; i += 2) {
		uint32_t unit = Load<uint16_t>(data + i);
		if (unit >= 0xD800 && unit <= 0xDBFF) {
			if (i + 3 < length) {
				uint32_t low = Load<uint16_t>(data + i + 2);
				if (low >= 0xDC00 && low <= 0xDFFF) {
					append(0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00));
					i += 2;
					continue;
				}
			}
			// an unpaired surrogate (allowed in UCS-2 data) cannot be represented in UTF-8
			append(REPLACEMENT_CHARACTER);
		} else if (unit >= 0xDC00 && unit <= 0xDFFF) {
			append(REPLACEMENT_CHARACTER);
		} else {
			append(unit);
		}
	}
}

void CheckUTF16Length(const BCPColumn &column, idx_t length, const BCPFileReader &reader) {
	if (length % 2 != 0) {
		throw InvalidInputException("read_bcp: column \"%s\" has a unicode value of an odd number of bytes (%llu) %s "
		                            "- the columns or the format file do not match the layout of the data file",
		                            column.name, length, reader.Location());
	}
}

//! TDS type codes of the base types a sql_variant can hold
enum class VariantBaseType : uint8_t {
	GUID = 0x24,
	DATE = 0x28,
	TIME = 0x29,
	DATETIME2 = 0x2A,
	DATETIMEOFFSET = 0x2B,
	TINYINT = 0x30,
	BIT = 0x32,
	SMALLINT = 0x34,
	SMALLDATETIME = 0x3A,
	REAL = 0x3B,
	MONEY = 0x3C,
	DATETIME = 0x3D,
	FLOAT = 0x3E,
	DECIMAL = 0x6A,
	NUMERIC = 0x6C,
	SMALLMONEY = 0x7A,
	BIGINT = 0x7F,
	VARBINARY = 0xA5,
	VARCHAR = 0xA7,
	BINARY = 0xAD,
	CHAR = 0xAF,
	NVARCHAR = 0xE7,
	NCHAR = 0xEF,
	INT = 0x38
};

//! Decodes a sql_variant (base type, property length, properties, value) into its text representation.
//! Returns false if the value is not a valid sql_variant
bool TryDecodeVariant(const_data_ptr_t data, idx_t length, string &result) {
	if (length < 2 || idx_t(2) + data[1] > length) {
		return false;
	}
	auto base_type = VariantBaseType(data[0]);
	idx_t property_length = data[1];
	auto properties = data + 2;
	auto value = data + 2 + property_length;
	idx_t value_length = length - 2 - property_length;
	auto expect = [&](idx_t expected_properties, idx_t expected_length) {
		return property_length == expected_properties && value_length == expected_length;
	};
	switch (base_type) {
	case VariantBaseType::TINYINT:
		if (!expect(0, 1)) {
			return false;
		}
		result = Value::UTINYINT(value[0]).ToString();
		return true;
	case VariantBaseType::BIT:
		if (!expect(0, 1)) {
			return false;
		}
		result = Value::BOOLEAN(value[0] != 0).ToString();
		return true;
	case VariantBaseType::SMALLINT:
		if (!expect(0, 2)) {
			return false;
		}
		result = Value::SMALLINT(Load<int16_t>(value)).ToString();
		return true;
	case VariantBaseType::INT:
		if (!expect(0, 4)) {
			return false;
		}
		result = Value::INTEGER(Load<int32_t>(value)).ToString();
		return true;
	case VariantBaseType::BIGINT:
		if (!expect(0, 8)) {
			return false;
		}
		result = Value::BIGINT(Load<int64_t>(value)).ToString();
		return true;
	case VariantBaseType::REAL:
		if (!expect(0, 4)) {
			return false;
		}
		result = Value::FLOAT(Load<float>(value)).ToString();
		return true;
	case VariantBaseType::FLOAT:
		if (!expect(0, 8)) {
			return false;
		}
		result = Value::DOUBLE(Load<double>(value)).ToString();
		return true;
	case VariantBaseType::MONEY:
		if (!expect(0, 8)) {
			return false;
		}
		result = Value::DECIMAL(DecodeMoney(value), 19, 4).ToString();
		return true;
	case VariantBaseType::SMALLMONEY:
		if (!expect(0, 4)) {
			return false;
		}
		result = Value::DECIMAL(int64_t(Load<int32_t>(value)), 10, 4).ToString();
		return true;
	case VariantBaseType::DATETIME:
		if (!expect(0, 8)) {
			return false;
		}
		result = Value::TIMESTAMP(DecodeDateTime(value)).ToString();
		return true;
	case VariantBaseType::SMALLDATETIME:
		if (!expect(0, 4)) {
			return false;
		}
		result = Value::TIMESTAMP(DecodeSmallDateTime(value)).ToString();
		return true;
	case VariantBaseType::GUID:
		if (!expect(0, 16)) {
			return false;
		}
		result = Value::UUID(DecodeUUID(value)).ToString();
		return true;
	case VariantBaseType::DATE:
		if (!expect(0, 3)) {
			return false;
		}
		result = Value::DATE(DecodeDate(value)).ToString();
		return true;
	case VariantBaseType::TIME:
	case VariantBaseType::DATETIME2:
	case VariantBaseType::DATETIMEOFFSET: {
		if (property_length != 1 || properties[0] > 7) {
			return false;
		}
		idx_t scale = properties[0];
		auto time_length = TimeLength(scale);
		if (base_type == VariantBaseType::TIME) {
			if (value_length != time_length) {
				return false;
			}
			result = Value::TIME(dtime_t(DecodeTime(value, time_length, scale))).ToString();
		} else if (base_type == VariantBaseType::DATETIME2) {
			if (value_length != time_length + 3) {
				return false;
			}
			result = Value::TIMESTAMP(DecodeDateTime2(value, time_length, scale)).ToString();
		} else {
			if (value_length != time_length + 5) {
				return false;
			}
			auto utc = DecodeDateTime2(value, time_length, scale);
			auto offset = Load<int16_t>(value + time_length + 3);
			// shown in the offset it was stored with
			auto local = Timestamp::ToString(timestamp_t(utc.value + int64_t(offset) * Interval::MICROS_PER_MINUTE));
			auto sign = offset < 0 ? '-' : '+';
			auto minutes = offset < 0 ? -offset : offset;
			result = StringUtil::Format("%s%c%02d:%02d", local, sign, minutes / 60, minutes % 60);
		}
		return true;
	}
	case VariantBaseType::DECIMAL:
	case VariantBaseType::NUMERIC: {
		hugeint_t decimal;
		if (property_length != 2 || properties[0] < 1 || properties[0] > Decimal::MAX_WIDTH_DECIMAL ||
		    properties[1] > properties[0] || !TryDecodeDecimal(value, value_length, decimal)) {
			return false;
		}
		result = Value::DECIMAL(decimal, properties[0], properties[1]).ToString();
		return true;
	}
	case VariantBaseType::VARCHAR:
	case VariantBaseType::CHAR:
		// collation (5 bytes) and maximum length (2 bytes)
		if (property_length != 7) {
			return false;
		}
		result = string(const_char_ptr_cast(value), value_length);
		if (Utf8Proc::Analyze(result.c_str(), result.size()) == UnicodeType::INVALID) {
			Utf8Proc::MakeValid(&result[0], result.size());
		}
		return true;
	case VariantBaseType::NVARCHAR:
	case VariantBaseType::NCHAR:
		if (property_length != 7 || value_length % 2 != 0) {
			return false;
		}
		ConvertUTF16(value, value_length, result);
		return true;
	case VariantBaseType::VARBINARY:
	case VariantBaseType::BINARY:
		// maximum length (2 bytes)
		if (property_length != 2) {
			return false;
		}
		result = ToHexString(value, value_length);
		return true;
	default:
		return false;
	}
}

//! Decodes the hexadecimal text of a binary value in character format
bool TryDecodeHex(const char *text, idx_t length, string &result) {
	if (length >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
		text += 2;
		length -= 2;
	}
	if (length % 2 != 0) {
		return false;
	}
	result.clear();
	for (idx_t i = 0; i < length; i += 2) {
		int digits[2];
		for (idx_t d = 0; d < 2; d++) {
			auto c = text[i + d];
			if (c >= '0' && c <= '9') {
				digits[d] = c - '0';
			} else if (c >= 'a' && c <= 'f') {
				digits[d] = c - 'a' + 10;
			} else if (c >= 'A' && c <= 'F') {
				digits[d] = c - 'A' + 10;
			} else {
				return false;
			}
		}
		result += char(digits[0] * 16 + digits[1]);
	}
	return true;
}

//===--------------------------------------------------------------------===//
// Inferring the layout of a native data file without a format file
//===--------------------------------------------------------------------===//
//! A field layout the inference considers: a length prefix, or (without a prefix) a fixed length
struct SniffKind {
	uint8_t prefix_length;
	uint8_t length;
};

//! Fields with a prefix, and the sizes NOT NULL fixed-length types are stored in without one
constexpr SniffKind SNIFF_KINDS[] = {{1, 0}, {2, 0}, {4, 0}, {8, 0}, {0, 4}, {0, 8},
                                     {0, 1}, {0, 2}, {0, 3}, {0, 5}, {0, 10}};
constexpr idx_t SNIFF_KIND_COUNT = sizeof(SNIFF_KINDS) / sizeof(SNIFF_KINDS[0]);
//! The bytes of the file the inference looks at
constexpr idx_t SNIFF_SAMPLE_BYTES = 1 << 20;
//! The bytes a candidate layout is checked against while searching
constexpr idx_t SNIFF_SEARCH_BYTES = 16384;
//! The layouts the search keeps per position of the first row
constexpr idx_t SNIFF_STATES_PER_POSITION = 8;
//! The row lengths the search tries, and the bytes at the start of a row it compares to guess them
constexpr idx_t SNIFF_ROW_LENGTHS = 32;
constexpr idx_t SNIFF_ROW_START_BYTES[] = {16, 64};
//! The weight of the evidence for the types of the values while searching, and the cost of a column
constexpr double SNIFF_SEARCH_PRIOR = 0.5;
constexpr double SNIFF_SEARCH_COLUMN_COST = 8.0;
//! The total length of the rows the search tries
constexpr idx_t SNIFF_SEARCH_ROW_BYTES = 32768;
constexpr idx_t SNIFF_MAX_COLUMNS = 1024;
//! The shortest row of an inferred layout
constexpr idx_t SNIFF_MIN_ROW_BYTES = 4;
constexpr idx_t SNIFF_FINAL_CANDIDATES = 16;
//! The bytes the best layouts are checked against
constexpr idx_t SNIFF_FINAL_BYTES = 1 << 16;
//! The evidence for a one-byte prefix that holds the length the column always has
constexpr double SNIFF_PREFIX1_LENGTH_BITS = 8.0;
//! The cost of a value in the evidence for the types of the values - fewer, longer values are preferred
constexpr double SNIFF_VALUE_PRIOR_COST = 6.0;
//! The most columns of a layout whose neighbours are tried
constexpr idx_t SNIFF_REFINED_COLUMNS = 128;
//! The layouts whose neighbours are tried
constexpr idx_t SNIFF_REFINED_CANDIDATES = 8;
//! Layouts whose score is this close to the best one are considered as good
constexpr double SNIFF_SCORE_TOLERANCE = 0.1;
constexpr double SNIFF_SCORE_MARGIN = 32.0;
//! The weight of the evidence for the types of the values in the score of a layout
constexpr double SNIFF_PRIOR_SHARE = 1.0;
//! The cost of a column in bits - layouts that explain the data with fewer columns are preferred
constexpr double SNIFF_COLUMN_COST = 4.0;
//! How quickly the model of a byte position learns from the bytes it sees
constexpr double SNIFF_PRIOR_WEIGHT = 0.5;

//! The bytes at the start of a text value that tell whether it is text
constexpr idx_t SNIFF_TEXT_BYTES = 256;
//! The bytes of a value the search compares between the first and the second row
constexpr idx_t SNIFF_COMPARED_BYTES = 64;

struct SniffValue {
	bool is_null = false;
	//! The bytes of the value - nullptr for a (max) value that is stored in chunks
	const_data_ptr_t data = nullptr;
	idx_t length = 0;
};

enum class SniffParseResult : uint8_t { OK, INVALID, INCOMPLETE };

//! Valid lengths of a value with a one-byte prefix, as bcp writes them: tinyint/bit, smallint, date,
//! int/real/smallmoney/smalldatetime, time, bigint/float/money/datetime/datetime2, datetimeoffset, uniqueidentifier,
//! decimal/numeric
bool IsSniffPrefix1Length(uint64_t length) {
	switch (length) {
	case 1:
	case 2:
	case 3:
	case 4:
	case 5:
	case 8:
	case 10:
	case 16:
	case 19:
		return true;
	default:
		return false;
	}
}

SniffParseResult SniffField(const_data_ptr_t buffer, idx_t size, idx_t &pos, const SniffKind &kind, SniffValue &value) {
	value = SniffValue();
	if (kind.prefix_length == 0) {
		if (pos + kind.length > size) {
			return SniffParseResult::INCOMPLETE;
		}
		value.data = buffer + pos;
		value.length = kind.length;
		pos += kind.length;
		return SniffParseResult::OK;
	}
	if (pos + kind.prefix_length > size) {
		return SniffParseResult::INCOMPLETE;
	}
	auto prefix = LoadUnsigned(buffer + pos, kind.prefix_length);
	pos += kind.prefix_length;
	auto null_marker =
	    kind.prefix_length == 8 ? NumericLimits<uint64_t>::Maximum() : (uint64_t(1) << (8 * kind.prefix_length)) - 1;
	if (prefix == null_marker) {
		value.is_null = true;
		return SniffParseResult::OK;
	}
	switch (kind.prefix_length) {
	case 1:
		if (!IsSniffPrefix1Length(prefix)) {
			return SniffParseResult::INVALID;
		}
		break;
	case 2:
		if (prefix > 8000) {
			return SniffParseResult::INVALID;
		}
		break;
	case 4:
		if (prefix > NumericLimits<int32_t>::Maximum()) {
			return SniffParseResult::INVALID;
		}
		break;
	default:
		if (prefix == NumericLimits<uint64_t>::Maximum() - 1) {
			// a (max) value of unknown length, stored in chunks
			while (true) {
				if (pos + sizeof(uint32_t) > size) {
					return SniffParseResult::INCOMPLETE;
				}
				auto chunk_length = Load<uint32_t>(buffer + pos);
				pos += sizeof(uint32_t);
				if (chunk_length == 0) {
					return SniffParseResult::OK;
				}
				if (pos + chunk_length > size) {
					return SniffParseResult::INCOMPLETE;
				}
				value.length += chunk_length;
				pos += chunk_length;
			}
		}
		if (prefix > NumericLimits<int32_t>::Maximum()) {
			return SniffParseResult::INVALID;
		}
		break;
	}
	if (pos + prefix > size) {
		return SniffParseResult::INCOMPLETE;
	}
	value.data = buffer + pos;
	value.length = prefix;
	pos += prefix;
	return SniffParseResult::OK;
}

bool IsTextControlCharacter(uint32_t c) {
	return c < 0x20 && c != '\t' && c != '\n' && c != '\r';
}

//! Whether the bytes are UTF-8 text without control characters
bool IsUTF8Text(const_data_ptr_t data, idx_t length) {
	for (idx_t i = 0; i < length; i++) {
		if (IsTextControlCharacter(data[i]) || data[i] == 0x7F) {
			return false;
		}
	}
	return Utf8Proc::Analyze(const_char_ptr_cast(data), length) != UnicodeType::INVALID;
}

//! Whether the bytes are UTF-16LE text without control characters or unpaired surrogates. "ascii_units" counts the
//! code units that are ASCII characters - text that is mostly ASCII is a strong sign of UTF-16
bool IsUTF16Text(const_data_ptr_t data, idx_t length, idx_t &ascii_units) {
	if (length % 2 != 0) {
		return false;
	}
	for (idx_t i = 0; i < length; i += 2) {
		uint32_t unit = Load<uint16_t>(data + i);
		if (IsTextControlCharacter(unit) || unit == 0xFFFE || unit == 0xFFFF) {
			return false;
		}
		if (unit >= 0xD800 && unit <= 0xDBFF) {
			if (i + 3 >= length) {
				return false;
			}
			uint32_t low = Load<uint16_t>(data + i + 2);
			if (low < 0xDC00 || low > 0xDFFF) {
				return false;
			}
			i += 2;
			continue;
		}
		if (unit >= 0xDC00 && unit <= 0xDFFF) {
			return false;
		}
		if (unit < 0x80) {
			ascii_units++;
		}
	}
	return true;
}

//! Whether the time of day stored in 5 bytes (7 fractional digits) is valid
bool IsValidTime(const_data_ptr_t data) {
	return LoadUnsigned(data, 5) < uint64_t(Interval::MICROS_PER_DAY) * 10;
}

//! Whether a date stored as days since 0001-01-01 lies between 1900 and 2100
bool IsPlausibleDate(const_data_ptr_t data) {
	auto days = LoadUnsigned(data, 3);
	return days >= 693595 && days <= 766644;
}

bool IsValidDateTimeOffset(const_data_ptr_t data) {
	auto offset = Load<int16_t>(data + 8);
	return IsValidTime(data) && IsPlausibleDate(data + 5) && offset >= -840 && offset <= 840;
}

bool IsValidDecimal(const_data_ptr_t data) {
	auto precision = data[0];
	auto scale = data[1];
	hugeint_t value;
	return precision >= 1 && precision <= Decimal::MAX_WIDTH_DECIMAL && scale <= precision && data[2] <= 1 &&
	       TryDecodeDecimal(data + 2, 17, value) && (value < 0 ? -value : value) < Hugeint::POWERS_OF_TEN[precision];
}

//! Loads a little-endian signed integer of 2, 4 or 8 bytes
int64_t LoadSigned(const_data_ptr_t data, idx_t length) {
	switch (length) {
	case 2:
		return Load<int16_t>(data);
	case 4:
		return Load<int32_t>(data);
	default:
		return Load<int64_t>(data);
	}
}

//! The bits an integer of "length" bytes does not need: small numbers are far more likely than random bytes
double SmallIntegerBits(int64_t value, idx_t length) {
	auto magnitude = uint64_t(value < 0 ? ~value : value);
	idx_t significant = 0;
	while (magnitude) {
		significant++;
		magnitude >>= 1;
	}
	return double(8 * length) - double(significant + 1);
}

//! Whether a fixed-length value is ASCII text, as UTF-8 (step 1) or UTF-16 (step 2)
bool IsFixedText(const_data_ptr_t data, idx_t length, idx_t step) {
	if (length % step != 0) {
		return false;
	}
	bool has_letter = false;
	for (idx_t i = 0; i < length; i += step) {
		auto c = data[i];
		if (c < 0x20 || c >= 0x7F || (step == 2 && data[i + 1] != 0)) {
			return false;
		}
		has_letter = has_letter || StringUtil::CharacterIsAlpha(char(c));
	}
	return has_letter;
}

//! Whether a fixed-length value is text: char(n) or nchar(n) NOT NULL
bool IsFixedText(const_data_ptr_t data, idx_t length) {
	return IsFixedText(data, length, 1) || IsFixedText(data, length, 2);
}

//! The number of zero bits at the end of the low "max_bits" bits of the value
idx_t TrailingZeroBits(uint64_t value, idx_t max_bits) {
	idx_t bits = 0;
	while (bits < max_bits && (value & 1) == 0) {
		value >>= 1;
		bits++;
	}
	return bits;
}

//! The evidence that an integer is small
double IntegerBits(const_data_ptr_t data, idx_t length) {
	return MaxValue<double>(SmallIntegerBits(LoadSigned(data, length), length), 0.0);
}

//! The evidence that a fixed-length value of the given size has the type it is read as, in bits: how unlikely
//! random bytes are to look like it. Returns false if no type of that size can hold the bytes
bool SniffFixedBits(const_data_ptr_t data, idx_t length, double &bits) {
	bits = 0;
	switch (length) {
	case 1:
		return true;
	case 2:
		bits = IntegerBits(data, 2);
		return true;
	case 3:
		// a date between 1900 and 2100
		bits = IsPlausibleDate(data) ? 7.8 : 0;
		return true;
	case 4: {
		bits = IntegerBits(data, 4);
		auto float_value = Load<float>(data);
		if (std::isfinite(float_value) && std::abs(float_value) >= 1e-6 && std::abs(float_value) <= 1e12) {
			// a number with few significant digits has a mantissa that ends in zeros
			bits = MaxValue<double>(bits, 3.0 + double(TrailingZeroBits(Load<uint32_t>(data), 23)));
		}
		return true;
	}
	case 5:
		if (IsFixedText(data, length)) {
			// char(5) NOT NULL
			bits = double(length);
			return true;
		}
		if (!IsValidTime(data)) {
			return false;
		}
		bits = 0.3;
		return true;
	case 8: {
		bits = IntegerBits(data, 8);
		auto days = Load<int32_t>(data);
		auto ticks = Load<uint32_t>(data + 4);
		if (ticks < 25920000 && days >= 0 && days < 73049) {
			// datetime between 1900 and 2100
			bits = MaxValue<double>(bits, 23.0);
		}
		if (IsValidTime(data) && IsPlausibleDate(data + 5)) {
			// datetime2 between 1900 and 2100
			bits = MaxValue<double>(bits, 8.0);
		}
		auto high = Load<uint32_t>(data);
		if (high == 0 || high == NumericLimits<uint32_t>::Maximum()) {
			// money, which stores the high 32 bits first
			bits = MaxValue<double>(bits, 31.0 + IntegerBits(data + 4, 4));
		}
		auto double_value = Load<double>(data);
		if (std::isfinite(double_value) && std::abs(double_value) >= 1e-10 && std::abs(double_value) <= 1e15) {
			bits = MaxValue<double>(bits, 4.5 + double(TrailingZeroBits(Load<uint64_t>(data), 52)));
		}
		return true;
	}
	case 10:
		if (IsFixedText(data, length)) {
			// char(10) or nchar(5) NOT NULL
			bits = double(length);
			return true;
		}
		if (!IsValidDateTimeOffset(data)) {
			return false;
		}
		bits = 13.0;
		return true;
	case 16:
		return true;
	case 19:
		if (!IsValidDecimal(data)) {
			return false;
		}
		bits = 12.0;
		for (idx_t i = 18; i > 3 && data[i] == 0; i--) {
			// the unused high bytes of the magnitude
			bits += 8.0;
		}
		return true;
	default:
		return false;
	}
}

//! The evidence that text is text, in bits per character
double SniffTextBits(const_data_ptr_t data, idx_t length) {
	// long text is judged by its start - cut at the start of a character
	idx_t utf8_length = MinValue<idx_t>(length, SNIFF_TEXT_BYTES);
	while (utf8_length > 0 && utf8_length < length && (data[utf8_length] & 0xC0) == 0x80) {
		utf8_length--;
	}
	idx_t utf16_length = MinValue<idx_t>(length, SNIFF_TEXT_BYTES);
	if (utf16_length < length) {
		utf16_length -= utf16_length % 2;
		if (utf16_length >= 2 && Load<uint16_t>(data + utf16_length - 2) >= 0xD800 &&
		    Load<uint16_t>(data + utf16_length - 2) <= 0xDBFF) {
			utf16_length -= 2;
		}
	}
	bool is_utf8 = IsUTF8Text(data, utf8_length);
	idx_t ascii_units = 0;
	if (IsUTF16Text(data, utf16_length, ascii_units)) {
		// a UTF-16 code unit of an ASCII character has a zero high byte
		idx_t non_ascii_units = utf16_length / 2 - ascii_units;
		auto utf16_bits = 8.0 * double(ascii_units) + double(non_ascii_units);
		if (!is_utf8 || utf16_bits > double(utf8_length)) {
			return utf16_bits;
		}
	}
	return is_utf8 ? double(utf8_length) : 0;
}

//! The evidence for a value read as the given kind of field, in bits: how unlikely it is that random bytes look
//! like it. Returns false if the bytes cannot be a value of that kind
bool SniffValueBits(const SniffKind &kind, const SniffValue &value, idx_t sample_size, double &bits) {
	bits = 0;
	if (kind.prefix_length == 0) {
		return SniffFixedBits(value.data, value.length, bits);
	}
	auto prefix_bits = 8.0 * double(kind.prefix_length);
	if (value.is_null) {
		bits = prefix_bits;
		return true;
	}
	if (kind.prefix_length == 1) {
		// the length of a value of one of the 9 sizes bcp writes
		if (!SniffFixedBits(value.data, value.length, bits)) {
			return false;
		}
		bits += 4.8;
		return true;
	}
	// a length that fits in the data
	auto max_length = kind.prefix_length == 2 ? 8001.0 : double(MaxValue<idx_t>(sample_size, 2));
	bits = MaxValue<double>(prefix_bits - std::log2(max_length), 0.0);
	if (value.data) {
		bits += SniffTextBits(value.data, value.length);
		string variant;
		if (kind.prefix_length == 4 && TryDecodeVariant(value.data, value.length, variant)) {
			bits += 10;
		}
	}
	return true;
}

//! A layout the inference considers: the kinds of the fields of a row
struct SniffState {
	vector<uint8_t> kinds;
	//! The length of the values of each one-byte prefix field - 0 while unknown
	vector<uint8_t> prefix1_lengths;
	//! The length of the first row
	idx_t position = 0;
	//! How well the layout explains the sample: the bits it saves
	double score = 0;
	//! How much the values look like the types they are read as
	double prior = 0;
};

//! Checks that one-byte prefix fields always have values of the same length - a column has a single type
bool CheckPrefix1Length(const SniffKind &kind, const SniffValue &value, uint8_t &known_length) {
	if (kind.prefix_length != 1 || value.is_null) {
		return true;
	}
	if (known_length == 0) {
		known_length = NumericCast<uint8_t>(value.length);
		return true;
	}
	return known_length == value.length;
}

//! The sample of the file the inference looks at, and the code length of each byte value in it
struct SniffSample {
	SniffSample(const_data_ptr_t buffer_p, idx_t size_p, bool at_end_p)
	    : buffer(buffer_p), size(size_p), at_end(at_end_p) {
		idx_t counts[256] = {};
		for (idx_t i = 0; i < size; i++) {
			counts[buffer[i]]++;
		}
		for (idx_t b = 0; b < 256; b++) {
			probability[b] = (double(counts[b]) + 0.5) / (double(size) + 128.0);
			code_length[b] = -std::log2(probability[b]);
		}
	}

	const_data_ptr_t buffer;
	idx_t size;
	bool at_end;
	//! How often each byte value occurs in the sample
	double probability[256];
	double code_length[256];
};

//! Predicts the bytes at one position of a row (or of the text of a column). It mixes the byte frequencies of the
//! whole sample with the frequencies seen at this position, weighted by how well each predicted the bytes so far
struct SniffByteModel {
	uint32_t total = 0;
	double sample_weight = 0;
	double position_weight = 0;

	//! Returns the code length of the byte in bits, and learns from it. "counts" holds the 256 counts of the model
	double Code(const SniffSample &sample, uint32_t *counts, uint8_t byte) {
		auto sample_probability = sample.probability[byte];
		auto position_probability =
		    (double(counts[byte]) + SNIFF_PRIOR_WEIGHT * sample_probability) / (double(total) + SNIFF_PRIOR_WEIGHT);
		auto sample_share = 1.0 / (1.0 + std::exp2(position_weight - sample_weight));
		auto probability = sample_share * sample_probability + (1.0 - sample_share) * position_probability;
		sample_weight += std::log2(sample_probability);
		position_weight += std::log2(position_probability);
		auto max_weight = MaxValue<double>(sample_weight, position_weight);
		sample_weight -= max_weight;
		position_weight -= max_weight;
		counts[byte]++;
		total++;
		return -std::log2(probability);
	}
};

//! Predicts the byte at one position of a row from the byte at that position in the previous row
struct SniffCopyModel {
	uint32_t equal = 0;
	uint32_t total = 0;
	int32_t previous = -1;

	//! Returns the code length of the byte in bits, and learns from it
	double Code(const SniffSample &sample, uint8_t byte) {
		double probability = sample.probability[byte];
		if (previous >= 0) {
			auto copy_probability = (double(equal) + 0.5) / (double(total) + 1.0);
			probability *= 1.0 - copy_probability;
			if (byte == previous) {
				probability += copy_probability;
				equal++;
			}
			total++;
		}
		previous = byte;
		return -std::log2(probability);
	}
};

//! Reads the sample with the given layout, and scores how well the layout explains it: the bits it saves over
//! coding the bytes by their frequency alone. Every byte position of a row has its own model, so a layout that
//! aligns the values of a column across rows explains the data best. Returns false if the data does not fit
bool ValidateSniffLayout(const SniffSample &sample, const SniffState &state, idx_t max_bytes, double &score,
                         double &prior, idx_t &first_row_length) {
	prior = 0;
	first_row_length = 0;
	auto &buffer = sample.buffer;
	auto columns = state.kinds.size();
	auto prefix1_lengths = state.prefix1_lengths;
	// the models of the bytes of the fixed-length values and the prefixes of each column
	vector<idx_t> model_offsets;
	idx_t model_count = 0;
	for (idx_t c = 0; c < columns; c++) {
		auto &kind = SNIFF_KINDS[state.kinds[c]];
		model_offsets.push_back(model_count);
		// a value with a one-byte prefix has at most 19 bytes; text has two models, for odd and even bytes
		model_count += kind.prefix_length == 0 ? kind.length : kind.prefix_length == 1 ? 20 : kind.prefix_length + 2;
	}
	vector<SniffByteModel> models(model_count);
	vector<SniffCopyModel> copy_models(model_count);
	vector<uint32_t> counts(model_count * 256);
	double saved_bits = 0;
	idx_t position = 0;
	idx_t rows = 0;
	SniffValue value;
	while (position < sample.size && position < max_bytes) {
		auto row_start = position;
		double row_bits = 0;
		bool incomplete = false;
		for (idx_t c = 0; c < columns; c++) {
			auto &kind = SNIFF_KINDS[state.kinds[c]];
			auto field_start = position;
			auto result = SniffField(buffer, sample.size, position, kind, value);
			if (result == SniffParseResult::INVALID) {
				return false;
			}
			if (result == SniffParseResult::INCOMPLETE) {
				incomplete = true;
				break;
			}
			if (!CheckPrefix1Length(kind, value, prefix1_lengths[c])) {
				return false;
			}
			double value_bits;
			if (!SniffValueBits(kind, value, sample.size, value_bits)) {
				return false;
			}
			if (kind.prefix_length == 1 && !value.is_null) {
				// the length is the one the column always has
				value_bits += SNIFF_PREFIX1_LENGTH_BITS;
			}
			prior += value_bits - SNIFF_VALUE_PRIOR_COST;
			auto model = models.data() + model_offsets[c];
			idx_t aligned_bytes = kind.prefix_length <= 1 ? position - field_start : kind.prefix_length;
			for (idx_t i = field_start; i < position; i++) {
				auto byte = buffer[i];
				auto offset = i - field_start;
				if (offset < aligned_bytes) {
					row_bits += sample.code_length[byte] - copy_models[model_offsets[c] + offset].Code(sample, byte);
					continue;
				}
				auto model_index = aligned_bytes + offset % 2;
				auto counts_ptr = counts.data() + (model_offsets[c] + model_index) * 256;
				row_bits += sample.code_length[byte] - model[model_index].Code(sample, counts_ptr, byte);
			}
		}
		if (incomplete) {
			// the sample ends in the middle of a row - fine, unless that is the end of the file
			if (sample.at_end) {
				return false;
			}
			break;
		}
		if (position == row_start) {
			return false;
		}
		saved_bits += row_bits;
		if (rows == 0) {
			first_row_length = position;
		}
		rows++;
	}
	if (rows == 0) {
		return false;
	}
	score = saved_bits - SNIFF_COLUMN_COST * double(columns);
	return true;
}

//! Per column statistics that determine the SQL Server type of an inferred column
struct SniffColumnStats {
	idx_t values = 0;
	idx_t length = 0;
	// fixed-length types
	bool all_bit = true;
	bool all_char = true;
	bool all_nchar = true;
	bool all_small_int = true;
	bool all_real = true;
	bool all_smalldatetime = true;
	bool smalldatetime_has_time = false;
	bool all_datetime2 = true;
	bool all_datetime = true;
	bool datetime_has_time = false;
	bool all_datetime_dates = true;
	bool all_money = true;
	bool money_has_low = false;
	bool all_double = true;
	bool all_small_bigint = true;
	uint8_t precision = 0;
	uint8_t scale = 0;
	// variable-length types
	bool all_utf8 = true;
	bool all_utf16 = true;
	bool all_variant = true;
	bool has_control = false;
	idx_t utf16_units = 0;
	idx_t utf16_ascii_units = 0;

	void Update(const SniffKind &kind, const SniffValue &value) {
		if (value.is_null) {
			return;
		}
		values++;
		if (kind.prefix_length >= 2) {
			UpdateText(kind, value);
			return;
		}
		length = value.length;
		auto data = value.data;
		all_char = all_char && IsFixedText(data, value.length, 1);
		all_nchar = all_nchar && IsFixedText(data, value.length, 2);
		switch (value.length) {
		case 1:
			all_bit = all_bit && data[0] <= 1;
			break;
		case 4: {
			auto int_value = Load<int32_t>(data);
			auto float_value = Load<float>(data);
			all_small_int = all_small_int && int_value > -(1 << 24) && int_value < (1 << 24);
			all_real = all_real && std::isfinite(float_value) &&
			           (float_value == 0 || (std::abs(float_value) >= 1e-7 && std::abs(float_value) <= 1e15));
			auto days = Load<uint16_t>(data);
			auto minutes = Load<uint16_t>(data + 2);
			all_smalldatetime = all_smalldatetime && minutes < 1440 && days >= 25567;
			smalldatetime_has_time = smalldatetime_has_time || minutes > 0;
			break;
		}
		case 8: {
			auto int_value = Load<int64_t>(data);
			auto double_value = Load<double>(data);
			all_small_bigint = all_small_bigint && int_value > -(int64_t(1) << 40) && int_value < (int64_t(1) << 40);
			all_double = all_double && std::isfinite(double_value) &&
			             (double_value == 0 || (std::abs(double_value) >= 1e-10 && std::abs(double_value) <= 1e15));
			all_datetime2 = all_datetime2 && IsValidTime(data) && IsPlausibleDate(data + 5);
			auto days = Load<int32_t>(data);
			auto ticks = Load<uint32_t>(data + 4);
			all_datetime = all_datetime && ticks < 25920000 && days >= -53690 && days <= 2958463;
			all_datetime_dates = all_datetime_dates && days >= 25567 && days < 73049;
			datetime_has_time = datetime_has_time || ticks > 0;
			auto high = Load<uint32_t>(data);
			all_money = all_money && (high == 0 || high == NumericLimits<uint32_t>::Maximum());
			money_has_low = money_has_low || Load<uint32_t>(data + 4) != 0;
			break;
		}
		case 19:
			precision = MaxValue<uint8_t>(precision, data[0]);
			scale = MaxValue<uint8_t>(scale, data[1]);
			break;
		default:
			break;
		}
	}

	void UpdateText(const SniffKind &kind, const SniffValue &value) {
		if (!value.data) {
			return;
		}
		all_utf8 = all_utf8 && IsUTF8Text(value.data, value.length);
		idx_t ascii_units = 0;
		if (all_utf16 && IsUTF16Text(value.data, value.length, ascii_units)) {
			utf16_units += value.length / 2;
			utf16_ascii_units += ascii_units;
		} else {
			all_utf16 = false;
		}
		string variant;
		all_variant = all_variant && kind.prefix_length == 4 && TryDecodeVariant(value.data, value.length, variant);
		for (idx_t i = 0; i < value.length && !has_control; i++) {
			has_control = IsTextControlCharacter(value.data[i]);
		}
	}

	//! The SQL Server type of the column
	string GetType(const SniffKind &kind, bool utf8) const {
		string not_null = kind.prefix_length == 0 ? " NOT NULL" : "";
		if (kind.prefix_length >= 2) {
			// text that is mostly ASCII in UTF-16 cannot be confused with UTF-8 text
			bool is_nchar = values > 0 && all_utf16 && (!all_utf8 || utf16_ascii_units * 2 >= utf16_units);
			bool is_char = values == 0 || all_utf8 || (!utf8 && !has_control);
			if (kind.prefix_length == 4 && values > 0 && all_variant) {
				return "sql_variant";
			}
			string suffix = kind.prefix_length == 8 ? "(max)" : "";
			if (is_nchar) {
				return kind.prefix_length == 2 ? "nvarchar(4000)" : kind.prefix_length == 4 ? "ntext" : "nvarchar(max)";
			}
			if (is_char) {
				return kind.prefix_length == 2 ? "varchar(8000)" : kind.prefix_length == 4 ? "text" : "varchar(max)";
			}
			return kind.prefix_length == 2 ? "varbinary(8000)" : kind.prefix_length == 4 ? "image" : "varbinary(max)";
		}
		auto value_length = kind.prefix_length == 0 ? kind.length : length;
		if (kind.prefix_length == 0 && values > 0 && value_length > 1) {
			if (all_nchar) {
				return StringUtil::Format("nchar(%d) NOT NULL", value_length / 2);
			}
			if (all_char) {
				return StringUtil::Format("char(%d) NOT NULL", value_length);
			}
		}
		switch (value_length) {
		case 0:
			// a column that is always NULL - its type cannot be told
			return "int";
		case 1:
			// bit is always stored with a prefix
			return kind.prefix_length == 1 && all_bit ? "bit" : "tinyint" + not_null;
		case 2:
			return "smallint" + not_null;
		case 3:
			return "date" + not_null;
		case 4:
			if (all_real && !all_small_int) {
				return "real" + not_null;
			}
			if (all_smalldatetime && smalldatetime_has_time) {
				return "smalldatetime" + not_null;
			}
			return "int" + not_null;
		case 5:
			return "time" + not_null;
		case 8:
			if (all_datetime2) {
				return "datetime2" + not_null;
			}
			if (all_datetime && all_datetime_dates) {
				return "datetime" + not_null;
			}
			if (all_money && money_has_low) {
				return "money" + not_null;
			}
			if (all_datetime && datetime_has_time) {
				return "datetime" + not_null;
			}
			if (all_double && !all_small_bigint) {
				return "float" + not_null;
			}
			return "bigint" + not_null;
		case 10:
			return "datetimeoffset" + not_null;
		case 16:
			return "uniqueidentifier";
		case 19:
			return StringUtil::Format("decimal(%d,%d)", MaxValue<uint8_t>(precision, 1), scale);
		default:
			throw InternalException("read_bcp: unexpected inferred field length");
		}
	}
};

//! The row lengths that are worth searching: the offsets at which the bytes of the file repeat the bytes it starts
//! with. Rows that start with the same columns look alike
vector<idx_t> SniffRowLengths(const SniffSample &sample) {
	vector<idx_t> result;
	if (sample.at_end && sample.size <= SNIFF_SEARCH_BYTES) {
		// a file with a single row
		result.push_back(sample.size);
	}
	auto max_length = MinValue<idx_t>(sample.size, SNIFF_SEARCH_BYTES);
	// compare a few bytes, which tells rows apart that start with the same values, and more bytes, which tells
	// rows apart that start with different values but have the same structure
	for (auto compared_bytes : SNIFF_ROW_START_BYTES) {
		vector<pair<double, idx_t>> scores;
		for (idx_t row_length = 1; row_length < max_length; row_length++) {
			double score = 0;
			for (idx_t i = 0; i < compared_bytes && row_length + i < sample.size; i++) {
				auto byte = sample.buffer[i];
				score += byte == sample.buffer[row_length + i] ? sample.code_length[byte] : -1.0;
			}
			scores.emplace_back(score, row_length);
		}
		std::stable_sort(scores.begin(), scores.end(),
		                 [](const pair<double, idx_t> &a, const pair<double, idx_t> &b) { return a.first > b.first; });
		for (idx_t i = 0; i < scores.size() && i < SNIFF_ROW_LENGTHS; i++) {
			if (std::find(result.begin(), result.end(), scores[i].second) == result.end()) {
				result.push_back(scores[i].second);
			}
		}
	}
	return result;
}

//! A layout being searched: the columns that read the start of both the first and the second row
struct SniffRowPairState {
	vector<uint8_t> kinds;
	vector<uint8_t> prefix1_lengths;
	idx_t first_position = 0;
	idx_t second_position = 0;
	double bits = 0;
};

//! The values of each kind at each position of the start of the sample, which the search reads many times
class SniffFieldCache {
public:
	struct Field {
		bool valid = false;
		bool is_null = false;
		idx_t end = 0;
		idx_t length = 0;
		double bits = 0;
	};

	explicit SniffFieldCache(const SniffSample &sample_p)
	    : sample(sample_p), limit(MinValue<idx_t>(sample.size, 2 * SNIFF_SEARCH_BYTES)),
	      fields(limit * SNIFF_KIND_COUNT), known(limit * SNIFF_KIND_COUNT, false) {
	}

	//! The field of the given kind at the position - not valid if it cannot be read
	const Field &Get(idx_t position, idx_t kind_index) {
		if (position >= limit) {
			Read(position, kind_index, scratch);
			return scratch;
		}
		auto index = position * SNIFF_KIND_COUNT + kind_index;
		if (!known[index]) {
			Read(position, kind_index, fields[index]);
			known[index] = true;
		}
		return fields[index];
	}

private:
	void Read(idx_t position, idx_t kind_index, Field &field) {
		auto &kind = SNIFF_KINDS[kind_index];
		SniffValue value;
		field = Field();
		if (SniffField(sample.buffer, sample.size, position, kind, value) != SniffParseResult::OK ||
		    !SniffValueBits(kind, value, sample.size, field.bits)) {
			return;
		}
		field.valid = true;
		field.is_null = value.is_null;
		field.end = position;
		field.length = value.length;
	}

private:
	const SniffSample &sample;
	idx_t limit;
	vector<Field> fields;
	vector<bool> known;
	Field scratch;
};

//! Checks that one-byte prefix fields always have values of the same length
bool CheckPrefix1Length(const SniffKind &kind, const SniffFieldCache::Field &field, uint8_t &known_length) {
	SniffValue value;
	value.is_null = field.is_null;
	value.length = field.length;
	return CheckPrefix1Length(kind, value, known_length);
}

//! Searches the layouts that read exactly "row_length" bytes as the first row, and can read the row that follows
void SearchRowLayouts(const SniffSample &sample, SniffFieldCache &cache, idx_t row_length,
                      vector<SniffState> &candidates) {
	bool has_second_row = row_length < sample.size;
	std::map<idx_t, vector<SniffRowPairState>> frontier;
	frontier[0].emplace_back();
	frontier.begin()->second.back().second_position = row_length;
	while (!frontier.empty()) {
		auto entry = frontier.begin();
		auto states = std::move(entry->second);
		frontier.erase(entry);
		for (auto &state : states) {
			if (state.first_position == row_length) {
				SniffState candidate;
				candidate.kinds = state.kinds;
				candidates.push_back(std::move(candidate));
				continue;
			}
			if (state.kinds.size() >= SNIFF_MAX_COLUMNS) {
				continue;
			}
			for (idx_t k = 0; k < SNIFF_KIND_COUNT; k++) {
				auto &kind = SNIFF_KINDS[k];
				auto &first_field = cache.Get(state.first_position, k);
				if (!first_field.valid || first_field.end > row_length) {
					continue;
				}
				auto first_position = first_field.end;
				auto second_position = state.second_position;
				uint8_t prefix1_length = 0;
				CheckPrefix1Length(kind, first_field, prefix1_length);
				double bits = first_field.bits;
				double total_bits = state.bits + SNIFF_SEARCH_PRIOR * bits - SNIFF_SEARCH_COLUMN_COST;
				if (has_second_row) {
					auto &second_field = cache.Get(state.second_position, k);
					if (!second_field.valid || !CheckPrefix1Length(kind, second_field, prefix1_length)) {
						continue;
					}
					second_position = second_field.end;
					bits = second_field.bits;
					total_bits += SNIFF_SEARCH_PRIOR * bits;
					// the bytes of a column are alike in consecutive rows
					auto first_bytes = sample.buffer + state.first_position;
					auto second_bytes = sample.buffer + state.second_position;
					auto compared =
					    MinValue<idx_t>(first_position - state.first_position, second_position - state.second_position);
					compared = MinValue<idx_t>(compared, SNIFF_COMPARED_BYTES);
					for (idx_t i = 0; i < compared; i++) {
						auto byte = first_bytes[i];
						total_bits += byte == second_bytes[i] ? sample.code_length[byte] - 1.0 : -1.0;
					}
				}
				SniffRowPairState new_state;
				new_state.kinds = state.kinds;
				new_state.kinds.push_back(NumericCast<uint8_t>(k));
				new_state.first_position = first_position;
				new_state.second_position = second_position;
				new_state.bits = total_bits;
				// keep the best few layouts that read up to the same position of the first row
				auto &target = frontier[first_position];
				if (target.size() >= SNIFF_STATES_PER_POSITION) {
					auto worst = std::min_element(
					    target.begin(), target.end(),
					    [](const SniffRowPairState &a, const SniffRowPairState &b) { return a.bits < b.bits; });
					if (worst->bits >= total_bits) {
						continue;
					}
					*worst = std::move(new_state);
				} else {
					target.push_back(std::move(new_state));
				}
			}
		}
	}
}

//! Scores the layouts against the first "max_bytes" of the sample, drops the duplicates and the ones that do not
//! fit, and sorts the rest - best first
void ScoreSniffLayouts(const SniffSample &sample, idx_t max_bytes, vector<SniffState> &candidates) {
	for (auto &candidate : candidates) {
		candidate.prefix1_lengths.assign(candidate.kinds.size(), 0);
	}
	std::sort(candidates.begin(), candidates.end(),
	          [](const SniffState &a, const SniffState &b) { return a.kinds < b.kinds; });
	candidates.erase(std::unique(candidates.begin(), candidates.end(),
	                             [](const SniffState &a, const SniffState &b) { return a.kinds == b.kinds; }),
	                 candidates.end());
	vector<SniffState> valid;
	for (auto &candidate : candidates) {
		if (ValidateSniffLayout(sample, candidate, max_bytes, candidate.score, candidate.prior, candidate.position)) {
			valid.push_back(std::move(candidate));
		}
	}
	std::stable_sort(valid.begin(), valid.end(),
	                 [](const SniffState &a, const SniffState &b) { return a.score > b.score; });
	candidates = std::move(valid);
}

//! The kind of a fixed-length value of the given length, if there is one
optional_idx FixedSniffKind(idx_t length) {
	for (idx_t k = 0; k < SNIFF_KIND_COUNT; k++) {
		if (SNIFF_KINDS[k].prefix_length == 0 && SNIFF_KINDS[k].length == length) {
			return k;
		}
	}
	return optional_idx();
}

//! Adds the layouts that split two neighbouring fixed-length values differently, or merge them into one value
void AddSniffNeighbours(const SniffState &state, vector<SniffState> &candidates) {
	auto &kinds = state.kinds;
	for (idx_t c = 0; c + 1 < kinds.size(); c++) {
		auto &left = SNIFF_KINDS[kinds[c]];
		auto &right = SNIFF_KINDS[kinds[c + 1]];
		if (left.prefix_length != 0 || right.prefix_length != 0) {
			continue;
		}
		idx_t total = left.length + right.length;
		auto merged = FixedSniffKind(total);
		if (merged.IsValid()) {
			SniffState neighbour;
			neighbour.kinds = kinds;
			neighbour.kinds[c] = NumericCast<uint8_t>(merged.GetIndex());
			neighbour.kinds.erase(neighbour.kinds.begin() + NumericCast<int64_t>(c + 1));
			candidates.push_back(std::move(neighbour));
		}
		for (idx_t split = 1; split < total; split++) {
			auto first = FixedSniffKind(split);
			auto second = FixedSniffKind(total - split);
			if (split == left.length || !first.IsValid() || !second.IsValid()) {
				continue;
			}
			SniffState neighbour;
			neighbour.kinds = kinds;
			neighbour.kinds[c] = NumericCast<uint8_t>(first.GetIndex());
			neighbour.kinds[c + 1] = NumericCast<uint8_t>(second.GetIndex());
			candidates.push_back(std::move(neighbour));
		}
	}
	// a fixed-length value that holds two values
	for (idx_t c = 0; c < kinds.size(); c++) {
		auto &kind = SNIFF_KINDS[kinds[c]];
		if (kind.prefix_length != 0) {
			continue;
		}
		for (idx_t split = 1; split < kind.length; split++) {
			auto first = FixedSniffKind(split);
			auto second = FixedSniffKind(kind.length - split);
			if (!first.IsValid() || !second.IsValid()) {
				continue;
			}
			SniffState neighbour;
			neighbour.kinds = kinds;
			neighbour.kinds[c] = NumericCast<uint8_t>(first.GetIndex());
			neighbour.kinds.insert(neighbour.kinds.begin() + NumericCast<int64_t>(c + 1),
			                       NumericCast<uint8_t>(second.GetIndex()));
			candidates.push_back(std::move(neighbour));
		}
	}
}

//! Whether the sample is text with line breaks, as bcp writes in character (-c) or unicode character (-w) format.
//! Character format writes an empty string as a NUL character
bool IsCharacterFormat(const_data_ptr_t buffer, idx_t size, bool at_end) {
	// the sample may end in the middle of a character
	auto length = at_end ? size : size - MinValue<idx_t>(size, 4);
	bool has_line_break = false;
	bool utf8 = true;
	for (idx_t i = 0; i < length && utf8; i++) {
		has_line_break = has_line_break || buffer[i] == '\n';
		utf8 = buffer[i] == 0 || !IsTextControlCharacter(buffer[i]);
	}
	if (utf8 && has_line_break && Utf8Proc::Analyze(const_char_ptr_cast(buffer), length) != UnicodeType::INVALID) {
		return true;
	}
	has_line_break = false;
	length -= length % 2;
	for (idx_t i = 0; i < length; i += 2) {
		uint32_t unit = Load<uint16_t>(buffer + i);
		if (unit != 0 && IsTextControlCharacter(unit)) {
			return false;
		}
		has_line_break = has_line_break || unit == '\n';
	}
	return has_line_break;
}

//! Infers the SQL Server types of the columns of a native (-n) or unicode native (-N) data file
vector<string> InferColumnTypes(ClientContext &context, const OpenFileInfo &file, bool utf8) {
	BCPFileReader reader(context, file);
	const_data_ptr_t buffer;
	auto size = reader.Peek(SNIFF_SAMPLE_BYTES, buffer);
	bool at_end = size < SNIFF_SAMPLE_BYTES;
	if (size == 0) {
		throw InvalidInputException("read_bcp: cannot infer the columns of \"%s\" - the file is empty. Pass the "
		                            "\"columns\" or \"format_file\" option",
		                            file.path);
	}
	if (IsCharacterFormat(buffer, size, at_end)) {
		throw InvalidInputException("read_bcp: \"%s\" looks like a bcp file in character format (-c or -w) - its "
		                            "columns cannot be inferred. Pass the \"format_file\" option",
		                            file.path);
	}
	SniffSample sample(buffer, size, at_end);
	// guess where the second row starts, then search the layouts that read both the first and the second row
	vector<SniffState> candidates;
	SniffFieldCache cache(sample);
	idx_t searched_bytes = 0;
	for (auto row_length : SniffRowLengths(sample)) {
		if (searched_bytes + row_length > SNIFF_SEARCH_ROW_BYTES) {
			continue;
		}
		searched_bytes += row_length;
		SearchRowLayouts(sample, cache, row_length, candidates);
	}
	// a layout that repeats itself reads several rows as one - try the layout of a single row as well
	auto searched = candidates.size();
	for (idx_t i = 0; i < searched; i++) {
		auto column_count = candidates[i].kinds.size();
		for (idx_t period = 1; period < column_count; period++) {
			if (column_count % period != 0) {
				continue;
			}
			bool repeats = true;
			for (idx_t c = period; c < column_count && repeats; c++) {
				repeats = candidates[i].kinds[c] == candidates[i].kinds[c - period];
			}
			if (repeats) {
				SniffState reduced;
				reduced.kinds.assign(candidates[i].kinds.begin(),
				                     candidates[i].kinds.begin() + NumericCast<int64_t>(period));
				candidates.push_back(std::move(reduced));
			}
		}
	}
	ScoreSniffLayouts(sample, SNIFF_SEARCH_BYTES, candidates);
	// try the neighbours of the best layouts: fixed-length values next to each other can be split differently
	vector<SniffState> neighbours;
	for (idx_t i = 0, refined = 0; i < candidates.size() && refined < SNIFF_REFINED_CANDIDATES; i++) {
		if (candidates[i].kinds.size() > SNIFF_REFINED_COLUMNS) {
			continue;
		}
		AddSniffNeighbours(candidates[i], neighbours);
		refined++;
	}
	ScoreSniffLayouts(sample, SNIFF_SEARCH_BYTES, neighbours);
	for (auto &neighbour : neighbours) {
		candidates.push_back(std::move(neighbour));
	}
	std::stable_sort(candidates.begin(), candidates.end(),
	                 [](const SniffState &a, const SniffState &b) { return a.score > b.score; });
	// check the most promising layouts against the whole sample
	vector<SniffState> finalists;
	for (idx_t i = 0; i < candidates.size() && finalists.size() < SNIFF_FINAL_CANDIDATES; i++) {
		auto &candidate = candidates[i];
		if (!ValidateSniffLayout(sample, candidate, SNIFF_FINAL_BYTES, candidate.score, candidate.prior,
		                         candidate.position)) {
			continue;
		}
		if (candidate.score <= 0 || candidate.position >= size || candidate.position < SNIFF_MIN_ROW_BYTES) {
			// a layout that does not explain the data, that reads the whole file as a single row, or whose rows are
			// so short that any data fits them
			continue;
		}
		finalists.push_back(candidate);
	}
	// layouts that explain the data about as well as the best one are as likely - prefer the one with the shortest
	// first row, which does not read several rows as one, and then the one whose values look most like their types
	optional_ptr<const SniffState> best;
	if (!finalists.empty()) {
		auto total_score = [](const SniffState &state) {
			return state.score + SNIFF_PRIOR_SHARE * state.prior;
		};
		double best_score = total_score(finalists[0]);
		for (auto &finalist : finalists) {
			best_score = MaxValue<double>(best_score, total_score(finalist));
		}
		auto threshold =
		    best_score - MaxValue<double>(std::abs(best_score) * SNIFF_SCORE_TOLERANCE, SNIFF_SCORE_MARGIN);
		for (auto &finalist : finalists) {
			if (total_score(finalist) < threshold) {
				continue;
			}
			if (!best || finalist.position < best->position ||
			    (finalist.position == best->position && total_score(finalist) > total_score(*best))) {
				best = finalist;
			}
		}
	}
	if (!best) {
		throw InvalidInputException(
		    "read_bcp: could not infer the columns of \"%s\" - it does not look like a bcp file in native format. Pass "
		    "the \"columns\" or \"format_file\" option",
		    file.path);
	}
	// determine the type of each column from all values in the sample
	vector<SniffColumnStats> stats(best->kinds.size());
	SniffValue value;
	idx_t position = 0;
	while (position < size) {
		bool complete = true;
		for (idx_t c = 0; c < best->kinds.size() && complete; c++) {
			complete = SniffField(buffer, size, position, SNIFF_KINDS[best->kinds[c]], value) == SniffParseResult::OK;
			if (complete) {
				stats[c].Update(SNIFF_KINDS[best->kinds[c]], value);
			}
		}
		if (!complete) {
			break;
		}
	}
	vector<string> types;
	for (idx_t c = 0; c < best->kinds.size(); c++) {
		types.push_back(stats[c].GetType(SNIFF_KINDS[best->kinds[c]], utf8));
	}
	return types;
}

BCPLayout InferLayout(ClientContext &context, const OpenFileInfo &file, bool utf8) {
	auto types = InferColumnTypes(context, file, utf8);
	child_list_t<Value> columns;
	for (idx_t i = 0; i < types.size(); i++) {
		columns.emplace_back("column" + to_string(i), Value(types[i]));
	}
	return ParseColumns(Value::STRUCT(std::move(columns)), false);
}

void PrepareReader(BCPFileReader &reader, const BCPLayout &layout) {
	auto &first_field = layout.fields[0];
	if (first_field.type == BCPType::NCHAR && !first_field.terminator.empty()) {
		reader.SkipByteOrderMark();
	}
}

//===--------------------------------------------------------------------===//
// Bind
//===--------------------------------------------------------------------===//
struct ReadBCPData : public TableFunctionData {
	OpenFileInfo file;
	BCPLayout layout;
	//! The encoding of non-unicode character data
	string encoding = "utf-8";
	//! The types the columns are produced as
	vector<LogicalType> return_types;

	bool IsUTF8() const {
		return encoding == "utf-8";
	}

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<ReadBCPData>();
		result->file = file;
		result->layout = layout;
		result->encoding = encoding;
		result->return_types = return_types;
		return std::move(result);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<ReadBCPData>();
		return file.path == other.file.path && encoding == other.encoding && return_types == other.return_types;
	}
};

//! The decimal precision and scale of a non-XML format file are not part of the format file - read them from the
//! first value of each such column, which carries its precision and scale
void SniffDecimals(ClientContext &context, ReadBCPData &data) {
	auto &layout = data.layout;
	idx_t unknown = 0;
	for (auto &column : layout.columns) {
		if (column.type == BCPType::DECIMAL && !column.precision.IsValid()) {
			unknown++;
		}
	}
	if (unknown == 0) {
		return;
	}
	BCPFileReader reader(context, data.file);
	PrepareReader(reader, layout);
	for (; reader.row < SNIFF_ROW_LIMIT && unknown > 0 && !reader.AtEndOfFile(); reader.row++) {
		for (auto &field : layout.fields) {
			const_data_ptr_t value;
			idx_t length;
			if (!reader.ReadField(field, value, length) || !field.column.IsValid()) {
				continue;
			}
			auto &column = layout.columns[field.column.GetIndex()];
			if (column.type != BCPType::DECIMAL || field.type != BCPType::DECIMAL || column.precision.IsValid() ||
			    length < 2) {
				continue;
			}
			column.precision = value[0];
			column.scale = value[1];
			VerifyPrecisionAndScale(column, reader.Location());
			unknown--;
		}
	}
}

unique_ptr<FunctionData> ReadBCPBind(ClientContext &context, TableFunctionBindInput &input,
                                     vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &file_input = TableFunctionFileBindInput::Get(input);
	auto result = make_uniq<ReadBCPData>();
	if (input.inputs[0].IsNull()) {
		throw BinderException("read_bcp requires a non-NULL file name");
	}
	result->file = TableFunctionFileBindInput::GetFile(input);

	if (file_input.HasExpectedSchema() && file_input.expected_bind_data) {
		// another file of this scan determined the layout - read this file the same way
		auto &schema_data = file_input.expected_bind_data->Cast<ReadBCPData>();
		result->layout = schema_data.layout;
		result->encoding = schema_data.encoding;
		names = *file_input.expected_names;
		return_types = *file_input.expected_types;
		result->return_types = return_types;
		return std::move(result);
	}

	Value columns;
	string format_file;
	bool unicode = false;
	for (auto &kv : input.named_parameters) {
		auto &key = kv.first.GetIdentifierName();
		auto &value = kv.second;
		if (StringUtil::CIEquals(key, "columns")) {
			columns = value;
		} else if (StringUtil::CIEquals(key, "format_file")) {
			if (value.IsNull()) {
				throw BinderException("read_bcp: the \"format_file\" option must not be NULL");
			}
			format_file = StringValue::Get(value);
		} else if (StringUtil::CIEquals(key, "encoding")) {
			if (value.IsNull()) {
				throw BinderException("read_bcp: the \"encoding\" option must not be NULL");
			}
			result->encoding = StringUtil::Lower(StringValue::Get(value));
		} else if (StringUtil::CIEquals(key, "unicode")) {
			unicode = !value.IsNull() && BooleanValue::Get(value);
		}
	}
	if (result->encoding == "utf8") {
		result->encoding = "utf-8";
	}
	if (!result->IsUTF8()) {
		// verify the encoding exists
		vector<unique_ptr<Expression>> children;
		children.push_back(make_uniq<BoundReferenceExpression>(LogicalType::BLOB, 0ULL));
		children.push_back(make_uniq<BoundConstantExpression>(Value(result->encoding)));
		if (!EncodingFunction::BindCall(context, children, false)) {
			throw BinderException("read_bcp: unknown encoding \"%s\"", result->encoding);
		}
	}
	if (columns.IsNull()) {
		if (format_file.empty()) {
			// the data file does not describe its columns - infer them from the data
			result->layout = InferLayout(context, result->file, result->IsUTF8());
		} else {
			result->layout = ParseFormatFile(context, format_file);
		}
	} else {
		if (!format_file.empty()) {
			throw BinderException("read_bcp: the \"columns\" and \"format_file\" options cannot be combined");
		}
		result->layout = ParseColumns(columns, unicode);
	}
	VerifyLayout(result->layout);
	SniffDecimals(context, *result);

	auto &layout = result->layout;
	if (file_input.HasExpectedSchema()) {
		// COPY: the columns are given by the target table
		auto &expected_names = *file_input.expected_names;
		if (expected_names.size() != layout.columns.size()) {
			throw BinderException("read_bcp: the data file has %llu columns, but %llu columns are expected",
			                      layout.columns.size(), expected_names.size());
		}
		names = expected_names;
		return_types = *file_input.expected_types;
	} else {
		for (auto &column : layout.columns) {
			names.emplace_back(column.name);
			return_types.push_back(GetColumnType(column));
		}
	}
	result->return_types = return_types;
	return std::move(result);
}

//===--------------------------------------------------------------------===//
// Scan
//===--------------------------------------------------------------------===//
struct ReadBCPGlobalState : public GlobalTableFunctionState {
	unique_ptr<BCPFileReader> reader;
	bool finished = false;
	//! The types the fields are decoded into
	vector<LogicalType> read_types;
	//! Decodes non-unicode character data that is not UTF-8
	unique_ptr<Expression> decode_expression;
	unique_ptr<ExpressionExecutor> decoder;
	DataChunk decode_input;
	string conversion_buffer;
	string hex_buffer;
	//! The index in the output of each column - invalid for a column that is not projected
	vector<optional_idx> output_index;
	//! Output columns that are always NULL (virtual columns this function does not produce)
	vector<idx_t> null_columns;

	idx_t MaxThreads() const override {
		return 1;
	}
};

unique_ptr<GlobalTableFunctionState> ReadBCPInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<ReadBCPData>();
	auto result = make_uniq<ReadBCPGlobalState>();
	result->reader = make_uniq<BCPFileReader>(context, bind_data.file);
	PrepareReader(*result->reader, bind_data.layout);
	result->output_index.resize(bind_data.layout.columns.size());
	for (idx_t i = 0; i < input.column_ids.size(); i++) {
		auto column_id = input.column_ids[i];
		if (!IsVirtualColumn(column_id) && column_id < bind_data.layout.columns.size()) {
			result->output_index[column_id] = i;
		} else {
			result->null_columns.push_back(i);
		}
	}
	for (auto &column : bind_data.layout.columns) {
		auto &field = bind_data.layout.fields[column.field];
		result->read_types.push_back(GetReadType(field, column, bind_data.IsUTF8()));
	}
	if (!bind_data.IsUTF8()) {
		vector<unique_ptr<Expression>> children;
		children.push_back(make_uniq<BoundReferenceExpression>(LogicalType::BLOB, 0ULL));
		children.push_back(make_uniq<BoundConstantExpression>(Value(bind_data.encoding)));
		result->decode_expression = EncodingFunction::BindCall(context, children, false);
		if (!result->decode_expression) {
			throw BinderException("read_bcp: unknown encoding \"%s\"", bind_data.encoding);
		}
		result->decoder = make_uniq<ExpressionExecutor>(context, *result->decode_expression);
		result->decode_input.Initialize(context, {LogicalType::BLOB});
	}
	return std::move(result);
}

template <class T>
void WriteNumeric(Vector &target, idx_t row, T value) {
	FlatVector::GetDataMutable<T>(target)[row] = value;
}

void WriteDecimal(Vector &target, idx_t row, hugeint_t value) {
	switch (target.GetType().InternalType()) {
	case PhysicalType::INT16:
		WriteNumeric<int16_t>(target, row, Hugeint::Cast<int16_t>(value));
		break;
	case PhysicalType::INT32:
		WriteNumeric<int32_t>(target, row, Hugeint::Cast<int32_t>(value));
		break;
	case PhysicalType::INT64:
		WriteNumeric<int64_t>(target, row, Hugeint::Cast<int64_t>(value));
		break;
	case PhysicalType::INT128:
		WriteNumeric<hugeint_t>(target, row, value);
		break;
	default:
		throw InternalException("read_bcp: unsupported decimal type");
	}
}

void WriteString(Vector &target, idx_t row, const char *data, idx_t length) {
	FlatVector::GetDataMutable<string_t>(target)[row] = StringVector::AddStringOrBlob(target, data, length);
}

void WriteValue(ReadBCPGlobalState &state, const ReadBCPData &bind_data, const BCPField &field, const BCPColumn &column,
                Vector &target, idx_t row, const_data_ptr_t data, idx_t length) {
	auto &reader = *state.reader;
	switch (field.type) {
	case BCPType::CHAR:
	case BCPType::NCHAR: {
		auto text = const_char_ptr_cast(data);
		if (field.type == BCPType::NCHAR) {
			CheckUTF16Length(column, length, reader);
			ConvertUTF16(data, length, state.conversion_buffer);
			text = state.conversion_buffer.c_str();
			length = state.conversion_buffer.size();
		} else if (bind_data.IsUTF8() && Utf8Proc::Analyze(text, length) == UnicodeType::INVALID) {
			throw InvalidInputException(
			    "read_bcp: column \"%s\" has a value that is not valid UTF-8 %s - set the \"encoding\" option to the "
			    "code page of the data (e.g. encoding='latin-1', or encoding='shift_jis' with the encodings "
			    "extension), or export the data in unicode format (bcp -N)",
			    column.name, reader.Location());
		}
		if (column.type == BCPType::BINARY) {
			// character format stores binary values as hexadecimal text
			if (!TryDecodeHex(text, length, state.hex_buffer)) {
				throw InvalidInputException("read_bcp: column \"%s\" has a binary value that is not hexadecimal %s",
				                            column.name, reader.Location());
			}
			WriteString(target, row, state.hex_buffer.c_str(), state.hex_buffer.size());
			break;
		}
		WriteString(target, row, text, length);
		break;
	}
	case BCPType::BINARY:
		WriteString(target, row, const_char_ptr_cast(data), length);
		break;
	case BCPType::VARIANT:
		if (length == 0) {
			// a NULL sql_variant is stored as an empty value
			FlatVector::SetNull(target, row, true);
			break;
		}
		if (!TryDecodeVariant(data, length, state.conversion_buffer)) {
			throw InvalidInputException("read_bcp: column \"%s\" has an invalid or unsupported sql_variant value %s",
			                            column.name, reader.Location());
		}
		WriteString(target, row, state.conversion_buffer.c_str(), state.conversion_buffer.size());
		break;
	case BCPType::BIT:
		CheckLength(column, 1, length, reader);
		WriteNumeric<bool>(target, row, data[0] != 0);
		break;
	case BCPType::TINYINT:
		CheckLength(column, 1, length, reader);
		WriteNumeric<uint8_t>(target, row, data[0]);
		break;
	case BCPType::SMALLINT:
		CheckLength(column, 2, length, reader);
		WriteNumeric<int16_t>(target, row, Load<int16_t>(data));
		break;
	case BCPType::INT:
		CheckLength(column, 4, length, reader);
		WriteNumeric<int32_t>(target, row, Load<int32_t>(data));
		break;
	case BCPType::BIGINT:
		CheckLength(column, 8, length, reader);
		WriteNumeric<int64_t>(target, row, Load<int64_t>(data));
		break;
	case BCPType::REAL:
		CheckLength(column, 4, length, reader);
		WriteNumeric<float>(target, row, Load<float>(data));
		break;
	case BCPType::FLOAT:
		CheckLength(column, 8, length, reader);
		WriteNumeric<double>(target, row, Load<double>(data));
		break;
	case BCPType::DECIMAL: {
		// precision, scale, sign (1 = positive) and a 16-byte little-endian magnitude
		hugeint_t value;
		if (length < 3 || length > 19) {
			ThrowLengthMismatch(column, 19, length, reader);
		}
		uint8_t value_scale = data[1];
		if (value_scale > Decimal::MAX_WIDTH_DECIMAL || !TryDecodeDecimal(data + 2, length - 2, value)) {
			throw InvalidInputException("read_bcp: invalid decimal value in column \"%s\" %s", column.name,
			                            reader.Location());
		}
		auto &type = target.GetType();
		auto width = DecimalType::GetWidth(type);
		auto scale = DecimalType::GetScale(type);
		bool negative = value < 0;
		if (negative) {
			value = -value;
		}
		if (value_scale > scale) {
			value = value / Hugeint::POWERS_OF_TEN[value_scale - scale];
		}
		if (value >= Hugeint::POWERS_OF_TEN[width - (scale > value_scale ? scale - value_scale : 0)]) {
			throw ConversionException("read_bcp: decimal value in column \"%s\" %s does not fit in %s", column.name,
			                          reader.Location(), type.ToString());
		}
		if (value_scale < scale) {
			value = value * Hugeint::POWERS_OF_TEN[scale - value_scale];
		}
		WriteDecimal(target, row, negative ? -value : value);
		break;
	}
	case BCPType::MONEY:
		CheckLength(column, 8, length, reader);
		WriteDecimal(target, row, hugeint_t(DecodeMoney(data)));
		break;
	case BCPType::SMALLMONEY:
		CheckLength(column, 4, length, reader);
		WriteDecimal(target, row, hugeint_t(Load<int32_t>(data)));
		break;
	case BCPType::DATETIME:
		CheckLength(column, 8, length, reader);
		WriteNumeric<timestamp_t>(target, row, DecodeDateTime(data));
		break;
	case BCPType::SMALLDATETIME:
		CheckLength(column, 4, length, reader);
		WriteNumeric<timestamp_t>(target, row, DecodeSmallDateTime(data));
		break;
	case BCPType::DATE:
		CheckLength(column, 3, length, reader);
		WriteNumeric<date_t>(target, row, DecodeDate(data));
		break;
	case BCPType::TIME:
		if (length < 3 || length > 5) {
			ThrowLengthMismatch(column, 5, length, reader);
		}
		WriteNumeric<dtime_t>(target, row, dtime_t(DecodeTime(data, length)));
		break;
	case BCPType::DATETIME2:
	case BCPType::DATETIMEOFFSET: {
		// the time of day, followed by the days since 0001-01-01 - and for datetimeoffset the offset in minutes.
		// datetimeoffset stores the time in UTC
		idx_t extra = field.type == BCPType::DATETIMEOFFSET ? 5 : 3;
		if (length < extra + 3 || length > extra + 5) {
			ThrowLengthMismatch(column, extra + 5, length, reader);
		}
		WriteNumeric<timestamp_t>(target, row, DecodeDateTime2(data, length - extra));
		break;
	}
	case BCPType::UNIQUEIDENTIFIER:
		CheckLength(column, 16, length, reader);
		WriteNumeric<hugeint_t>(target, row, DecodeUUID(data));
		break;
	default:
		throw InternalException("read_bcp: unsupported field type");
	}
}

void ReadBCPFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &bind_data = input.bind_data->Cast<ReadBCPData>();
	auto &state = input.global_state->Cast<ReadBCPGlobalState>();
	if (state.finished) {
		return;
	}
	auto &layout = bind_data.layout;
	auto &reader = *state.reader;
	auto column_count = layout.columns.size();

	// fields whose decoded type differs from the type they are produced as are read into a vector of their own
	vector<unique_ptr<Vector>> read_vectors(column_count);
	vector<optional_ptr<Vector>> targets(column_count);
	for (idx_t c = 0; c < column_count; c++) {
		if (!state.output_index[c].IsValid()) {
			continue;
		}
		auto &result = output.data[state.output_index[c].GetIndex()];
		if (state.read_types[c] == result.GetType()) {
			targets[c] = result;
		} else {
			read_vectors[c] = make_uniq<Vector>(state.read_types[c]);
			targets[c] = *read_vectors[c];
		}
	}

	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (reader.AtEndOfFile()) {
			state.finished = true;
			break;
		}
		for (auto &field : layout.fields) {
			const_data_ptr_t data;
			idx_t length;
			bool is_valid = reader.ReadField(field, data, length);
			if (!field.column.IsValid() || !targets[field.column.GetIndex()]) {
				continue;
			}
			auto column_idx = field.column.GetIndex();
			auto &target = *targets[column_idx];
			if (!is_valid) {
				FlatVector::SetNull(target, count, true);
				continue;
			}
			WriteValue(state, bind_data, field, layout.columns[column_idx], target, count, data, length);
		}
		count++;
		reader.row++;
	}

	for (idx_t c = 0; c < column_count; c++) {
		if (!read_vectors[c]) {
			continue;
		}
		auto &column = layout.columns[c];
		auto &field = layout.fields[column.field];
		auto &result = output.data[state.output_index[c].GetIndex()];
		auto &read_vector = *read_vectors[c];
		FlatVector::SetSize(read_vector, count);
		reference<Vector> source(read_vector);
		Vector decoded(LogicalType::VARCHAR);
		if (field.type == BCPType::CHAR && !bind_data.IsUTF8() && column.type != BCPType::BINARY) {
			state.decode_input.Reset();
			state.decode_input.data[0].Reference(read_vector);
			state.decode_input.SetChildCardinality(count);
			if (result.GetType().id() == LogicalTypeId::VARCHAR) {
				state.decoder->ExecuteExpression(state.decode_input, result);
				continue;
			}
			state.decoder->ExecuteExpression(state.decode_input, decoded);
			source = decoded;
		}
		VectorOperations::Cast(context, source.get(), result, count);
	}
	for (auto &index : state.null_columns) {
		output.data[index].Reference(Value(output.data[index].GetType()), count_t(count));
	}
	output.SetChildCardinality(count);
}

unique_ptr<NodeStatistics> ReadBCPCardinality(ClientContext &context, const FunctionData *bind_data_p) {
	auto &bind_data = bind_data_p->Cast<ReadBCPData>();
	idx_t row_width = 0;
	for (auto &field : bind_data.layout.fields) {
		row_width += field.prefix_length + MaxValue<idx_t>(field.length, 8);
	}
	auto &fs = FileSystem::GetFileSystem(context);
	auto file_info = fs.GetStatsIfExists(bind_data.file);
	if (!file_info || file_info->file_size < 0 || row_width == 0) {
		return make_uniq<NodeStatistics>();
	}
	return make_uniq<NodeStatistics>(NumericCast<idx_t>(file_info->file_size) / row_width);
}

//===--------------------------------------------------------------------===//
// sniff_bcp
//===--------------------------------------------------------------------===//
struct SniffBCPData : public TableFunctionData {
	vector<string> names;
	vector<string> sql_server_types;
	vector<string> duckdb_types;
};

struct SniffBCPState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

unique_ptr<FunctionData> SniffBCPBind(ClientContext &context, TableFunctionBindInput &input,
                                      vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("sniff_bcp requires a non-NULL file name");
	}
	string encoding = "utf-8";
	for (auto &kv : input.named_parameters) {
		if (StringUtil::CIEquals(kv.first.GetIdentifierName(), "encoding") && !kv.second.IsNull()) {
			encoding = StringUtil::Lower(StringValue::Get(kv.second));
		}
	}
	auto result = make_uniq<SniffBCPData>();
	OpenFileInfo file(StringValue::Get(input.inputs[0]));
	auto types = InferColumnTypes(context, file, encoding == "utf-8" || encoding == "utf8");
	for (idx_t i = 0; i < types.size(); i++) {
		BCPField field;
		BCPColumn column;
		column.name = "column" + to_string(i);
		ParseSQLServerType(types[i], false, field, column);
		result->names.push_back(column.name);
		result->sql_server_types.push_back(types[i]);
		result->duckdb_types.push_back(GetColumnType(column).ToString());
	}
	names.emplace_back("column_name");
	names.emplace_back("sql_server_type");
	names.emplace_back("duckdb_type");
	return_types.assign(3, LogicalType::VARCHAR);
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> SniffBCPInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<SniffBCPState>();
}

void SniffBCPFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<SniffBCPData>();
	auto &state = input.global_state->Cast<SniffBCPState>();
	auto count = MinValue<idx_t>(data.names.size() - state.offset, STANDARD_VECTOR_SIZE);
	auto names = FlatVector::Writer<string_t>(output.data[0], count);
	auto sql_server_types = FlatVector::Writer<string_t>(output.data[1], count);
	auto duckdb_types = FlatVector::Writer<string_t>(output.data[2], count);
	for (idx_t i = 0; i < count; i++, state.offset++) {
		names.WriteValue(string_t(data.names[state.offset]));
		sql_server_types.WriteValue(string_t(data.sql_server_types[state.offset]));
		duckdb_types.WriteValue(string_t(data.duckdb_types[state.offset]));
	}
	output.SetChildCardinality(count);
}

} // namespace

//===--------------------------------------------------------------------===//
// Register
//===--------------------------------------------------------------------===//
TableFunction ReadBCPTableFunction::GetSingleFileFunction() {
	TableFunction read_bcp("read_single_bcp_file", FunctionSignature().AddPositionalOnly("file", LogicalType::ANY),
	                       ReadBCPFunction, ReadBCPBind, ReadBCPInitGlobal);
	read_bcp.cardinality = ReadBCPCardinality;
	read_bcp.projection_pushdown = true;
	read_bcp.GetSignature().WithTypedKwargs("options", [](TypedKwargs &options) {
		options.Add("columns", LogicalType::ANY)
		    .Add("format_file", LogicalType::VARCHAR)
		    .Add("encoding", LogicalType::VARCHAR)
		    .Add("unicode", LogicalType::BOOLEAN);
	});
	return read_bcp;
}

TableFunction ReadBCPTableFunction::GetFunction() {
	TableFunctionMultiFileSettings settings;
	settings.reader_type = "BCP";
	return TableFunctionMultiFileWrapper::CreateFunction(GetSingleFileFunction(), Identifier("read_bcp"),
	                                                     std::move(settings));
}

void ReadBCPTableFunction::RegisterFunction(BuiltinFunctions &set) {
	set.AddFunction(MultiFileReader::CreateFunctionSet(GetFunction()));
	TableFunction sniff_bcp("sniff_bcp", FunctionSignature().AddPositionalOnly("file", LogicalType::VARCHAR),
	                        SniffBCPFunction, SniffBCPBind, SniffBCPInit);
	sniff_bcp.GetSignature().WithTypedKwargs(
	    "options", [](TypedKwargs &options) { options.Add("encoding", LogicalType::VARCHAR); });
	set.AddFunction(sniff_bcp);
}

void BCPCopyFunction::RegisterFunction(BuiltinFunctions &set) {
	CopyFunction info("bcp");
	info.copy_from_bind = TableFunctionMultiFileWrapper::MultiFileBindCopy;
	info.copy_from_function = ReadBCPTableFunction::GetFunction();
	info.extension = "dat";
	set.AddFunction(info);
}

} // namespace duckdb
