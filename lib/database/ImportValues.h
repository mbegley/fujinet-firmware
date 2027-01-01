#pragma once

#include "CsvReader.h"
#include <utility>
#include <variant>

namespace Import
{
constexpr unsigned ruleVersion = 1;
enum class Type { Text, Integer, Real };
enum class LetterCase { Preserve, Upper, Lower };
enum class Format { Plain, PaddedInteger, DecimalComma, DayFirst, MonthFirst, YesNo, TrueFalse };
enum class Invalid { Rule, Number, Date, Boolean, Field };
using Value = std::variant<std::monostate, std::string, int64_t, double, Invalid>;
struct Rule
{
    Type type = Type::Text;
    Format format = Format::Plain;
    LetterCase letters = LetterCase::Preserve;
    bool trim = false;
    std::vector<std::string> nullTokens{""};
    std::vector<std::string> mapToNull;
};
Value convert(const Csv::Field &field, const Rule &rule);

struct Column
{
    std::string name;
    Type type = Type::Text;
    bool renamed = false;
    size_t observed = 0;
};
struct Cell
{
    std::string text;
    bool quoted, truncated;
};

class Sample
{
public:
    explicit Sample(bool header, std::vector<std::string> nullTokens = {""})
        : _header(header), _nullTokens(std::move(nullTokens)) {}
    Csv::Error observe(const Csv::Row &row, Csv::Location location);
    const auto &columns() const { return _columns; }
    const auto &preview() const { return _preview; }
    size_t sampled() const { return _sampled; }

private:
    void infer(size_t index, const std::string &text);
    bool _header;
    std::vector<std::string> _nullTokens;
    size_t _sampled = 0;
    std::vector<Column> _columns;
    std::vector<bool> _textOnly, _unsafeReal;
    std::vector<std::vector<Cell>> _preview;
};
}
