#include "Schema.h"
#include "DatabaseCatalog.h"
#include <chrono>
#include <filesystem>
#include <sqlite3.h>

namespace
{
using Clock = std::chrono::steady_clock;
constexpr size_t detailLimit = 65536;

struct Budget
{
    Clock::time_point end = Clock::now() + std::chrono::milliseconds(250);
    unsigned ticks = 0;
};

int progress(void *context)
{
    auto &budget = *static_cast<Budget *>(context);
    return ++budget.ticks > 2500 || Clock::now() >= budget.end;
}

// Only active while preparing and executing one generated DDL statement.
int authorize(void *, int action, const char *, const char *function, const char *, const char *source)
{
    if (source)
        return SQLITE_DENY;
    switch (action)
    {
    case SQLITE_ATTACH:
    case SQLITE_DETACH:
    case SQLITE_PRAGMA:
    case SQLITE_TRANSACTION:
    case SQLITE_SAVEPOINT:
    case SQLITE_CREATE_VTABLE:
    case SQLITE_DROP_VTABLE:
        return SQLITE_DENY;
    case SQLITE_FUNCTION:
        if (!function || !sqlite3_stricmp(function, "load_extension") ||
            !sqlite3_stricmp(function, "readfile") || !sqlite3_stricmp(function, "writefile"))
            return SQLITE_DENY;
    }
    return SQLITE_OK;
}

using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
Statement prepare(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *raw = nullptr;
    const char *tail = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, &tail) != SQLITE_OK || !tail || *tail)
    {
        sqlite3_finalize(raw);
        raw = nullptr;
    }
    return Statement(raw, sqlite3_finalize);
}

int scalar(sqlite3 *db, const char *sql)
{
    auto stmt = prepare(db, sql);
    return stmt && sqlite3_step(stmt.get()) == SQLITE_ROW ? sqlite3_column_int(stmt.get(), 0) : -1;
}

success_is_true rows(sqlite3 *db, std::string &json, const char *sql, int limit)
{
    auto stmt = prepare(db, sql);
    if (!stmt)
        RETURN_ERROR_AS_FALSE();
    json += "[";
    int rc;
    while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW)
    {
        auto row = sqlite3_column_text(stmt.get(), 0);
        int bytes = sqlite3_column_bytes(stmt.get(), 0);
        if (!row || !Schema::validUtf8({reinterpret_cast<const char *>(row), size_t(bytes)}) || !limit-- || json.size() + bytes + 64 > detailLimit)
            RETURN_ERROR_AS_FALSE();
        if (json.back() != '[')
            json += ',';
        json.append(reinterpret_cast<const char *>(row), bytes);
    }
    json += "]";
    RETURN_SUCCESS_IF(rc == SQLITE_DONE);
}

