#ifdef FN_REBUILD_TEST
#include "SqlRebuild.h"
namespace TableRebuild = SqlRebuild;
#else
#include "TableRebuild.h"
#endif
#include "ConsoleSession.h"
#include "ResultSnapshot.h"
#include <algorithm>
#include <charconv>

namespace
{
using Bytes = ConsoleSession::Bytes;
using namespace std::chrono_literals;

uint16_t word(Bytes bytes)
{
    u16le_t value{};
    std::memcpy(&value, bytes.data(), 2);
    return value;
}

std::string_view text(Bytes bytes)
{
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

success_is_true field(ByteBuffer &out, char tag, std::string_view value)
{
    if (value.size() > 4096 || out.size() + 3 + value.size() > ResultSnapshot::maxRow)
        RETURN_ERROR_AS_FALSE();
    u16le_t length{};
    length = static_cast<uint16_t>(value.size());
    out.push_back(tag);
    out.insert(out.end(), length.bytes, length.bytes + 2);
    out.insert(out.end(), value.begin(), value.end());
    RETURN_SUCCESS_AS_TRUE();
}

}

int ConsoleSession::encode(sqlite3_stmt *stmt, int i, ByteBuffer &row)
{
    int type = sqlite3_column_type(stmt, i);
    if (type == SQLITE_NULL)
        return field(row, 'N', "").is_success() ? SQLITE_OK : SQLITE_TOOBIG;
    const char *data = type == SQLITE_BLOB ? static_cast<const char *>(sqlite3_column_blob(stmt, i))
        : reinterpret_cast<const char *>(sqlite3_column_text(stmt, i));
    int size = sqlite3_column_bytes(stmt, i);
    if (!data && (size || type != SQLITE_BLOB))
        return SQLITE_NOMEM;
    char tag = type == SQLITE_BLOB ? 'B' : type == SQLITE_TEXT ? 'T' : type == SQLITE_INTEGER ? 'I' : 'F';
    return field(row, tag, {data ? data : "", static_cast<size_t>(size)}).is_success() ? SQLITE_OK : SQLITE_TOOBIG;
}

ConsoleSession::ConsoleSession(const char *path, Access access, const char *root, Clock::duration idle)
    : _path(path), _access(access), _catalog(access == Access::Disposable ? root : nullptr), _idle(idle)
{
    _catalog.protect(_path);
    renew();
}

ConsoleSession::~ConsoleSession()
{
    clear();
}

void ConsoleSession::renew()
{
    _status = {};
    if (_access == Access::Disposable)
        _status.capabilities |= 2;
    if (_catalog.configured())
        _status.capabilities |= 4;
    sqlite3_randomness(8, _status.nonce.data());
    _expires = Clock::time_point::max();
    _response.clear();
}

void ConsoleSession::expire()
{
    _size = 0;
    renew();
}

void ConsoleSession::clear()
{
    _objects = {};
    _database = "demo";
    _restricted = false;
    if (_db)
        sqlite3_close_v2(_db);
    _db = nullptr;
}

success_is_true ConsoleSession::abortRequest(Bytes identity)
{
    if (identity.size() != 10 || !_status.id ||
        !std::equal(identity.begin(), identity.end(), _request.begin()))
        RETURN_ERROR_AS_FALSE();
    if (pending())
        interrupt();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true ConsoleSession::submit(Bytes request)
{
    if (request.size() < 13 || request.size() > _request.size())
        RETURN_ERROR_AS_FALSE();
    if (_size == request.size() && std::equal(request.begin(), request.end(), _request.begin()))
    {
        _expires = Clock::now() + _idle;
        RETURN_SUCCESS_AS_TRUE();
    }
    uint16_t id = word(request.subspan(8));
    if (pending() || !std::equal(_status.nonce.begin(), _status.nonce.end(), request.begin()) ||
        id != _status.id + 1 || (id == 65535 && request[10] != 'Z'))
        RETURN_ERROR_AS_FALSE();
    std::copy(request.begin(), request.end(), _request.begin());
    _size = request.size();
    _expires = Clock::now() + _idle;
    auto nonce = _status.nonce;
    auto caps = _status.capabilities;
    _status = {};
    _status.nonce = nonce;
    _status.capabilities = caps;
    _status.id = id;
    _status.state = State::Busy;
    _cancel = false;
    RETURN_SUCCESS_AS_TRUE();
}

ConsoleSession::Status ConsoleSession::status()
{
    if (_status.state != State::Idle)
        _expires = Clock::now() + _idle;
    return _status;
}

success_is_true ConsoleSession::page(uint16_t number, std::array<uint8_t, 256> &data)
{
    size_t start = static_cast<size_t>(number) * 256;
    if (pending() || start >= _response.size())
        RETURN_ERROR_AS_FALSE();
    _expires = Clock::now() + _idle;
    data.fill(0);
    std::copy_n(_response.data() + start, std::min(data.size(), _response.size() - start), data.data());
    RETURN_SUCCESS_AS_TRUE();
}

void ConsoleSession::process()
{
    auto start = Clock::now();
    _deadline = start + 2s;
    _ticks = 0;
    _output.clear();
    _outcome = _status;
    _outcome.state = State::Complete;
    Bytes frame(_request.data(), _size);
    char op = frame[10];
    uint16_t handle = word(frame.subspan(11));
    auto body = frame.subspan(13);
    if (_cancel)
        fail(Error::Interrupted, "Cancelled", SQLITE_INTERRUPT);
    else if (!TableRebuild::reserved.empty() &&
             (op == 'C' || op == 'K' || op == 'U' || (op == 'X' && _database == TableRebuild::reserved)))
        fail(Error::Request, "Schema maintenance");
    else if (op == 'Z' && !handle && body.empty())
    {
        clear();
        _outcome.state = State::Idle;
    }
    else if (!handle && (op == 'C' || op == 'U' || op == 'K' || op == 'H'))
        manage(op, text(body));
    else if (op == 'X' && !handle)
    {
        _rolledBack = false;
        execute(body);
        // A rolled-back schema cookie can be reused by an identical CREATE.
        for (auto &item : _objects)
            if (item && item->transactional && item->database == _database)
            {
                if (_rolledBack)
                    item->schemaVersion = -1;
                if (!_db || sqlite3_get_autocommit(_db))
                    item->transactional = false;
            }
    }
    else
        navigate(op, handle, body);
    _outcome.length = static_cast<uint16_t>(_output.size());
    _outcome.elapsed = static_cast<uint16_t>(std::min<int64_t>(65535,
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count()));
}

void ConsoleSession::deliver()
{
    if (_outcome.state == State::Idle)
        renew();
    else
    {
        _response.swap(_output);
        _status = _outcome;
    }
}

void ConsoleSession::fail(Error error, std::string_view message, int code)
{
    _outcome.state = State::Failed;
    _outcome.error = error;
    _outcome.code = code;
    _output.assign(message.begin(), message.begin() + std::min<size_t>(160, message.size()));
}

void ConsoleSession::sqlError(int code)
{
    Error error = code == SQLITE_INTERRUPT ? Error::Interrupted :
        code == SQLITE_TOOBIG || code == SQLITE_FULL ? Error::Quota : Error::SQL;
    fail(error, _db && sqlite3_errcode(_db) == code ? sqlite3_errmsg(_db) : sqlite3_errstr(code), code);
}

void ConsoleSession::describe(const ResultSnapshot &result)
{
    _outcome.count = result.count;
    _outcome.index = result.index;
    _outcome.columns = result.columns;
    _outcome.handle = result.handle;
}

void ConsoleSession::navigate(char op, uint16_t handle, Bytes body)
{
    auto slot = std::find_if(_objects.begin(), _objects.end(), [handle](const auto &item) {
        return item && item->handle == handle;
    });
    if (slot == _objects.end())
        return fail(Error::Object, "Unknown result");
    auto &result = **slot;
    describe(result);
    if (!TableRebuild::reserved.empty() && result.database == TableRebuild::reserved && (op == 'W' || op == 'V'))
        return fail(Error::Request, "Schema maintenance");
    if (_policy && _policy->access(result.database) == SqlSettings::Access::Disabled)
        return fail(Error::Object, "Database changed. Reopen");
    if ((op == 'W' || op == 'V') && (_restricted ||
        (_policy && _policy->access(result.database) != SqlSettings::Access::Write)))
        return fail(Error::Request, "Read only. Reopen database");
    if (op == 'W' && body.size() >= 7)
        return edit(result, word(body), body.subspan(2));
    if (op == 'V' && body.size() == 2)
        return save(result, word(body));
    if (body.size() != ((op == 'J' || op == 'G') ? 2 : 0))
        return fail(Error::Request, "Invalid argument");
    if (op == 'D')
    {
        slot->reset();
        return;
    }
    unsigned position = result.index;
    switch (op)
    {
    case 'F': position = 1; break;
    case 'L': position = result.count; break;
    case 'N': ++position; break;
    case 'B': if (position) --position; break;
    case 'G':
    case 'J': position = word(body); break;
    case 'R': break;
    default: return fail(Error::Request, "Unknown operation");
    }
    if (!position || position > result.count)
        return fail(Error::Object, result.count ? "Index out of range" : "Empty result");
    auto it = result.edits.find(position);
    if (it != result.edits.end())
        _output = it->second.pending.empty() ? it->second.saved : it->second.pending;
    else if (result.readRow(position, _output).is_error())
        return fail(Error::Storage, "Cannot read snapshot");
    if (op != 'G')
        result.index = position;
    describe(result);
}

int ConsoleSession::progress(void *context)
{
    auto &self = *static_cast<ConsoleSession *>(context);
    return self._cancel || ++self._ticks >= 20000 || Clock::now() >= self._deadline;
}

int ConsoleSession::authorize(void *context, int action, const char *a, const char *b,
                              const char *schema, const char *source)
{
    auto &self = *static_cast<ConsoleSession *>(context);
    if (schema && std::string_view(schema) != "main" && action != SQLITE_READ && action != SQLITE_UPDATE)
        return SQLITE_DENY;
    if (action == SQLITE_SAVEPOINT && a && !sqlite3_stricmp(a, "ROLLBACK"))
        self._rolledBack = true;
    switch (action)
    {
    case SQLITE_INSERT:
    case SQLITE_UPDATE:
    case SQLITE_DELETE:
        if (self._restricted || self._access != Access::Disposable)
            return SQLITE_DENY;
        if (!source && !self._mutation && a && std::string_view(a) != "sqlite_master")
            self._mutation = action;
        return SQLITE_OK;
    case SQLITE_CREATE_TABLE:
    case SQLITE_CREATE_INDEX:
    case SQLITE_CREATE_VIEW:
    case SQLITE_DROP_TABLE:
    case SQLITE_DROP_INDEX:
    case SQLITE_DROP_VIEW:
    case SQLITE_ALTER_TABLE:
    case SQLITE_REINDEX:
        self._mutation = -1;
        [[fallthrough]];
    case SQLITE_TRANSACTION:
    case SQLITE_SAVEPOINT:
        return !self._restricted && self._access == Access::Disposable ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_READ:
    case SQLITE_SELECT:
    case SQLITE_RECURSIVE:
        return SQLITE_OK;
    case SQLITE_FUNCTION:
        return b && sqlite3_stricmp(b, "load_extension") && sqlite3_stricmp(b, "writefile") &&
            sqlite3_stricmp(b, "readfile") ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_PRAGMA:
        if (self._readingSchema && a && !b && !sqlite3_stricmp(a, "schema_version"))
            return SQLITE_OK;
        return a && (!sqlite3_stricmp(a, "table_info") || !sqlite3_stricmp(a, "index_list") ||
                     (!b && !sqlite3_stricmp(a, "user_version"))) ? SQLITE_OK : SQLITE_DENY;
    default:
        return SQLITE_DENY;
    }
}

int ConsoleSession::connect()
{
    auto access = _policy ? _policy->access(_database) : SqlSettings::Access::Write;
    if (_database.empty() || access == SqlSettings::Access::Disabled)
        return SQLITE_AUTH;
    if (_db)
        return SQLITE_OK;
    _restricted = access == SqlSettings::Access::Read;
    int flags = !_restricted && _access == Access::Disposable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    auto file = _database == "demo" ? _path : _catalog.lookup(_database).string();
    if (file.empty())
        return SQLITE_CANTOPEN;
    int rc = sqlite3_open_v2(file.c_str(), &_db, flags | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (rc == SQLITE_OK && !_restricted && _access == Access::Disposable)
        rc = sqlite3_exec(_db, "PRAGMA max_page_count=2048", nullptr, nullptr, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_db_config(_db, SQLITE_DBCONFIG_ENABLE_FKEY, 1, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_busy_timeout(_db, 100);
    if (rc == SQLITE_OK)
        rc = sqlite3_db_config(_db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_db_config(_db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_set_authorizer(_db, authorize, this);
    if (rc != SQLITE_OK)
    {
        sqlite3_close_v2(_db);
        _db = nullptr;
        return rc;
    }
    sqlite3_limit(_db, SQLITE_LIMIT_LENGTH, 65536);
    sqlite3_limit(_db, SQLITE_LIMIT_VARIABLE_NUMBER, 16);
    sqlite3_limit(_db, SQLITE_LIMIT_EXPR_DEPTH, 64);
    sqlite3_limit(_db, SQLITE_LIMIT_ATTACHED, 0);
    sqlite3_rollback_hook(_db, [](void *ctx) {
        static_cast<ConsoleSession *>(ctx)->_rolledBack = true;
    }, this);
    sqlite3_update_hook(_db, [](void *ctx, int op, const char *, const char *, sqlite3_int64 id) {
        auto &self = *static_cast<ConsoleSession *>(ctx);
        if (op == SQLITE_INSERT)
        {
            self._inserted = true;
            self._rowid = id;
        }
    }, this);
    sqlite3_progress_handler(_db, 100, progress, this);
    return SQLITE_OK;
}

int ConsoleSession::bind(sqlite3_stmt *stmt, Bytes params)
{
    std::array<bool, 17> bound{};
    while (!params.empty())
    {
        size_t len = params[0];
        if (!len || len > 16 || params.size() < len + 4)
            return SQLITE_RANGE;
        std::string name(":");
        name += text(params.subspan(1, len));
        int index = sqlite3_bind_parameter_index(stmt, name.c_str());
        params = params.subspan(1 + len);
        auto type = params[0];
        size_t size = word(params.subspan(1));
        params = params.subspan(3);
        if (!index || index > 16 || bound[index] || size > params.size())
            return SQLITE_RANGE;
        bound[index] = true;
        auto value = text(params.first(size));
        int rc = SQLITE_MISMATCH;
        if (type == 'I')
        {
            int64_t integer{};
            auto end = value.data() + size;
            auto parsed = std::from_chars(value.data(), end, integer);
            if (parsed.ec == std::errc{} && parsed.ptr == end)
                rc = sqlite3_bind_int64(stmt, index, integer);
        }
        else if (type == 'T')
            rc = sqlite3_bind_text(stmt, index, value.data(), size, SQLITE_TRANSIENT);
        else if (type == 'N' && !size)
            rc = sqlite3_bind_null(stmt, index);
        if (rc != SQLITE_OK)
            return rc;
        params = params.subspan(size);
    }
    for (int i = 1; i <= sqlite3_bind_parameter_count(stmt); ++i)
        if (!bound[i])
            return SQLITE_RANGE;
    return SQLITE_OK;
}

void ConsoleSession::execute(Bytes body)
{
    if (body.size() < 3 || body[0] > 16 || body.size() < size_t(body[0]) + 3)
        return fail(Error::Request, "Invalid name");
    auto name = text(body.subspan(1, body[0]));
    if (name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != name.npos)
        return fail(Error::Request, "Invalid result name");
    body = body.subspan(name.size() + 1);
    size_t size = word(body);
    if (!size || size > body.size() - 2)
        return fail(Error::Request, "Invalid SQL length");
    auto sql = text(body.subspan(2, size));
    if (sql.find_first_not_of(" ") == sql.npos ||
        std::any_of(sql.begin(), sql.end(), [](unsigned char c) { return c < 32 || c > 126; }))
        return fail(Error::Request, "Use printable ASCII");
    int rc = connect();
    if (rc != SQLITE_OK)
        return sqlError(rc);
    _mutation = 0;
    _inserted = false;
    const char *tail = nullptr;
    sqlite3_stmt *raw = nullptr;
    rc = sqlite3_prepare_v3(_db, sql.data(), size, SQLITE_PREPARE_NO_VTAB, &raw, &tail);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    if (rc != SQLITE_OK)
        return sqlError(rc);
    if (!stmt || std::string_view(tail, sql.data() + size - tail).find_first_not_of(" ") != sql.npos)
        return fail(Error::Request, "Submit one statement");
    rc = bind(raw, body.subspan(2 + size));
    if (rc != SQLITE_OK)
        return fail(Error::Request, "Invalid or missing binding", rc);
    if (_cancel)
        return sqlError(SQLITE_INTERRUPT);
    if (sqlite3_column_count(raw))
    {
        if (!sqlite3_stmt_readonly(raw))
            return fail(Error::Request, "RETURNING is unavailable");
        return materialize(raw, name, body.subspan(2 + size));
    }
    if (!name.empty() || _access != Access::Disposable)
        return fail(Error::Request, "Expected a row query");
    rc = sqlite3_step(raw);
    if (rc != SQLITE_DONE)
        return sqlError(rc);
    if (_mutation == -1)
        for (auto &item : _objects)
            if (item && item->database == _database)
                item->sources.clear();
    auto changes = sqlite3_changes64(_db);
    bool inserted = _mutation == SQLITE_INSERT && _inserted && changes &&
                    sqlite3_last_insert_rowid(_db) == _rowid;
    if (field(_output, _mutation > 0 ? 'I' : 'N', _mutation > 0 ? std::to_string(changes) : "").is_error() ||
        field(_output, inserted ? 'I' : 'N', inserted ? std::to_string(_rowid) : "").is_error())
        fail(Error::Quota, "Summary too large");
}

size_t ConsoleSession::spoolBytes() const
{
    size_t total = 0;
    for (const auto &object : _objects)
        if (object)
            total += object->used;
    return total;
}

void ConsoleSession::materialize(sqlite3_stmt *stmt, std::string_view name, Bytes params)
{
    auto slot = _objects.end();
    size_t used = 0;
    for (auto it = _objects.begin(); it != _objects.end(); ++it)
    {
        if (*it)
        {
            used += (*it)->used;
            if ((*it)->name == name)
                slot = it;
        }
        else if (slot == _objects.end())
            slot = it;
    }
    int columns = sqlite3_column_count(stmt);
    size_t labelBytes = 0;
    if (slot == _objects.end() || columns > 16)
        return fail(Error::Quota, "Too many results or columns");
    auto result = std::make_unique<ResultSnapshot>();
    result->name = name;
    result->database = _database;
    result->columns = columns;
    for (int i = 0; i < columns; ++i)
    {
        const char *label = sqlite3_column_name(stmt, i);
        if (!label)
            return sqlError(SQLITE_NOMEM);
        labelBytes += std::strlen(label) + 1;
        if (labelBytes > 256 || field(_output, 'T', label).is_error())
            return fail(Error::Quota, "Labels too long");
    }
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> keyed(
        name.empty() ? nullptr : withKey(stmt, *result, params), sqlite3_finalize);
    if (keyed)
        stmt = keyed.get();
    int rc;
    ByteBuffer row;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        if (_cancel || Clock::now() >= _deadline)
            return sqlError(SQLITE_INTERRUPT);
        if (result->count >= 4096)
            return fail(Error::Quota, "Limit 4096 rows");
        if (keyed)
        {
            for (size_t i = 0; i < result->sources.size(); ++i)
            {
                if (sqlite3_column_type(stmt, columns + i) != SQLITE_INTEGER)
                {
                    result->sources.clear();
                    break;
                }
                result->sources[i].keys.push_back(sqlite3_column_int64(stmt, columns + i));
            }
        }
        row.clear();
        for (int i = 0; i < columns; ++i)
        {
            int code = encode(stmt, i, row);
            if (code != SQLITE_OK)
                return sqlError(code);
        }
        if (used + result->used + row.size() + sizeof(long) + 2 > ResultSnapshot::quota)
            return fail(Error::Quota, "Snapshot limit");
        if (result->append(row).is_error())
            return fail(Error::Storage, "Cannot write snapshot");
    }
    if (rc != SQLITE_DONE)
        return sqlError(rc);
    if (result->count && result->readRow(1, row).is_error())
        return fail(Error::Storage, "Cannot finish snapshot");
    result->index = result->count ? 1 : 0;
    result->handle = _outcome.id;
    describe(*result);
    *slot = std::move(result);
}

bool ConsoleSession::owns(std::string_view name) const
{
    return _database == name || std::ranges::any_of(_objects, [&](const auto &item) {
        return item && item->database == name;
    });
}

void ConsoleSession::manage(char op, std::string_view name)
{
    if (_catalogPaused && !(op == 'U' && name == "demo"))
        return fail(Error::Request, "Catalog paused until restart");
    if (op == 'H' && name.empty())
    {
        std::vector<std::string> names{"demo"};
        if (_catalog.configured() && _catalog.list(names).is_error())
            return fail(Error::Storage, "Check private catalog directory");
        for (const auto &entry : names)
            if (field(_output, 'T', entry).is_error())
                return fail(Error::Quota, "Too many databases");
        return;
    }
    if (!_catalog.configured() || !DatabaseCatalog::valid(name))
        return fail(Error::Request, "Manager disabled or invalid name");
    if (_db && !sqlite3_get_autocommit(_db))
        return fail(Error::Request, "Finish transaction first");
    if (op == 'C')
    {
        if (_catalog.create(name) != DatabaseCatalog::Change::Complete)
            fail(Error::Storage, "Cannot create database");
        return;
    }
    if (op == 'U')
    {
        if (name == _database && !_restricted)
            return;
        auto restricted = _restricted;
        sqlite3 *previous = _db;
        auto previousName = _database;
        _db = nullptr;
        _database = name;
        int rc = connect();
        if (rc != SQLITE_OK)
        {
            _database = previousName;
            _db = previous;
            _restricted = restricted;
            return fail(Error::Storage, "Cannot open database", rc);
        }
        if (previous)
            sqlite3_close_v2(previous);
        return;
    }
    if (op != 'K' || name == "demo" || name == _database)
        return fail(Error::Request, "Active or protected database");
    for (const auto &item : _objects)
        if (item && item->database == name)
            return fail(Error::Object, "Drop dependent results first");
    if (_catalog.remove(name) != DatabaseCatalog::Change::Complete)
        fail(Error::Storage, "Cannot drop database");
}
