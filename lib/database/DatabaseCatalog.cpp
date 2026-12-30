#include "DatabaseCatalog.h"
#include <algorithm>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <cstdio>
#include <sqlite3.h>

namespace fs = std::filesystem;

namespace
{
bool owned(const fs::path &file)
{
#ifdef _WIN32
    return false;
#else
    struct stat info{};
    return !stat(file.c_str(), &info) && info.st_uid == geteuid();
#endif
}

bool safeSidecars(const fs::path &file, bool allowRegular)
{
    for (auto suffix : {"-journal", "-wal", "-shm"})
    {
        std::error_code ec;
        fs::path sidecar(file.string()+suffix);
        auto status = fs::symlink_status(sidecar, ec);
        if (status.type() == fs::file_type::not_found)
            continue;
        if (!allowRegular || ec || !fs::is_regular_file(status) || !owned(sidecar) ||
            fs::hard_link_count(sidecar, ec) != 1 || ec)
            return false;
    }
    return true;
}
}

DatabaseCatalog::DatabaseCatalog(const char *directory) : _root(directory ? directory : "")
{
}

bool DatabaseCatalog::valid(std::string_view name)
{
    return !name.empty() && name.size() <= 16 && name.front() >= 'a' && name.front() <= 'z' &&
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == name.npos;
}

bool DatabaseCatalog::privateRoot() const
{
    std::error_code ec;
    if (!_root.is_absolute() || fs::canonical(_root, ec) != _root || ec)
        return false;
    auto info = fs::symlink_status(_root, ec);
    auto shared = fs::perms::group_all | fs::perms::others_all;
    return !ec && owned(_root) && fs::is_directory(info) && (info.permissions() & shared) == fs::perms::none;
}

fs::path DatabaseCatalog::path(std::string_view name) const
{
    return _root / ("fuji-" + std::string(name) + ".db");
}

bool DatabaseCatalog::reserved(std::string_view name) const
{
    if (name == "demo" || name == "books" || name == "archive")
        return true;
    for (const auto &alias : _aliases)
    {
        std::error_code ec;
        auto absolute = fs::absolute(alias, ec);
        if (ec)
            return true;
        auto target = fs::weakly_canonical(absolute, ec);
        if (ec || target == path(name))
            return true;
    }
    return false;
}

bool DatabaseCatalog::eligible(std::string_view name, bool creating) const
{
    if (!valid(name) || !privateRoot() || reserved(name))
        return false;
    auto file = path(name);
    auto expected = file.filename().string();
    std::error_code ec;
    fs::directory_iterator it(_root, ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec))
    {
        auto actual = it->path().filename().string();
        if (actual == expected && !creating)
            continue;
        for (auto &c : actual)
            if (c >= 'A' && c <= 'Z')
                c += 'a'-'A';
        if (actual == expected)
            return false;
    }
    return !ec && safeSidecars(file, !creating);
}

fs::path DatabaseCatalog::lookup(std::string_view name) const
{
    return probe(name, false);
}

fs::path DatabaseCatalog::probe(std::string_view name, bool metadataOnly) const
{
    if (!eligible(name, false))
        return {};
    auto file = path(name);
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec || !owned(file) ||
        fs::hard_link_count(file, ec) != 1 || ec)
        return {};

    // Use SQLite's VFS so closing a probe cannot release another connection's POSIX locks.
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(file.string().c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr);
    // A read-only WAL connection may create shared memory. Inspect the header
    // through the SQLite handle before allowing a management probe to read.
    if (metadataOnly && rc == SQLITE_OK)
    {
        sqlite3_file *handle = nullptr;
        unsigned char format[2]{};
        rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &handle);
        if (rc == SQLITE_OK)
            rc = handle->pMethods->xRead(handle, format, sizeof(format), 18);
        if (rc == SQLITE_OK && (format[0] != 1 || format[1] != 1))
            rc = SQLITE_CANTOPEN;
    }
    sqlite3_stmt *stmt = nullptr;
    if (rc == SQLITE_OK)
        rc = sqlite3_prepare_v2(db, "PRAGMA application_id", -1, &stmt, nullptr);
    if (rc == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 0x46554a49)
        rc = sqlite3_exec(db, "PRAGMA trusted_schema=OFF;SELECT 1 FROM sqlite_schema LIMIT 0", nullptr, nullptr, nullptr);
    else
        rc = SQLITE_ERROR;
    sqlite3_finalize(stmt);
    sqlite3_close_v2(db);
    return rc == SQLITE_OK ? file : fs::path{};
}

success_is_true DatabaseCatalog::list(std::vector<std::string> &names, size_t limit) const
{
    const auto initial = names.size();
    if (!privateRoot())
        RETURN_ERROR_AS_FALSE();
    std::error_code ec;
    if (limit != SIZE_MAX)
    {
        size_t scanned = 0;
        fs::directory_iterator check(_root, ec);
        for (; !ec && check != fs::directory_iterator(); check.increment(ec))
            if (++scanned > limit)
                RETURN_ERROR_AS_FALSE();
        if (ec)
            RETURN_ERROR_AS_FALSE();
    }
    fs::directory_iterator it(_root, ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec))
    {
        auto filename = it->path().filename().string();
        if (filename.starts_with("fuji-") && filename.ends_with(".db") && filename.size() > 8)
        {
            auto name = filename.substr(5, filename.size()-8);
            if (!probe(name, limit != SIZE_MAX).empty())
                names.push_back(name);
            if (names.size()-initial > 16)
                RETURN_ERROR_AS_FALSE();
        }
    }
    std::sort(names.begin(), names.end());
    RETURN_SUCCESS_IF(!ec);
}

