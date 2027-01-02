#include "ConsoleSession.h"
#include "ResultSnapshot.h"
#include "Persistence.h"
#include "QuerySave.h"
#include <algorithm>

using namespace Persistence;

namespace
{
constexpr int conflictingEdits = -1;
// Recognize only direct projections. SQLite resolves the actual column origins.
std::string projectionEnd(std::string_view &rest)
{
    if (token(rest) != "select")
        return {};
    for (;;)
    {
        auto field = token(rest);
        if (field == "distinct" || field == "all" || (field != "*" && !identifier(field)))
            return {};
        auto after = rest;
        auto next = token(rest);
        if (next == ".")
        {
            field = token(rest);
            if (field != "*" && !identifier(field))
                return {};
            after = rest;
            next = token(rest);
        }
        if (next == "as")
        {
            if (!identifier(token(rest)))
                return {};
            after = rest;
            next = token(rest);
        }
        if (next == "from")
            return std::string(after);
        if (next != ",")
            return {};
    }
}

using Source = ResultSnapshot::Source;


}

int ConsoleSession::schemaVersion()
{
    _readingSchema = true;
    int version = QuerySave::schema(_db);
    _readingSchema = false;
    return version;
}

sqlite3_stmt *ConsoleSession::withKey(sqlite3_stmt *stmt, ResultSnapshot &r, Bytes params)
{
    std::string_view sql(sqlite3_sql(stmt)), rest = sql;
    auto suffix = projectionEnd(rest);
    std::vector<Source> sources;
    if (suffix.empty() || readSources(_db, rest, sources).is_error())
        return nullptr;
    std::string extended(sql.substr(0, sql.size() - suffix.size()));
    for (auto &source : sources)
    {
        if (identify(_db, source).is_error())
            return nullptr;
        extended += "," + quotedName(source.alias) + "." + quotedName(source.key);
    }
    for (int i = 0; i < r.columns; ++i)
    {
        const char *table = sqlite3_column_table_name(stmt, i);
        const char *column = sqlite3_column_origin_name(stmt, i);
        const char *schema = sqlite3_column_database_name(stmt, i);
        if (!schema || sqlite3_stricmp(schema, "main") || !table || !column || !identifier(column))
            return nullptr;
        unsigned owner = sqlite3_stricmp(table, sources[0].table.c_str()) ? 1 : 0;
        if (owner >= sources.size() || sqlite3_stricmp(table, sources[owner].table.c_str()))
            return nullptr;
        for (int j = 0; j < i; ++j)
            if (r.owner[j] == owner && r.fields[j] == column)
                return nullptr;
        r.owner[i] = owner;
        r.fields.emplace_back(column);
    }
    extended += " " + suffix;
    auto keyed = prepare(_db, extended);
    if (!keyed || sqlite3_column_count(keyed.get()) != static_cast<int>(r.columns + sources.size()) ||
        bind(keyed.get(), params) != SQLITE_OK)
        return nullptr;
    r.schemaVersion = schemaVersion();
    r.transactional = !sqlite3_get_autocommit(_db);
    r.fileIdentity = QuerySave::identity(_db);
    QuerySave::captureGeneration(r);
    r.sources = std::move(sources);
    return keyed.release();
}

void ConsoleSession::edit(ResultSnapshot &r, uint16_t position, Bytes fields)
{
    if (!position || position > r.count || fields.empty() || fields[0] > 1)
        return fail(Error::Object, "Invalid edit position");
    bool move = fields[0];
    fields = fields.subspan(1);
    std::array<Bytes, 16> changes{};
    while (!fields.empty())
    {
        unsigned i = fields[0];
        fields = fields.subspan(1);
        auto value = take(fields);
        if (i >= r.columns || !changes[i].empty() || value.empty() || bindValue(nullptr, 0, value) != SQLITE_OK)
            return fail(Error::Request, "Invalid or repeated field");
        if (!r.sources.empty())
        {
            const auto &source = r.sources[r.owner[i]];
            if (r.fields[i] == source.key)
                return fail(Error::Object, "Primary key is fixed");
            if (!sqlite3_stricmp(r.fields[i].c_str(), source.link.c_str()))
                return fail(Error::Object, "Join column is fixed");
        }
        changes[i] = value;
    }
    auto it = r.edits.find(position);
    ByteBuffer original, pending;
    if (it == r.edits.end() || it->second.saved.empty())
    {
        if (r.readRow(position, original).is_error())
            return fail(Error::Storage, "Cannot read snapshot");
    }
    else
        original = it->second.saved;
    Bytes row(original);
    size_t used = r.editBytes;
    if (it != r.edits.end() && !it->second.pending.empty())
    {
        row = it->second.pending;
        used -= row.size();
    }
    for (unsigned i = 0; i < r.columns; ++i)
    {
        auto part = take(row);
        if (part.empty())
            return fail(Error::Storage, "Invalid row");
        if (!changes[i].empty())
            part = changes[i];
        pending.insert(pending.end(), part.begin(), part.end());
    }
    if (pending == original)
        pending.clear();
    if (pending.size() > ResultSnapshot::maxRow || used + pending.size() > ResultSnapshot::editLimit)
        return fail(Error::Quota, "Edit buffer full");
    r.editBytes = used + pending.size();
    if (pending.empty() && (it == r.edits.end() || it->second.saved.empty()))
        r.edits.erase(position);
    else
        r.edits[position].pending = std::move(pending);
    if (move)
        r.index = position;
    describe(r);
}

