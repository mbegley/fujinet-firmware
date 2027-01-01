#include "ImportValues.h"
#include "Schema.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <optional>

namespace Import
{
namespace
{
using View = std::string_view;
bool digits(View s)
{
    return !s.empty() && s.find_first_not_of("0123456789") == View::npos;
}

std::optional<int64_t> integer(View s, bool padded)
{
    auto magnitude = s.starts_with('-') ? s.substr(1) : s;
    if (!digits(magnitude) || (!padded && ((magnitude.size()>1 && magnitude.front()=='0') || s=="-0")))
        return {};
    int64_t value;
    auto end = s.data()+s.size();
    auto result = std::from_chars(s.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        return {};
    return value;
}

bool exact(int64_t n)
{
    double d = static_cast<double>(n);
    return d < 0x1p63 && static_cast<int64_t>(d) == n;
}

std::optional<double> real(View s)
{
    auto magnitude = s.starts_with('-') ? s.substr(1) : s;
    auto point = magnitude.find('.');
    auto exponent = magnitude.find_first_of("eE");
    auto whole = magnitude.substr(0,std::min(point,exponent));
    if (!digits(whole) || (whole.size()>1 && whole.front()=='0'))
        return {};
    if (point != View::npos && (point > exponent || !digits(magnitude.substr(0,exponent).substr(point+1))))
        return {};
    if (point == View::npos && exponent == View::npos)
    {
        auto n = integer(s,false);
        if (!n || !exact(*n))
            return {};
    }
    double value;
    auto end = s.data()+s.size();
    auto result = std::from_chars(s.data(),end,value);
    if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value))
        return {};
    if (value == 0 && magnitude.substr(0,exponent).find_first_not_of("0.") != View::npos)
        return {};
    return value;
}

Value date(View s, bool dayFirst)
{
    if (s.size()!=10 || s[2]!='/' || s[5]!='/' || !digits(s.substr(0,2)) ||
        !digits(s.substr(3,2)) || !digits(s.substr(6)) || s.substr(6)=="0000")
        return Invalid::Date;
    auto day = s.substr(dayFirst ? 0 : 3,2);
    auto month = s.substr(dayFirst ? 3 : 0,2);
    auto number = [](View v) {
        unsigned n = 0;
        for (char c : v)
            n = 10*n + (c-'0');
        return n;
    };
    auto year = s.substr(6);
    std::chrono::year_month_day ymd{std::chrono::year(int(number(year))),
        std::chrono::month(number(month)),std::chrono::day(number(day))};
    if (!ymd.ok())
        return Invalid::Date;
    return std::string(year)+"-"+std::string(month)+"-"+std::string(day);
}

bool validList(const std::vector<std::string> &tokens)
{
    return tokens.size() <= 8 && std::ranges::all_of(tokens, [](View t) {
        return t.size()<=64 && t.find('\0')==View::npos && Schema::validUtf8(t);
    });
}

std::string normalize(View header, size_t ordinal)
{
    std::string name;
    bool separator = false;
    for (char c : header)
    {
        if (c>='A' && c<='Z')
            c += 'a'-'A';
        if ((c>='a' && c<='z') || (c>='0' && c<='9'))
        {
            if (separator && !name.empty())
                name += '_';
            separator = false;
            name += c;
        }
        else
            separator = true;
    }
    if (name.empty())
        return "column_"+std::to_string(ordinal);
    if (name.starts_with("sqlite_") || name.starts_with("pragma_") || name=="rowid" ||
        name=="oid" || name=="id" || (name.front()>='0' && name.front()<='9'))
        name = "source_"+name;
    return name.substr(0,64);
}

bool identifierLike(View name)
{
    for (View token : {"isbn","postal","postcode","zip","phone","sku","barcode","id"})
    {
        auto rest = name;
        while (!rest.empty())
        {
            auto end = rest.find('_');
            if (rest.substr(0,end)==token)
                return true;
            if (end==View::npos)
                break;
            rest.remove_prefix(end+1);
        }
    }
    return false;
}
}

