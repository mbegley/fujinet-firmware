#include "QueryText.h"
#include "QuerySave.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <type_traits>
#include <span>

namespace QueryText
{
namespace
{
int escape(ByteBuffer &row, const uint8_t *data, size_t length, bool fields, bool blob,
           size_t limit = ResultSnapshot::maxRow)
{
    constexpr char hex[] = "0123456789ABCDEF";
    bool quoted = !fields && !blob && (!length || std::memchr(data, ',', length) ||
                            std::memchr(data, '"', length));
    if (quoted)
        row.push_back('"');
    if (blob)
        row.insert(row.end(), {'\\','B'});
    for (size_t pos = 0; pos < length; ++pos)
    {
        if (row.size() >= limit)
            return SQLITE_TOOBIG;
        uint8_t byte = data[pos];
        if (blob || byte < 32 || byte > 126)
        {
            if (!blob)
            {
                row.push_back('\\');
                if (byte == 9 || byte == 10 || byte == 13)
                {
                    row.push_back(byte == 9 ? 't' : byte == 10 ? 'n' : 'r');
                    continue;
                }
                row.push_back('x');
            }
            row.push_back(hex[byte / 16]);
            row.push_back(hex[byte % 16]);
        }
        else
        {
            if ((!fields && byte == '"') || byte == '\\')
                row.push_back(byte);
            row.push_back(byte);
        }
    }
    if (quoted)
        row.push_back('"');
    return row.size() < limit ? SQLITE_OK : SQLITE_TOOBIG;
}
}

struct Cell { uint8_t type; std::span<const uint8_t> bytes; };
using Cells = std::array<Cell, QueryLimits::maxColumns>;

static int decode(const ByteBuffer &typed, Cells &cells, size_t &count)
{
    std::span<const uint8_t> input(typed);
    while (!input.empty())
    {
        if (input.size() < 3)
            return SQLITE_CORRUPT;
        uint8_t type = input.front();
        u16le_t length{};
        std::memcpy(&length, input.data()+1, 2);
        input = input.subspan(3);
        if (length > input.size() || count == cells.size())
            return SQLITE_CORRUPT;
        cells[count++] = {type, input.first(length)};
        input = input.subspan(length);
    }
    return SQLITE_OK;
}

Error pin(const ByteBuffer &typed, size_t index, ByteBuffer &bytes)
{
    Cells cells{};
    size_t count = 0;
    if (decode(typed, cells, count) != SQLITE_OK || index >= count)
        return Error::Storage;
    auto [type, value] = cells[index];
    if (type != 'T' && type != 'B' && type != 'N')
        return Error::Unsupported;
    if (value.size() > QueryLimits::fieldBytes)
        return Error::Limit;
    bytes.assign(value.begin(), value.end());
    return Error::None;
}

namespace
{
using Payload = std::array<uint8_t, 8>;
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);

template<typename T>
int binaryNumber(std::span<const uint8_t> bytes, Payload &out)
{
    const auto *first = reinterpret_cast<const char *>(bytes.data());
    T value{};
    auto parsed = std::from_chars(first, first+bytes.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != first+bytes.size())
        return SQLITE_CORRUPT;
    if constexpr (std::is_floating_point_v<T>)
        if (!std::isfinite(value))
            return SQLITE_CORRUPT;
    out = std::bit_cast<Payload>(value);
    if constexpr (std::endian::native == std::endian::big)
        std::ranges::reverse(out);
    return SQLITE_OK;
}
}

