#include "ReadQuery.h"
#include <algorithm>
#include <charconv>
#include <cmath>

namespace
{
// Same tag and u16 length layout as the console. REAL needs round-trip precision.
int capture(sqlite3_stmt *statement, ByteBuffer &row)
{
    for (int idx = 0; idx < sqlite3_column_count(statement); ++idx)
    {
        int type = sqlite3_column_type(statement, idx);
        uint8_t tag = 'N';
        char number[64];
        std::string_view bytes;
        if (type == SQLITE_FLOAT)
        {
            tag = 'F';
            double value = sqlite3_column_double(statement, idx);
            auto end = std::to_chars(number, number + sizeof(number), value, std::chars_format::general);
            if (!std::isfinite(value) || end.ec != std::errc{})
                return SQLITE_MISMATCH;
            bytes = {number, static_cast<size_t>(end.ptr - number)};
        }
        else if (type != SQLITE_NULL)
        {
            tag = type == SQLITE_BLOB ? 'B' : type == SQLITE_INTEGER ? 'I' : 'T';
            const void *data = tag == 'B' ? sqlite3_column_blob(statement, idx)
                                          : sqlite3_column_text(statement, idx);
            int size = sqlite3_column_bytes(statement, idx);
            if (!data && (size || tag != 'B'))
                return SQLITE_NOMEM;
            if (size)
                bytes = {static_cast<const char *>(data), static_cast<size_t>(size)};
        }
        if (bytes.size() > 4096 || row.size() + bytes.size() + 3 > ResultSnapshot::maxRow + 3 * sqlite3_column_count(statement))
            return SQLITE_TOOBIG;
        u16le_t length{};
        length = bytes.size();
        row.push_back(tag);
        row.insert(row.end(), length.bytes, length.bytes+2);
        if (!bytes.empty())
            row.insert(row.end(), bytes.begin(), bytes.end());
    }
    return SQLITE_OK;
}

int describe(sqlite3_stmt *statement, ResultSnapshot &snapshot, size_t budget)
{
    snapshot.columns = sqlite3_column_count(statement);
    if (snapshot.columns > 16)
        return SQLITE_TOOBIG;
    auto optional = [](const char *value) { return value ? value : ""; };
    for (int idx = 0; idx < snapshot.columns; ++idx)
    {
        const char *label = sqlite3_column_name(statement, idx);
        if (!label)
            return SQLITE_NOMEM;
        ResultSnapshot::Column column{label, optional(sqlite3_column_decltype(statement, idx)),
            optional(sqlite3_column_database_name(statement, idx)),
            optional(sqlite3_column_table_name(statement, idx)),
            optional(sqlite3_column_origin_name(statement, idx))};
        snapshot.metadataBytes += sizeof(column) + column.label.size() + column.declared.size() +
                                  column.database.size() + column.table.size() + column.origin.size();
        if (snapshot.metadataBytes > budget || snapshot.metadataBytes > 16384)
            return SQLITE_TOOBIG;
        snapshot.metadata.push_back(std::move(column));
    }
    return SQLITE_OK;
}

int authorizeRead(void *, int action, const char *, const char *argument, const char *schema,
                  const char *source)
{
    if (source)
        return SQLITE_DENY;
    switch (action)
    {
    case SQLITE_SELECT:
    case SQLITE_RECURSIVE:
        return SQLITE_OK;
    case SQLITE_READ:
        // COUNT(*) may authorize a table with no schema and an empty column name.
        if (!schema && argument && !*argument)
            return SQLITE_OK;
        return schema && !sqlite3_stricmp(schema, "main") ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_FUNCTION:
        return argument && sqlite3_stricmp(argument, "load_extension") &&
               sqlite3_stricmp(argument, "readfile") && sqlite3_stricmp(argument, "writefile")
                   ? SQLITE_OK : SQLITE_DENY;
    default:
        return SQLITE_DENY;
    }
}
}

