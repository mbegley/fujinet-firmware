#include "SqlConversion.h"
#include <charconv>
#include <cmath>
#include <cstring>
#include <optional>

namespace SqlConversion
{
namespace
{
struct Value
{
    int type;
    sqlite3_int64 integer{};
    double real{};
    std::string bytes;
};

template<class T>
std::string canonical(T value)
{
    char buffer[64];
    auto end = std::to_chars(buffer,buffer+sizeof(buffer),value);
    if (end.ec!=std::errc{})
        return {};
    std::string result(buffer,end.ptr);
    if constexpr (std::is_same_v<T,double>)
        if (result.find_first_of(".e")==result.npos)
            result += ".0";
    return result;
}

template<class T>
bool canonicalInput(const std::string &input, T &value)
{
    auto end = input.data()+input.size();
    auto parsed = std::from_chars(input.data(),end,value);
    return parsed.ec==std::errc{} && parsed.ptr==end && std::isfinite(value) && canonical(value)==input;
}

std::optional<Value> convert(sqlite3_stmt *stmt, int i, std::string_view target)
{
    Value v{sqlite3_column_type(stmt,i)};
    if (v.type==SQLITE_NULL)
        return v;
    if (v.type==SQLITE_INTEGER)
        v.integer = sqlite3_column_int64(stmt,i);
    else if (v.type==SQLITE_FLOAT)
        v.real = sqlite3_column_double(stmt,i);
    else
    {
        auto data = static_cast<const char *>(sqlite3_column_blob(stmt,i));
        int n = sqlite3_column_bytes(stmt,i);
        if (!data && (n || sqlite3_errcode(sqlite3_db_handle(stmt))==SQLITE_NOMEM))
            return {};
        v.bytes.assign(data ? data : "",n);
    }
    if (target.empty() || target=="NUMERIC")
        return v;
    if (target=="BLOB" || v.type==SQLITE_BLOB)
    {
        if (target=="BLOB" && v.type==SQLITE_BLOB)
            return v;
        return {};
    }
    if (v.type==SQLITE_FLOAT && !std::isfinite(v.real))
        return {};
    if (target=="TEXT")
    {
        if (v.type==SQLITE_INTEGER)
            v.bytes = canonical(v.integer);
        if (v.type==SQLITE_FLOAT)
        {
            v.bytes = canonical(v.real);
            double back{};
            if (!canonicalInput(v.bytes,back) || std::memcmp(&back,&v.real,sizeof(back)))
                return {};
        }
        v.type = SQLITE_TEXT;
    }
    else if (target=="INTEGER")
    {
        if (v.type==SQLITE_TEXT && !canonicalInput(v.bytes,v.integer))
            return {};
        if (v.type==SQLITE_FLOAT)
        {
            if (v.real < -0x1p63 || v.real >= 0x1p63 || std::trunc(v.real)!=v.real ||
                (v.real==0 && std::signbit(v.real)))
                return {};
            v.integer = static_cast<sqlite3_int64>(v.real);
        }
        v.type = SQLITE_INTEGER;
    }
    else if (target=="REAL")
    {
        if (v.type==SQLITE_TEXT && !canonicalInput(v.bytes,v.real))
            return {};
        if (v.type==SQLITE_INTEGER)
        {
            v.real = static_cast<double>(v.integer);
            if (v.real>=0x1p63 || static_cast<sqlite3_int64>(v.real)!=v.integer)
                return {};
        }
        v.type = SQLITE_FLOAT;
    }
    else
        return {};
    return v;
}
}

int bind(sqlite3_stmt *from, int field, sqlite3_stmt *to, int parameter, std::string_view target)
{
    auto v = convert(from,field,target);
    if (!v)
        return SQLITE_MISMATCH;
    switch (v->type)
    {
    case SQLITE_NULL: return sqlite3_bind_null(to,parameter);
    case SQLITE_INTEGER: return sqlite3_bind_int64(to,parameter,v->integer);
    case SQLITE_FLOAT: return sqlite3_bind_double(to,parameter,v->real);
    case SQLITE_TEXT: return sqlite3_bind_text(to,parameter,v->bytes.data(),v->bytes.size(),SQLITE_TRANSIENT);
    default: return sqlite3_bind_blob(to,parameter,v->bytes.data(),v->bytes.size(),SQLITE_TRANSIENT);
    }
}

Match compare(sqlite3_stmt *source, int field, sqlite3_stmt *actual, std::string_view target)
{
    auto a = convert(source,field,target), b = convert(actual,field,{});
    if (!a || !b || a->type!=b->type || (a->integer!=b->integer && a->type==SQLITE_INTEGER) ||
        (a->type==SQLITE_FLOAT && std::memcmp(&a->real,&b->real,sizeof(double))) ||
        ((a->type==SQLITE_TEXT || a->type==SQLITE_BLOB) && a->bytes!=b->bytes))
        return Match::Different;
    return Match::Equal;
}

std::string preview(sqlite3_stmt *source, int field)
{
    auto v = convert(source,field,{});
    if (!v)
        return "unavailable";
    if (v->type==SQLITE_INTEGER)
        return canonical(v->integer);
    if (v->type==SQLITE_FLOAT)
        return canonical(v->real);
    if (v->type==SQLITE_NULL)
        return "NULL";
    std::string result = v->type==SQLITE_BLOB ? "BLOB " : "TEXT ";
    result += std::to_string(v->bytes.size()) + " bytes ";
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned char c : v->bytes)
    {
        if (result.size()>76)
            return result+"...";
        if (v->type==SQLITE_TEXT && c>=32 && c<127 && c!='\\')
            result += c;
        else
        {
            if (v->type==SQLITE_TEXT)
                result += "\\x";
            result += hex[c/16];
            result += hex[c%16];
        }
    }
    return result;
}
}
