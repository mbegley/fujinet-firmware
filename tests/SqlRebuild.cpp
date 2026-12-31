#include "SqlRebuild.h"
#include "DatabaseCatalog.h"
#include "Schema.h"
#include <sqlite3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <sys/stat.h>

namespace SqlRebuild
{
thread_local std::string_view reserved;
namespace
{
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
std::mutex mutex;
Status published;
std::atomic<bool> cancelled;
}

Admission queue(const std::string &id)
{
    std::lock_guard lock(mutex);
    if (published.id == id)
        return Admission::Duplicate;
    if (published.phase != Phase::Idle && published.phase != Phase::Finished)
        return Admission::Busy;
    cancelled = false;
    published = {id, Phase::Queued};
    return Admission::Accepted;
}

Cancellation cancel(std::string_view id)
{
    std::lock_guard lock(mutex);
    if (id != published.id || published.phase == Phase::Idle)
        return Cancellation::Unknown;
    if (published.phase >= Phase::Committing)
        return Cancellation::TooLate;
    cancelled = true;
    return Cancellation::Requested;
}

Status status()
{
    std::lock_guard lock(mutex);
    return published;
}

void finish(const SqlOutcome &out)
{
    std::lock_guard lock(mutex);
    published.phase = Phase::Finished;
    published.outcome = out.state;
}

namespace
{
struct Work
{
    Clock::time_point slice = Clock::now(), end = slice + std::chrono::seconds(10);
    Status state = status();
    bool exhausted = false;
    bool stop()
    {
        auto now = Clock::now();
        exhausted |= state.instructions >= 2000000 || now >= end || now - slice >= std::chrono::milliseconds(25);
        return exhausted || cancelled.load();
    }
    void publish(Phase phase)
    {
        auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-slice);
        state.peakSliceUs = std::max(state.peakSliceUs, static_cast<unsigned>(elapsed.count()));
        state.phase = phase;
        std::lock_guard lock(mutex);
        published = state;
    }
};

int progress(void *context)
{
    auto &work = *static_cast<Work *>(context);
    work.state.instructions += 100;
    return work.stop();
}

using Stmt = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
Stmt prepare(sqlite3 *db, const std::string &sql)
{
    sqlite3_stmt *stmt = nullptr;
    const char *tail = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, &tail) != SQLITE_OK || !tail || *tail)
    {
        sqlite3_finalize(stmt);
        stmt = nullptr;
    }
    return Stmt(stmt, sqlite3_finalize);
}

std::string text(sqlite3_stmt *stmt, int i)
{
    const auto *p = sqlite3_column_text(stmt,i);
    return p ? std::string(reinterpret_cast<const char *>(p), sqlite3_column_bytes(stmt,i)) : "";
}

std::string scalar(sqlite3 *db, const std::string &sql)
{
    auto stmt = prepare(db,sql);
    if (!stmt || sqlite3_step(stmt.get()) != SQLITE_ROW)
        return {};
    auto value = text(stmt.get(),0);
    return sqlite3_step(stmt.get()) == SQLITE_DONE ? value : "";
}

std::string quote(const std::string &s)
{
    std::string result = "\"";
    for (char c : s)
    {
        if (c == '"')
            result += c;
        result += c;
    }
    return result + '"';
}

bool identifier(const std::string &s)
{
    return !s.empty() && s.size() <= 64 && Schema::validUtf8(s) &&
        sqlite3_strnicmp(s.c_str(),"sqlite_",7) && sqlite3_strnicmp(s.c_str(),"pragma_",7) &&
        std::none_of(s.begin(),s.end(),[](unsigned char c) { return c < 32 || c == 127; });
}

struct Column
{
    std::string name, type;
    bool required;
};

struct Definition
{
    std::vector<Column> columns;
    std::string key, index;
    std::string list = "rowid", parameters = "?";
    std::string ddl(const std::string &table, const std::string &target) const
    {
        std::string sql = "CREATE TABLE " + quote(table) + " (";
        for (const auto &column : columns)
        {
            sql += quote(column.name) + " " + column.type;
            if (column.required || column.name == target)
                sql += " NOT NULL";
            sql += ", ";
        }
        if (key.empty())
            sql.resize(sql.size()-2);
        else
            sql += "PRIMARY KEY (" + quote(key) + ")";
        return sql + ")";
    }
};