int renderRow(const ByteBuffer &typed, ByteBuffer &row, const QueryProjection &projection, uint8_t config,
              Geometry *geometry)
{
    if (!(config & binaryRows))
        return render(typed, row, projection, config & 32, geometry);

    Cells cells{};
    size_t count = 0;
    if (decode(typed, cells, count) != SQLITE_OK || !count)
        return SQLITE_CORRUPT;
    const auto &order = projection.order;
    size_t visible = order.empty() ? count : order.size();
    if (visible > cells.size())
        return SQLITE_CORRUPT;
    size_t total = 2;
    for (size_t i = 0; i < visible; ++i)
    {
        size_t index = order.empty() ? i : order[i];
        if (index >= count)
            return SQLITE_CORRUPT;
        auto [tag, bytes] = cells[index];
        size_t length = tag == 'I' || tag == 'F' ? sizeof(Payload) : bytes.size();
        if (bytes.size() > QueryLimits::fieldBytes || 5+length > ResultSnapshot::maxRow-total)
            return SQLITE_TOOBIG;
        total += 5+length;
    }
    row.reserve(total);
    u16le_t columns{};
    columns = visible;
    row.assign(columns.bytes, columns.bytes+2);
    for (size_t i = 0; i < visible; ++i)
    {
        auto [tag, bytes] = cells[order.empty() ? i : order[i]];
        size_t raw = bytes.size();
        Payload numeric{};
        uint8_t type;
        switch (tag)
        {
        case 'N':
            if (raw)
                return SQLITE_CORRUPT;
            type = 0;
            break;
        case 'I': case 'F':
            if (!raw || (tag == 'I' ? binaryNumber<int64_t>(bytes, numeric) :
                                       binaryNumber<double>(bytes, numeric)) != SQLITE_OK)
                return SQLITE_CORRUPT;
            type = tag == 'I' ? 1 : 2;
            bytes = numeric;
            break;
        case 'T': type = 3; break;
        case 'B': type = 4; break;
        default: return SQLITE_CORRUPT;
        }
        size_t start = row.size();
        u32le_t length{};
        length = bytes.size();
        row.push_back(type);
        row.insert(row.end(), length.bytes, length.bytes+4);
        row.insert(row.end(), bytes.begin(), bytes.end());
        if (geometry)
            (*geometry)[i] = {tag, raw, start, row.size()};
    }
    return SQLITE_OK;
}

int render(const ByteBuffer &typed, ByteBuffer &row, const QueryProjection &projection, bool fields,
           Geometry *geometry)
{
    Cells cells{};
    size_t count = 0;
    if (decode(typed, cells, count) != SQLITE_OK)
        return SQLITE_CORRUPT;
    const auto &order = projection.order;
    size_t visible = order.empty() ? count : order.size();
    for (size_t i = 0; i < visible; ++i)
    {
        size_t index = order.empty() ? i : order[i];
        if (index >= count)
            return SQLITE_CORRUPT;
        auto [type, bytes] = cells[index];
        const auto *data = bytes.data();
        size_t length = bytes.size();
        if (i)
            row.push_back(fields ? 0x9b : ',');
        size_t start = row.size();
        if (type == 'N')
            row.insert(row.end(), {'\\', 'N'});
        else if (type == 'F')
        {
            row.insert(row.end(), data, data+length);
            std::string_view number(reinterpret_cast<const char *>(data), length);
            if (number.find_first_of(".eE") == std::string_view::npos)
                row.insert(row.end(), {'.','0'});
        }
        else
        {
            bool blob = type == 'B';
            if (escape(row, data, length, fields, blob) != SQLITE_OK)
                return SQLITE_TOOBIG;
        }
        if (geometry)
            (*geometry)[i] = {type, length, start, row.size()};
        if (row.size() >= ResultSnapshot::maxRow)
            return SQLITE_TOOBIG;
    }
    row.push_back(0x9b);
    return SQLITE_OK;
}

