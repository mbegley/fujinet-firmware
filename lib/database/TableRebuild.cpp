#include "TableRebuild.h"
#include "SqlConversion.h"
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

namespace TableRebuild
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
    const char *limit = "";
    bool stop()
    {
        auto now = Clock::now();
        if (!exhausted)
        {
            if (state.instructions >= 2000000)
                limit = "instructions";
            else if (now >= end)
                limit = "deadline";
            else if (now - slice >= std::chrono::milliseconds(25))
                limit = "slice";
            exhausted = *limit != 0;
        }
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

struct Definition
{
    std::string list = "rowid", parameters = "?";
    std::string index, indexKeys;
    bool uniqueIndex = false;
};

std::optional<Definition> inspect(sqlite3 *db, const SqlChange &job)
{
    if (!identifier(job.table) || job.fields.empty() ||
        scalar(db,"SELECT count(*)<=128 FROM sqlite_schema")!="1" ||
        scalar(db,"SELECT count(*) FROM sqlite_schema WHERE type IN ('view','trigger') OR lower(name) GLOB 'pragma_*'")!="0" ||
        scalar(db,"SELECT count(*) FROM pragma_table_list WHERE schema='main' AND type!='table'")!="0")
        return {};
    auto table = prepare(db,"SELECT sql FROM sqlite_schema WHERE type='table' AND name=?");
    if (!table || sqlite3_bind_text(table.get(),1,job.table.c_str(),-1,SQLITE_STATIC) ||
        sqlite3_step(table.get())!=SQLITE_ROW || text(table.get(),0)!=job.original)
        return {};
    auto refs = prepare(db,R"(SELECT 1 FROM sqlite_schema s, pragma_foreign_key_list(s.name,'main') f
        WHERE s.type='table' AND (s.name=?1 OR f."table"=?1 COLLATE NOCASE))");
    if (!refs || sqlite3_bind_text(refs.get(),1,job.table.c_str(),-1,SQLITE_STATIC) ||
        sqlite3_step(refs.get())!=SQLITE_DONE)
        return {};
    Definition def;
    for (const auto &field : job.fields)
    {
        def.list += "," + quote(field.name);
        def.parameters += ",?";
    }
    auto index = prepare(db,"SELECT name,sql FROM sqlite_schema WHERE type='index' AND tbl_name=? AND sql IS NOT NULL");
    if (!index || sqlite3_bind_text(index.get(),1,job.table.c_str(),-1,SQLITE_STATIC))
        return {};
    int rc = sqlite3_step(index.get());
    if (rc==SQLITE_DONE)
        return def;
    if (rc!=SQLITE_ROW)
        return {};
    auto name = text(index.get(),0);
    def.index = text(index.get(),1);
    if (!identifier(name) || sqlite3_step(index.get())!=SQLITE_DONE)
        return {};
    for (const auto &field : job.fields)
        for (bool unique : {false,true})
            for (const char *order : {" ASC)"," DESC)"})
            {
                auto keys = " (" + quote(field.name) + order;
                auto prefix = unique ? "CREATE UNIQUE INDEX " : "CREATE INDEX ";
                if (def.index == prefix + quote(name) + " ON " + quote(job.table) + keys)
                {
                    def.indexKeys = keys;
                    def.uniqueIndex = unique;
                    return def;
                }
            }
    return {};
}

int transfer(sqlite3 *db, const SqlChange &job, const Definition &def, const std::string &dest,
             Work &work, const Yield &yield, SqlOutcome::Validation &report)
{
    auto input = prepare(db,"SELECT "+def.list+" FROM main."+quote(job.table)+" ORDER BY rowid");
    auto insert = prepare(db,"INSERT INTO "+quote(dest)+" ("+def.list+") VALUES ("+def.parameters+")");
    auto read = prepare(db,"SELECT "+def.list+" FROM "+quote(dest)+" WHERE rowid=?");
    if (!input || !insert || !read)
        return SQLITE_ERROR;
    auto row = input.get();
    unsigned limit = def.index.empty() && !job.unique ? 4096 : 512;
    int rc;
    while ((rc=sqlite3_step(row))==SQLITE_ROW)
    {
        if (report.examined>=limit)
        {
            work.limit = def.index.empty() && !job.unique ? "rows" : "indexedRows";
            return SQLITE_TOOBIG;
        }
        auto key = sqlite3_column_int64(row,0);
        unsigned bytes = 8;
        bool invalid = false;
        auto reject = [&](int i,const char *reason) {
            invalid = true;
            ++report.counts[reason];
            if (report.failures.size()<20 &&
                (report.failures.empty() || report.failures.back().key!=std::to_string(key)))
                report.failures.push_back({std::to_string(key),i ? job.fields[i-1].name : job.table,
                    reason,i ? SqlConversion::preview(row,i) : ""});
        };
        sqlite3_reset(insert.get());
        if (sqlite3_bind_int64(insert.get(),1,key))
            return SQLITE_ERROR;
        for (int i=1; i<sqlite3_column_count(row); ++i)
        {
            const auto &field = job.fields[i-1];
            int type = sqlite3_column_type(row,i);
            bytes += type==SQLITE_NULL ? 0 : type==SQLITE_BLOB || type==SQLITE_TEXT ? sqlite3_column_bytes(row,i) : 8;
            if (bytes>4096)
            {
                work.limit = "rowBytes";
                return SQLITE_TOOBIG;
            }
            if (field.required && type==SQLITE_NULL)
                reject(i,"required");
            if (field.name==job.primary && (type!=SQLITE_INTEGER || sqlite3_column_int64(row,i)!=key))
                reject(i,"rowid");
            rc = SqlConversion::bind(row,i,insert.get(),i+1,field.conversion);
            if (rc==SQLITE_MISMATCH)
                reject(i,"conversion");
            else if (rc!=SQLITE_OK)
                return rc;
        }
        if (!invalid)
        {
            rc = sqlite3_step(insert.get());
            if (rc==SQLITE_CONSTRAINT)
            {
                int code = sqlite3_extended_errcode(db);
                reject(0,code==SQLITE_CONSTRAINT_UNIQUE ? "unique" :
                    code==SQLITE_CONSTRAINT_CHECK ? "check" : "constraint");
            }
            else if (rc!=SQLITE_DONE)
                return rc;
        }
        if (!invalid)
        {
            if (sqlite3_bind_int64(read.get(),1,key) || sqlite3_step(read.get())!=SQLITE_ROW)
                return SQLITE_MISMATCH;
            for (int i=1; i<sqlite3_column_count(row); ++i)
                if (SqlConversion::compare(row,i,read.get(),job.fields[i-1].conversion)==SqlConversion::Match::Different)
                    reject(i,"affinity");
            if (sqlite3_reset(read.get()))
                return SQLITE_ERROR;
        }
        report.invalid += invalid;
        ++report.examined;
        work.state.rows = report.examined;
        work.state.bytes += bytes;
        if (report.examined%16==0)
        {
            if (work.stop())
                return SQLITE_INTERRUPT;
            work.publish(job.action=="preview" ? Phase::Validating : Phase::Copying);
            yield();
            work.slice = Clock::now();
            if (work.stop())
                return SQLITE_INTERRUPT;
        }
    }
    if (rc!=SQLITE_DONE)
        return rc;
    report.complete = true;
    if (report.invalid)
        return SQLITE_CONSTRAINT;
    return scalar(db,"SELECT count(*) FROM "+quote(dest))==std::to_string(report.examined) ? SQLITE_OK : SQLITE_ERROR;
}
}