// Accept only byte-for-byte reproducible M10c definitions.
std::optional<Definition> inspect(sqlite3 *db, const SqlChange &job)
{
    if (!identifier(job.table) || !identifier(job.target) ||
        scalar(db,"SELECT count(*) FROM sqlite_schema WHERE type!='index'") != "1" ||
        scalar(db,"SELECT count(*) FROM sqlite_schema WHERE lower(name) GLOB 'pragma_*'") != "0")
        return {};
    auto original = scalar(db,"SELECT sql FROM sqlite_schema WHERE type='table'");
    if (!original.starts_with("CREATE TABLE " + quote(job.table) + " ("))
        return {};
    auto fields = prepare(db,"PRAGMA main.table_xinfo(" + quote(job.table) + ")");
    if (!fields)
        return {};
    Definition def;
    bool found = false;
    int rc;
    while ((rc = sqlite3_step(fields.get())) == SQLITE_ROW)
    {
        auto p = fields.get();
        auto name = text(p,1), type = text(p,2);
        if (!identifier(name) || !sqlite3_stricmp(name.c_str(),"rowid") || def.columns.size() >= 8 ||
            (type!="TEXT" && type!="INTEGER" && type!="BLOB" && type!="REAL" && type!="NUMERIC") ||
            sqlite3_column_int(p,6) || sqlite3_column_type(p,4)!=SQLITE_NULL)
            return {};
        bool required = sqlite3_column_int(p,3);
        if (sqlite3_column_int(p,5))
        {
            if (type!="INTEGER" || !def.key.empty() || name==job.target)
                return {};
            def.key = name;
        }
        found |= name == job.target && !required;
        def.columns.push_back({name,type,required});
        def.list += "," + quote(name);
        def.parameters += ",?";
    }
    if (rc!=SQLITE_DONE || !found || def.ddl(job.table,{})!=original)
        return {};
    auto indexes = scalar(db,"SELECT count(*) FROM sqlite_schema WHERE type='index'");
    if (indexes=="0")
        return def;
    if (indexes!="1")
        return {};
    auto name = scalar(db,"SELECT name FROM sqlite_schema WHERE type='index'");
    auto index = scalar(db,"SELECT sql FROM sqlite_schema WHERE type='index'");
    if (!identifier(name))
        return {};
    for (const auto &col : def.columns)
        for (const char *prefix : {"CREATE INDEX ","CREATE UNIQUE INDEX "})
            for (const char *order : {" ASC)"," DESC)"})
                if (index == prefix + quote(name) + " ON " + quote(job.table) + " (" + quote(col.name) + order)
                {
                    def.index = index;
                    return def;
                }
    return {};
}

enum class Comparison { Equal, Different };
Comparison compare(sqlite3_stmt *a, sqlite3_stmt *b)
{
    if (sqlite3_column_count(a) != sqlite3_column_count(b))
        return Comparison::Different;
    for (int i=0; i<sqlite3_column_count(a); ++i)
    {
        int type = sqlite3_column_type(a,i);
        if (type!=sqlite3_column_type(b,i))
            return Comparison::Different;
        if (type==SQLITE_INTEGER && sqlite3_column_int64(a,i)!=sqlite3_column_int64(b,i))
            return Comparison::Different;
        if (type==SQLITE_FLOAT)
        {
            auto x = sqlite3_column_double(a,i), y = sqlite3_column_double(b,i);
            if (std::memcmp(&x,&y,sizeof(x)))
                return Comparison::Different;
        }
        if (type==SQLITE_TEXT || type==SQLITE_BLOB)
        {
            auto x = sqlite3_column_blob(a,i), y = sqlite3_column_blob(b,i);
            int bytes = sqlite3_column_bytes(a,i);
            if (bytes!=sqlite3_column_bytes(b,i) || (bytes && (!x || !y || std::memcmp(x,y,bytes))))
                return Comparison::Different;
        }
    }
    return Comparison::Equal;
}

