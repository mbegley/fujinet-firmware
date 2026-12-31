#pragma once

#include "DatabaseService.h"
#include <cJSON.h>
#include <charconv>
#include "Schema.h"
#include <algorithm>
#include <set>

namespace SqlSchemaRequest
{
using namespace std;

inline cJSON *get(cJSON *obj, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

inline string text(cJSON *obj, const char *key)
{
    auto item = get(obj, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

inline bool shape(cJSON *obj, initializer_list<string_view> keys)
{
    if (!cJSON_IsObject(obj) || cJSON_GetArraySize(obj) != int(keys.size()))
        return false;
    for (auto key : keys)
        if (!get(obj, key.data()))
            return false;
    return true;
}

inline bool token(string_view input, initializer_list<string_view> choices)
{
    return find(choices.begin(), choices.end(), input) != choices.end();
}

inline string quote(const string &s, char delimiter = '"')
{
    string result(1, delimiter);
    for (char c : s)
    {
        result += c;
        if (c == delimiter)
            result += c;
    }
    return result + delimiter;
}

inline string fold(string s)
{
    for (char &c : s)
        if (c >= 'A' && c <= 'Z')
            c += 'a'-'A';
    return s;
}

inline bool identifier(const string &s)
{
    if (s.empty() || s.size() > 64 || fold(s).starts_with("sqlite_") || fold(s).starts_with("pragma_"))
        return false;
    return none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

inline string literal(cJSON *item)
{
    if (!shape(item, {"type","value"}) || !cJSON_IsString(get(item,"value")))
        return {};
    string type = text(item,"type"), value = text(item,"value");
    if (type == "NULL" && value.empty())
        return "NULL";
    if (type == "TEXT" && value.size() <= 128)
        return quote(value, 39);
    if (value.empty() || value.size() > 32 || value.find_first_not_of("-0123456789.") != string::npos)
        return {};
    auto end = value.data()+value.size();
    auto numeric = [&](auto n) {
        auto parsed = from_chars(value.data(), end, n);
        return parsed.ec == errc{} && parsed.ptr == end;
    };
    if ((type == "INTEGER" && numeric(int64_t{})) ||
        (type == "REAL" && value.find('.') != string::npos && numeric(double{})))
        return value;
    return {};
}

inline string column(cJSON *item, bool add)
{
    if (!shape(item, {"name","type","required","default","check"}))
        return {};
    string name = text(item,"name"), type = text(item,"type");
    if (!identifier(name) || !token(type, {"INTEGER","REAL","TEXT","NUMERIC","BLOB"}) ||
        !cJSON_IsBool(get(item,"required")))
        return {};
    bool required = cJSON_IsTrue(get(item,"required"));
    string sql = quote(name) + " " + type + (required ? " NOT NULL" : "");
    auto value = get(item,"default");
    if (!cJSON_IsNull(value))
    {
        auto constant = literal(value);
        if (constant.empty() || (required && constant == "NULL"))
            return {};
        sql += " DEFAULT " + constant;
    }
    else if (required && add)
        return {};
    auto check = get(item,"check");
    if (!cJSON_IsNull(check))
    {
        auto op = text(check,"op"), constant = literal(get(check,"value"));
        if (!shape(check, {"op","value"}) || !token(op, {"=","<>","<","<=",">",">="}) ||
            constant.empty() || constant == "NULL")
            return {};
        sql += " CHECK (" + quote(name) + " " + op + " " + constant + ")";
    }
    return sql;
}

inline string names(cJSON *array, const set<string> *allowed = nullptr, bool ordered = false)
{
    if (!cJSON_IsArray(array) || !array->child || cJSON_GetArraySize(array)>8)
        return {};
    string result;
    set<string> seen;
    for (auto p = array->child; p; p = p->next)
    {
        if (ordered ? !shape(p, {"name","direction"}) : !cJSON_IsString(p))
            return {};
        string value = ordered ? text(p,"name") : p->valuestring;
        if (!identifier(value) || (allowed && !allowed->contains(value)) || !seen.insert(fold(value)).second)
            return {};
        if (!result.empty())
            result += ", ";
        result += quote(value);
        if (ordered)
        {
            auto direction = text(p,"direction");
            if (!token(direction, {"ASC","DESC"}))
                return {};
            result += " " + direction;
        }
    }
    return "(" + result + ")";
}

inline string create(cJSON *op, const string &table)
{
    if (!shape(op, {"kind","table","columns","primary","unique","foreign"}))
        return {};
    auto columns = get(op,"columns");
    if (!cJSON_IsArray(columns) || !columns->child || cJSON_GetArraySize(columns)>16)
        return {};
    set<string> known, seen;
    string body;
    for (auto item = columns->child; item; item = item->next)
    {
        auto def = column(item, false), name = text(item,"name");
        if (def.empty() || !seen.insert(fold(name)).second)
            return {};
        known.insert(name);
        if (!body.empty())
            body += ", ";
        body += def;
    }
    for (auto key : {"primary","unique"})
    {
        auto list = get(op,key);
        if (!cJSON_IsArray(list))
            return {};
        if (!list->child)
            continue;
        auto fields = names(list, &known);
        if (fields.empty())
            return {};
        body += (string_view(key) == "primary" ? ", PRIMARY KEY " : ", UNIQUE ") + fields;
    }
    auto fk = get(op,"foreign");
    if (!cJSON_IsNull(fk))
    {
        if (!shape(fk, {"table","local","remote","delete","update"}))
            return {};
        auto parent = text(fk,"table"), local = names(get(fk,"local"),&known), remote = names(get(fk,"remote"));
        if (!identifier(parent) || local.empty() || remote.empty() ||
            cJSON_GetArraySize(get(fk,"local")) != cJSON_GetArraySize(get(fk,"remote")))
            return {};
        body += ", FOREIGN KEY " + local + " REFERENCES " + quote(parent) + " " + remote;
        for (auto key : {"delete","update"})
        {
            auto action = text(fk,key);
            if (!token(action, {"NO ACTION","RESTRICT"}))
                return {};
            body += (string_view(key) == "delete" ? " ON DELETE " : " ON UPDATE ") + action;
        }
    }
    return "CREATE TABLE " + table + " (" + body + ")";
}

inline string generate(cJSON *op, SqlChange &job)
{
    job.object = text(op,"kind");
    job.table = text(op,"table");
    if (!identifier(job.table))
        return {};
    auto table = quote(job.table);
    auto kind = job.object;
    if (kind == "rebuild" && shape(op, {"kind","table","before","after"}))
    {
        auto before = get(op,"before"), after = get(op,"after");
        for (auto def : {before,after})
            if (text(def,"kind")!="createTable" || text(def,"table")!=job.table ||
                !cJSON_IsNull(get(def,"foreign")) || cJSON_GetArraySize(get(def,"primary"))>1)
                return {};
        job.original = create(before,table);
        auto sql = create(after,table);
        if (job.original.empty() || sql.empty() || job.original==sql)
            return {};
        auto a = get(before,"columns"), b = get(after,"columns");
        int length = cJSON_GetArraySize(a);
        if (length>8 || length!=cJSON_GetArraySize(b))
            return {};
        auto pk = get(after,"primary");
        if (pk->child)
            job.primary = pk->child->valuestring;
        job.unique = get(after,"unique")->child != nullptr;
        for (int i=0; i<length; ++i)
        {
            auto x = cJSON_GetArrayItem(a,i), y = cJSON_GetArrayItem(b,i);
            auto name = text(y,"name"), type = text(y,"type");
            if (text(x,"name")!=name || fold(name)=="rowid" || (name==job.primary && type!="INTEGER"))
                return {};
            job.fields.push_back({name, type==text(x,"type") ? "" : type, bool(cJSON_IsTrue(get(y,"required")))});
        }
        job.target = job.table;
        return sql;
    }
    if (kind == "createTable")
        return create(op,table);
    if (kind == "dropTable" && shape(op, {"kind","table"}))
    {
        job.target = job.table;
        return "DROP TABLE " + table;
    }
    if (kind == "addColumn" && shape(op, {"kind","table","column"}))
    {
        auto def = column(get(op,"column"),true);
        return def.empty() ? "" : "ALTER TABLE " + table + " ADD COLUMN " + def;
    }
    string name = text(op,"name");
    if (!identifier(name))
        return {};
    if (kind == "createIndex" && shape(op, {"kind","table","name","columns","unique"}) &&
        cJSON_IsBool(get(op,"unique")))
    {
        auto fields = names(get(op,"columns"),nullptr,true);
        if (!fields.empty())
            return string(cJSON_IsTrue(get(op,"unique")) ? "CREATE UNIQUE INDEX " : "CREATE INDEX ") +
                   quote(name) + " ON " + table + " " + fields;
    }
    if (kind == "renameTable" && shape(op, {"kind","table","name"}))
        return "ALTER TABLE " + table + " RENAME TO " + quote(name);
    if (kind == "renameColumn" && shape(op, {"kind","table","name","destination"}) &&
        identifier(text(op,"destination")))
        return "ALTER TABLE " + table + " RENAME COLUMN " + quote(name) + " TO " + quote(text(op,"destination"));
    if (shape(op, {"kind","table","name"}) && token(kind, {"dropColumn","dropIndex"}))
    {
        job.target = name;
        return kind=="dropIndex" ? "DROP INDEX " + quote(name) :
            "ALTER TABLE " + table + " DROP COLUMN " + quote(name);
    }
    return {};
}

inline optional<SqlChange> parse(const char *body, size_t length)
{
    if (!body || !length || length>2048)
        return {};
    string data(body,length);
    if (!Schema::validUtf8(data) || data.find('\0') != data.npos || data.find("\\u0000") != data.npos ||
        count(data.begin(),data.end(),'{') + count(data.begin(),data.end(),'[') > 64)
        return {};
    unique_ptr<cJSON,decltype(&cJSON_Delete)> json(cJSON_ParseWithOpts(data.c_str(),nullptr,1),cJSON_Delete);
    auto root = json.get();
    SqlChange job;
    job.id = text(root,"id");
    job.name = text(root,"name");
    job.identity = text(root,"identity");
    job.action = text(root,"action");
    auto number = [&](const char *key, unsigned &n) {
        auto v=get(root,key);
        if (!cJSON_IsNumber(v) || v->valueint<0 || v->valuedouble!=v->valueint)
            return false;
        n=v->valueint;
        return true;
    };
    if (job.id.size()<8 || job.id.size()>64 || job.id.find_first_not_of("0123456789abcdef-")!=string::npos ||
        !cJSON_IsString(get(root,"id")))
        return {};
    if (job.action=="cancel" && shape(root,{"action","id"}))
        return job;
    if (!DatabaseCatalog::valid(job.name) || job.identity.empty() || job.identity.size()>128 ||
        !number("revision",job.settings.revision))
        return {};
    if (job.action=="inspect" && shape(root, {"action","id","name","identity","revision"}))
        return job;
    if (!shape(root, {"action","id","name","identity","revision","version","operation","ticket","confirm","confirmation"}) ||
        !number("version",job.version) || !token(job.action, {"preview","apply"}))
        return {};
    for (auto key : {"ticket","confirm","confirmation"})
        if (!cJSON_IsString(get(root,key)))
            return {};
    job.ddl=generate(get(root,"operation"),job);
    job.ticket=text(root,"ticket");
    job.confirmation=text(root,"confirmation");
    if (job.ddl.empty() || job.ddl.size()>4096 || job.ticket.size()>32 || job.confirmation.size()>32 ||
        (job.action=="apply" ? job.ticket.empty() || text(root,"confirm")!=job.target :
         !job.ticket.empty() || !job.confirmation.empty() || !text(root,"confirm").empty()))
        return {};
    return job;
}
}
