#pragma once
#include <sqlite3.h>
#include <string>
#include <string_view>

namespace SqlConversion
{
enum class Match { Equal, Different };
int bind(sqlite3_stmt *from, int field, sqlite3_stmt *to, int parameter, std::string_view target);
Match compare(sqlite3_stmt *source, int field, sqlite3_stmt *actual, std::string_view target);
std::string preview(sqlite3_stmt *source, int field);
}
