#include "QuerySave.h"
#include "Persistence.h"
#include <algorithm>
#include <charconv>
#include <cmath>

std::optional<QueryLimits> QueryLimits::parse(const char *rows, const char *columns)
{
    QueryLimits limits;
    auto read = [](const char *setting, unsigned maximum, uint16_t &out) -> success_is_true {
        if (!setting)
            RETURN_SUCCESS_AS_TRUE();
        unsigned value{};
        const char *end = setting + std::strlen(setting);
        auto result = std::from_chars(setting, end, value);
        if (result.ec != std::errc{} || result.ptr != end || !value || value > maximum)
            RETURN_ERROR_AS_FALSE();
        out = static_cast<uint16_t>(value);
        RETURN_SUCCESS_AS_TRUE();
    };
    if (read(rows, maxRows, limits.rows).is_error() || read(columns, maxColumns, limits.columns).is_error())
        return std::nullopt;
    return limits;
}

int QuerySave::encode(sqlite3_stmt *statement, int idx, ByteBuffer &row)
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
    if (bytes.size() > QueryLimits::fieldBytes || row.size() + bytes.size() + 3 > ResultSnapshot::maxRow + 3 * sqlite3_column_count(statement))
        return SQLITE_TOOBIG;
    u16le_t length{};
    length = bytes.size();
    row.push_back(tag);
    row.insert(row.end(), length.bytes, length.bytes+2);
    if (!bytes.empty())
        row.insert(row.end(), bytes.begin(), bytes.end());
    return SQLITE_OK;
}

