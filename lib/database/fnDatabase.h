#pragma once

#include <sqlite3.h>
#include <string_view>

class fnDatabase
{
public:
    static constexpr std::string_view query = "SELECT message FROM test WHERE id = 1";

    fnDatabase() = default;
    ~fnDatabase();
    fnDatabase(const fnDatabase&) = delete;
    fnDatabase& operator=(const fnDatabase&) = delete;

    [[nodiscard]] int open(const char *path);
    [[nodiscard]] int close();
    [[nodiscard]] int scan(int (*progress)(void *), int (*row)(void *, sqlite3_stmt *), void *context);

private:
    sqlite3 *_db = nullptr;
};