bool DatabaseCatalog::available(std::string_view name, bool creating, bool rename) const
{
    if (!eligible(name, creating))
        return false;
    if (!creating)
        return !probe(name, true).empty();
    // LIST can omit locked databases. Reserve capacity for every candidate.
    std::error_code scan;
    unsigned occupied = 0;
    fs::directory_iterator it(_root, scan);
    for (; !scan && it != fs::directory_iterator(); it.increment(scan))
    {
        auto entry = it->path().filename().string();
        for (auto &c : entry)
            if (c >= 'A' && c <= 'Z')
                c += 'a'-'A';
        if (entry.starts_with("fuji-") && entry.ends_with(".db") && ++occupied >= (rename ? 17u : 16u))
            return false;
    }
    return !scan;
}

DatabaseCatalog::Change DatabaseCatalog::create(std::string_view name) const
{
    if (!eligible(name, true))
        return Change::Rejected;
    if (!available(name, true))
        return Change::Limit;
    if (lifecycle)
        if (auto result = lifecycle(name, true))
            return *result;
    auto file = path(name);
    auto filename = file.string();
    FILE *stream = std::fopen(filename.c_str(), "wbx");
    if (!stream)
        return Change::Rejected;
    int rc = std::fclose(stream);
    sqlite3 *db = nullptr;
    if (!rc)
        rc = sqlite3_open_v2(filename.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(db, "PRAGMA application_id=0x46554a49", nullptr, nullptr, nullptr);
    int closed = sqlite3_close_v2(db);
    if (rc == SQLITE_OK && closed == SQLITE_OK)
        return Change::Complete;
    std::error_code ec;
    if (!fs::remove(file, ec) || ec || !safeSidecars(file, false))
        return Change::Uncertain;
    return Change::Rejected;
}

DatabaseCatalog::Change DatabaseCatalog::remove(std::string_view name) const
{
    if (!valid(name) || (protectedName && protectedName(name)) || (peerOwns && peerOwns(name)))
        return Change::Rejected;
    auto file = lookup(name);
    if (file.empty() || !safeSidecars(file, false))
        return Change::Rejected;
    if (lifecycle)
        if (auto result = lifecycle(name, false))
            return *result;
    std::error_code ec;
    return fs::remove(file, ec) && !ec ? Change::Complete : Change::Uncertain;
}

DatabaseCatalog::Summary DatabaseCatalog::summary(const fs::path &file)
{
    Summary result;
    std::error_code ec;
    if (!file.is_absolute() || fs::canonical(file, ec) != file || ec || !owned(file) ||
        !fs::is_regular_file(file, ec) || ec || fs::hard_link_count(file, ec) != 1 || ec ||
        !safeSidecars(file, true))
        return result;
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr);
    sqlite3_file *handle = nullptr;
    unsigned char format[2]{};
    if (rc == SQLITE_OK)
        rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &handle);
    if (rc == SQLITE_OK)
        rc = handle->pMethods->xRead(handle, format, sizeof(format), 18);
    if (rc == SQLITE_OK && format[0] == 1 && format[1] == 1)
    {
        sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
        sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 65536);
        unsigned ticks = 0;
        sqlite3_progress_handler(db, 100, [](void *ctx) -> int {
            return ++*static_cast<unsigned *>(ctx) > 500;
        }, &ticks);
        sqlite3_stmt *stmt = nullptr;
        rc = sqlite3_prepare_v2(db, "PRAGMA main.table_list", -1, &stmt, nullptr);
        int count = 0;
        bool virtualTables = false;
        if (rc == SQLITE_OK && stmt)
        {
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
            {
                auto type = sqlite3_column_text(stmt, 2);
                auto name = sqlite3_column_text(stmt, 1);
                if (!name || !type)
                    break;
                // Without the module, SQLite can label shadow tables as ordinary.
                if (!sqlite3_stricmp(reinterpret_cast<const char *>(type), "virtual"))
                    virtualTables = true;
                if (!sqlite3_stricmp(reinterpret_cast<const char *>(type), "table") &&
                    sqlite3_strnicmp(reinterpret_cast<const char *>(name), "sqlite_", 7))
                    ++count;
            }
            sqlite3_int64 bytes{};
            if (rc == SQLITE_DONE && handle->pMethods->xFileSize(handle, &bytes) == SQLITE_OK)
                result = {bytes, virtualTables ? -1 : count};
        }
        sqlite3_finalize(stmt);
        sqlite3_progress_handler(db, 0, nullptr, nullptr);
    }
    sqlite3_close_v2(db);
    return result;
}