success_is_true describe(sqlite3 *db, std::string &json, int version, bool ordinary)
{
    json = "{\"version\":" + std::to_string(version) + ",\"objects\":";
    if (rows(db, json, R"(SELECT json_array(type,name,tbl_name,sql) FROM main.sqlite_schema
        WHERE name NOT GLOB 'sqlite_*' ORDER BY type,name)", 96).is_error())
        RETURN_ERROR_AS_FALSE();
    json += ",\"tables\":";
    if (rows(db, json, R"(SELECT json_array(name,type,ncol,wr,strict) FROM pragma_table_list
        WHERE schema='main' AND name NOT GLOB 'sqlite_*' ORDER BY name)", 64).is_error())
        RETURN_ERROR_AS_FALSE();
    if (!ordinary)
    {
        json += "}";
        RETURN_SUCCESS_IF(true);
    }
    json += ",\"columns\":";
    if (rows(db, json, R"(SELECT json_array(s.name,c.name,c.type,c."notnull",c.dflt_value,c.pk,c.hidden)
        FROM main.sqlite_schema s, pragma_table_xinfo(s.name,'main') c
        WHERE s.type='table' AND s.name NOT GLOB 'sqlite_*' ORDER BY s.name,c.cid)", 1024).is_error())
        RETURN_ERROR_AS_FALSE();
    json += ",\"foreignKeys\":";
    if (rows(db, json, R"(SELECT json_array(s.name,f.id,f.seq,f."from",f."table",f."to",f.on_update,f.on_delete)
        FROM main.sqlite_schema s, pragma_foreign_key_list(s.name,'main') f
        WHERE s.type='table' AND s.name NOT GLOB 'sqlite_*' ORDER BY s.name,f.id,f.seq)", 64).is_error())
        RETURN_ERROR_AS_FALSE();
    json += ",\"indexes\":";
    if (rows(db, json, R"(SELECT json_array(s.name,i.name,i."unique",i.origin,i.partial,k.name,k.desc,k.coll)
        FROM main.sqlite_schema s, pragma_index_list(s.name,'main') i, pragma_index_xinfo(i.name,'main') k
        WHERE s.type='table' AND s.name NOT GLOB 'sqlite_*' AND k.key ORDER BY s.name,i.name,k.seqno)", 128).is_error())
        RETURN_ERROR_AS_FALSE();
    json += "}";
    RETURN_SUCCESS_IF(true);
}

success_is_true dependencies(sqlite3 *db, const SqlChange &job)
{
    if (scalar(db, R"(SELECT count(*) FROM main.sqlite_schema WHERE type IN ('view','trigger'))") != 0 ||
        scalar(db, R"(SELECT count(*) FROM main.sqlite_schema s, pragma_table_xinfo(s.name,'main') c
        WHERE s.type='table' AND c.hidden)") != 0 ||
        scalar(db, R"(SELECT count(*) FROM main.sqlite_schema s, pragma_index_list(s.name,'main') i,
        pragma_index_xinfo(i.name,'main') k WHERE s.type='table' AND (i.partial OR k.cid=-2))") != 0)
        RETURN_ERROR_AS_FALSE();
    if (job.object == "createTable")
        RETURN_SUCCESS_IF(true);
    auto table = prepare(db, "SELECT 1 FROM main.sqlite_schema WHERE type='table' AND name=?1");
    if (!table || sqlite3_bind_text(table.get(), 1, job.table.c_str(), -1, SQLITE_STATIC) ||
        sqlite3_step(table.get()) != SQLITE_ROW)
        RETURN_ERROR_AS_FALSE();
    if (job.object == "dropIndex")
    {
        auto index = prepare(db, "SELECT 1 FROM main.sqlite_schema WHERE type='index' AND name=?1 AND tbl_name=?2 AND sql IS NOT NULL");
        if (!index || sqlite3_bind_text(index.get(), 1, job.target.c_str(), -1, SQLITE_STATIC) ||
            sqlite3_bind_text(index.get(), 2, job.table.c_str(), -1, SQLITE_STATIC) ||
            sqlite3_step(index.get()) != SQLITE_ROW)
            RETURN_ERROR_AS_FALSE();
    }
    if (job.object == "dropTable" || job.object == "dropColumn" || job.object == "dropIndex" ||
        job.object == "renameTable" || job.object == "renameColumn")
    {
        auto refs = prepare(db, R"(SELECT 1 FROM main.sqlite_schema s, pragma_foreign_key_list(s.name,'main') f
            WHERE s.type='table' AND (s.name=?1 OR f."table"=?1 COLLATE NOCASE))");
        if (!refs || sqlite3_bind_text(refs.get(), 1, job.table.c_str(), -1, SQLITE_STATIC) ||
            sqlite3_step(refs.get()) != SQLITE_DONE)
            RETURN_ERROR_AS_FALSE();
    }
    if (job.object == "dropColumn")
    {
        // SQLite can silently remove a column-local CHECK with its column.
        auto checks = prepare(db, "SELECT 1 FROM main.sqlite_schema WHERE name=?1 AND instr(lower(sql),'check')");
        if (!checks || sqlite3_bind_text(checks.get(), 1, job.table.c_str(), -1, SQLITE_STATIC) ||
            sqlite3_step(checks.get()) != SQLITE_DONE)
            RETURN_ERROR_AS_FALSE();
    }
    if (job.object == "dropTable")
    {
        auto indexes = prepare(db, "SELECT 1 FROM main.sqlite_schema WHERE type='index' AND tbl_name=?1 AND sql IS NOT NULL");
        if (!indexes || sqlite3_bind_text(indexes.get(), 1, job.table.c_str(), -1, SQLITE_STATIC) ||
            sqlite3_step(indexes.get()) != SQLITE_DONE)
            RETURN_ERROR_AS_FALSE();
    }
    RETURN_SUCCESS_IF(true);
}
}

void Schema::run(const SqlSettings &settings, const SqlChange &job, SqlOutcome &out,
                 Stage stage, std::string &stamp)
{
    namespace fs = std::filesystem;
    const auto path = fs::path(settings.root) / ("fuji-" + job.name + ".db");
    const bool inspect = stage == Stage::Inspect;
    const bool apply = stage == Stage::Apply;
    out.state = "unavailable";
    std::error_code ec;
    auto bytes = fs::file_size(path, ec);
    if (ec || settings.identity(job.name) != job.identity)
        return;
    if (bytes > (inspect ? 8388608u : 1048576u))
    {
        out.state = "limit";
        return;
    }
    sqlite3 *db = nullptr;
    int flags = apply ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    int rc = sqlite3_open_v2(path.c_str(), &db, flags | SQLITE_OPEN_NOFOLLOW, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> owner(db, sqlite3_close_v2);
    if (rc != SQLITE_OK)
        return;
    Budget budget;
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 65536);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 16384);
    sqlite3_limit(db, SQLITE_LIMIT_COLUMN, 128);
    sqlite3_limit(db, SQLITE_LIMIT_EXPR_DEPTH, 32);
    sqlite3_limit(db, SQLITE_LIMIT_ATTACHED, 0);
    sqlite3_progress_handler(db, 100, progress, &budget);
    auto exec = [&](const char *sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr); };
    if (sqlite3_db_config(db, SQLITE_DBCONFIG_DQS_DDL, 0, nullptr) ||
        sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) ||
        sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) ||
        sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, nullptr) ||
        exec("PRAGMA cache_size=-128;PRAGMA temp_store=MEMORY") ||
        (apply && (scalar(db, "PRAGMA page_size") > 16384 || scalar(db, "PRAGMA max_page_count=512") != 512)) ||
        exec(apply ? "BEGIN IMMEDIATE" : "BEGIN"))
        return;
    auto execute = [&] {
        int moved = 0;
        if (settings.identity(job.name) != job.identity ||
            sqlite3_file_control(db, "main", SQLITE_FCNTL_HAS_MOVED, &moved) || moved ||
            scalar(db, "PRAGMA application_id") != 0x46554a49)
            return;
        int version = scalar(db, "PRAGMA main.schema_version");
        if (version < 0 || (!inspect && (unsigned(version) != job.version || version == 2147483647)))
        {
            out.state = "stale";
            return;
        }
        // Ordinary tables and views take precedence over table-valued PRAGMAs.
        if (scalar(db, "SELECT count(*) FROM main.sqlite_schema WHERE lower(name) GLOB 'pragma_*'") != 0)
        {
            out.state = "unsupported";
            return;
        }
        if (scalar(db, "SELECT count(*) <= 128 FROM main.sqlite_schema") != 1)
        {
            out.state = "limit";
            return;
        }
        int virtuals = scalar(db, "SELECT count(*) FROM pragma_table_list WHERE schema='main' AND type IN ('virtual','shadow')");
        std::string detail;
        if (virtuals < 0 || describe(db, detail, version, !virtuals).is_error())
        {
            out.state = "limit";
            return;
        }
        if (inspect)
        {
            out.detail = std::make_shared<const std::string>(std::move(detail));
            out.state = "complete";
            return;
        }
        if (apply && stamp != detail)
        {
            out.state = "stale";
            return;
        }
        if (virtuals || dependencies(db, job).is_error())
        {
            out.state = "unsupported";
            return;
        }
        out.state = "invalid";
        if (sqlite3_set_authorizer(db, authorize, nullptr))
            return;
        auto stmt = prepare(db, job.ddl.c_str());
        if (!stmt || sqlite3_stmt_readonly(stmt.get()))
            return;
        if (!apply)
        {
            stamp = std::move(detail);
            out.detail = std::make_shared<const std::string>(job.ddl);
            out.state = "preview";
            return;
        }
        out.state = "failed";
        rc = sqlite3_step(stmt.get());
        stmt.reset();
        sqlite3_set_authorizer(db, nullptr, nullptr);
        if (rc != SQLITE_DONE)
            return;
        if (job.object == "createTable")
        {
            // Resolve parent keys even for an empty child. Never step this statement.
            auto insert = sqlite3_mprintf("INSERT INTO main.\"%w\" DEFAULT VALUES", job.table.c_str());
            if (!insert)
                return;
            auto validate = prepare(db, insert);
            sqlite3_free(insert);
            if (!validate)
                return;
        }
        std::string updated;
        if (scalar(db, "SELECT count(*) <= 128 FROM main.sqlite_schema") != 1 ||
            describe(db, updated, version + 1, true).is_error())
        {
            out.state = "limit";
            return;
        }
        auto foreign = prepare(db, "PRAGMA main.foreign_key_check");
        if (!foreign || sqlite3_step(foreign.get()) != SQLITE_DONE ||
            scalar(db, "PRAGMA main.schema_version") != version + 1 ||
            settings.identity(job.name) != job.identity)
            return;
        if (Clock::now() >= budget.end)
        {
            out.state = "limit";
            return;
        }
        rc = exec("COMMIT");
        if (rc == SQLITE_OK)
            out.state = "complete";
        else if (sqlite3_get_autocommit(db))
            out.state = "uncertain";
    };
    execute();
    sqlite3_progress_handler(db, 0, nullptr, nullptr);
    sqlite3_set_authorizer(db, nullptr, nullptr);
    if (!sqlite3_get_autocommit(db) && exec("ROLLBACK") != SQLITE_OK)
        out.state = "uncertain";
    else if (out.state != "uncertain" && (rc == SQLITE_INTERRUPT || rc == SQLITE_FULL))
        out.state = "limit";
}
