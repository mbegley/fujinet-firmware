#include "QuerySave.h"
#include "Persistence.h"
#include "QueryEdits.h"
#include <algorithm>

using namespace Persistence;

#ifdef __linux__
#include <sys/stat.h>
#include <fcntl.h>
#endif

namespace
{
// The database worker owns both clients. Only live snapshots keep a generation alive.
thread_local std::map<std::string, std::weak_ptr<const ResultSnapshot::Generation>> generations;
}

void QuerySave::captureGeneration(ResultSnapshot &result)
{
    std::erase_if(generations, [](const auto &entry) { return entry.second.expired(); });
    auto &token = generations[result.fileIdentity];
    result.generation = token.lock();
    if (!result.generation)
    {
        result.generation = std::make_shared<ResultSnapshot::Generation>();
        token = result.generation;
    }
}

void QuerySave::invalidateGeneration(const std::string &identity)
{
    generations.erase(identity);
}

bool QuerySave::currentGeneration(const ResultSnapshot &result)
{
    auto found = generations.find(result.fileIdentity);
    return result.generation && found != generations.end() && found->second.lock() == result.generation;
}

std::string QuerySave::identity(sqlite3 *db)
{
    const char *file = sqlite3_db_filename(db, "main");
    if (!file)
        return {};
#ifdef __linux__
    struct statx info{};
    if (statx(AT_FDCWD, file, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_BTIME, &info) ||
        !S_ISREG(info.stx_mode))
        return {};
    return std::to_string(info.stx_dev_major) + "-" + std::to_string(info.stx_dev_minor) + "-" +
           std::to_string(info.stx_ino) + "-" + std::to_string(info.stx_btime.tv_sec) + "-" +
           std::to_string(info.stx_btime.tv_nsec);
#else
    return file;
#endif
}

int QuerySave::schema(sqlite3 *db)
{
    auto stmt = prepare(db, "PRAGMA main.schema_version");
    return stmt && sqlite3_step(stmt.get()) == SQLITE_ROW ? sqlite3_column_int(stmt.get(), 0) : -1;
}

namespace
{
// Reject syntax where appending hidden columns could change the result shape.
std::string_view projection(std::string_view sql)
{
    if (sql.find_first_of("()[]\x60\"") != sql.npos || sql.find("--") != sql.npos ||
        sql.find("/*") != sql.npos || token(sql) != "select")
        return {};
    std::string_view suffix;
    while (!sql.empty())
    {
        auto before = sql;
        auto part = token(sql);
        if (part == "'" && suffix.empty())
            return {};
        if (part == "from")
        {
            if (!suffix.empty())
                return {};
            suffix = before;
        }
        if (part == "distinct" || part == "group" || part == "having" || part == "union" ||
            part == "select" || part == "intersect" || part == "except" || part == "window" ||
            part == "left" || part == "right" || part == "outer" || part == "cross" ||
            part == "natural" || part == "full")
            return {};
    }
    return suffix;
}

success_is_true ordinary(sqlite3 *db, Source &source)
{
    if (identify(db, source).is_error() || source.table.size() > 128 || source.alias.size() > 128 ||
        source.link.size() > 128 || source.key.size() > 128)
        RETURN_ERROR_AS_FALSE();
    auto table = prepare(db, "PRAGMA main.table_list(" + quotedName(source.table) + ")");
    if (!table || sqlite3_step(table.get()) != SQLITE_ROW || !sqlite3_column_text(table.get(), 2) ||
        std::strcmp(reinterpret_cast<const char *>(sqlite3_column_text(table.get(), 2)), "table"))
        RETURN_ERROR_AS_FALSE();
    auto info = prepare(db, "PRAGMA main.table_xinfo(" + quotedName(source.table) + ")");
    if (!info)
        RETURN_ERROR_AS_FALSE();
    int rc;
    while ((rc = sqlite3_step(info.get())) == SQLITE_ROW)
        if (sqlite3_column_int(info.get(), 6))
            RETURN_ERROR_AS_FALSE();
    RETURN_SUCCESS_IF(rc == SQLITE_DONE);
}
}

