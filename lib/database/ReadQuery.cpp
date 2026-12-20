#include "ReadQuery.h"

namespace
{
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
    _first.clear();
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

int ReadQuery::execute(const std::string &sql, Encoder encode, size_t budget)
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
    if (code == SQLITE_OK)
    {
        candidate->columns = sqlite3_column_count(statement);
        if (candidate->columns > 16)
            code = SQLITE_TOOBIG;
    }
    ByteBuffer row;
    while (code == SQLITE_OK && (code = sqlite3_step(statement)) == SQLITE_ROW)
    {
        row.clear();
        code = encode(statement, row);
        if (code != SQLITE_OK)
            break;
        if (candidate->count >= 4096 || row.size() > ResultSnapshot::maxRow ||
            candidate->used + row.size() + sizeof(long) + 2 > budget)
            code = SQLITE_TOOBIG;
        else if (candidate->append(row).is_error())
            code = SQLITE_IOERR;
    }
    int finish = sqlite3_finalize(statement);
    sqlite3_progress_handler(_connection, 0, nullptr, nullptr);
    if (code != SQLITE_DONE)
        return code;
    if (finish != SQLITE_OK)
        return finish;
    row.clear();
    if (candidate->count && candidate->readRow(1, row).is_error())
        return SQLITE_IOERR;
    _first.swap(row);
    _result.swap(candidate);
    return SQLITE_OK;
}