int copy(sqlite3 *db, const Definition &def, const std::string &source, const std::string &dest,
         Work &work, const Yield &yield)
{
    auto select = [&](const std::string &name) {
        return prepare(db,"SELECT " + def.list + " FROM " + quote(name) + " ORDER BY rowid");
    };
    auto input = select(source);
    auto insert = prepare(db,"INSERT INTO " + quote(dest) + " (" + def.list + ") VALUES (" + def.parameters + ")");
    if (!input || !insert)
        return SQLITE_ERROR;
    auto batch = [&]() {
        if (work.stop())
            return SQLITE_INTERRUPT;
        work.publish(Phase::Copying);
        yield();
        work.slice = Clock::now();
        return work.stop() ? SQLITE_INTERRUPT : SQLITE_OK;
    };
    int rc;
    while ((rc = sqlite3_step(input.get())) == SQLITE_ROW)
    {
        if (work.state.rows >= (def.index.empty() ? 4096u : 512u))
            return SQLITE_TOOBIG;
        unsigned bytes = 0;
        for (int i=0; i<sqlite3_column_count(input.get()); ++i)
        {
            int type = sqlite3_column_type(input.get(),i);
            bytes += type==SQLITE_NULL ? 0 : type==SQLITE_BLOB || type==SQLITE_TEXT ?
                     sqlite3_column_bytes(input.get(),i) : 8;
            if (bytes>4096)
                return SQLITE_TOOBIG;
            rc = sqlite3_bind_value(insert.get(),i+1,sqlite3_column_value(input.get(),i));
            if (rc!=SQLITE_OK)
                return rc;
        }
        rc = sqlite3_step(insert.get());
        if (rc!=SQLITE_DONE)
            return rc;
        if (sqlite3_reset(insert.get())!=SQLITE_OK)
            return SQLITE_ERROR;
        work.state.bytes += bytes;
        if (++work.state.rows%16==0 && batch()!=SQLITE_OK)
            return SQLITE_INTERRUPT;
    }
    if (rc!=SQLITE_DONE)
        return rc;
    insert.reset();
    input = select(source);
    auto output = select(dest);
    if (!input || !output)
        return SQLITE_ERROR;
    unsigned verified = 0;
    while ((rc = sqlite3_step(input.get())) == SQLITE_ROW)
    {
        if (sqlite3_step(output.get())!=SQLITE_ROW || compare(input.get(),output.get())!=Comparison::Equal)
            return SQLITE_MISMATCH;
        if (++verified%16==0 && batch()!=SQLITE_OK)
            return SQLITE_INTERRUPT;
    }
    return rc==SQLITE_DONE && sqlite3_step(output.get())==SQLITE_DONE && verified==work.state.rows ?
           SQLITE_OK : SQLITE_ERROR;
}
}