sqlite3_stmt *QuerySave::captureKeys(sqlite3 *db, sqlite3_stmt *original, ResultSnapshot &result, bool normalized)
{
    std::string_view sql(sqlite3_sql(original));
    std::string mask;
    if (normalized)
        mask = ReadQuery::normalizeSql(sql, ReadQuery::Spelling::SourceMask);
    auto suffix = projection(normalized ? std::string_view(mask) : sql);
    int columns = sqlite3_column_count(original);
    if (suffix.empty() || columns > static_cast<int>(QueryLimits::maxColumns))
        return nullptr;
    auto rest = suffix;
    token(rest);
    std::vector<Source> sources;
    int version = schema(db);
    if (version < 0 || readSources(db, rest, sources).is_error())
        return nullptr;
    std::string query(sql.substr(0, sql.size()-suffix.size()));
    for (auto &source : sources)
    {
        if (ordinary(db, source).is_error())
            return nullptr;
        query += "," + quotedName(source.alias) + "." + quotedName(source.key);
    }
    if (sources.size() == 2)
        for (const auto &source : sources)
            query += "," + quotedName(source.alias) + "." + quotedName(source.link);
    query += " ";
    query += sql.substr(sql.size()-suffix.size());
    // Hidden keys may push a comment-heavy read past the prepare limit.
    if (normalized && query.size() > 4096)
        query = ReadQuery::normalizeSql(query);
    auto stmt = prepare(db, query);
    unsigned hidden = sources.size() == 2 ? 4 : 1;
    if (!stmt || sqlite3_column_count(stmt.get()) != columns+static_cast<int>(hidden))
        return nullptr;
    for (int i = 0; i < columns; ++i)
    {
        const char *table = sqlite3_column_table_name(original, i);
        const char *field = sqlite3_column_origin_name(original, i);
        const char *database = sqlite3_column_database_name(original, i);
        result.owner[i] = 2;
        if (!table || !field || !database || sqlite3_stricmp(database, "main") || !identifier(field))
            continue;
        for (unsigned j = 0; j < sources.size(); ++j)
            if (!sqlite3_stricmp(table, sources[j].table.c_str()))
                result.owner[i] = j;
    }
    result.fields.resize(columns);
    for (int i = 0; i < columns; ++i)
        if (result.owner[i] < sources.size())
            result.fields[i] = sqlite3_column_origin_name(original, i);
    result.sources = std::move(sources);
    result.hidden = hidden;
    result.schemaVersion = version;
    result.fileIdentity = identity(db);
    captureGeneration(result);
    return stmt.release();
}

const char *QuerySave::reason(const ResultSnapshot &result, unsigned column)
{
    if (result.sources.empty())
        return "IDENTITY";
    auto owner = result.owner[column];
    if (owner >= result.sources.size())
        return "COMPUTED";
    const auto &source = result.sources[owner];
    const auto &name = result.fields[column];
    if (!sqlite3_stricmp(name.c_str(), "rowid") || !sqlite3_stricmp(name.c_str(), "_rowid_") ||
        !sqlite3_stricmp(name.c_str(), "oid") || !sqlite3_stricmp(name.c_str(), source.key.c_str()))
        return "PRIMARY_KEY";
    if (!sqlite3_stricmp(name.c_str(), source.link.c_str()))
        return "JOIN_KEY";
    for (unsigned i = 0; i < result.columns; ++i)
        if (i != column && result.owner[i] == owner && result.fields[i] == name)
            return "DUPLICATE";
    return nullptr;
}

void ReadQuery::Execution::report(unsigned row, unsigned column, const char *symbol, const char *message)
{
    ++detected;
    // Fixed ASCII reasons, each complete encoded record fits in 256 bytes.
    if (details.size() < 32)
        details.push_back({static_cast<uint16_t>(row), static_cast<uint16_t>(column), symbol, message});
    else
        truncated = true;
}