namespace
{
using Identity = std::pair<unsigned, int64_t>;

Identity identity(const ResultSnapshot &r, unsigned source, uint16_t position)
{
    return {source, r.sources[source].keys[position - 1]};
}

int baselineRow(ResultSnapshot &r, uint16_t position, ByteBuffer &row)
{
    auto it = r.edits.find(position);
    if (it != r.edits.end() && !it->second.saved.empty())
        row = it->second.saved;
    else if (r.readRow(position, row).is_error())
        return SQLITE_IOERR;
    return SQLITE_OK;
}

Statement linkCheck(sqlite3 *db, const ResultSnapshot &r)
{
    const auto &a = r.sources[0];
    const auto &b = r.sources[1];
    return prepare(db, "SELECT 1 FROM main." + quotedName(a.table) + " a JOIN main." +
        quotedName(b.table) + " b ON a." + quotedName(a.link) + "=b." + quotedName(b.link) +
        " WHERE a." + quotedName(a.key) + "=? AND b." + quotedName(b.key) + "=?");
}
}

int ConsoleSession::saveRows(ResultSnapshot &r, uint16_t position,
                             std::map<uint16_t, ResultSnapshot::Edit> &staged,
                             size_t &bytes, uint16_t &count)
{
    std::map<Identity, Write> writes;
    Statement link(nullptr, sqlite3_finalize);
    if (r.sources.size() == 2)
    {
        link = linkCheck(_db, r);
        if (!link)
            return sqlite3_errcode(_db);
    }
    for (const auto &[index, edit] : r.edits)
    {
        if (edit.pending.empty() || (position && position != index))
            continue;
        if (link)
        {
            sqlite3_bind_int64(link.get(), 1, r.sources[0].keys[index - 1]);
            sqlite3_bind_int64(link.get(), 2, r.sources[1].keys[index - 1]);
            int rc = sqlite3_step(link.get());
            if (rc != SQLITE_ROW)
                return rc == SQLITE_DONE ? SQLITE_NOTFOUND : rc;
            sqlite3_reset(link.get());
        }
        ByteBuffer baseline;
        if (baselineRow(r, index, baseline) != SQLITE_OK)
            return SQLITE_IOERR;
        Bytes old(baseline), pending(edit.pending);
        std::array<ByteBuffer, 2> parts;
        std::array<Write *, 2> dirty{};
        for (unsigned i = 0; i < r.columns; ++i)
        {
            auto a = take(old);
            auto b = take(pending);
            if (a.empty() || b.empty())
                return SQLITE_CORRUPT;
            unsigned owner = r.owner[i];
            parts[owner].insert(parts[owner].end(), a.begin(), a.end());
            if (std::equal(a.begin(), a.end(), b.begin(), b.end()))
                continue;
            auto &write = writes[identity(r, owner, index)];
            dirty[owner] = &write;
            auto [it, added] = write.changes.try_emplace(i, b.begin(), b.end());
            if (!added && !std::equal(b.begin(), b.end(), it->second.begin(), it->second.end()))
                return conflictingEdits;
        }
        for (unsigned i = 0; i < r.sources.size(); ++i)
            if (dirty[i])
                dirty[i]->baseline = std::move(parts[i]);
        ++count;
    }
    if (writes.empty())
        return SQLITE_OK;
    for (auto &[id, write] : writes)
    {
        if (_cancel || Clock::now() >= _deadline)
            return SQLITE_INTERRUPT;
        int rc = Persistence::persist(_db, r, id.first, id.second, write, encode);
        if (rc != SQLITE_OK)
            return rc;
    }

    // Refresh every occurrence of a saved source row, retaining unrelated pending fields.
    for (uint16_t index = 1; index <= r.count; ++index)
    {
        std::array<Write *, 2> applied{};
        std::array<Bytes, 2> fresh{};
        for (unsigned i = 0; i < r.sources.size(); ++i)
        {
            auto it = writes.find(identity(r, i, index));
            if (it != writes.end())
            {
                applied[i] = &it->second;
                fresh[i] = it->second.refreshed;
            }
        }
        if (!applied[0] && !applied[1])
            continue;
        ByteBuffer baseline;
        if (baselineRow(r, index, baseline) != SQLITE_OK)
            return SQLITE_IOERR;
        Bytes old(baseline), pending(baseline);
        auto it = r.edits.find(index);
        if (it != r.edits.end())
        {
            bytes -= it->second.saved.size() + it->second.pending.size();
            if (!it->second.pending.empty())
                pending = it->second.pending;
        }
        auto &row = staged[index];
        for (unsigned i = 0; i < r.columns; ++i)
        {
            unsigned owner = r.owner[i];
            auto a = take(old);
            auto b = take(pending);
            auto value = applied[owner] ? take(fresh[owner]) : a;
            if (a.empty() || b.empty() || value.empty())
                return SQLITE_CORRUPT;
            if (std::equal(a.begin(), a.end(), b.begin(), b.end()))
                b = value;
            else if (applied[owner] && applied[owner]->changes.contains(i))
            {
                const auto &change = applied[owner]->changes.at(i);
                if (!std::equal(b.begin(), b.end(), change.begin(), change.end()))
                    return conflictingEdits;
                b = value;
            }
            row.saved.insert(row.saved.end(), value.begin(), value.end());
            row.pending.insert(row.pending.end(), b.begin(), b.end());
        }
        if (row.pending == row.saved)
            row.pending = {};
        bytes += row.saved.size() + row.pending.size();
        if (bytes > ResultSnapshot::editLimit || row.saved.size() > ResultSnapshot::maxRow ||
            row.pending.size() > ResultSnapshot::maxRow)
            return SQLITE_TOOBIG;
        if (_cancel || Clock::now() >= _deadline)
            return SQLITE_INTERRUPT;
    }
    return SQLITE_OK;
}

