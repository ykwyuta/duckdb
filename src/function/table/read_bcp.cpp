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
    {"bit", BCPType::BIT, 0, 1},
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
    {"date", BCPType::DATE, 1, 1},
    {"time", BCPType::TIME, 1, 1},
    {"datetime2", BCPType::DATETIME2, 1, 1},
    {"datetimeoffset", BCPType::DATETIMEOFFSET, 1, 1},
    {"uniqueidentifier", BCPType::UNIQUEIDENTIFIER, 1, 1},
    {"char", BCPType::CHAR, 2, 2},
    {"varchar", BCPType::CHAR, 2, 2},
    {"text", BCPType::CHAR, 4, 4},
    {"nchar", BCPType::NCHAR, 2, 2},
    {"nvarchar", BCPType::NCHAR, 2, 2},
    {"sysname", BCPType::NCHAR, 2, 2},
    {"ntext", BCPType::NCHAR, 4, 4},
    {"xml", BCPType::NCHAR, 8, 8},
    {"binary", BCPType::BINARY, 2, 2},
    {"varbinary", BCPType::BINARY, 2, 2},
    {"image", BCPType::BINARY, 4, 4},
    {"timestamp", BCPType::BINARY, 1, 1},
    {"rowversion", BCPType::BINARY, 1, 1},
    {"hierarchyid", BCPType::BINARY, 8, 8},
    {"geometry", BCPType::BINARY, 8, 8},
    {"geography", BCPType::BINARY, 8, 8},
    {"sql_variant", BCPType::VARIANT, 8, 8},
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
	case BCPType::BINARY:
	case BCPType::VARIANT:
		return LogicalType::BLOB;
	default:
		throw InternalException("Unsupported BCPType");
	}
}

