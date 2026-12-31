#pragma once
#include "ReadQuery.h"

namespace QuerySave
{
sqlite3_stmt *captureKeys(sqlite3 *db, sqlite3_stmt *original, ResultSnapshot &result, bool normalized);
std::string identity(sqlite3 *db);
int schema(sqlite3 *db);
const char *reason(const ResultSnapshot &result, unsigned column);
int encode(sqlite3_stmt *stmt, int column, ByteBuffer &row);
}
