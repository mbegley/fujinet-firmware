#include "Persistence.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cctype>

namespace Persistence
{
Statement prepare(sqlite3 *db, const std::string &sql)
{
    sqlite3_stmt *stmt = nullptr;
    sqlite3_prepare_v3(db, sql.c_str(), -1, SQLITE_PREPARE_NO_VTAB, &stmt, nullptr);
    return Statement(stmt, sqlite3_finalize);
}

std::string token(std::string_view &s)
{
    while (!s.empty() && s.front() == ' ')
        s.remove_prefix(1);
    if (s.empty())
        return {};
    size_t n = 0;
    while (n < s.size() && (std::isalnum(static_cast<unsigned char>(s[n])) || s[n] == '_'))
        ++n;
    auto part = s.substr(0, n ? n : 1);
    s.remove_prefix(part.size());
    std::string value(part);
    for (char &c : value)
        c = std::tolower(static_cast<unsigned char>(c));
    return value;
}

bool identifier(std::string_view name)
{
    return !name.empty() && !std::isdigit(static_cast<unsigned char>(name.front())) &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == name.npos;
}

std::string quotedName(const std::string &s)
{
    return "\"" + s + "\"";
}

Bytes take(Bytes &input)
{
    if (input.size() < 3)
        return {};
    u16le_t size{};
    std::memcpy(&size, input.data() + 1, 2);
    if (size > input.size() - 3)
        return {};
    auto field = input.first(3 + size);
    input = input.subspan(field.size());
    return field;
}

template<typename T>
success_is_true number(const char *p, size_t n, T &value)
{
    auto parsed = std::from_chars(p, p + n, value);
    RETURN_SUCCESS_IF(parsed.ec == std::errc{} && parsed.ptr == p + n);
}

// A null statement validates a value before publishing an in-memory edit.
int bindValue(sqlite3_stmt *stmt, int index, Bytes value)
{
    const char *p = reinterpret_cast<const char *>(value.data() + 3);
    int n = value.size() - 3;
    int64_t integer;
    double real;
    switch (value[0])
    {
    case 'N':
        if (!n)
            return stmt ? sqlite3_bind_null(stmt, index) : SQLITE_OK;
        break;
    case 'T':
        return stmt ? sqlite3_bind_text(stmt, index, p, n, SQLITE_TRANSIENT) : SQLITE_OK;
    case 'I':
        if (number(p, n, integer).is_success())
            return stmt ? sqlite3_bind_int64(stmt, index, integer) : SQLITE_OK;
        break;
    case 'F':
        if (number(p, n, real).is_success() && std::isfinite(real))
            return stmt ? sqlite3_bind_double(stmt, index, real) : SQLITE_OK;
        break;
    }
    return SQLITE_MISMATCH;
}

std::string readSource(std::string_view &rest, Source &source)
{
    source.table = token(rest);
    source.alias = source.table;
    auto next = token(rest);
    if (next == "as")
    {
        source.alias = token(rest);
        next = token(rest);
    }
    else if (identifier(next) && next != "where" && next != "order" && next != "limit" &&
             next != "inner" && next != "join" && next != "on" && next != "left" &&
             next != "right" && next != "full" && next != "cross" && next != "natural")
    {
        source.alias = next;
        next = token(rest);
    }
    return next;
}

success_is_true linkColumn(sqlite3 *db, std::string_view &rest, std::vector<Source> &sources)
{
    auto name = token(rest);
    auto after = rest;
    auto separator = token(after);
    Source *match = nullptr;
    if (separator == ".")
    {
        for (auto &source : sources)
            if (source.alias == name)
                match = &source;
        name = token(after);
        rest = after;
    }
    else
    {
        for (auto &source : sources)
        {
            if (sqlite3_table_column_metadata(db, "main", source.table.c_str(), name.c_str(),
                                              nullptr, nullptr, nullptr, nullptr, nullptr) != SQLITE_OK)
                continue;
            if (match)
                RETURN_ERROR_AS_FALSE();
            match = &source;
        }
    }
    if (!match || !match->link.empty() || !identifier(name))
        RETURN_ERROR_AS_FALSE();
    match->link = name;
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true readSources(sqlite3 *db, std::string_view rest, std::vector<Source> &sources)
{
    sources.resize(1);
    auto next = readSource(rest, sources[0]);
    if (next == "inner")
        next = token(rest);
    if (next == "join" || next == ",")
    {
        std::string_view clause = next == "," ? "where" : "on";
        sources.resize(2);
        if (readSource(rest, sources[1]) != clause || sources[0].table == sources[1].table ||
            sources[0].alias == sources[1].alias)
            RETURN_ERROR_AS_FALSE();
        if (linkColumn(db, rest, sources).is_error() || token(rest) != "=" ||
            linkColumn(db, rest, sources).is_error())
            RETURN_ERROR_AS_FALSE();
        next = token(rest);
        if (next == "and" && clause == "where")
            next = "where";
    }
    if (!next.empty() && next != ";" && next != "where" && next != "order" && next != "limit")
        RETURN_ERROR_AS_FALSE();
    while (!rest.empty())
    {
        auto t = token(rest);
        if (t == "union" || t == "except" || t == "intersect" || t == "group" || t == "select" ||
            (sources.size() == 2 && (t == "join" || t == "or")))
            RETURN_ERROR_AS_FALSE();
    }
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true identify(sqlite3 *db, Source &source)
{
    if (!identifier(source.table) || source.table.starts_with("sqlite_") || !identifier(source.alias))
        RETURN_ERROR_AS_FALSE();
    auto info = prepare(db, "PRAGMA table_info(" + quotedName(source.table) + ")");
    if (!info)
        RETURN_ERROR_AS_FALSE();
    int rc;
    bool linked = source.link.empty();
    while ((rc = sqlite3_step(info.get())) == SQLITE_ROW)
    {
        auto name = reinterpret_cast<const char *>(sqlite3_column_text(info.get(), 1));
        auto type = reinterpret_cast<const char *>(sqlite3_column_text(info.get(), 2));
        if (!name || !identifier(name))
            RETURN_ERROR_AS_FALSE();
        if (!sqlite3_stricmp(name, source.link.c_str()))
            linked = true;
        if (sqlite3_column_int(info.get(), 5))
        {
            if (!source.key.empty() || !type || sqlite3_stricmp(type, "INTEGER"))
                RETURN_ERROR_AS_FALSE();
            source.key = name;
        }
    }
    RETURN_SUCCESS_IF(rc == SQLITE_DONE && !source.key.empty() && linked);
}

int persist(sqlite3 *db, const ResultSnapshot &r, unsigned source, int64_t key, Write &write, Encode encode)
{
    const auto &origin = r.sources[source];
    std::string projection, assignments;
    int count = 0;
    for (unsigned i = 0; i < r.columns; ++i)
    {
        if (r.owner[i] != source)
            continue;
        if (count++)
            projection += ",";
        projection += quotedName(r.fields[i]);
        if (write.changes.contains(i))
        {
            if (!assignments.empty())
                assignments += ",";
            assignments += quotedName(r.fields[i]) + "=?";
        }
    }
    auto target = "main." + quotedName(origin.table);
    auto where = " WHERE " + quotedName(origin.key) + "=?";
    auto read = prepare(db, "SELECT " + projection + " FROM " + target + where);
    if (!read)
        return sqlite3_errcode(db);
    if (sqlite3_bind_int64(read.get(), 1, key) != SQLITE_OK)
        return sqlite3_errcode(db);
    auto fetch = [&]() -> int {
        write.refreshed.clear();
        int rc = sqlite3_step(read.get());
        if (rc != SQLITE_ROW)
            return rc == SQLITE_DONE ? SQLITE_NOTFOUND : rc;
        for (int i = 0; i < count; ++i)
        {
            rc = encode(read.get(), i, write.refreshed);
            if (rc != SQLITE_OK)
                return rc;
        }
        return sqlite3_reset(read.get());
    };
    int rc = fetch();
    if (rc != SQLITE_OK)
        return rc;
    if (write.refreshed != write.baseline)
        return SQLITE_NOTFOUND;
    if (write.changes.empty())
        return SQLITE_OK;
    // Only this internal UPDATE binds the changed columns plus a captured key.
    int limit = sqlite3_limit(db, SQLITE_LIMIT_VARIABLE_NUMBER, static_cast<int>(write.changes.size())+1);
    auto update = prepare(db, "UPDATE OR ABORT " + target + " SET " + assignments + where);
    sqlite3_limit(db, SQLITE_LIMIT_VARIABLE_NUMBER, limit);
    if (!update)
        return sqlite3_errcode(db);
    int param = 0;
    for (const auto &[column, value] : write.changes)
    {
        if (value[0] == 'B')
            rc = sqlite3_bind_blob(update.get(), ++param, value.data()+3, value.size()-3, SQLITE_TRANSIENT);
        else
            rc = bindValue(update.get(), ++param, value);
        if (rc != SQLITE_OK)
            return rc;
    }
    if (sqlite3_bind_int64(update.get(), ++param, key) != SQLITE_OK)
        return sqlite3_errcode(db);
    rc = sqlite3_step(update.get());
    if (rc != SQLITE_DONE)
        return rc;
    if (sqlite3_changes64(db) != 1)
        return SQLITE_NOTFOUND;
    return fetch();
}
}