ReadQuery::~ReadQuery()
{
    close();
}

void ReadQuery::close()
{
    _result.reset();
    _position = 0;
    _row.clear();
    sqlite3_close_v2(_connection);
    _connection = nullptr;
}

int ReadQuery::open(const std::string &path)
{
    int code = sqlite3_open_v2(path.c_str(), &_connection,
                               SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (code == SQLITE_OK)
        code = sqlite3_busy_timeout(_connection, 100);
    if (code == SQLITE_OK)
        code = sqlite3_set_authorizer(_connection, authorizeRead, nullptr);
    if (code == SQLITE_OK)
        code = sqlite3_exec(_connection, "SELECT 1 FROM sqlite_schema LIMIT 0", nullptr, nullptr, nullptr);
    if (code != SQLITE_OK)
    {
        close();
        return code;
    }
    sqlite3_limit(_connection, SQLITE_LIMIT_LENGTH, 16384);
    sqlite3_limit(_connection, SQLITE_LIMIT_SQL_LENGTH, 4096);
    sqlite3_limit(_connection, SQLITE_LIMIT_VARIABLE_NUMBER, 0);
    sqlite3_limit(_connection, SQLITE_LIMIT_EXPR_DEPTH, 64);
    sqlite3_limit(_connection, SQLITE_LIMIT_COMPOUND_SELECT, 32);
    sqlite3_limit(_connection, SQLITE_LIMIT_VDBE_OP, 32768);
    return SQLITE_OK;
}

int ReadQuery::progress(void *context)
{
    auto &query = *static_cast<ReadQuery *>(context);
    return ++query._ticks >= 20000 || std::chrono::steady_clock::now() >= query._deadline;
}

int ReadQuery::execute(const std::string &sql, size_t budget, Renderer render)
{
    _ticks = 0;
    _deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    sqlite3_progress_handler(_connection, 100, progress, this);
    sqlite3_stmt *statement = nullptr;
    const char *tail = nullptr;
    constexpr unsigned flags = SQLITE_PREPARE_NO_VTAB;
    int code = sqlite3_prepare_v3(_connection, sql.c_str(), -1, flags, &statement, &tail);
    if (code == SQLITE_OK && (!statement || !sqlite3_stmt_readonly(statement) ||
                              !sqlite3_column_count(statement) || sqlite3_bind_parameter_count(statement)))
        code = SQLITE_AUTH;
    if (code == SQLITE_OK && *tail)
    {
        sqlite3_stmt *extra = nullptr;
        code = sqlite3_prepare_v3(_connection, tail, -1, flags, &extra, nullptr);
        if (extra)
            code = SQLITE_ERROR;
        sqlite3_finalize(extra);
    }
    auto candidate = std::make_unique<ResultSnapshot>();
    ByteBuffer row, first, scratch;
    // The first step can reprepare on schema change, even for an empty result.
    if (code == SQLITE_OK)
    {
        code = sqlite3_step(statement);
        if (code == SQLITE_ROW || code == SQLITE_DONE)
        {
            int metadata = describe(statement, *candidate, budget);
            if (metadata != SQLITE_OK)
                code = metadata;
        }
    }
    while (code == SQLITE_ROW)
    {
        row.clear();
        code = capture(statement, row);
        if (code == SQLITE_OK && render)
        {
            scratch.clear();
            code = render(row, scratch);
            if (!candidate->count)
                first.swap(scratch);
        }
        if (code != SQLITE_OK)
            break;
        if (candidate->count >= 4096 || candidate->metadataBytes + candidate->used + row.size() + sizeof(long) + 2 > budget)
            code = SQLITE_TOOBIG;
        else if (candidate->append(row).is_error())
            code = SQLITE_IOERR;
        else
            code = sqlite3_step(statement);
    }
    int finish = sqlite3_finalize(statement);
    sqlite3_progress_handler(_connection, 0, nullptr, nullptr);
    if (code != SQLITE_DONE)
        return code;
    if (finish != SQLITE_OK)
        return finish;
    if (candidate->flush().is_error())
        return SQLITE_IOERR;
    _position = candidate->count ? 1 : 0;
    _row.swap(first);
    _result.swap(candidate);
    return SQLITE_OK;
}

int ReadQuery::selectRow(uint32_t position, Renderer render)
{
    if (!_result || !position || position > _result->count)
        return SQLITE_RANGE;
    ByteBuffer typed, candidate;
    if (_result->readRow(position, typed).is_error())
        return SQLITE_IOERR;
    int code = render(typed, candidate);
    if (code == SQLITE_OK)
    {
        _row.swap(candidate);
        _position = position;
    }
    return code;
}

namespace
{
bool identifierStart(char c)
{
    return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

success_is_true quotedLabel(std::string_view &input, std::string &label)
{
    input.remove_prefix(1);
    while (!input.empty())
    {
        char c = input.front();
        input.remove_prefix(1);
        if (c == '"')
        {
            if (!input.starts_with('"'))
                RETURN_SUCCESS_AS_TRUE();
            input.remove_prefix(1);
        }
        else if (c == '\\')
        {
            if (input.empty())
                RETURN_ERROR_AS_FALSE();
            c = input.front();
            input.remove_prefix(1);
            switch (c)
            {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case '\\': break;
            case 'x':
            {
                if (input.size() < 2)
                    RETURN_ERROR_AS_FALSE();
                unsigned byte{};
                auto parsed = std::from_chars(input.data(), input.data()+2, byte, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != input.data()+2 || !byte)
                    RETURN_ERROR_AS_FALSE();
                c = static_cast<char>(byte);
                input.remove_prefix(2);
                break;
            }
            default:
                RETURN_ERROR_AS_FALSE();
            }
        }
        if (!c)
            RETURN_ERROR_AS_FALSE();
        label.push_back(c);
    }
    RETURN_ERROR_AS_FALSE();
}
}

QueryProjection::Error QueryProjection::resolve(const ResultSnapshot &result, std::string_view input,
                                               bool singleName)
{
    std::vector<uint8_t> selected;
    if (input.size() > 4096)
        return Error::Syntax;
    for (;;)
    {
        if (input.empty())
            return Error::Syntax;
        unsigned ordinal = 0;
        if (!singleName && input.front() == '#')
        {
            input.remove_prefix(1);
            auto parsed = std::from_chars(input.data(), input.data()+input.size(), ordinal);
            if (parsed.ec == std::errc::invalid_argument)
                return Error::Syntax;
            if (parsed.ec != std::errc{} || !ordinal || ordinal > result.columns)
                return Error::Ordinal;
            input.remove_prefix(parsed.ptr-input.data());
        }
        else
        {
            std::string label;
            if (input.front() == '"')
            {
                if (quotedLabel(input, label).is_error())
                    return Error::Syntax;
            }
            else
            {
                if (!identifierStart(input.front()))
                    return Error::Syntax;
                while (!input.empty() && (identifierStart(input.front()) ||
                       (input.front() >= '0' && input.front() <= '9')))
                {
                    label.push_back(input.front());
                    input.remove_prefix(1);
                }
            }
            if (!input.empty() && (singleName || input.front() != ','))
                return Error::Syntax;
            for (size_t i = 0; i < result.metadata.size(); ++i)
            {
                if (sqlite3_stricmp(label.c_str(), result.metadata[i].label.c_str()) != 0)
                    continue;
                if (ordinal)
                    return Error::Missing;
                ordinal = i+1;
            }
            if (!ordinal)
                return Error::Missing;
        }
        if (std::ranges::find(selected, ordinal-1) != selected.end())
            return Error::Duplicate;
        selected.push_back(ordinal-1);
        if (input.empty())
            break;
        if (singleName || input.front() != ',')
            return Error::Syntax;
        input.remove_prefix(1);
    }
    order.swap(selected);
    return Error::None;
}
