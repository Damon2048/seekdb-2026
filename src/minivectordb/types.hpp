#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace mvdb {
struct Error : std::runtime_error {
  std::string code;
  Error(std::string code_, std::string message) : std::runtime_error(message), code(std::move(code_)) {}
};
using Vector = std::vector<float>;
using Value = std::variant<int64_t, std::string, Vector, double>;
using Row = std::vector<Value>;
enum class Type : uint8_t { Bigint, Varchar, Vector };
struct Column { std::string name; Type type = Type::Bigint; uint32_t width = 0; bool primary = false; };
struct Schema {
  std::string name;
  std::vector<Column> columns;
  size_t primary = 0;
  int vector_column = -1;
  std::string vector_index;
};
struct Literal { std::string text; bool quoted = false; bool vector = false; };
struct Expression { std::string column; bool distance = false; Literal query; std::string alias; };
struct Condition { std::string column, op; Literal value; };
struct Ordering { Expression expression; bool descending = false; };
struct Statement {
  enum Kind { Create, CreateIndex, Insert, Select, Update, Delete, Begin, Commit, Rollback } kind;
  std::string table, index;
  std::vector<Column> columns;
  std::vector<std::string> insert_columns;
  std::vector<std::vector<Literal>> values;
  std::vector<Expression> projection;
  std::vector<Condition> conditions;
  std::vector<std::pair<std::string, Literal>> assignments;
  std::vector<Ordering> ordering;
  std::optional<uint64_t> limit;
};
Statement parse(const std::string& sql);
Value convert(const Literal& literal, const Column& column);
size_t utf8_length(const std::string& value);
std::string encode_schema(const Schema& schema);
Schema decode_schema(const std::string& bytes);
std::string encode_row(const Row& row);
Row decode_row(const std::string& bytes);
std::string row_key(const std::string& table, int64_t primary);
std::string table_prefix(const std::string& table);
}
