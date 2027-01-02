#pragma once
#include "ReadQuery.h"

namespace QuerySave
{
sqlite3_stmt *captureKeys(sqlite3 *db, sqlite3_stmt *original, ResultSnapshot &result, bool normalized);
std::string identity(sqlite3 *db);
void captureGeneration(ResultSnapshot &result);
void invalidateGeneration(const std::string &identity);
bool currentGeneration(const ResultSnapshot &result);
int schema(sqlite3 *db);
const char *reason(const ResultSnapshot &result, unsigned column);
int encode(sqlite3_stmt *stmt, int column, ByteBuffer &row);
}