namespace
{
struct Selectors
{
    unsigned row = 0, column = 0, start = 1, count = 16, feature = 0;
    Error parse(std::string_view text, std::string_view allowed)
    {
        std::string_view keys = "rcsnf";
        unsigned *values[] = {&row, &column, &start, &count, &feature};
        while (!text.empty())
        {
            auto index = keys.find(text.front());
            if (text.size() < 3 || text[1] != '=' || index == keys.npos ||
                !values[index] || allowed.find(text.front()) == allowed.npos)
                return Error::Request;
            unsigned value{};
            auto end = text.data()+text.size();
            auto number = std::from_chars(text.data()+2, end, value);
            if (number.ec != std::errc{} || (index == 3 && (value == 0 || value > 32)))
                return Error::Request;
            if (!value && index != 4)
                return Error::Position;
            *values[index] = value;
            values[index] = nullptr;
            if (number.ptr == end)
                break;
            if (*number.ptr != ',' || number.ptr+1 == end)
                return Error::Request;
            text.remove_prefix(number.ptr+1-text.data());
        }
        return Error::None;
    }
};

Error scalar(ByteBuffer &out, std::string_view value)
{
    if (value.size() >= ResultSnapshot::maxRow)
        return Error::Limit;
    out.assign(value.begin(), value.end());
    out.push_back(0x9b);
    return Error::None;
}

// Use the same escaping and limit as a single field.
Error label(ByteBuffer &out, std::string_view value)
{
    if (value.size() >= ResultSnapshot::maxRow)
        return Error::Limit;
    out.clear();
    if (escape(out, reinterpret_cast<const uint8_t *>(value.data()), value.size(), true, false) != SQLITE_OK)
        return Error::Limit;
    out.push_back(0x9b);
    return Error::None;
}

const char *typeName(uint8_t tag)
{
    switch (tag)
    {
    case 'I': return "INTEGER";
    case 'F': return "REAL";
    case 'T': return "TEXT";
    case 'B': return "BLOB";
    case 'N': return "NULL";
    default: return "\\N";
    }
}
}

Error provenance(const ResultSnapshot *result, const ReadQuery::Execution &execution,
                 uint8_t category, uint8_t property, ByteBuffer &response)
{
    bool eligible = result && !result->originSql.empty();
    if (category == 1 && property == 10)
        return scalar(response, eligible ? "1" : "0");
    const auto sql = category == 4 ? execution.sql :
                     eligible ? ReadQuery::normalizeSql(result->originSql) : std::string{};
    if (sql.empty())
        return scalar(response, "\\N");
    // Printable SQL can double in length when escaping backslashes.
    response.reserve(2*sql.size()+1);
    if (escape(response, reinterpret_cast<const uint8_t *>(sql.data()), sql.size(), true, false, 8193) != SQLITE_OK)
        return Error::Limit;
    response.push_back(0x9b);
    return Error::None;
}