namespace
{
using Identity = std::pair<unsigned, int64_t>;
using Groups = std::map<Identity, Write>;

Identity identity(const ResultSnapshot &r, unsigned source, unsigned row)
{
    return {source, r.sources[source].keys[row-1]};
}

int plan(const ResultSnapshot &r, unsigned position, Groups &groups, ReadQuery::Execution &summary,
         size_t &budget)
{
    unsigned count = 0;
    for (const auto &[row, edit] : r.edits)
    {
        if (position && position != row)
            continue;
        ++count;
        for (unsigned i = 0; i < r.columns; ++i)
            if (r.changed(row, i))
                if (auto why = QuerySave::reason(r, i))
                    summary.report(row, i+1, why, "Field cannot be saved.");
    }
    if (!count)
    {
        summary.saved = 0;
        return SQLITE_OK;
    }
    if (r.sources.empty())
    {
        summary.validated = true;
        return SQLITE_MISMATCH;
    }
    for (const auto &[row, edit] : r.edits)
    {
        if (position && position != row)
            continue;
        size_t charge = 1024 + 128*r.columns + edit.saved.size()*2 + edit.pending.size();
        if (charge > budget)
            return SQLITE_TOOBIG;
        budget -= charge;
        std::array<ByteBuffer, 2> baseline;
        Bytes before(edit.saved), after(edit.pending);
        for (unsigned i = 0; i < r.columns; ++i)
        {
            auto old = take(before), next = take(after);
            unsigned owner = r.owner[i];
            if (owner >= r.sources.size())
                continue;
            auto &part = baseline[owner];
            part.insert(part.end(), old.begin(), old.end());
            if (!std::ranges::equal(old, next) && !QuerySave::reason(r, i))
                groups[identity(r, owner, row)].changes.try_emplace(i, next.begin(), next.end());
        }
        for (unsigned j = 0; j < r.sources.size(); ++j)
        {
            auto &write = groups[identity(r, j, row)];
            if (!write.baseline.empty() && write.baseline != baseline[j])
                summary.report(row, 0, "CONFLICT", "Inconsistent source baseline.");
            write.baseline = std::move(baseline[j]);
        }
    }
    // Unselected occurrences may contain an incompatible edit to a selected cell.
    for (const auto &[row, edit] : r.edits)
    {
        Bytes after(edit.pending);
        for (unsigned i = 0; i < r.columns; ++i)
        {
            auto next = take(after);
            if (r.owner[i] >= r.sources.size() || !r.changed(row,i))
                continue;
            auto it = groups.find(identity(r, r.owner[i], row));
            if (it == groups.end())
                continue;
            auto &changes = it->second.changes;
            if (changes.contains(i) && !std::ranges::equal(next, changes.at(i)))
                summary.report(row, i+1, "CONFLICT", "Different edits to one source field.");
        }
    }
    summary.validated = true;
    if (summary.detected)
        return SQLITE_MISMATCH;
    summary.saved = count;
    return SQLITE_OK;
}

int checkLinks(sqlite3 *db, const ResultSnapshot &r, unsigned position)
{
    if (r.sources.size() != 2)
        return SQLITE_OK;
    for (unsigned j = 0; j < 2; ++j)
    {
        const auto &s = r.sources[j];
        auto read = prepare(db, "SELECT "+quotedName(s.link)+" FROM main."+quotedName(s.table)+
                               " WHERE "+quotedName(s.key)+"=?");
        if (!read)
            return sqlite3_errcode(db);
        for (const auto &[row, edit] : r.edits)
        {
            if (position && position != row)
                continue;
            int rc = sqlite3_bind_int64(read.get(), 1, s.keys[row-1]);
            if (rc == SQLITE_OK)
                rc = sqlite3_step(read.get());
            if (rc != SQLITE_ROW)
                return rc == SQLITE_DONE ? SQLITE_NOTFOUND : rc;
            if (sqlite3_column_type(read.get(), 0) != SQLITE_INTEGER ||
                sqlite3_column_int64(read.get(), 0) != r.links[2*(row-1)+j])
                return SQLITE_NOTFOUND;
            sqlite3_reset(read.get());
        }
    }
    return SQLITE_OK;
}

int reconcile(const ResultSnapshot &r, ResultSnapshot &candidate, const Groups &groups,
              const ReadQuery::Renderer &render, unsigned current, ByteBuffer &publication,
              size_t budget, std::chrono::steady_clock::time_point deadline)
{
    for (unsigned row = 1; row <= r.count; ++row)
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return SQLITE_INTERRUPT;
        ByteBuffer previous, effective, saved, pending, encoded;
        if (r.readRow(row, previous).is_error() || r.effective(row, effective).is_error())
            return SQLITE_IOERR;
        std::array<Bytes, 2> fresh{}, original{};
        std::array<const Write *, 2> applied{};
        for (unsigned j = 0; j < r.sources.size(); ++j)
        {
            auto it = groups.find(identity(r, j, row));
            if (it != groups.end())
            {
                applied[j] = &it->second;
                fresh[j] = it->second.refreshed;
                original[j] = it->second.baseline;
            }
        }
        Bytes before(previous), after(effective);
        for (unsigned i = 0; i < r.columns; ++i)
        {
            auto old = take(before), next = take(after);
            unsigned j = r.owner[i];
            if (j < 2 && applied[j])
            {
                auto actual = take(fresh[j]);
                if (!std::ranges::equal(old, take(original[j])))
                    return SQLITE_NOTFOUND;
                if (applied[j]->changes.contains(i))
                    old = next = actual;
                else if (!std::ranges::equal(old, actual))
                    return SQLITE_NOTFOUND;
            }
            if (old.empty() || next.empty())
                return SQLITE_CORRUPT;
            saved.insert(saved.end(), old.begin(), old.end());
            pending.insert(pending.end(), next.begin(), next.end());
        }
        if (candidate.used+saved.size()+sizeof(long)+2 > budget ||
            saved.size() > ResultSnapshot::maxRow+3U*r.columns ||
            pending.size() > ResultSnapshot::maxRow+3U*r.columns)
            return SQLITE_TOOBIG;
        if (candidate.append(saved).is_error())
            return SQLITE_IOERR;
        if (saved != previous && render(saved, encoded) != SQLITE_OK)
            return SQLITE_TOOBIG;
        if (pending != effective)
        {
            encoded.clear();
            if (render(pending, encoded) != SQLITE_OK)
                return SQLITE_TOOBIG;
            if (row == current)
                publication.swap(encoded);
        }
        if (pending != saved)
        {
            candidate.editBytes += sizeof(decltype(r.edits)::value_type)+64+saved.size()+pending.size();
            if (candidate.editBytes > ResultSnapshot::editLimit-QueryEdits::scratch)
                return SQLITE_TOOBIG;
            candidate.edits[row] = {{saved.begin(),saved.end()}, {pending.begin(),pending.end()}};
        }
    }
    return candidate.flush().is_success() ? SQLITE_OK : SQLITE_IOERR;
}
}