void run(const SqlSettings &settings, const SqlChange &job, SqlOutcome &out, const Yield &yield)
{
    Work work;
    work.publish(Phase::Preparing);
    out.state = "unavailable";
    auto path = fs::path(settings.root)/("fuji-"+job.name+".db");
    std::error_code ec;
    struct stat info{};
    if (!DatabaseCatalog::valid(job.name) || job.identity.empty() || settings.identity(job.name)!=job.identity ||
        lstat(path.c_str(),&info) || !S_ISREG(info.st_mode) || info.st_nlink!=1 ||
        info.st_size<=0 || info.st_size>262144 || info.st_blocks*512 < info.st_size ||
        fs::space(path,ec).available < 8388608 || ec)
        return;
    // A local transaction may still own the rollback journal during conflict inspection.
    if (yield && (fs::exists(path.string()+"-journal",ec) || ec))
        return;
    for (auto suffix : {"-wal","-shm"})
        if (fs::exists(path.string()+suffix,ec) || ec)
            return;
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(path.c_str(),&db,(yield ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY) | SQLITE_OPEN_NOFOLLOW,nullptr);
    std::unique_ptr<sqlite3,decltype(&sqlite3_close_v2)> owner(db,sqlite3_close_v2);
    if (rc!=SQLITE_OK)
        return;
    auto exec = [&](const std::string &sql) { return sqlite3_exec(db,sql.c_str(),nullptr,nullptr,nullptr); };
    sqlite3_limit(db,SQLITE_LIMIT_LENGTH,8192);
    sqlite3_limit(db,SQLITE_LIMIT_SQL_LENGTH,8192);
    sqlite3_limit(db,SQLITE_LIMIT_COLUMN,16);
    sqlite3_limit(db,SQLITE_LIMIT_ATTACHED,0);
    sqlite3_progress_handler(db,100,progress,&work);
    auto stable = [&]() {
        int moved = 1;
        return settings.identity(job.name)==job.identity &&
               sqlite3_file_control(db,"main",SQLITE_FCNTL_HAS_MOVED,&moved)==SQLITE_OK && !moved;
    };
    if (sqlite3_db_config(db,SQLITE_DBCONFIG_DEFENSIVE,1,nullptr) ||
        sqlite3_db_config(db,SQLITE_DBCONFIG_DQS_DDL,0,nullptr) ||
        sqlite3_db_config(db,SQLITE_DBCONFIG_TRUSTED_SCHEMA,0,nullptr) ||
        sqlite3_db_config(db,SQLITE_DBCONFIG_ENABLE_FKEY,1,nullptr) ||
        exec("PRAGMA cache_size=-128; PRAGMA temp_store=MEMORY") ||
        scalar(db,"PRAGMA journal_mode")!="delete" || scalar(db,"PRAGMA page_size")!="4096" ||
        scalar(db,"PRAGMA encoding")!="UTF-8" || scalar(db,"PRAGMA max_page_count=256")!="256" ||
        exec(yield ? "BEGIN IMMEDIATE" : "BEGIN"))
        return;
    auto execute = [&]() {
        out.state = "stale";
        if (!stable() || scalar(db,"PRAGMA application_id")!="1179994697" ||
            job.version>2147483642 || scalar(db,"PRAGMA schema_version")!=std::to_string(job.version) ||
            scalar(db,"PRAGMA page_count")!=std::to_string(info.st_size/4096))
            return;
        out.state = "unsupported";
        auto def = inspect(db,job);
        if (!def)
            return;
        if (!yield)
        {
            out.state = "eligible";
            return;
        }
        auto scratch = "fn_copy_" + scalar(db,"SELECT hex(randomblob(8))");
        if (scratch.size()!=24 || scalar(db,"SELECT count(*) FROM sqlite_schema WHERE name='"+scratch+"' COLLATE NOCASE")!="0")
            return;
        out.state = "failed";
        work.publish(Phase::Copying);
        yield();
        work.slice = Clock::now();
        if (work.stop() || (rc=exec(def->ddl(scratch,job.target)))!=SQLITE_OK)
            return;
        rc = copy(db,*def,job.table,scratch,work,yield);
        if (rc!=SQLITE_OK || work.stop())
            return;
        work.publish(Phase::Replacing);
        if ((rc=exec("DROP TABLE "+quote(job.table))) ||
            (rc=exec("ALTER TABLE "+quote(scratch)+" RENAME TO "+quote(job.table))) ||
            (!def->index.empty() && (rc=exec(def->index))))
            return;
        if (scalar(db,"SELECT sql FROM sqlite_schema WHERE type='table'")!=def->ddl(job.table,job.target) ||
            (!def->index.empty() && scalar(db,"SELECT sql FROM sqlite_schema WHERE type='index'")!=def->index) ||
            scalar(db,"PRAGMA schema_version")!=std::to_string(job.version+(def->index.empty()?3:4)) ||
            scalar(db,"PRAGMA integrity_check(1)")!="ok" || !stable() || work.stop())
            return;
        int cache = 0, high = 0;
        if (sqlite3_db_status(db,SQLITE_DBSTATUS_CACHE_USED,&cache,&high,0)==SQLITE_OK)
            work.state.cacheBytes = cache;
        work.publish(Phase::Replacing);
        yield();
        work.slice = Clock::now();
        if (!stable() || work.stop())
            return;
        {
            std::lock_guard lock(mutex);
            if (cancelled)
                return;
            published.phase = Phase::Committing;
        }
        sqlite3_progress_handler(db,0,nullptr,nullptr);
        auto commit = Clock::now();
        rc = exec("COMMIT");
        work.state.commitUs = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-commit).count();
        work.slice = Clock::now();
        if (rc==SQLITE_OK)
            out.state = "complete";
        else if (sqlite3_get_autocommit(db))
            out.state = "uncertain";
    };
    execute();
    sqlite3_progress_handler(db,0,nullptr,nullptr);

    if (!sqlite3_get_autocommit(db) && exec("ROLLBACK")!=SQLITE_OK)
        out.state = "uncertain";
    if (out.state!="uncertain" && out.state!="complete")
    {
        if (cancelled)
            out.state = "cancelled";
        else if (work.exhausted || rc==SQLITE_FULL || rc==SQLITE_TOOBIG)
            out.state = "limit";
        else if (rc==SQLITE_CONSTRAINT)
            out.state = "constraint";
    }
    work.publish(status().phase);
}
}