namespace
{
size_t identityBytes(const ResultSnapshot &result)
{
    if (result.sources.empty())
        return 0;
    size_t bytes = 4096 + result.fields.capacity()*sizeof(std::string) + result.links.capacity()*sizeof(int64_t);
    for (const auto &source : result.sources)
        bytes += source.keys.capacity()*sizeof(int64_t);
    for (const auto &field : result.fields)
        bytes += field.size();
    return bytes;
}

int capture(sqlite3_stmt *statement, ResultSnapshot &result, ByteBuffer &row, size_t budget)
{
    for (unsigned idx = 0; idx < result.columns; ++idx)
    {
        int rc = QuerySave::encode(statement, idx, row);
        if (rc != SQLITE_OK)
            return rc;
    }
    if (row.size() > ResultSnapshot::maxRow+3U*result.columns)
        return SQLITE_TOOBIG;
    size_t spool = result.used + row.size() + sizeof(long) + sizeof(u16le_t);
    if (spool + result.metadataBytes > budget)
        return SQLITE_TOOBIG;
    if (!result.sources.empty())
    {
        size_t available = budget - spool - result.metadataBytes;
        size_t retained = identityBytes(result);
        if (retained > available)
            return SQLITE_TOOBIG;
        for (unsigned i = 0; i < result.hidden; ++i)
        {
            int col = result.columns+i;
            if (sqlite3_column_type(statement, col) != SQLITE_INTEGER)
            {
                std::vector<ResultSnapshot::Source>{}.swap(result.sources);
                std::vector<int64_t>{}.swap(result.links);
                std::vector<std::string>{}.swap(result.fields);
                break;
            }
            auto value = sqlite3_column_int64(statement, col);
            auto &keys = i < result.sources.size() ? result.sources[i].keys : result.links;
            if (keys.size() == keys.capacity())
            {
                // The old allocation stays live until reserve completes.
                size_t next = std::max<size_t>(1, 2*keys.size());
                if (next*sizeof(value) > available-retained)
                    return SQLITE_TOOBIG;
                keys.reserve(next);
                retained = identityBytes(result);
                if (retained > available)
                    return SQLITE_TOOBIG;
            }
            keys.push_back(value);
        }
    }
    return SQLITE_OK;
}

int describe(sqlite3_stmt *statement, ResultSnapshot &snapshot, size_t budget, QueryLimits limits)
{
    snapshot.columns = sqlite3_column_count(statement)-snapshot.hidden;
    if (!snapshot.columns || snapshot.columns > limits.columns)
        return SQLITE_TOOBIG;
    if (snapshot.columns*sizeof(ResultSnapshot::Column) > budget)
        return SQLITE_TOOBIG;
    snapshot.metadata.reserve(snapshot.columns);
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

// Supplemental syntax restrictions. SQLite authorization remains active on reprepare.
std::string_view word(std::string_view &sql)
{
    for (;;)
    {
        sql.remove_prefix(std::min(sql.size(), sql.find_first_not_of(" ")));
        if (!sql.starts_with("/*"))
            break;
        auto end = sql.find("*/", 2);
        if (end == sql.npos)
            return {};
        sql.remove_prefix(end+2);
    }
    auto token = sql.substr(0, sql.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"));
    sql.remove_prefix(token.size());
    return token;
}

bool matches(std::string_view token, const char *literal)
{
    return token.size() == std::strlen(literal) && !sqlite3_strnicmp(token.data(), literal, token.size());
}
}

// Keep SQLite's input intact. This spelling is for provenance and source analysis.
std::string ReadQuery::normalizeSql(std::string_view input, Spelling spelling)
{
    std::string out;
    out.reserve(input.size());
    bool space = false;
    while (!input.empty())
    {
        size_t skip = 0;
        if (input.starts_with("--"))
            skip = std::min(input.size(), input.find('\n'));
        else if (input.size() > 2 && input.starts_with("/*"))
        {
            auto end = input.find("*/", 2);
            skip = end == input.npos ? input.size() : end + 2;
        }
        else if (std::string_view(" \t\n\r\f").find(input.front()) != input.npos)
            skip = 1;
        if (skip)
        {
            if (spelling != Spelling::Compact)
                out.append(skip, ' ');
            else
                space = !out.empty();
            input.remove_prefix(skip);
            continue;
        }
        if (space)
            out.push_back(' ');
        space = false;
        char first = input.front();
        size_t length = 1;
        bool quoted = first == '\'' || first == '"' || first == 0x60 || first == '[';
        if (quoted)
        {
            char end = first == '[' ? ']' : first;
            while (length < input.size())
            {
                if (input[length++] != end)
                    continue;
                if (end == ']' || length == input.size() || input[length] != end)
                    break;
                ++length;
            }
        }
        // Preserve byte offsets and delimiters for the conservative source parser.
        if (spelling == Spelling::ParameterMask && quoted)
            out.append(length, ' ');
        else if (spelling == Spelling::SourceMask && first == '\'' && length >= 2)
        {
            out.push_back(first);
            out.append(length-2, ' ');
            out.push_back(first);
        }
        else
            out.append(input.substr(0, length));
        input.remove_prefix(length);
    }
    return out;
}

int ReadQuery::authorize(void *context, int action, const char *, const char *argument,
                         const char *schema, const char *source)
{
    auto &self = *static_cast<ReadQuery *>(context);
    if (source)
        return SQLITE_DENY;
    if (self._internal && action == SQLITE_PRAGMA)
        return SQLITE_OK;
    if (self._persisting && (action == SQLITE_TRANSACTION ||
        (action == SQLITE_UPDATE && schema && !sqlite3_stricmp(schema, "main"))))
        return SQLITE_OK;
    switch (action)
    {
    case SQLITE_CREATE_TABLE:
    case SQLITE_CREATE_INDEX:
    case SQLITE_DROP_TABLE:
    case SQLITE_DROP_INDEX:
    case SQLITE_ALTER_TABLE:
    case SQLITE_REINDEX:
    case SQLITE_INSERT:
    case SQLITE_UPDATE:
    case SQLITE_DELETE:
    case SQLITE_TRANSACTION:
        if (self._access != Access::Disposable || !self._action)
            return SQLITE_DENY;
        if (schema && sqlite3_stricmp(schema, "main") &&
            !(self._action == SQLITE_ALTER_TABLE && action == SQLITE_UPDATE))
            return SQLITE_DENY;
        return SQLITE_OK;
    case SQLITE_SELECT:
        if (self._action == SQLITE_INSERT)
            return SQLITE_DENY;
        return SQLITE_OK;
    case SQLITE_RECURSIVE:
        return SQLITE_OK;
    case SQLITE_READ:
        // COUNT(*) may authorize a table with no schema and an empty column name.
        if (!schema && argument && !*argument)
            return SQLITE_OK;
        return schema && (!sqlite3_stricmp(schema, "main") || self._action == SQLITE_ALTER_TABLE)
            ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_FUNCTION:
        return argument && sqlite3_stricmp(argument, "load_extension") &&
               sqlite3_stricmp(argument, "readfile") && sqlite3_stricmp(argument, "writefile")
                   ? SQLITE_OK : SQLITE_DENY;
    default:
        return SQLITE_DENY;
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
    if (transaction())
    {
        sqlite3_set_authorizer(_connection, nullptr, nullptr);
        sqlite3_exec(_connection, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    sqlite3_close_v2(_connection);
    _execution = {};
    _connection = nullptr;
}

int ReadQuery::open(const std::string &path, Access access)
{
    close();
    _access = access;
    _action = 0;
    int mode = access == Access::Disposable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    int code = sqlite3_open_v2(path.c_str(), &_connection, mode | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (code == SQLITE_OK && access == Access::Disposable && sqlite3_db_readonly(_connection, "main") != 0)
        code = SQLITE_READONLY;
    if (code == SQLITE_OK)
        code = sqlite3_db_config(_connection, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    if (code == SQLITE_OK)
        code = sqlite3_db_config(_connection, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    if (code == SQLITE_OK)
        code = sqlite3_db_config(_connection, SQLITE_DBCONFIG_ENABLE_FKEY, 1, nullptr);
    if (code == SQLITE_OK)
        code = sqlite3_busy_timeout(_connection, 100);
    if (code == SQLITE_OK && access == Access::Disposable)
    {
        auto limit = [](void *, int, char **values, char **) {
            return !values[0] || std::strcmp(values[0], "2048") ? 1 : 0;
        };
        code = sqlite3_exec(_connection, "PRAGMA max_page_count=2048", limit, nullptr, nullptr);
        sqlite3_update_hook(_connection, [](void *ctx, int op, const char *, const char *, sqlite3_int64 id) {
            auto &query = *static_cast<ReadQuery *>(ctx);
            if (op == SQLITE_INSERT && query._action == SQLITE_INSERT)
                query._insert = id;
        }, this);
    }
    if (code == SQLITE_OK)
        code = sqlite3_set_authorizer(_connection, authorize, this);
    if (code == SQLITE_OK)
        code = sqlite3_exec(_connection, "SELECT 1 FROM sqlite_schema LIMIT 0", nullptr, nullptr, nullptr);
    if (code != SQLITE_OK)
    {
        close();
        return code;
    }
    sqlite3_limit(_connection, SQLITE_LIMIT_LENGTH, 16384);
    sqlite3_limit(_connection, SQLITE_LIMIT_SQL_LENGTH, 4096);
    sqlite3_limit(_connection, SQLITE_LIMIT_VARIABLE_NUMBER, _binding ? QueryLimits::maxBindings : 0);
    sqlite3_limit(_connection, SQLITE_LIMIT_EXPR_DEPTH, 64);
    sqlite3_limit(_connection, SQLITE_LIMIT_COMPOUND_SELECT, 32);
    sqlite3_limit(_connection, SQLITE_LIMIT_VDBE_OP, 32768);
    return SQLITE_OK;
}

struct ReadQuery::Control
{
    ReadQuery &query;
    const std::atomic_bool *cancel;
    sqlite3_stmt *write = nullptr;
    bool interrupted = false;

    bool cancellationPoint()
    {
        if (!cancel || !cancel->load())
            return false;
        interrupted = true;
        return true;
    }

    static int check(void *context)
    {
        auto &control = *static_cast<Control *>(context);
        // SQLite can run the last progress callback after the VM has committed.
        if (control.write && !sqlite3_stmt_busy(control.write))
            return 0;
        return progress(&control.query) || control.cancellationPoint();
    }
};

int ReadQuery::progress(void *context)
{
    auto &query = *static_cast<ReadQuery *>(context);
    return ++query._ticks >= 20000 || std::chrono::steady_clock::now() >= query._deadline;
}

int ReadQuery::execute(const std::string &sql, size_t budget, Renderer render, const Bindings &values,
                       const std::atomic_bool *cancel)
{
    auto start = std::chrono::steady_clock::now();
    _execution = {};
    _insert.reset();
    _action = 0;
    Control control{*this, cancel};
    int code = run(sql, budget, render, values, control);
    _execution.cancelled = control.interrupted && code == SQLITE_INTERRUPT;
    _execution.code = _execution.cancelled && !_execution.engine ? 0 : code & 255;
    if (!_execution.cancelled && code != SQLITE_OK && (!_execution.engine || code == SQLITE_AUTH ||
        code == SQLITE_READONLY || code == SQLITE_TOOBIG))
        _execution.rejected = true;
    _execution.micros = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-start).count();
    return code;
}

// Classify before finalize can change the connection error. Never publish
// SQLite's unfiltered text, which can include identifiers, SQL and paths.
void ReadQuery::captureError(int code)
{
    if (code == SQLITE_ROW || code == SQLITE_DONE || code == SQLITE_OK)
        return;
    _execution.engine = true;
    _execution.extended = sqlite3_extended_errcode(_connection);
    std::string_view text = sqlite3_errmsg(_connection);
    _execution.truncated = text.size() >= _execution.message.size();
    const char *message = sqlite3_errstr(code);
    if (text.starts_with("no such table:"))
        message = "Table not found. Check the database and table name.";
    else if (text.starts_with("no such column:"))
        message = "Column not found. Check the name or alias.";
    else if (text.starts_with("no such function:"))
        message = "Function unavailable.";
    else if (text.find("syntax error") != text.npos || text == "incomplete input")
        message = "SQL syntax error. Check spelling, quotes and punctuation.";
    else if (text == "too many SQL variables" || text.starts_with("variable number must be"))
    {
        _execution.rejected = true;
        message = "SQL parameters are unsupported.";
    }
    else if (_execution.extended == SQLITE_CONSTRAINT_FOREIGNKEY)
        message = "Foreign key constraint failed.";
    else if (_execution.extended == SQLITE_CONSTRAINT_PRIMARYKEY || _execution.extended == SQLITE_CONSTRAINT_UNIQUE)
        message = "Duplicate key. Check unique values.";
    else if (code == SQLITE_BUSY || code == SQLITE_LOCKED)
        message = "Database locked. Check other transactions.";
    sqlite3_snprintf(_execution.message.size(), _execution.message.data(), "%s", message);
}

namespace
{
// SQLite reports the highest slot, which alone cannot distinguish holes.
int parameters(std::string_view raw, sqlite3_stmt *stmt, const ReadQuery::Bindings &values)
{
    auto mask = ReadQuery::normalizeSql(raw, ReadQuery::Spelling::ParameterMask);
    std::array<std::string_view, QueryLimits::maxBindings> names{};
    std::array<bool, QueryLimits::maxBindings> used{};
    unsigned high = 0;
    auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string_view text(mask);
    while (!text.empty())
    {
        char c = text.front();
        auto start = text;
        text.remove_prefix(1);
        if (letter(c))
        {
            while (!text.empty() && (letter(text.front()) || digit(text.front()) || text.front() == '$'))
                text.remove_prefix(1);
            continue;
        }
        if (c == '@' || c == '$' || c == '#')
            return SQLITE_RANGE;
        if (c != '?' && c != ':')
            continue;
        unsigned index = high+1;
        if (c == ':')
        {
            if (text.empty() || !letter(text.front()))
                return SQLITE_RANGE;
            while (!text.empty() && (letter(text.front()) || digit(text.front())))
                text.remove_prefix(1);
            if (text.starts_with('$') || text.starts_with(':') || text.starts_with('('))
                return SQLITE_RANGE;
            auto name = start.substr(0,start.size()-text.size());
            for (unsigned i = 0; i < high; ++i)
                if (names[i] == name)
                    index = i+1;
        }
        else if (!text.empty() && digit(text.front()))
        {
            index = 0;
            while (!text.empty() && digit(text.front()))
            {
                index = index*10 + text.front()-'0';
                if (index > QueryLimits::maxBindings)
                    return SQLITE_RANGE;
                text.remove_prefix(1);
            }
        }
        if (!index || index > QueryLimits::maxBindings)
            return SQLITE_RANGE;
        high = std::max(high,index);
        used[index-1] = true;
        if (names[index-1].empty() && start.size()-text.size() > 1)
            names[index-1] = start.substr(0,start.size()-text.size());
    }
    if (!stmt)
        return SQLITE_OK;
    if (high != values.size() || sqlite3_bind_parameter_count(stmt) != static_cast<int>(high))
        return SQLITE_RANGE;
    for (unsigned i = 0; i < high; ++i)
    {
        const char *name = sqlite3_bind_parameter_name(stmt,i+1);
        if (!used[i] || values[i].size() < 3 || names[i] != (name ? name : "") ||
            (name && sqlite3_bind_parameter_index(stmt,name) != static_cast<int>(i+1)))
            return SQLITE_RANGE;
    }
    return SQLITE_OK;
}

int bindStatement(sqlite3_stmt *stmt, const ReadQuery::Bindings &values)
{
    int rc = SQLITE_OK;
    for (size_t i = 0; rc == SQLITE_OK && i < values.size(); ++i)
    {
        const auto &cell = values[i];
        rc = cell[0] == 'B' ? sqlite3_bind_blob(stmt,i+1,cell.data()+3,cell.size()-3,SQLITE_TRANSIENT)
                            : Persistence::bindValue(stmt,i+1,cell);
    }
    return rc;
}
}

int ReadQuery::run(const std::string &sql, size_t budget, const Renderer &render, const Bindings &values,
                   Control &control)
{
    if (_reload)
    {
        if (sql.size() > 4096 || sql.find('\0') != sql.npos)
            return SQLITE_TOOBIG;
        _execution.sql = normalizeSql(sql);
    }
    size_t charge = values.size()*ResultSnapshot::bindCharge;
    if (_binding)
    {
        if (parameters(sql,nullptr,values) != SQLITE_OK)
            return SQLITE_RANGE;
        if (budget < charge)
            return SQLITE_TOOBIG;
        budget -= charge;
    }
    std::string_view input(_reload ? _execution.sql : sql);
    auto verb = word(input);
    if (_access == Access::Disposable)
    {
        if (matches(verb, "insert"))
            _action = SQLITE_INSERT;
        else if (matches(verb, "update"))
            _action = SQLITE_UPDATE;
        else if (matches(verb, "delete"))
            _action = SQLITE_DELETE;
        else if (matches(verb, "create") || matches(verb, "drop"))
            _action = SQLITE_CREATE_TABLE;
        else if (matches(verb, "alter"))
            _action = SQLITE_ALTER_TABLE;
        else if (matches(verb, "begin") || matches(verb, "commit") || matches(verb, "rollback"))
            _action = SQLITE_TRANSACTION;
        if ((_action == SQLITE_INSERT || _action == SQLITE_UPDATE) && matches(word(input), "or"))
        {
            auto conflict = word(input);
            if (!matches(conflict, "rollback") && !matches(conflict, "ignore") && !matches(conflict, "abort"))
                return SQLITE_AUTH;
        }
    }
    if (control.cancellationPoint())
        return SQLITE_INTERRUPT;
    _ticks = 0;
    _deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    sqlite3_progress_handler(_connection, 100, Control::check, &control);
    sqlite3_stmt *statement = nullptr;
    const char *tail = nullptr;
    constexpr unsigned flags = SQLITE_PREPARE_NO_VTAB;
    int code = sqlite3_prepare_v3(_connection, sql.c_str(), -1, flags, &statement, &tail);
    captureError(code);
    if (code == SQLITE_OK && (!statement || (!_binding && sqlite3_bind_parameter_count(statement)) ||
        (_action ? sqlite3_column_count(statement) != 0 :
                   !sqlite3_stmt_readonly(statement) || !sqlite3_column_count(statement))))
        code = SQLITE_AUTH;
    if (code == SQLITE_OK && *tail)
    {
        sqlite3_stmt *extra = nullptr;
        code = sqlite3_prepare_v3(_connection, tail, -1, flags, &extra, nullptr);
        if (extra || code != SQLITE_OK)
        {
            _execution.rejected = true;
            captureError(code);
            if (extra)
                code = SQLITE_ERROR;
        }
        sqlite3_finalize(extra);
    }
    if (code == SQLITE_OK && _binding)
        code = parameters(sqlite3_sql(statement),statement,values);
    if (code == SQLITE_OK && !_action && _result && !_result->edits.empty())
        code = SQLITE_BUSY;
    if (code == SQLITE_OK && _action && _binding)
        code = bindStatement(statement,values);
    if (code == SQLITE_OK && control.cancellationPoint())
        code = SQLITE_INTERRUPT;
    if (code != SQLITE_OK || _action)
    {
        if (code == SQLITE_OK)
        {
            control.write = statement;
            code = sqlite3_step(statement);
            control.write = nullptr;
            captureError(code);
        }
        int finish = sqlite3_finalize(statement);
        sqlite3_progress_handler(_connection, 0, nullptr, nullptr);
        if (code != SQLITE_DONE)
            return code;
        captureError(finish);
        if (finish == SQLITE_OK && (_action == SQLITE_INSERT || _action == SQLITE_UPDATE || _action == SQLITE_DELETE))
        {
            _execution.changes = sqlite3_changes64(_connection);
            if (*_execution.changes)
                _execution.insertId = _insert;
        }
        return finish;
    }
    auto candidate = std::make_unique<ResultSnapshot>();
    if (_save && _access == Access::Disposable && !transaction())
    {
        _internal = true;
        auto keyed = QuerySave::captureKeys(_connection, statement, *candidate, _reload);
        _internal = false;
        if (keyed)
        {
            if (_binding)
            {
                code = parameters(sqlite3_sql(keyed),keyed,values);
                for (size_t i = 1; code == SQLITE_OK && i <= values.size(); ++i)
                {
                    const char *before = sqlite3_bind_parameter_name(statement,i);
                    const char *after = sqlite3_bind_parameter_name(keyed,i);
                    if (std::string_view(before ? before : "") != (after ? after : ""))
                        code = SQLITE_RANGE;
                }
            }
            sqlite3_finalize(statement);
            statement = keyed;
        }
    }
    if (_binding && code == SQLITE_OK)
        code = bindStatement(statement,values);
    // Execution bindings and the candidate's retained copy coexist.
    size_t origin = _reload || !candidate->sources.empty() ? charge + sql.size() : 0;
    if (code == SQLITE_OK && origin > budget)
        code = SQLITE_TOOBIG;
    if (code == SQLITE_OK)
        budget -= origin;
    ByteBuffer row, first, scratch;
    if (code == SQLITE_OK && control.cancellationPoint())
        code = SQLITE_INTERRUPT;
    // The first step can reprepare on schema change, even for an empty result.
    if (code == SQLITE_OK)
    {
        code = sqlite3_step(statement);
        captureError(code);
        if (code == SQLITE_ROW || code == SQLITE_DONE)
        {
            if (candidate->hidden)
            {
                _internal = true;
                if (QuerySave::schema(_connection) != candidate->schemaVersion)
                    code = SQLITE_SCHEMA;
                _internal = false;
            }
            int metadata = describe(statement, *candidate, budget, _limits);
            if (metadata != SQLITE_OK)
                code = metadata;
        }
    }
    while (code == SQLITE_ROW)
    {
        if (control.cancellationPoint())
        {
            code = SQLITE_INTERRUPT;
            break;
        }
        row.clear();
        if (candidate->count >= _limits.rows)
        {
            code = SQLITE_TOOBIG;
            break;
        }
        code = capture(statement, *candidate, row, budget);
        if (code == SQLITE_OK && render)
        {
            scratch.clear();
            code = render(row, scratch);
            if (!candidate->count)
                first.swap(scratch);
        }
        if (code != SQLITE_OK)
            break;
        if (candidate->append(row).is_error())
            code = SQLITE_IOERR;
        else
        {
            code = sqlite3_step(statement);
            captureError(code);
        }
    }
    int finish = sqlite3_finalize(statement);
    sqlite3_progress_handler(_connection, 0, nullptr, nullptr);
    if (code != SQLITE_DONE)
        return code;
    if (finish != SQLITE_OK)
    {
        captureError(finish);
        return finish;
    }
    if (candidate->flush().is_error())
        return SQLITE_IOERR;
    if (!candidate->sources.empty())
    {
        size_t identity = identityBytes(*candidate);
        if (identity+candidate->metadataBytes+candidate->used > budget)
            return SQLITE_TOOBIG;
        candidate->metadataBytes += identity;
    }
    if (_reload || !candidate->sources.empty())
    {
        candidate->metadataBytes += origin;
        candidate->originBindings = values;
        candidate->originSql = sql;
    }
    if (control.cancellationPoint())
        return SQLITE_INTERRUPT;
    _position = candidate->count ? 1 : 0;
    _row.swap(first);
    _result.swap(candidate);
    _execution.hasResult = true;
    return SQLITE_OK;
}

int ReadQuery::publishNames(const std::vector<std::string> &names, size_t budget, Renderer render)
{
    if (names.size() > _limits.rows)
        return SQLITE_TOOBIG;
    auto result = std::make_unique<ResultSnapshot>();
    result->columns = 1;
    result->metadata.resize(1);
    result->metadata[0].label = "name";
    result->metadata[0].declared = "TEXT";
    result->metadataBytes = sizeof(ResultSnapshot::Column)+8;
    if (result->metadataBytes > budget)
        return SQLITE_TOOBIG;
    ByteBuffer first;
    for (const auto &name : names)
    {
        ByteBuffer row{'T', static_cast<uint8_t>(name.size()), 0};
        row.insert(row.end(), name.begin(), name.end());
        if (result->metadataBytes + result->used + row.size() + sizeof(long) + 2 > budget)
            return SQLITE_TOOBIG;
        if (!result->count && render(row, first) != SQLITE_OK)
            return SQLITE_TOOBIG;
        if (result->append(row).is_error())
            return SQLITE_IOERR;
    }
    if (result->flush().is_error())
        return SQLITE_IOERR;
    _position = result->count ? 1 : 0;
    _row.swap(first);
    _result.swap(result);
    return SQLITE_OK;
}

int ReadQuery::selectRow(uint32_t position, Renderer render)
{
    if (!_result || !position || position > _result->count)
        return SQLITE_RANGE;
    ByteBuffer typed, candidate;
    if (_result->effective(position, typed).is_error())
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

int ReadQuery::rollbackForAdministration()
{
    if (!transaction())
        return SQLITE_OK;
    sqlite3_progress_handler(_connection, 0, nullptr, nullptr);
    sqlite3_set_authorizer(_connection, nullptr, nullptr);
    return sqlite3_exec(_connection, "ROLLBACK", nullptr, nullptr, nullptr);
}
