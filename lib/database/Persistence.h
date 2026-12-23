#pragma once

#include "ResultSnapshot.h"
#include <span>
#include <sqlite3.h>

namespace Persistence
{
using Bytes = std::span<const uint8_t>;
using Source = ResultSnapshot::Source;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
Statement prepare(sqlite3 *db, const std::string &sql);
std::string token(std::string_view &s);
bool identifier(std::string_view name);
std::string quotedName(const std::string &name);
Bytes take(Bytes &input);
int bindValue(sqlite3_stmt *stmt, int index, Bytes value);
success_is_true readSources(sqlite3 *db, std::string_view rest, std::vector<Source> &sources);
success_is_true identify(sqlite3 *db, Source &source);

struct Write
{
    ByteBuffer baseline, refreshed;
    std::map<unsigned, ByteBuffer> changes;
};
using Encode = int (*)(sqlite3_stmt *, int, ByteBuffer &);
int persist(sqlite3 *db, const ResultSnapshot &result, unsigned source, int64_t key, Write &write,
            Encode encode);
}