Error inspect(const ResultSnapshot *result, const QueryProjection &projection, Cursor cursor,
              uint8_t category, uint8_t property, std::string_view suffix, ByteBuffer &response)
{
    std::string_view allowed;
    switch (category)
    {
    case 1:
        if (property == 7)
            allowed = "sn";
        if (!property || (property > (cursor.saving ? 9 : cursor.editing ? 8 : 4) && property != 11))
            return Error::Unsupported;
        break;
    case 2:
        if ((cursor.saving && property == 6) || property == 2 || property == 3 || (cursor.editing && (property == 4 || property == 5)))
            allowed = "r";
        else if (property != 1 && property != 7)
            return Error::Unsupported;
        break;
    case 3:
        if (!property || (property > (cursor.saving ? 18 : cursor.editing ? 15 : 13) && property != 17))
            return Error::Unsupported;
        if (property == 2)
            allowed = "sn";
        else if (property == 5 || property == 6 || property == 8)
            allowed = "c";
        else if (property == 7 || (property >= 14 && property != 17) || (property >= 9 && property <= 11))
            allowed = "rc";
        break;
    case 4:
        if (property != 1 && property != 7)
            return Error::Unsupported;
        break;
    case 6:
        if (!property || property > 7)
            return Error::Unsupported;
        break;
    default:
        return Error::Unsupported;
    }
    Selectors args;
    if (auto error = args.parse(suffix, allowed); error != Error::None)
        return error;

    auto number = [&](size_t value) { return scalar(response, std::to_string(value)); };
    auto unknown = [&]() { return scalar(response, "\\N"); };
    if (category == 4)
    {
        if (property == 7)
            return number(cursor.outcome);
        return cursor.outcome && cursor.outcome != 4 ? number(cursor.outcome == 1) : unknown();
    }
    if (category == 6)
    {
        switch (property)
        {
        case 1: return scalar(response, cursor.database);
        case 2: return number(cursor.state);
        case 3: return number(0);
        case 4: return number(cursor.transaction);
        case 5: return number(!cursor.rawColumn && !cursor.transaction && (!result || result->edits.empty()));
        case 6: return number((cursor.config & 2) != 0);
        case 7: return number(cursor.config);
        }
    }
    bool editable = result && result->count && cursor.database != "@catalog";
    auto reason = [&](unsigned column) -> const char * {
        if (!editable)
            return "IDENTITY";
        return cursor.config & 2 ? "READONLY" : QuerySave::reason(*result, column);
    };
    if ((category == 1 && property == 9) || (category == 2 && property == 6))
    {
        if (args.row && (!result || args.row > result->count))
            return Error::Position;
        if (category == 2 && !cursor.position && !args.row)
            return unknown();
        if (editable)
            for (unsigned i = 0; i < result->columns; ++i)
                if (!reason(i))
                    return number(1);
        return number(0);
    }
    if (category == 1 && property >= 5 && property <= 8)
    {
        size_t dirty = result ? result->edits.size() : 0;
        if (property == 5)
            return number(dirty != 0);
        if (property == 6)
            return number(dirty);
        if (property == 8)
            return number(editable);
        if (args.start > std::max<size_t>(1, dirty))
            return Error::Position;
        unsigned count = std::min<size_t>(args.count, dirty+1-args.start);
        auto next = args.start+count <= dirty ? args.start+count : 0;
        std::string page = std::to_string(count)+'\x9b'+std::to_string(next)+'\x9b';
        if (count)
        {
            auto it = std::next(result->edits.begin(), args.start-1);
            for (unsigned i = 0; i < count; ++i)
                page += std::to_string((it++)->first)+'\x9b';
        }
        response.assign(page.begin(), page.end());
        return Error::None;
    }
    if (!result)
    {
        if (!suffix.empty() || (category == 3 && property == 2))
            return Error::Position;
        if ((category == 1 && (property == 2 || property == 4)) ||
            (category == 2 && property == 1) || (category == 3 && (property == 3 || property == 4)))
            return number(0);
        return unknown();
    }
    auto &order = projection.order;
    size_t visible = order.empty() ? result->columns : order.size();
    if (args.column > visible || args.row > result->count || args.start > visible)
        return Error::Position;
    auto column = [&](size_t n) -> const ResultSnapshot::Column & {
        return result->metadata[order.empty() ? n-1 : order[n-1]];
    };
    if (category == 1)
    {
        switch (property)
        {
        case 1: return number(result->count);
        case 2: return number(cursor.position);
        case 3: return number(!result->count);
        case 4: return number((cursor.flags & 2) != 0);
        case 11: return number(result->columns);
        }
    }
    if (category == 2 && property == 1)
        return number(cursor.position);
    if (category == 2 && property == 7)
        return number((cursor.flags & 128) != 0);
    if (category == 3 && property == 1)
        return number(visible);
    if (category == 3 && property == 2)
    {
        response.clear();
        unsigned next = args.start;
        while (next <= visible && next-args.start < args.count)
        {
            ByteBuffer item;
            auto error = label(item, column(next).label);
            auto count = std::to_string(next-args.start+1);
            auto resume = std::to_string(next == visible ? 0 : next+1);
            if (error != Error::None || response.size()+item.size()+count.size()+resume.size()+2 > ResultSnapshot::maxRow)
                break;
            response.insert(response.end(), item.begin(), item.end());
            ++next;
        }
        if (next == args.start)
            return Error::Limit;
        auto header = std::to_string(next-args.start)+'\x9b'+std::to_string(next > visible ? 0 : next)+'\x9b';
        response.insert(response.begin(), header.begin(), header.end());
        return Error::None;
    }
    if (category == 3 && property == 13)
        return number((cursor.flags & 64) != 0);

    // A sequential EOL advances the logical row before the next POSITION.
    bool exhausted = (cursor.flags & 2) || ((cursor.flags & 128) && !(cursor.config & 1));
    size_t delivered = cursor.flags & 128 ? 0 : cursor.delivered;
    unsigned position = args.row ? args.row : cursor.position;
    if (category == 2 && (property == 4 || property == 5))
        return !position ? unknown() : number(property == 5 ? editable : result->edits.contains(position));
    Geometry geometry{};
    ByteBuffer encoded;
    size_t current = cursor.rawColumn;
    bool binary = cursor.config & binaryRows;
    auto measure = [&](unsigned row, bool fields) {
        ByteBuffer typed;
        if (result->effective(row, typed).is_error())
            return Error::Storage;
        encoded.clear();
        int rc = renderRow(typed, encoded, projection, binary ? binaryRows : fields ? 32 : 0, &geometry);
        if (rc == SQLITE_TOOBIG)
            return Error::Limit;
        return rc == SQLITE_OK ? Error::None : Error::Storage;
    };
    bool fields = cursor.config & 32;
    if (!current && cursor.position && !exhausted && !args.column && category == 3)
    {
        if (auto error = measure(cursor.position, fields); error != Error::None)
            return error;
        for (size_t i = 0; i < visible; ++i)
            if (binary ? delivered < geometry[i].end : delivered <= geometry[i].end)
            {
                current = i+1;
                break;
            }
        if (!current)
            return Error::Position;
    }
    size_t selected = args.column ? args.column : current;
    if (category == 3)
    {
        if (property == 3)
            return number(current);
        if (property == 4)
            return number(current ? visible-current+1 : 0);
        if (!selected || property == 8)
            return unknown();
        const auto &meta = column(selected);
        if (property == 5)
            return label(response, meta.label);
        if (property == 6)
            return meta.declared.empty() ? unknown() : label(response, meta.declared);
    }
    if (!position)
        return unknown();
    if (category == 3 && (property == 16 || property == 18))
    {
        auto why = reason(order.empty() ? selected-1 : order[selected-1]);
        return property == 16 ? number(!why) : why ? scalar(response, why) : unknown();
    }
    if (category == 3 && (property == 14 || property == 15))
        return number(property == 15 ? editable :
            result->changed(position, order.empty() ? selected-1 : order[selected-1]));
    if (encoded.empty() || position != cursor.position)
    {
        // Raw sizes and tags remain available even if CSV quoting would overflow.
        bool raw = category == 2 ? property == 2 : property != 11;
        if (auto error = measure(position, fields || raw); error != Error::None)
            return error;
    }
    if (category == 2)
    {
        size_t raw = 0;
        for (auto &field : geometry)
            raw += field.raw;
        return number(property == 2 ? raw : encoded.size());
    }
    const auto &field = geometry[selected-1];
    switch (property)
    {
    case 7: return scalar(response, typeName(field.tag));
    case 9: return number(field.tag == 'N');
    case 10: return number(field.raw);
    case 11: return number(field.end-field.start);
    case 12:
        if (cursor.rawColumn)
            return number(field.raw-delivered);
        return number(field.end-std::max(delivered, field.start));
    case 17: return number(cursor.rawColumn ? delivered : delivered-std::min(delivered, field.start));
    default: return Error::Unsupported;
    }
}