void ConsoleSession::save(ResultSnapshot &r, uint16_t position)
{
    if (_access != Access::Disposable)
        return fail(Error::Request, "Database is read only");
    if (r.database != _database || !_db)
        return fail(Error::Object, "Select original database");
    if (r.sources.empty())
        return fail(Error::Object, "Need simple table or keyed join");
    if (position > r.count)
        return fail(Error::Object, "Index out of range");
    if (!sqlite3_get_autocommit(_db))
        return fail(Error::Request, "Finish transaction first");

    std::map<uint16_t, ResultSnapshot::Edit> staged;
    size_t bytes = r.editBytes;
    uint16_t count = 0;
    if (std::none_of(r.edits.begin(), r.edits.end(), [position](const auto &entry) {
            return (!position || entry.first == position) && !entry.second.pending.empty();
        }))
    {
        _output.assign(2, 0);
        return;
    }
    int rc = sqlite3_exec(_db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK)
        return sqlError(rc);
    int moved = 0;
    if (r.schemaVersion < 0 || !QuerySave::currentGeneration(r) || r.fileIdentity.empty() || QuerySave::identity(_db) != r.fileIdentity ||
        sqlite3_file_control(_db, "main", SQLITE_FCNTL_HAS_MOVED, &moved) != SQLITE_OK ||
        moved || schemaVersion() != r.schemaVersion)
        rc = SQLITE_SCHEMA;
    else
        rc = saveRows(r, position, staged, bytes, count);
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(_db, "COMMIT", nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK)
    {
        if (rc == SQLITE_SCHEMA)
            fail(Error::Object, "Database or schema changed. Requery");
        else if (rc == SQLITE_NOTFOUND)
            fail(Error::Object, "Row changed or missing. Requery");
        else if (rc == conflictingEdits)
            fail(Error::Object, "Conflicting edits to shared field");
        else
            sqlError(rc);
        sqlite3_progress_handler(_db, 0, nullptr, nullptr);
        if (!sqlite3_get_autocommit(_db))
            sqlite3_exec(_db, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_progress_handler(_db, 100, progress, this);
        return;
    }
    for (auto &[index, row] : staged)
        r.edits[index] = std::move(row);
    r.editBytes = bytes;
    u16le_t saved{};
    saved = count;
    _output.assign(saved.bytes, saved.bytes + 2);
}