int ReadQuery::save(uint16_t position, size_t budget, const Renderer &render, bool &changed)
{
    auto start = std::chrono::steady_clock::now();
    _execution = {};
    changed = false;
    if (!_save || _access != Access::Disposable || !_result || transaction() ||
        (position && position != _position))
        return SQLITE_AUTH;
    auto &result = *_result;
    Groups groups;
    int rc = plan(result, position, groups, _execution, budget);
    if (rc == SQLITE_OK && !_execution.saved.value_or(0))
    {
        _execution.micros = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now()-start).count();
        return SQLITE_OK;
    }
    if (rc == SQLITE_OK && budget < QueryEdits::scratch)
        rc = SQLITE_TOOBIG;
    if (rc == SQLITE_OK)
    {
        budget = std::min(budget-QueryEdits::scratch, QueryLimits::candidateBytes-result.metadataBytes);
        _persisting = _internal = true;
        _ticks = 0;
        _deadline = start + std::chrono::seconds(2);
        sqlite3_progress_handler(_connection, 100, progress, this);
        int variables = sqlite3_limit(_connection, SQLITE_LIMIT_VARIABLE_NUMBER, result.columns+1);
        auto execute = [&](const char *sql) {
            return sqlite3_exec(_connection, sql, nullptr, nullptr, nullptr);
        };
        rc = execute("BEGIN IMMEDIATE");
        int moved = 0;
        if (rc == SQLITE_OK && (sqlite3_file_control(_connection, "main", SQLITE_FCNTL_HAS_MOVED, &moved) != SQLITE_OK ||
            moved || !QuerySave::currentGeneration(result) || result.fileIdentity.empty() || QuerySave::identity(_connection) != result.fileIdentity ||
            QuerySave::schema(_connection) != result.schemaVersion))
            rc = SQLITE_SCHEMA;
        if (rc == SQLITE_OK)
            rc = checkLinks(_connection, result, position);
        for (auto &[id, write] : groups)
        {
            if (rc != SQLITE_OK)
                break;
            if (write.baseline.empty())
                continue;
            auto before = sqlite3_total_changes64(_connection);
            rc = persist(_connection, result, id.first, id.second, write, QuerySave::encode);
            if (rc == SQLITE_OK && sqlite3_total_changes64(_connection)-before != !write.changes.empty())
                rc = SQLITE_AUTH;
        }
        ResultSnapshot candidate;
        ByteBuffer publication;
        if (rc == SQLITE_OK)
            rc = reconcile(result, candidate, groups, render, _position, publication, budget, _deadline);
        if (rc == SQLITE_OK)
        {
            rc = execute("COMMIT");
            if (rc == SQLITE_OK)
            {
                result.replaceSpool(candidate);
                changed = !publication.empty();
                _row.swap(publication);
            }
            else if (!transaction() || rc == SQLITE_IOERR)
                _execution.uncertain = true;
        }
        sqlite3_progress_handler(_connection, 0, nullptr, nullptr);
        if (rc != SQLITE_OK && sqlite3_errcode(_connection) == rc)
            captureError(rc);
        if (transaction() && execute("ROLLBACK") != SQLITE_OK)
            _execution.uncertain = true;
        sqlite3_limit(_connection, SQLITE_LIMIT_VARIABLE_NUMBER, variables);
        _persisting = _internal = false;
    }
    if (rc != SQLITE_OK)
    {
        _execution.saved.reset();
        if (!_execution.detected)
        {
            _execution.validated = false;
            if (rc == SQLITE_NOTFOUND || rc == SQLITE_SCHEMA)
                _execution.report(0, 0, "CONFLICT", "Source or schema changed.");
            else if (rc == SQLITE_TOOBIG)
                _execution.report(0, 0, "QUOTA", "Save exceeds service limits.");
            else if (!_execution.engine)
                _execution.report(0, 0, "STORAGE", "Cannot prepare saved snapshot.");
        }
    }
    _execution.code = rc;
    _execution.micros = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-start).count();
    return rc;
}