Error discover(uint8_t category, uint8_t property, std::string_view suffix, Resources r, ByteBuffer &out)
{
    auto number = [&](uint64_t value) { return scalar(out, std::to_string(value)); };
    auto unknown = [&]() { return scalar(out, "\\N"); };
    if (category == 7)
    {
        if (!suffix.empty())
            return Error::Request;
        switch (property)
        {
        case 1: return number(r.limits.rows);
        case 2: return number(r.limits.columns);
        case 3: return number(QueryLimits::fieldBytes);
        case 4: return number(ResultSnapshot::maxRow);
        case 5: case 20: return number(8);
        case 6: return number(r.active);
        case 7: case 8: case 9: case 10: case 11: return unknown();
        case 12: return r.system ? unknown() : number(r.snapshot);
        case 13: return !r.editing ? Error::Unsupported : r.system ? unknown() : number(r.editBytes);
        case 14: return r.system ? unknown() : scalar(out, "FILE");
        case 15: case 16: return number(4096);
        case 17: return r.binding ? number(QueryLimits::maxBindings) : Error::Unsupported;
        case 18: return number(QueryLimits::poolBytes);
        case 19: return number(r.used);
        case 21: return number(r.saving ? 32 : 1);
        case 22: return number(r.saving ? 8192 : ReadQuery::Execution{}.message.size());
        case 23: return number(r.idle);
        default: return Error::Unsupported;
        }
    }
    constexpr unsigned features[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,14,15,16,17,18,20,21,22,23,44,45,47};
    constexpr unsigned editing[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,44,45,47};
    std::span<const unsigned> supported = r.editing ? std::span<const unsigned>(editing) : std::span<const unsigned>(features);
    constexpr unsigned saves[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,44,45,47};
    constexpr unsigned reloads[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,44,45,47};
    constexpr unsigned bindings[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,44,45,47};
    constexpr unsigned raw[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,36,37,38,44,45,46,47};
    constexpr unsigned streams[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,36,37,38,39,40,44,45,46,47};
    constexpr unsigned binary[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,44,45,46,47};
    constexpr unsigned asyncFeatures[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,44,45,46,47};
    constexpr unsigned cancelFeatures[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47};
    if (r.cancelEnabled)
        supported = cancelFeatures;
    else if (r.asyncEnabled)
        supported = asyncFeatures;
    else if (r.binary)
        supported = binary;
    else if (r.stream)
        supported = streams;
    else if (r.raw)
        supported = raw;
    else if (r.binding)
        supported = bindings;
    else if (r.reload)
        supported = reloads;
    else if (r.saving)
        supported = saves;
    Selectors args;
    auto error = args.parse(suffix, property == 1 ? "f" : property == 6 ? "sn" : "");
    if (error != Error::None)
        return error;
    switch (property)
    {
    case 1:
        if (suffix.empty())
            return Error::Request;
        return number(std::ranges::find(supported, args.feature) != supported.end());
    case 2: return number(2);
    case 3: return number(0);
    case 4: return scalar(out, "1.0.0");
    case 5: return r.handler.empty() ? unknown() : scalar(out, r.handler);
    case 6: break;
    default: return Error::Unsupported;
    }
    if (args.start > supported.size())
        return Error::Position;
    unsigned count = std::min<unsigned>(args.count, supported.size()+1-args.start);
    std::string page;
    auto item = [&](unsigned n) {
        page += std::to_string(n);
        page += '\x9b';
    };
    item(count);
    item(args.start+count <= supported.size() ? args.start+count : 0);
    for (unsigned i = 0; i < count; ++i)
        item(supported[args.start-1+i]);
    out.assign(page.begin(), page.end());
    return Error::None;
}

