#include "ImportRow.h"
#include <cstring>

namespace Import
{
namespace
{
int bindField(sqlite3_stmt *stmt, int index, const Value &value)
{
    if (auto text = std::get_if<std::string>(&value))
        return sqlite3_bind_text(stmt,index,text->data(),int(text->size()),SQLITE_TRANSIENT);
    if (auto integer = std::get_if<int64_t>(&value))
        return sqlite3_bind_int64(stmt,index,*integer);
    if (auto number = std::get_if<double>(&value))
        return sqlite3_bind_double(stmt,index,*number);
    return sqlite3_bind_null(stmt,index);
}

bool matches(sqlite3_stmt *stmt, int index, const Value &value)
{
    int type = sqlite3_column_type(stmt,index);
    if (auto text = std::get_if<std::string>(&value))
    {
        if (type != SQLITE_TEXT)
            return false;
        auto bytes = sqlite3_column_text(stmt,index);
        return bytes && size_t(sqlite3_column_bytes(stmt,index)) == text->size() &&
            std::memcmp(bytes,text->data(),text->size()) == 0;
    }
    if (auto integer = std::get_if<int64_t>(&value))
        return type == SQLITE_INTEGER && sqlite3_column_int64(stmt,index) == *integer;
    if (auto number = std::get_if<double>(&value))
        return type == SQLITE_FLOAT && sqlite3_column_double(stmt,index) == *number;
    return type == SQLITE_NULL && std::holds_alternative<std::monostate>(value);
}
}

RowWriter::RowWriter(sqlite3 *db, const std::string &table, std::vector<Mapping> fields)
    : _db(db), _fields(std::move(fields))
{
    using namespace Persistence;
    if (!identifier(table) || _fields.empty() || _fields.size()>Csv::maxColumns)
        return;
    std::string columns, parameters;
    for (size_t i=0; i<_fields.size(); ++i)
    {
        const auto &field = _fields[i];
        int key = 0;
        if (sqlite3_table_column_metadata(db,"main",table.c_str(),field.name.c_str(),nullptr,nullptr,nullptr,&key,nullptr) != SQLITE_OK)
            return;
        _keys[i] = key != 0;
        if (field.ordinal>=Csv::maxColumns || !identifier(field.name))
            return;
        for (size_t j=0; j<i; ++j)
            if (_fields[j].ordinal==field.ordinal || !sqlite3_stricmp(_fields[j].name.c_str(),field.name.c_str()))
                return;
        if (i)
        {
            columns += ',';
            parameters += ',';
        }
        columns += quotedName(field.name);
        parameters += '?';
    }
    auto target = "main."+quotedName(table);
    _write = prepare(db,"INSERT OR ABORT INTO "+target+"("+columns+") VALUES("+parameters+")");
    _read = prepare(db,"SELECT "+columns+" FROM "+target+" WHERE _rowid_=?");
}

RowResult RowWriter::insert(const Csv::Row &row)
{
    if (!_write || !_read || sqlite3_get_autocommit(_db))
        return {RowState::MappingError};
    auto write = _write.get();
    auto read = _read.get();
    sqlite3_reset(write);
    sqlite3_reset(read);
    std::vector<Value> values;
    values.reserve(_fields.size());
    for (size_t i=0; i<_fields.size(); ++i)
    {
        auto &field = _fields[i];
        if (field.ordinal>=row.size())
            return {RowState::MappingError,i};
        values.push_back(convert(row[field.ordinal],field.rule));
        if (std::holds_alternative<Invalid>(values.back()) ||
            (_keys[i] && std::holds_alternative<std::monostate>(values.back())))
            return {RowState::Conversion,i};
        int rc = bindField(write,int(i+1),values.back());
        if (rc != SQLITE_OK)
            return {RowState::Storage,i,rc};
    }
    auto before = sqlite3_total_changes64(_db);
    int rc = sqlite3_step(write);
    if (rc != SQLITE_DONE)
        return {(rc&255)==SQLITE_CONSTRAINT ? RowState::Constraint : RowState::Storage,0,sqlite3_extended_errcode(_db)};
    if (sqlite3_total_changes64(_db)-before != 1)
        return {RowState::Readback};
    rc = sqlite3_bind_int64(read,1,sqlite3_last_insert_rowid(_db));
    if (rc != SQLITE_OK)
        return {RowState::Storage,0,rc};
    if (sqlite3_step(read) != SQLITE_ROW)
        return {RowState::Readback};
    for (size_t i=0; i<values.size(); ++i)
    {
        if (!matches(read,int(i),values[i]))
        {
            sqlite3_reset(read);
            return {RowState::Readback,i};
        }
    }
    return {sqlite3_step(read)==SQLITE_DONE ? RowState::Inserted : RowState::Readback};
}
}
