#pragma once

#include "ImportValues.h"
#include "Persistence.h"

namespace Import
{
struct Mapping
{
    size_t ordinal;
    std::string name;
    Rule rule;
};

enum class RowState { Inserted, MappingError, Conversion, Constraint, Storage, Readback };
struct RowResult
{
    RowState state;
    size_t field = 0;
    int code = SQLITE_OK;
};

// Caller owns the transaction and verifies a side-effect-free ordinary rowid table.
// Only Inserted permits commit. A Readback error can follow an actual insertion.
class RowWriter
{
public:
    RowWriter(sqlite3 *db, const std::string &table, std::vector<Mapping> fields);
    RowResult insert(const Csv::Row &row);
private:
    sqlite3 *_db;
    std::vector<Mapping> _fields;
    std::array<bool, Csv::maxColumns> _keys{};
    Persistence::Statement _write{nullptr,sqlite3_finalize}, _read{nullptr,sqlite3_finalize};
};
}