Diagnostic local(uint8_t status)
{
    switch (status)
    {
    case 0: case 1: return {};
    case 132: return {status, "ARGUMENT", "Check the operation and its arguments."};
    case 135: return {status, "PERMISSION", "Operation denied. Check read-only access and SQL policy."};
    case 136: return {status, "EOF", "End of result."};
    case 137: return {status, "TRUNCATED", "Input record exceeds the caller buffer."};
    case 144: return {status, "REQUEST", "Request failed. Check channel state and limits."};
    case 146: return {status, "UNSUPPORTED", "Unsupported operation or flags."};
    case 162: return {status, "FULL", "Database or storage full."};
    case 170: return {status, "MISSING", "Database or selected name unavailable."};
    case 171: return {status, "RANGE", "Row or column outside the result."};
    default: return {status, "TRANSPORT", "Communication interrupted. Verify the session."};
    }
}

Diagnostic failure(const ReadQuery::Execution &execution)
{
    if (!execution.code)
        return {};
    Diagnostic issue{144, "SQL", execution.message.data(), execution.extended, execution.truncated};
    if (!execution.details.empty())
        return {144, execution.details.front().symbol, execution.details.front().message,
                execution.extended, execution.truncated};
    switch (execution.code)
    {
    case SQLITE_BUSY: case SQLITE_LOCKED: issue.symbol = "BUSY"; break;
    case SQLITE_CONSTRAINT: issue.symbol = "CONSTRAINT"; break;
    case SQLITE_FULL: issue.symbol = "FULL"; issue.native = 162; break;
    case SQLITE_IOERR:
        issue.symbol = "STORAGE";
        if (!execution.engine)
            issue.message = "Result storage failed.";
        break;
    case SQLITE_INTERRUPT: issue.symbol = "INTERRUPTED"; break;
    }
    return issue;
}

