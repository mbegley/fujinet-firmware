#include "DatabaseCatalog.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <sqlite3.h>

namespace fs = std::filesystem;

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
    return !ec && fs::is_directory(info) && (info.permissions() & shared) == fs::perms::none;
}

fs::path DatabaseCatalog::path(std::string_view name) const
{
    return _root / ("fuji-" + std::string(name) + ".db");
}

fs::path DatabaseCatalog::lookup(std::string_view name) const
{
    if (!valid(name) || name == "demo" || !privateRoot())
        return {};
    auto file = path(name);
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec || fs::hard_link_count(file, ec) != 1 || ec)
        return {};

    // Check the SQLite application ID without opening foreign files as databases.
    std::array<char, 72> header{};
    FILE *stream = std::fopen(file.string().c_str(), "rb");
    if (!stream)
        return {};
    size_t n = std::fread(header.data(), 1, header.size(), stream);
    if (std::fclose(stream) || n != header.size() || std::memcmp(header.data(), "SQLite format 3", 16) ||
        std::memcmp(header.data()+68, "FUJI", 4))
        return {};
    return file;
}

success_is_true DatabaseCatalog::list(std::vector<std::string> &names) const
{
    if (!privateRoot())
        RETURN_ERROR_AS_FALSE();
    std::error_code ec;
    fs::directory_iterator it(_root, ec);
    for (; !ec && it != fs::directory_iterator(); it.increment(ec))
    {
        auto filename = it->path().filename().string();
        if (filename.starts_with("fuji-") && filename.ends_with(".db") && filename.size() > 8)
        {
            auto name = filename.substr(5, filename.size()-8);
            if (!lookup(name).empty())
                names.push_back(name);
            if (names.size() > 17)
                RETURN_ERROR_AS_FALSE();
        }
    }
    std::sort(names.begin(), names.end());
    RETURN_SUCCESS_IF(!ec);
}

success_is_true DatabaseCatalog::create(std::string_view name) const
{
    std::vector<std::string> names;
    if (!valid(name) || name == "demo" || list(names).is_error() || names.size() >= 16)
        RETURN_ERROR_AS_FALSE();
    auto file = path(name);
    auto filename = file.string();
    FILE *stream = std::fopen(filename.c_str(), "wbx");
    if (!stream)
        RETURN_ERROR_AS_FALSE();
    int rc = std::fclose(stream);
    sqlite3 *db = nullptr;
    if (!rc)
        rc = sqlite3_open_v2(filename.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(db, "PRAGMA application_id=0x46554a49", nullptr, nullptr, nullptr);
    int closed = sqlite3_close_v2(db);
    if (rc == SQLITE_OK && closed == SQLITE_OK)
        RETURN_SUCCESS_AS_TRUE();
    std::error_code ec;
    fs::remove(file, ec);
    RETURN_ERROR_AS_FALSE();
}

success_is_true DatabaseCatalog::remove(std::string_view name) const
{
    auto file = lookup(name);
    if (file.empty())
        RETURN_ERROR_AS_FALSE();
    std::error_code ec;
    for (auto suffix : {"-journal", "-wal", "-shm"})
        if (fs::exists(file.string() + suffix, ec) || ec)
            RETURN_ERROR_AS_FALSE();
    RETURN_SUCCESS_IF(fs::remove(file, ec) && !ec);
}
