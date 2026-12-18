#include "fnDatabase.h"

namespace
{
int authorize(void *, int action, const char *table, const char *column, const char *schema, const char *source)
{
    if (source)
        return SQLITE_DENY;
    if (action == SQLITE_SELECT)
        return SQLITE_OK;
    if (action == SQLITE_READ && schema && table && column &&
        std::string_view(schema) == "main" && std::string_view(table) == "test" &&
        (std::string_view(column) == "id" || std::string_view(column) == "message"))
        return SQLITE_OK;
    return SQLITE_DENY;
}
}

fnDatabase::~fnDatabase()
{
    if (close() != SQLITE_OK)
        sqlite3_close_v2(_db);
}

int fnDatabase::open(const char *path)
{
    if (_db || !path || !*path)
        return SQLITE_MISUSE;

    int rc = sqlite3_open_v2(path, &_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_busy_timeout(_db, 100);
    if (rc == SQLITE_OK)
        rc = sqlite3_set_authorizer(_db, authorize, nullptr);
    if (rc != SQLITE_OK)
    {
        int cleanup = close();
        return cleanup == SQLITE_OK ? rc : cleanup;
    }
    sqlite3_limit(_db, SQLITE_LIMIT_LENGTH, 16384);
    return SQLITE_OK;
}

int fnDatabase::close()
{
    if (!_db)
        return SQLITE_OK;
    int rc = sqlite3_close(_db);
    if (rc == SQLITE_OK)
        _db = nullptr;
    return rc;
}

int fnDatabase::scan(int (*progress)(void *), int (*row)(void *, sqlite3_stmt *), void *context)
{
    if (!_db || !row)
        return SQLITE_MISUSE;

    sqlite3_progress_handler(_db, 100, progress, context);
    sqlite3_stmt *statement = nullptr;
    int rc = sqlite3_prepare_v3(_db, query.data(), -1, SQLITE_PREPARE_NO_VTAB, &statement, nullptr);
    if (rc == SQLITE_OK && (sqlite3_column_count(statement) != 1 || !sqlite3_stmt_readonly(statement)))
        rc = SQLITE_AUTH;
    while (rc == SQLITE_OK)
    {
        rc = sqlite3_step(statement);
        if (rc == SQLITE_ROW)
            rc = row(context, statement);
    }
    int finish = sqlite3_finalize(statement);
    sqlite3_progress_handler(_db, 0, nullptr, nullptr);
    return rc == SQLITE_DONE ? finish : rc;
}