Error diagnostics(uint8_t category, uint8_t property, std::string_view suffix,
                  const ReadQuery::Execution &execution, uint8_t outcome,
                  Diagnostic request, ByteBuffer &response, bool saving)
{
    auto unknown = [&]() { return scalar(response, "\\N"); };
    auto number = [&](int64_t value) { return scalar(response, std::to_string(value)); };
    auto sql = outcome == 2 ? failure(execution) : Diagnostic{};
    if (outcome == 3)
        sql = {144, "CANCELLED", "SQL execution cancelled.", execution.extended};
    if (category == 4)
    {
        if (!property || (!saving && property == 6) || property > 9)
            return Error::Unsupported;
        if (!suffix.empty())
            return Error::Request;
        if (property == 7)
            return number(outcome);
        if (outcome < 1 || outcome > 3)
            return unknown();
        switch (property)
        {
        case 1: return number(outcome == 1);
        case 2: return execution.changes ? number(*execution.changes) : unknown();
        case 3: return execution.insertId ? number(*execution.insertId) : unknown();
        case 4: return number(execution.hasResult);
        case 5: return number(execution.micros/1000);
        case 6: return execution.saved ? number(*execution.saved) : unknown();
        case 8: return sql.native ? number(sql.native) : unknown();
        case 9: return sql.message ? label(response, sql.message) : unknown();
        }
    }
    if (!property || property > 10)
        return Error::Unsupported;
    unsigned domain = 0, index = 0;
    while (!suffix.empty())
    {
        if (suffix.size() < 3 || suffix[1] != '=')
            return Error::Request;
        auto key = suffix.front();
        unsigned *value = key == 'd' && category == 5 ? &domain :
                          key == 'i' && property == 10 ? &index : nullptr;
        if (!value || *value)
            return Error::Request;
        auto end = suffix.data()+suffix.size();
        auto parsed = std::from_chars(suffix.data()+2, end, *value);
        if (parsed.ec != std::errc{})
            return Error::Request;
        if (!*value)
            return key == 'i' ? Error::Position : Error::Request;
        if (parsed.ptr == end)
            break;
        if (*parsed.ptr != ',' || parsed.ptr+1 == end)
            return Error::Request;
        suffix.remove_prefix(parsed.ptr+1-suffix.data());
    }
    if (domain > 2 || (property == 10 && !index))
        return Error::Request;
    auto issue = domain == 2 ? sql : request;
    if (domain == 2 && outcome == 2 && !execution.details.empty())
    {
        if (property == 6)
            return number(execution.detected);
        if (property == 7)
            return number(execution.details.size());
        if (property == 9)
            return number(execution.validated);
        if (property == 10)
        {
            if (index > execution.details.size())
                return Error::Position;
            const auto &item = execution.details[index-1];
            auto id = [](unsigned value) { return value ? std::to_string(value) : "\\N"; };
            std::string line = id(item.row)+","+id(item.column)+","+item.symbol+","+item.message+'\x9b';
            response.assign(line.begin(), line.end());
            return Error::None;
        }
    }
    if (property == 10 && (index != 1 || !issue.native))
        return Error::Position;
    if (property == 6 || property == 7)
        return number(issue.native != 0);
    if (property == 8)
        return number(issue.truncated);
    if (!issue.native)
        return unknown();
    switch (property)
    {
    case 1: return label(response, issue.symbol);
    case 2: return number(issue.native);
    case 3: return label(response, issue.message);
    case 4: return issue.extended ? number(issue.extended & 255) : unknown();
    case 5: return issue.extended ? number(issue.extended) : unknown();
    case 9: return number(0);
    case 10:
        response.clear();
        for (auto value : {issue.symbol, issue.message})
        {
            if (response.empty())
                response = {'\\','N',',','\\','N',','};
            else
                response.push_back(',');
            if (escape(response, reinterpret_cast<const uint8_t *>(value), std::strlen(value), false, false) != SQLITE_OK)
                return Error::Limit;
        }
        response.push_back(0x9b);
        return Error::None;
    default: return Error::Unsupported;
    }
}
}