void run(const SqlSettings &settings, const SqlChange &job, SqlOutcome &out, const Yield &yield, std::string &stamp)
{
    const bool preview = job.action=="preview";
    const bool apply = yield && !preview;
    Work work;
    if (cancelled)
    {
        out.state = "cancelled";
        return;
    }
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
    if (apply && (fs::exists(path.string()+"-journal",ec) || ec))
        return;
    for (auto suffix : {"-wal","-shm"})
        if (fs::exists(path.string()+suffix,ec) || ec)
            return;
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(path.c_str(),&db,(apply ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY) | SQLITE_OPEN_NOFOLLOW,nullptr);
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
        exec(apply ? "BEGIN IMMEDIATE" : "BEGIN"))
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
        auto fingerprint = scalar(db,R"(SELECT json_group_array(json_array(type,name,tbl_name,sql))
            FROM (SELECT * FROM sqlite_schema ORDER BY type,name))");
        if (fingerprint.empty())
            return;
        if (!preview && stamp!=fingerprint)
        {
            out.state = "stale";
            return;
        }
        if (!yield)
        {
            out.state = "eligible";
            return;
        }
        auto scratch = "fn_copy_" + scalar(db,"SELECT hex(randomblob(8))");
        if (scratch.size()!=24 || scalar(db,"SELECT count(*) FROM sqlite_schema WHERE name='"+scratch+"' COLLATE NOCASE")!="0")
            return;
        out.state = "failed";
        auto report = std::make_shared<SqlOutcome::Validation>();
        report->source = info.st_size;
        out.validation = report;
        work.publish(preview ? Phase::Validating : Phase::Copying);
        yield();
        work.slice = Clock::now();
        auto ddl = std::string(preview ? "CREATE TEMP TABLE " : "CREATE TABLE ") + quote(scratch) +
            job.ddl.substr(std::string("CREATE TABLE ").size()+quote(job.table).size());
        if (work.stop() || (rc=exec(ddl))!=SQLITE_OK)
            return;
        if (preview && scalar(db,"PRAGMA temp.max_page_count=256")!="256")
            return;
        if (preview && def->uniqueIndex &&
            (rc=exec("CREATE UNIQUE INDEX temp."+quote(scratch+"_idx")+" ON "+quote(scratch)+def->indexKeys)))
            return;
        rc = transfer(db,job,*def,scratch,work,yield,*report);
        if (rc!=SQLITE_OK || work.stop())
            return;
        if (preview)
        {
            if (!stable())
                return;
            stamp = std::move(fingerprint);
            out.state = "preview";
            out.detail = std::make_shared<const std::string>(job.ddl+
                (def->index.empty() ? "" : ";\n"+def->index));
            return;
        }
        work.publish(Phase::Replacing);
        if ((rc=exec("DROP TABLE "+quote(job.table))) ||
            (rc=exec("ALTER TABLE "+quote(scratch)+" RENAME TO "+quote(job.table))) ||
            (!def->index.empty() && (rc=exec(def->index))))
            return;
        auto expected = job;
        expected.original = job.ddl;
        auto actual = inspect(db,expected);
        if (!actual || actual->index!=def->index ||
            scalar(db,"PRAGMA schema_version")!=std::to_string(job.version+(def->index.empty()?3:4)) ||
            scalar(db,"PRAGMA integrity_check(1)")!="ok" || !stable() || work.stop())
            return;
        auto foreign = prepare(db,"PRAGMA main.foreign_key_check");
        if (!foreign || sqlite3_step(foreign.get())!=SQLITE_DONE)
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
        {
            out.state = "limit";
            out.reason = *work.limit ? work.limit : rc==SQLITE_FULL ? "space" : "length";
        }
        else if (rc==SQLITE_CONSTRAINT)
            out.state = "constraint";
    }
    work.publish(status().phase);
}
}