//! The type a field is decoded into, before it is converted to the type of its column
LogicalType GetReadType(const BCPField &field, const BCPColumn &column, bool utf8) {
	switch (field.type) {
	case BCPType::CHAR:
		// text in another encoding is collected as a blob and decoded afterwards
		return utf8 ? LogicalType::VARCHAR : LogicalType::BLOB;
	case BCPType::NCHAR:
		return LogicalType::VARCHAR;
	case BCPType::BINARY:
	case BCPType::VARIANT:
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
			throw InvalidInputException("read_bcp: invalid decimal precision/scale (%llu, %llu) for column \"%s\" in %s",
			                            precision, scale, column.name, source);
		}
	}
	if ((column.type == BCPType::TIME || column.type == BCPType::DATETIME2 ||
	     column.type == BCPType::DATETIMEOFFSET) &&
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
	field.length = NativeLength(column.type);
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
	std::stable_sort(columns.begin(), columns.end(),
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
	if (content.size() >= 2 && ((uint8_t(content[0]) == 0xFF && uint8_t(content[1]) == 0xFE) ||
	                            (content.size() > 1 && content[1] == '\0'))) {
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
	if (!columns.type().IsValid() || columns.type().id() == LogicalTypeId::INVALID) {
		if (format_file.empty()) {
			throw BinderException("read_bcp: either the \"columns\" or the \"format_file\" option is required - bcp "
			                      "native data files do not describe their own columns. Pass the SQL Server types, "
			                      "e.g. columns={'id': 'int NOT NULL', 'name': 'nvarchar(50)'}, or a format file "
			                      "written by \"bcp ... format nul -n -f file.fmt\"");
		}
		result->layout = ParseFormatFile(context, format_file);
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
	date_t date_epoch_1900;
	date_t date_epoch_0001;

	idx_t MaxThreads() const override {
		return 1;
	}
};

unique_ptr<GlobalTableFunctionState> ReadBCPInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<ReadBCPData>();
	auto result = make_uniq<ReadBCPGlobalState>();
	result->reader = make_uniq<BCPFileReader>(context, bind_data.file);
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
	result->date_epoch_1900 = Date::FromDate(1900, 1, 1);
	result->date_epoch_0001 = Date::FromDate(1, 1, 1);
	return std::move(result);
}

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

//! The time of day of a time, datetime2 or datetimeoffset value in microseconds
int64_t DecodeTime(const BCPColumn &column, const_data_ptr_t data, idx_t length, const BCPFileReader &reader) {
	if (length < 3 || length > 5) {
		ThrowLengthMismatch(column, 5, length, reader);
	}
	idx_t scale;
	if (column.scale.IsValid()) {
		scale = column.scale.GetIndex();
	} else {
		// the fractional seconds precision is not stored with the value - assume the most common one for its size
		scale = length == 3 ? 0 : length == 4 ? 3 : 7;
	}
	auto ticks = int64_t(LoadUnsigned(data, length));
	if (scale <= 6) {
		return ticks * NumericCast<int64_t>(Hugeint::Cast<int64_t>(Hugeint::POWERS_OF_TEN[6 - scale]));
	}
	return ticks / NumericCast<int64_t>(Hugeint::Cast<int64_t>(Hugeint::POWERS_OF_TEN[scale - 6]));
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

void ConvertUTF16(const BCPColumn &column, const_data_ptr_t data, idx_t length, string &result,
                  const BCPFileReader &reader) {
	if (length % 2 != 0) {
		throw InvalidInputException("read_bcp: column \"%s\" has a unicode value of an odd number of bytes (%llu) %s "
		                            "- the columns or the format file do not match the layout of the data file",
		                            column.name, length, reader.Location());
	}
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
	for (idx_t i = 0; i < length; i += 2) {
		uint32_t unit = Load<uint16_t>(data + i);
		if (unit >= 0xD800 && unit <= 0xDBFF) {
			if (i + 2 < length) {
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

void WriteValue(ReadBCPGlobalState &state, const ReadBCPData &bind_data, const BCPField &field,
                const BCPColumn &column, Vector &target, idx_t row, const_data_ptr_t data, idx_t length) {
	auto &reader = *state.reader;
	switch (field.type) {
	case BCPType::CHAR: {
		auto text = const_char_ptr_cast(data);
		if (bind_data.IsUTF8()) {
			if (Utf8Proc::Analyze(text, length) == UnicodeType::INVALID) {
				throw InvalidInputException(
				    "read_bcp: column \"%s\" has a value that is not valid UTF-8 %s - set the \"encoding\" option to the "
				    "code page of the data (e.g. encoding='latin-1', or encoding='shift_jis' with the encodings "
				    "extension), or export the data in unicode format (bcp -N)",
				    column.name, reader.Location());
			}
			FlatVector::GetDataMutable<string_t>(target)[row] = StringVector::AddString(target, text, length);
		} else {
			FlatVector::GetDataMutable<string_t>(target)[row] = StringVector::AddStringOrBlob(target, text, length);
		}
		break;
	}
	case BCPType::NCHAR:
		ConvertUTF16(column, data, length, state.conversion_buffer, reader);
		FlatVector::GetDataMutable<string_t>(target)[row] = StringVector::AddString(target, state.conversion_buffer);
		break;
	case BCPType::BINARY:
	case BCPType::VARIANT:
		FlatVector::GetDataMutable<string_t>(target)[row] =
		    StringVector::AddStringOrBlob(target, const_char_ptr_cast(data), length);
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
		if (length < 3 || length > 19) {
			ThrowLengthMismatch(column, 19, length, reader);
		}
		uint8_t value_scale = data[1];
		bool positive = data[2] != 0;
		uint8_t magnitude[16] = {};
		memcpy(magnitude, data + 3, length - 3);
		auto lower = Load<uint64_t>(magnitude);
		auto upper = Load<uint64_t>(magnitude + 8);
		auto &type = target.GetType();
		auto width = DecimalType::GetWidth(type);
		auto scale = DecimalType::GetScale(type);
		if (upper > uint64_t(NumericLimits<int64_t>::Maximum()) || value_scale > Decimal::MAX_WIDTH_DECIMAL) {
			throw InvalidInputException("read_bcp: invalid decimal value in column \"%s\" %s", column.name,
			                            reader.Location());
		}
		hugeint_t value(int64_t(upper), lower);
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
		WriteDecimal(target, row, positive ? value : -value);
		break;
	}
	case BCPType::MONEY: {
		// the high 32 bits are stored first
		CheckLength(column, 8, length, reader);
		uint64_t bits = (uint64_t(Load<uint32_t>(data)) << 32) | uint64_t(Load<uint32_t>(data + 4));
		int64_t value;
		memcpy(&value, &bits, sizeof(value));
		WriteNumeric<int64_t>(target, row, value);
		break;
	}
	case BCPType::SMALLMONEY:
		CheckLength(column, 4, length, reader);
		WriteNumeric<int64_t>(target, row, Load<int32_t>(data));
		break;
	case BCPType::DATETIME: {
		// days since 1900-01-01 and 1/300 seconds since midnight
		CheckLength(column, 8, length, reader);
		int64_t days = Load<int32_t>(data);
		int64_t ticks = Load<uint32_t>(data + 4);
		int64_t micros = (ticks * 10000 + 1) / 3;
		WriteNumeric<timestamp_t>(
		    target, row, timestamp_t((state.date_epoch_1900.days + days) * Interval::MICROS_PER_DAY + micros));
		break;
	}
	case BCPType::SMALLDATETIME: {
		// days since 1900-01-01 and minutes since midnight
		CheckLength(column, 4, length, reader);
		int64_t days = Load<uint16_t>(data);
		int64_t minutes = Load<uint16_t>(data + 2);
		WriteNumeric<timestamp_t>(target, row,
		                          timestamp_t((state.date_epoch_1900.days + days) * Interval::MICROS_PER_DAY +
		                                      minutes * Interval::MICROS_PER_MINUTE));
		break;
	}
	case BCPType::DATE: {
		// days since 0001-01-01
		CheckLength(column, 3, length, reader);
		auto days = int32_t(LoadUnsigned(data, 3));
		WriteNumeric<date_t>(target, row, date_t(state.date_epoch_0001.days + days));
		break;
	}
	case BCPType::TIME:
		WriteNumeric<dtime_t>(target, row, dtime_t(DecodeTime(column, data, length, reader)));
		break;
	case BCPType::DATETIME2:
	case BCPType::DATETIMEOFFSET: {
		// the time of day, followed by the days since 0001-01-01 - and for datetimeoffset the offset in minutes.
		// datetimeoffset stores the time in UTC
		idx_t extra = field.type == BCPType::DATETIMEOFFSET ? 5 : 3;
		if (length < extra + 3 || length > extra + 5) {
			ThrowLengthMismatch(column, extra + 5, length, reader);
		}
		auto time_length = length - extra;
		auto micros = DecodeTime(column, data, time_length, reader);
		auto days = int64_t(LoadUnsigned(data + time_length, 3));
		WriteNumeric<timestamp_t>(
		    target, row, timestamp_t((state.date_epoch_0001.days + days) * Interval::MICROS_PER_DAY + micros));
		break;
	}
	case BCPType::UNIQUEIDENTIFIER: {
		// the first three groups are stored little-endian
		CheckLength(column, 16, length, reader);
		data_t bytes[16];
		const idx_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
		for (idx_t i = 0; i < 16; i++) {
			bytes[i] = data[order[i]];
		}
		WriteNumeric<hugeint_t>(target, row, UUID::FromBlob(bytes));
		break;
	}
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
	D_ASSERT(output.ColumnCount() == column_count);

	// fields whose decoded type differs from the type they are produced as are read into a vector of their own
	vector<unique_ptr<Vector>> read_vectors(column_count);
	vector<reference<Vector>> targets;
	for (idx_t c = 0; c < column_count; c++) {
		if (state.read_types[c] == output.data[c].GetType()) {
			targets.push_back(output.data[c]);
		} else {
			read_vectors[c] = make_uniq<Vector>(state.read_types[c]);
			targets.push_back(*read_vectors[c]);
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
			if (!field.column.IsValid()) {
				continue;
			}
			auto column_idx = field.column.GetIndex();
			auto &target = targets[column_idx].get();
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
		auto &field = layout.fields[layout.columns[c].field];
		auto &read_vector = *read_vectors[c];
		FlatVector::SetSize(read_vector, count);
		reference<Vector> source(read_vector);
		Vector decoded(LogicalType::VARCHAR);
		if (field.type == BCPType::CHAR && !bind_data.IsUTF8()) {
			state.decode_input.Reset();
			state.decode_input.data[0].Reference(read_vector);
			state.decode_input.SetChildCardinality(count);
			if (output.data[c].GetType().id() == LogicalTypeId::VARCHAR) {
				state.decoder->ExecuteExpression(state.decode_input, output.data[c]);
				continue;
			}
			state.decoder->ExecuteExpression(state.decode_input, decoded);
			source = decoded;
		}
		VectorOperations::Cast(context, source.get(), output.data[c], count);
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

} // namespace

//===--------------------------------------------------------------------===//
// Register
//===--------------------------------------------------------------------===//
TableFunction ReadBCPTableFunction::GetSingleFileFunction() {
	TableFunction read_bcp("read_single_bcp_file", FunctionSignature().AddPositionalOnly("file", LogicalType::ANY),
	                       ReadBCPFunction, ReadBCPBind, ReadBCPInitGlobal);
	read_bcp.cardinality = ReadBCPCardinality;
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
}

void BCPCopyFunction::RegisterFunction(BuiltinFunctions &set) {
	CopyFunction info("bcp");
	info.copy_from_bind = TableFunctionMultiFileWrapper::MultiFileBindCopy;
	info.copy_from_function = ReadBCPTableFunction::GetFunction();
	info.extension = "dat";
	set.AddFunction(info);
}

} // namespace duckdb