Value convert(const Csv::Field &field, const Rule &rule)
{
    if (!validList(rule.nullTokens) || !validList(rule.mapToNull) || rule.type<Type::Text || rule.type>Type::Real ||
        rule.letters<LetterCase::Preserve || rule.format<Format::Plain ||
        rule.letters>LetterCase::Lower || rule.format>Format::TrueFalse)
        return Invalid::Rule;
    switch (rule.format)
    {
    case Format::Plain: break;
    case Format::DecimalComma:
        if (rule.type!=Type::Real) return Invalid::Rule;
        break;
    case Format::DayFirst:
    case Format::MonthFirst:
        if (rule.type!=Type::Text) return Invalid::Rule;
        break;
    default:
        if (rule.type!=Type::Integer) return Invalid::Rule;
    }
    if (field.text.size()>Csv::maxField || field.text.find('\0')!=std::string::npos || !Schema::validUtf8(field.text))
        return Invalid::Field;
    if (!field.quoted && std::ranges::find(rule.nullTokens,field.text)!=rule.nullTokens.end())
        return std::monostate{};
    std::string text = field.text;
    if (rule.trim)
    {
        constexpr View ws = " \t\r\n\v\f";
        auto start = text.find_first_not_of(ws);
        text = start==View::npos ? "" : text.substr(start,text.find_last_not_of(ws)-start+1);
    }
    for (char &c : text)
    {
        if (rule.letters==LetterCase::Upper && c>='a' && c<='z') c -= 'a'-'A';
        if (rule.letters==LetterCase::Lower && c>='A' && c<='Z') c += 'a'-'A';
    }
    if (std::ranges::find(rule.mapToNull,text)!=rule.mapToNull.end())
        return std::monostate{};
    if (rule.format==Format::DayFirst || rule.format==Format::MonthFirst)
        return date(text,rule.format==Format::DayFirst);
    if (rule.format==Format::YesNo || rule.format==Format::TrueFalse)
    {
        bool yesNo = rule.format==Format::YesNo;
        if (text==(yesNo?"yes":"true")) return int64_t{1};
        if (text==(yesNo?"no":"false")) return int64_t{0};
        return Invalid::Boolean;
    }
    if (rule.type==Type::Text)
        return text;
    if (rule.type==Type::Integer)
    {
        if (auto n = integer(text,rule.format==Format::PaddedInteger))
            return *n;
        return Invalid::Number;
    }
    if (rule.format==Format::DecimalComma)
    {
        if (text.find('.')!=text.npos)
            return Invalid::Number;
        std::replace(text.begin(),text.end(),',','.');
    }
    if (auto d = real(text))
        return *d;
    return Invalid::Number;
}

Csv::Error Sample::observe(const Csv::Row &row, Csv::Location)
{
    if (row.empty() || row.size()>Csv::maxColumns)
        return Csv::Error::Columns;
    if (_columns.empty())
    {
        if (!validList(_nullTokens))
            return Csv::Error::Settings;
        for (const auto &field : row)
        {
            auto base = normalize(_header ? View(field.text) : View{},_columns.size()+1);
            std::string name = base;
            for (unsigned n=2; std::ranges::find(_columns,name,&Column::name)!=_columns.end(); ++n)
            {
                auto suffix = "_"+std::to_string(n);
                name = base.substr(0,64-suffix.size())+suffix;
            }
            _columns.push_back({name,Type::Text,_header && name!=field.text});
            _textOnly.push_back(identifierLike(name));
            _unsafeReal.push_back(false);
        }
        if (_header)
            return Csv::Error::None;
    }
    if (row.size()!=_columns.size())
        return Csv::Error::Width;
    if (_sampled==100)
        return Csv::Error::None;
    if (++_sampled<=10)
        _preview.emplace_back();
    for (size_t i=0; i<row.size(); ++i)
    {
        const auto &field = row[i];
        const auto &s = field.text;
        if (_sampled<=10)
        {
            auto prefix = s.substr(0,80);
            while (!Schema::validUtf8(prefix))
                prefix.pop_back();
            _preview.back().push_back({prefix,field.quoted,prefix.size()!=s.size()});
        }
        if (field.quoted || std::ranges::find(_nullTokens,s)==_nullTokens.end())
            infer(i,s);
    }
    return Csv::Error::None;
}

void Sample::infer(size_t i, const std::string &s)
{
    auto &column = _columns[i];
    ++column.observed;
    if (_textOnly[i])
        return;
    if (auto n = integer(s,false))
    {
        if (column.observed == 1)
            column.type = Type::Integer;
        if (!exact(*n))
            _unsafeReal[i] = true;
        if (!_unsafeReal[i] || column.type != Type::Real)
            return;
    }
    else if (!_unsafeReal[i] && real(s))
    {
        column.type = Type::Real;
        return;
    }
    column.type = Type::Text;
    _textOnly[i] = true;
}
}
