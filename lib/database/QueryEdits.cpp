#include "QueryEdits.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <span>
#include <type_traits>

namespace
{
using Bytes = std::span<const uint8_t>;

Bytes cell(Bytes row, unsigned column)
{
    while (row.size() >= 3)
    {
        u16le_t length{};
        std::memcpy(&length, row.data()+1, 2);
        size_t size = 3+length;
        if (row.size() < size)
            break;
        if (!column--)
            return row.first(size);
        row = row.subspan(size);
    }
    return {};
}

template<typename T>
std::string number(std::string_view input)
{
    while (input.starts_with(' '))
        input.remove_prefix(1);
    while (input.ends_with(' '))
        input.remove_suffix(1);
    if (input.starts_with('+'))
    {
        input.remove_prefix(1);
        if (input.starts_with('-'))
            return {};
    }
    if (input.empty())
        return {};
    T value{};
    auto end = input.data()+input.size();
    auto parsed = std::from_chars(input.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value))
        return {};
    char buffer[64];
    if constexpr (std::is_floating_point_v<T>)
        return {buffer, std::to_chars(buffer, buffer+sizeof(buffer), value, std::chars_format::general).ptr};
    else
        return {buffer, std::to_chars(buffer, buffer+sizeof(buffer), value).ptr};
}

int hex(std::string_view &input)
{
    if (input.size() < 2)
        return -1;
    unsigned value = 0;
    auto parsed = std::from_chars(input.data(), input.data()+2, value, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != input.data()+2)
        return -1;
    input.remove_prefix(2);
    return value;
}
}

QueryEdits::Result QueryEdits::decode(std::string_view input, uint8_t tag, ByteBuffer &out, bool editing)
{
    using Result = QueryEdits::Result;
    if (editing && input == "\\N")
    {
        out = {'N',0,0};
        return Result::Pending;
    }
    if (editing && input.size() >= 2 && input.front() == '\\' && std::string_view("TIRB").find(input[1]) != input.npos)
    {
        tag = input[1] == 'R' ? 'F' : input[1];
        input.remove_prefix(2);
    }
    else if (tag == 'N' || tag == 'B')
        return Result::Invalid;
    out.push_back(tag);
    out.resize(3);
    if (tag == 'I' || tag == 'F')
    {
        auto text = tag == 'I' ? number<int64_t>(input) : number<double>(input);
        if (text.empty())
            return Result::Invalid;
        out.insert(out.end(), text.begin(), text.end());
    }
    else while (!input.empty())
    {
        if (out.size() == 4099)
            return Result::Limit;
        int byte;
        if (tag == 'B')
            byte = hex(input);
        else
        {
            byte = input.front();
            input.remove_prefix(1);
            if (byte == '\\')
            {
                if (input.empty())
                    return Result::Invalid;
                char escape = input.front();
                input.remove_prefix(1);
                switch (escape)
                {
                case '\\': break;
                case 'n': byte = '\n'; break;
                case 'r': byte = '\r'; break;
                case 't': byte = '\t'; break;
                case 'x': byte = hex(input); break;
                default: return Result::Invalid;
                }
            }
        }
        if (byte < 0)
            return Result::Invalid;
        out.push_back(byte);
    }
    u16le_t size{};
    size = out.size()-3;
    std::memcpy(out.data()+1, &size, 2);
    return Result::Pending;
}

success_is_true ResultSnapshot::effective(uint16_t position, ByteBuffer &row) const
{
    auto it = edits.find(position);
    if (it == edits.end())
        return readRow(position, row);
    row = it->second.pending;
    RETURN_SUCCESS_AS_TRUE();
}

bool ResultSnapshot::changed(uint16_t position, unsigned column) const
{
    auto it = edits.find(position);
    if (it == edits.end())
        return false;
    return !std::ranges::equal(cell(it->second.saved, column), cell(it->second.pending, column));
}

void QueryEdits::begin(uint16_t position, QueryProjection targets)
{
    _position = position;
    _order = std::move(targets.order);
    _values.clear();
}

QueryEdits::Result QueryEdits::beginStream(ReadQuery &query, QueryProjection targets, uint8_t tag, bool append)
{
    if (active() || !query.result() || !query.position() || targets.order.size() != 1 ||
        (tag != 'T' && tag != 'B'))
        return Result::Invalid;
    ByteBuffer current;
    if (query.result()->effective(query.position(), current).is_error())
        return Result::Storage;
    auto field = cell(current, targets.order.front());
    if (field.empty() || field.size() > 3+QueryLimits::fieldBytes)
        return Result::Storage;
    if (append && field.front() != tag)
        return Result::Invalid;

    begin(query.position(), std::move(targets));
    auto &value = _values.emplace_back();
    value.reserve(3+QueryLimits::fieldBytes);
    if (append)
        value.assign(field.begin(), field.end());
    else
        value.assign({tag, 0, 0});
    _stream = true;
    return Result::Pending;
}

QueryEdits::Result QueryEdits::beginWindow(uint16_t length)
{
    if (!streaming() || _expected || !length)
        return Result::Invalid;
    if (offset()+length > QueryLimits::fieldBytes)
        return Result::Limit;
    _expected = length;
    return Result::Pending;
}

QueryEdits::Result QueryEdits::appendFragment(std::string_view bytes)
{
    if (!streaming() || bytes.empty() || bytes.size() > _expected)
        return Result::Invalid;
    auto &value = _values.front();
    value.insert(value.end(), bytes.begin(), bytes.end());
    _expected -= bytes.size();
    return Result::Pending;
}

QueryEdits::Result QueryEdits::finishStream(ReadQuery &query, const ReadQuery::Renderer &render)
{
    if (!streaming() || _expected || _position != query.position())
        return Result::Invalid;
    u16le_t length{};
    length = offset();
    std::memcpy(_values.front().data()+1, &length, sizeof(length));
    return apply(query, render, 0);
}

QueryEdits::Result QueryEdits::value(ReadQuery &query, std::string_view input, const ReadQuery::Renderer &render)
{
    if (!active() || !remaining() || _position != query.position())
        return Result::Invalid;
    ByteBuffer current;
    if (query.result()->effective(_position, current).is_error())
        return Result::Storage;
    auto target = cell(current, _order[_values.size()]);
    if (target.empty())
        return Result::Invalid;
    ByteBuffer value;
    auto result = decode(input, target.front(), value, true);
    if (result != Result::Pending)
        return result;
    size_t total = value.size();
    for (const auto &other : _values)
        total += other.size();
    if (total > ResultSnapshot::maxRow+3*QueryLimits::maxEditTargets)
        return Result::Limit;
    _values.emplace_back(value.begin(), value.end());
    return remaining() ? Result::Pending : apply(query, render, 0);
}

QueryEdits::Result QueryEdits::revert(ReadQuery &query, unsigned action, unsigned column,
                                      const ReadQuery::Renderer &render)
{
    clear();
    _position = query.position();
    if (action == 1)
        _order.push_back(column);
    return apply(query, render, action);
}

QueryEdits::Result QueryEdits::apply(ReadQuery &query, const ReadQuery::Renderer &render, unsigned revert)
{
    auto &result = *query.result();
    auto it = result.edits.find(_position);
    bool dirty = it != result.edits.end();
    ByteBuffer baseline, current, candidate, row;
    if (revert && !dirty)
    {
        if (revert == 3)
        {
            result.edits.clear();
            result.editBytes = 0;
        }
        return Result::Unchanged;
    }
    if (result.readRow(_position, baseline).is_error() || result.effective(_position, current).is_error())
        return Result::Storage;
    candidate.reserve(ResultSnapshot::maxRow+3U*result.columns);
    for (unsigned i = 0; i < result.columns; ++i)
    {
        auto part = cell(current, i);
        auto target = std::ranges::find(_order, i);
        if (revert >= 2 || (revert && target != _order.end()))
            part = cell(baseline, i);
        else if (target != _order.end())
            part = _values[target-_order.begin()];
        if (part.empty())
            return Result::Storage;
        if (candidate.size()+part.size() > ResultSnapshot::maxRow+3U*result.columns)
            return Result::Limit;
        candidate.insert(candidate.end(), part.begin(), part.end());
    }
    if (candidate == current)
        return Result::Unchanged;
    if (render(candidate, row) != SQLITE_OK)
        return Result::Limit;

    constexpr size_t overhead = sizeof(decltype(result.edits)::value_type)+64;
    size_t old = dirty ? overhead+it->second.saved.size()+it->second.pending.size() : 0;
    if (revert == 3)
    {
        result.edits.clear();
        result.editBytes = 0;
    }
    else if (candidate == baseline)
    {
        result.edits.erase(_position);
        result.editBytes -= old;
    }
    else
    {
        size_t charge = overhead+baseline.size()+candidate.size();
        if (result.editBytes-old+charge > ResultSnapshot::editLimit-scratch)
            return Result::Limit;
        result.edits[_position] = {{baseline.begin(), baseline.end()}, {candidate.begin(), candidate.end()}};
        result.editBytes = result.editBytes-old+charge;
    }
    query.replaceRow(std::move(row));
    return Result::Changed;
}
