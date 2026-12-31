#ifdef FN_REBUILD_TEST
#include "SqlRebuild.h"
namespace TableRebuild = SqlRebuild;
#else
#include "TableRebuild.h"
#endif
#include "QueryProtocol.h"
#include "DatabaseCatalog.h"
#include "QueryText.h"
#include <algorithm>
#include <charconv>
#include <cstdlib>

namespace
{
using Op = QueryProtocol::Operation;
// This build implements all 38 query features. Grants are checked separately.
constexpr uint64_t features = 0x3fffffffffULL;

bool opening(Op op)
{
    return op == Op::Open || op == Op::OpenConfirmed || op == Op::OpenSave || op == Op::OpenReload || op == Op::OpenBind ||
           op == Op::OpenRaw || op == Op::OpenStream || op == Op::OpenBinary || op == Op::OpenAsync || op == Op::OpenCancel;
}

bool executing(Op op)
{
    return op == Op::Execute || op == Op::Reload;
}

bool saving(Op op)
{
    return op == Op::Save || op == Op::SaveAll;
}

QueryProtocol::Token freshToken()
{
    QueryProtocol::Token token;
    do
    {
        sqlite3_randomness(token.size(), token.data());
    } while (token == QueryProtocol::Token{});
    return token;
}

uint16_t idleSetting(const char *key, uint16_t fallback)
{
    const char *value = std::getenv(key);
    if (!value)
        return fallback;
    uint16_t minutes{};
    auto end = value + std::strlen(value);
    auto parsed = std::from_chars(value, end, minutes);
    return parsed.ec == std::errc{} && parsed.ptr == end && minutes ? minutes : fallback;
}

std::string normalize(std::string_view value)
{
    std::string name(value);
    for (char &letter : name)
        if (letter >= 'A' && letter <= 'Z')
            letter += 'a' - 'A';
    return name;
}

}

QueryProtocol::QueryProtocol(const char *path, const char *root, const char *archive, ReadQuery::Access access,
                             QueryLimits limits)
    : _limits(limits), _cleanMinutes(idleSetting("FUJINET_QUERY_IDLE_MINUTES", 60)),
      _uploadMinutes(std::min(_cleanMinutes, idleSetting("FUJINET_QUERY_UPLOAD_MINUTES", 5))),
      _catalog(root), _access(access), _path(path), _root(root ? root : ""), _archive(archive ? archive : ""),
      _challenge(freshToken())
{
    _catalog.protect(_path);
    _catalog.protect(_archive);
}

void QueryProtocol::Channel::touch()
{
    if (!busy && open)
        expiry = Clock::now() + std::chrono::minutes(status.idleMinutes);
}

QueryProtocol::Clock::time_point QueryProtocol::expiry() const
{
    auto deadline = Clock::time_point::max();
    for (const auto &channel : _channels)
        deadline = std::min(deadline, channel.expiry);
    return deadline;
}

void QueryProtocol::expire(Clock::time_point now)
{
    auto earliest = expiry();
    if (_cleanup != idle || earliest == Clock::time_point::max() || earliest > now)
        return;
    for (uint8_t idx = 0; idx < control; ++idx)
    {
        auto &channel = _channels[idx];
        if (channel.expiry != earliest)
            continue;
        _cleanup = idx;
        channel.expiry = Clock::time_point::max();
        channel.expired = true;
        channel.unconfirmed = false;
        channel.open = false;
        channel.row.clear();
        channel.temporary.clear();
        channel.status = {};
        channel.status.header = channel.request;
        channel.status.header.flags = 3;
        channel.status.header.error = static_cast<uint8_t>(Error::Stale);
        return;
    }
}

void QueryProtocol::Channel::clear()
{
    query.close();
    edit.clear();
    ReadQuery::Bindings{}.swap(values);
    bindIndex = 0;
    cancelEnabled = asyncEnabled = binaryEnabled = streamEnabled = rawEnabled = false;
    rawRow = 0;
    ByteBuffer{}.swap(raw);
    binding = reload = saving = editing = poisoned = false;
    config = 2;
    sqlState = sqlOutcome = 0;
    confirmedClient = diagnostics = errorsOnly = discovery = false;
    issue = {};
    sqlCode = 0;
    execution = {};
    projection.order.clear();
    candidate.clear();
    upload = {};
    database.clear();
    std::string{}.swap(prefix);
}

void QueryProtocol::clearExpired()
{
    if (_cleanup < control)
        _channels[_cleanup].clear();
    _cleanup = idle;
}

void QueryProtocol::clear()
{
    _failedOpen = {};
    for (auto &channel : _channels)
        channel.clear();
}

success_is_true QueryProtocol::receive(Bytes data)
{
    if (data.size() < sizeof(Header) || data.size() > 256)
        RETURN_ERROR_AS_FALSE();
    Header header;
    std::memcpy(&header, data.data(), sizeof(header));
    if (header.major != 3 || header.minor || header.error || header.flags != 3 ||
        header.size != data.size()-sizeof(header) || header.total != header.size)
        RETURN_ERROR_AS_FALSE();
    bool start = header.operation == Operation::Start;
    if (header.slot > control || start != (header.slot == control))
        RETURN_ERROR_AS_FALSE();
    auto &channel = _channels[header.slot];
    if (!start && _channels[control].busy)
        RETURN_ERROR_AS_FALSE();
    if (!channel.expired && std::ranges::equal(data, channel.last))
    {
        channel.touch();
        RETURN_SUCCESS_AS_TRUE();
    }
    if (channel.busy || channel.unconfirmed || (channel.open && saving(channel.request.operation) && channel.status.outcome == 4))
        RETURN_ERROR_AS_FALSE();
    if (start)
    {
        if (header.session != _challenge || header.generation || header.sequence != 1 ||
            header.offset || header.size != 8)
            RETURN_ERROR_AS_FALSE();
        u16le_t profile{};
        std::memcpy(&profile, data.data()+sizeof(Header), sizeof(profile));
        if (!profileError(profile, features).empty())
            RETURN_ERROR_AS_FALSE();
    }
    else
    {
        if (header.session != _session || _session == Token{} || !header.sequence || !header.generation)
            RETURN_ERROR_AS_FALSE();
        if (opening(header.operation))
        {
            if (channel.open || header.generation != channel.request.generation + 1 || header.sequence != 1)
                RETURN_ERROR_AS_FALSE();
        }
        else if (!channel.open || header.generation != channel.request.generation ||
                 header.sequence != channel.request.sequence + 1)
            RETURN_ERROR_AS_FALSE();
    }
    channel.cancellable = header.operation == Operation::Execute && channel.cancelEnabled &&
                          (channel.status.config & QueryText::asyncSql);
    channel.cancelRequested = false;
    channel.request = header;
    channel.last.assign(data.begin(), data.end());
    channel.busy = true;
    channel.expired = false;
    channel.expiry = Clock::time_point::max();
    if (!pending())
        _active = header.slot;
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true QueryProtocol::acknowledge(Bytes data)
{
    if (data.size() != sizeof(Header) || data[2] > control || _channels[control].busy)
        RETURN_ERROR_AS_FALSE();
    auto &channel = _channels[data[2]];
    if (channel.expired || channel.last.empty() || data[31] ||
        std::memcmp(data.data(), &channel.request, 20) ||
        std::any_of(data.begin()+20, data.begin()+30, [](uint8_t byte){ return byte != 0; }))
        RETURN_ERROR_AS_FALSE();
    if (data[30] == 2 && channel.cancellable && (channel.busy || channel.unconfirmed))
    {
        if (channel.busy)
            channel.cancelRequested = true;
        RETURN_SUCCESS_AS_TRUE();
    }
    if (data[30] != 1 || channel.busy)
        RETURN_ERROR_AS_FALSE();
    channel.unconfirmed = false;
    channel.touch();
    RETURN_SUCCESS_AS_TRUE();
}

std::string_view QueryProtocol::profileError(uint16_t profile, uint64_t available)
{
    if (profile != 1)
        return "NEED Q PROFILE 1";
    if ((available & requiredFeatures) != requiredFeatures)
        return "MISSING FEATURES";
    return {};
}

success_is_true QueryProtocol::read(char command, uint16_t aux, Frame &frame, size_t &size)
{
    frame.fill(0);
    if (command == 'H')
    {
        static_assert(control == 8 && Frame{}.size() == 256);
        auto error = profileError(aux, features);
        frame[0] = 'Q';
        frame[1] = 'D';
        frame[2] = 3;
        frame[12] = 1;
        frame[13] = 32;
        if (error.empty())
        {
            frame[14] = 1;
            std::copy(_challenge.begin(), _challenge.end(), frame.begin()+4);
        }
        else
        {
            frame[15] = 1;
            std::fill_n(frame.begin()+16, 16, ' ');
            std::copy_n(error.begin(), std::min<size_t>(16, error.size()), frame.begin()+16);
        }
        size = 32;
        RETURN_SUCCESS_AS_TRUE();
    }
    if (_channels[control].busy && !(command == 'U' && aux == control))
        RETURN_ERROR_AS_FALSE();
    if (command == 'U' && aux <= control)
    {
        auto &channel = _channels[aux];
        Status status = channel.status;
        if (channel.busy)
        {
            status = {};
            status.header = channel.request;
            status.header.flags = 1;
            status.flags = 0;
        }
        else
        {
            channel.touch();
            if (channel.unconfirmed)
                status.flags &= ~16;
        }
        size = sizeof(status);
        std::memcpy(frame.data(), &status, size);
        RETURN_SUCCESS_AS_TRUE();
    }
    unsigned slot = aux / 4096;
    if (command != 'Y' || slot >= control)
        RETURN_ERROR_AS_FALSE();
    auto &channel = _channels[slot];
    if (channel.busy || !channel.open || (channel.unconfirmed && (channel.config & QueryText::asyncSql) &&
        channel.request.operation == Operation::Execute))
        RETURN_ERROR_AS_FALSE();
    bool temporary = aux & 0x800;
    bool raw = !temporary && (aux & 0x400);
    const auto &row = raw ? channel.raw : temporary ? channel.temporary : channel.row;
    size_t offset = (aux % (raw ? 1024 : 2048)) * 224U;
    if (offset >= row.size())
        RETURN_ERROR_AS_FALSE();
    Header header = raw ? channel.pin : temporary ? channel.temporaryStream : channel.stream;
    header.offset = offset;
    header.total = row.size();
    header.size = std::min<size_t>(224, row.size()-offset);
    header.flags = offset + header.size == row.size();
    std::memcpy(frame.data(), &header, sizeof(header));
    std::copy_n(row.begin()+offset, header.size, frame.begin()+sizeof(header));
    size = frame.size();
    channel.touch();
    RETURN_SUCCESS_AS_TRUE();
}

QueryProtocol::Error QueryProtocol::open(Channel &channel, std::string_view name)
{
    auto canonical = normalize(name);
    if (!TableRebuild::reserved.empty() && (canonical == TableRebuild::reserved || canonical == "@catalog"))
        return Error::Busy;
    if (canonical == "@errors" && channel.diagnostics)
    {
        if (channel.config & ~2)
            return Error::Unsupported;
        channel.errorsOnly = true;
        channel.config = 2;
        return Error::None;
    }
    if (channel.discovery && (canonical == "@system" || canonical == "@catalog"))
    {
        bool system = canonical == "@system";
        if (channel.config & ~(system ? 2 : 35))
            return Error::Unsupported;
        if (!system && (!_permissions.managed || !_catalog.privateRoot()))
            return Error::Permission;
        if (system || !_permissions.administer)
            channel.config |= 2;
        channel.database = canonical;
        return Error::None;
    }
    if (!DatabaseCatalog::valid(canonical))
        return Error::Missing;
    const std::string *path = nullptr;
    if (canonical == "books" && !_path.empty())
        path = &_path;
    if (canonical == "archive" && !_archive.empty() && std::filesystem::path(_archive).is_absolute())
        path = &_archive;
    if (!path)
    {
        if (!channel.discovery || !_permissions.managed || _catalog.reserved(canonical))
            return Error::Missing;
        auto file = _catalog.lookup(canonical);
        if (file.empty())
            return Error::Missing;
        auto policy = _policy ? _policy->access(canonical) : SqlSettings::Access::Write;
        if (policy == SqlSettings::Access::Disabled)
            return Error::Permission;
        if (!_permissions.writable || policy == SqlSettings::Access::Read)
            channel.config |= 2;
        auto access = channel.config & 2 ? ReadQuery::Access::ReadOnly : ReadQuery::Access::Disposable;
        if (channel.query.open(file.string(), access) != SQLITE_OK)
            return Error::Missing;
        channel.database = canonical;
        return Error::None;
    }

    auto policy = aliasAccess(canonical, *path, channel.confirmedClient && !(channel.config & 2), SIZE_MAX);
    if (!policy)
        return Error::Missing;
    auto access = *policy;
    if (access == ReadQuery::Access::ReadOnly)
        channel.config |= 2;
    if (channel.query.open(*path, access) != SQLITE_OK)
        return Error::Missing;
    channel.database = canonical;
    return Error::None;
}

QueryProtocol::Error QueryProtocol::perform(Channel &channel, size_t budget)
{
    std::string_view body(reinterpret_cast<const char *>(channel.last.data()+sizeof(Header)), channel.request.size);
    auto op = channel.request.operation;
    if (!TableRebuild::reserved.empty() && op != Operation::Start && !opening(op) &&
        (channel.database == TableRebuild::reserved || channel.database == "@catalog") &&
        op != Operation::Meta && op != Operation::Name && op != Operation::Fields &&
        op != Operation::Field && op != Operation::Position && op != Operation::Seek && op != Operation::Close)
        return Error::Busy;
    if (_policy && op != Operation::Close && op != Operation::Meta &&
        _policy->rules.contains(channel.database) && _policy->access(channel.database) == SqlSettings::Access::Disabled)
        return Error::Permission;
    if (channel.rawRow && op != Operation::Meta && op != Operation::Seek &&
        op != Operation::Finish && op != Operation::Abandon && op != Operation::Close)
        return Error::Busy;
    if (channel.edit.streaming() && op != Operation::Close && op != Operation::Abandon)
    {
        if (channel.poisoned)
            return Error::Busy;
        if (op != Operation::StreamPart && op != Operation::WriteChunk && op != Operation::Finish)
            return Error::Busy;
        if (channel.request.offset != channel.edit.offset())
        {
            channel.poisoned = true;
            return Error::Request;
        }
        if (op == Operation::Finish)
            return editCommand(channel, body, budget);
        using State = QueryEdits::Result;
        if (op == Operation::WriteChunk)
        {
            u16le_t length{};
            if (body.size() != sizeof(length))
                return Error::Request;
            std::memcpy(&length, body.data(), sizeof(length));
            if (!length)
                return Error::Request;
            auto state = channel.edit.beginWindow(length);
            if (state == State::Limit)
                return Error::Limit;
            return state == State::Pending ? Error::None : Error::Busy;
        }
        if (channel.edit.appendFragment(body) != State::Pending)
        {
            channel.poisoned = true;
            return Error::InvalidValue;
        }
        return Error::None;
    }
    if (op == Operation::BindPart || op == Operation::BindFinal)
        return bindCommand(channel, body, budget);
    if (channel.bindIndex && op != Operation::Abandon && op != Operation::Close)
        return Error::Busy;
    if (op == Operation::ValuePart || op == Operation::Value)
        return editCommand(channel, body, budget);
    if ((channel.edit.active() || channel.poisoned) && op != Operation::Abandon && op != Operation::Close)
        return Error::Busy;
    if (channel.request.operation != Operation::Execute && channel.request.operation != Operation::Append &&
        channel.request.operation != Operation::List &&
        channel.request.offset)
        return Error::Request;
    if ((channel.errorsOnly || channel.database == "@system") && channel.request.operation != Operation::Meta &&
        channel.request.operation != Operation::Abandon && channel.request.operation != Operation::Close)
        return Error::Unsupported;
    switch (channel.request.operation)
    {
    case Operation::Start:
        clear();
        _handler.clear();
        for (unsigned i : {2,4,6})
        {
            u16le_t part{};
            std::memcpy(&part, body.data()+i, 2);
            _handler += (i == 2 ? "" : ".") + std::to_string(static_cast<uint16_t>(part));
        }
        _next = freshToken();
        channel.completed.echo = channel.request.session;
        do
            channel.completed.header.session = freshToken();
        while (channel.completed.header.session == channel.request.session);
        return Error::None;
    case Operation::OpenBinary:
    case Operation::OpenCancel:
    case Operation::OpenAsync:
    case Operation::OpenStream:
    case Operation::OpenRaw:
    case Operation::OpenBind:
    case Operation::OpenReload:
    case Operation::OpenSave:
    case Operation::OpenConfirmed:
    case Operation::Open:
    {
        if ((op == Operation::OpenReload || op == Operation::OpenBind || op == Operation::OpenRaw ||
             op == Operation::OpenStream || op == Operation::OpenBinary || op == Operation::OpenAsync ||
             op == Operation::OpenCancel) &&
            budget < Channel::provenance)
            return Error::Limit;
        channel.cancelEnabled = op == Operation::OpenCancel;
        channel.asyncEnabled = channel.cancelEnabled || op == Operation::OpenAsync;
        channel.binaryEnabled = channel.asyncEnabled || op == Operation::OpenBinary;
        auto limits = _limits;
        if (!channel.binaryEnabled)
        {
            limits.rows = std::min(limits.rows, QueryLimits{}.rows);
            limits.columns = std::min(limits.columns, QueryLimits{}.columns);
        }
        channel.query.setLimits(limits);
        channel.streamEnabled = channel.binaryEnabled || op == Operation::OpenStream;
        channel.rawEnabled = channel.streamEnabled || op == Operation::OpenRaw;
        channel.binding = channel.rawEnabled || op == Operation::OpenBind;
        channel.query.enableBinding(channel.binding);
        channel.reload = channel.binding || op == Operation::OpenReload;
        channel.query.enableReload(channel.reload);
        channel.saving = channel.reload || op == Operation::OpenSave;
        channel.confirmedClient = channel.saving || op == Operation::OpenConfirmed;
        channel.diagnostics = channel.confirmedClient && body.size() > 1 && !body[1];
        channel.discovery = channel.diagnostics && (body.front() & 128);
        channel.editing = channel.discovery && (body.front() & 64);
        if (channel.saving && !channel.editing)
            return Error::Request;
        channel.query.enableSave(channel.saving);
        const uint8_t allowed = channel.asyncEnabled ? 0xff : channel.binaryEnabled ? 0xfb : channel.editing ? 0xf3 :
                                channel.discovery ? 0xb3 : channel.diagnostics ? 0x33 : 0x23;
        if (body.empty() || (static_cast<uint8_t>(body.front()) & ~allowed))
            return Error::Unsupported;
        channel.config = body.front() & 63;
        if ((channel.config & QueryText::asyncSql) && body.substr(2).starts_with("@"))
            return Error::Unsupported;
        if ((channel.config & QueryText::binaryRows) && ((channel.config & 32) || body.substr(2).starts_with("@")))
            return Error::Unsupported;
        return open(channel, body.substr(channel.diagnostics ? 2 : 1));
    }
    case Operation::Bind:
    case Operation::ClearBinds:
        return bindCommand(channel, body, budget);
    case Operation::Reload:
        if (!channel.values.empty())
            return Error::Parameter;
        if (!channel.reload || channel.database.starts_with("@"))
            return Error::Unsupported;
        if (!body.empty())
            return Error::Request;
        if (!channel.prefix.empty())
            return Error::Busy;
        if (!channel.query.result() || channel.query.result()->originSql.empty())
            return Error::Position;
        if (channel.dirty())
            return Error::Dirty;
        return execute(channel, std::string(channel.query.result()->originSql), budget);
    case Operation::Save:
    case Operation::SaveAll:
    {
        if (!channel.saving || channel.database.starts_with("@"))
            return Error::Unsupported;
        if (body.size() != 4)
            return Error::Request;
        if (channel.config & 2)
            return Error::Permission;
        if (channel.query.transaction() || !channel.prefix.empty())
            return Error::Busy;
        u32le_t target{};
        std::memcpy(&target, body.data(), 4);
        if (!channel.query.result() || (!target && op == Operation::Save) ||
            (target && target != channel.query.position()))
            return Error::Position;
        channel.acceptedSave = true;
        bool changed = false;
        int rc = channel.query.save(op == Operation::Save ? channel.query.position() : 0, budget,
            [&](const ByteBuffer &typed, ByteBuffer &row) {
                ByteBuffer full;
                if (QueryText::renderRow(typed, full, {}, channel.config) != SQLITE_OK)
                    return SQLITE_TOOBIG;
                return QueryText::renderRow(typed, row, channel.projection, channel.config);
            }, changed);
        if (rc != SQLITE_OK)
        {
            if (channel.query.execution().engine)
                channel.completed.sqlite = rc;
            if (rc == SQLITE_FULL)
                return Error::Full;
            return rc == SQLITE_CONSTRAINT && channel.query.execution().engine ? Error::SQL : Error::Validation;
        }
        if (changed && target)
        {
            channel.completed.available = 1;
            channel.publish = Channel::Publication::Ordinary;
        }
        else if (changed)
            channel.query.takeRow();
        return Error::None;
    }
    case Operation::Guard:
        if (!channel.editing || channel.database.starts_with("@"))
            return Error::Unsupported;
        if (!body.empty())
            return Error::Request;
        if (channel.dirty())
            return Error::Dirty;
        return channel.query.transaction() || !channel.prefix.empty() ? Error::Busy : Error::None;
    case Operation::StreamWrite:
    case Operation::Edit:
    case Operation::EditFields:
    case Operation::Revert:
        return editCommand(channel, body, budget);
    case Operation::Seek:
    {
        if (!channel.rawRow)
            return Error::Unsupported;
        uint32_t target{};
        auto parsed = std::from_chars(body.data(), body.data()+body.size(), target);
        if (parsed.ec != std::errc{} || parsed.ptr != body.data()+body.size())
            return Error::Request;
        if (target > channel.raw.size())
            return Error::Position;
        channel.completed.available = target;
        return Error::None;
    }
    case Operation::Finish:
        if (!channel.rawRow || !body.empty())
            return Error::Request;
        channel.rawRow = 0;
        ByteBuffer{}.swap(channel.raw);
        return Error::None;
    case Operation::Raw:
        if (!channel.rawEnabled || channel.database.starts_with("@"))
            return Error::Unsupported;
        if (body.size() != 7)
            return Error::Request;
        [[fallthrough]];
    case Operation::Meta:
    case Operation::Config:
        return inspect(channel, body, budget);
    case Operation::Position:
    {
        u32le_t position{};
        if (body.size() != sizeof(position) || !channel.prefix.empty())
            return Error::Request;
        std::memcpy(&position, body.data(), sizeof(position));
        int code = channel.query.selectRow(position, [&](const auto &typed, auto &row) {
            return QueryText::renderRow(typed, row, channel.projection, channel.config);
        });
        if (code == SQLITE_RANGE)
            return Error::Position;
        if (code == SQLITE_TOOBIG)
            return Error::Limit;
        return code == SQLITE_OK ? Error::None : Error::Storage;
    }
    case Operation::Close:
        if (!body.empty())
            return Error::Request;
        channel.clear();
        return Error::None;
    case Operation::Abandon:
        if (!body.empty())
            return Error::Request;
        std::string{}.swap(channel.prefix);
        channel.edit.clear();
        channel.bindIndex = 0;
        channel.poisoned = false;
        return Error::None;
    case Operation::Field:
    case Operation::Name:
    case Operation::Fields:
        return select(channel, body);
    case Operation::List:
    case Operation::Append:
    case Operation::Execute:
        break;
    default:
        return Error::Unsupported;
    }
    auto domain = channel.request.operation == Operation::List ? Operation::List : Operation::Append;
    if ((!channel.prefix.empty() && channel.upload != domain) ||
        channel.request.offset != channel.prefix.size() || channel.prefix.size()+body.size() > 4096 ||
        std::any_of(body.begin(), body.end(), [](unsigned char byte){ return byte < 32 || byte > 126; }))
        return Error::Request;
    channel.upload = domain;
    channel.prefix.append(body);
    if (op != Operation::Execute)
        return Error::None;
    if (channel.database == "@catalog")
    {
        auto start = Clock::now();
        auto error = catalogCommand(channel, budget);
        channel.prefix.clear();
        if (error == Error::None)
        {
            ReadQuery::Execution summary;
            summary.hasResult = channel.publish == Channel::Publication::Ordinary;
            summary.micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
            channel.query.restoreExecution(summary);
        }
        return error;
    }
    auto error = execute(channel, channel.prefix, budget);
    channel.prefix.clear();
    return error;
}

QueryProtocol::Error QueryProtocol::execute(Channel &channel, const std::string &sql, size_t budget)
{
    const auto &values = channel.request.operation == Operation::Reload ?
                         channel.query.result()->originBindings : channel.values;
    int code = channel.query.execute(sql, budget, [&](const auto &typed, auto &row) {
        return QueryText::renderRow(typed, row, {}, channel.config);
    }, values, channel.cancellable ? &channel.cancelRequested : nullptr);
    if (channel.query.execution().cancelled)
    {
        channel.completed.sqlite = channel.query.execution().extended;
        return Error::Cancelled;
    }
    if (code == SQLITE_OK && channel.query.execution().hasResult)
    {
        channel.projection.order.clear();
        channel.publish = Channel::Publication::Ordinary;
    }
    channel.completed.sqlite = code;
    if (code == SQLITE_RANGE && channel.binding)
        return Error::Parameter;
    if (code == SQLITE_BUSY && channel.dirty() && !channel.query.execution().engine)
        return Error::Dirty;
    if (channel.diagnostics && code == SQLITE_FULL)
        return Error::Full;
    if (code == SQLITE_TOOBIG)
        return Error::Limit;
    if (code == SQLITE_IOERR)
        return Error::Storage;
    if (code == SQLITE_AUTH || code == SQLITE_READONLY)
        return Error::Permission;
    return code == SQLITE_OK ? Error::None : Error::SQL;
}

void QueryProtocol::process(size_t legacyBytes)
{
    // START can arrive after selection but before worker dispatch.
    if (_active != control && _channels[control].busy)
        return;
    auto &channel = _channels[_active];
    auto &completed = channel.completed;
    completed = {};
    completed.header = channel.request;
    size_t used = 0;
    for (const auto &other : _channels)
        used += other.query.bytes()+other.extraCharge();
    constexpr size_t pool = QueryLimits::poolBytes;
    constexpr size_t global = ResultSnapshot::quota + pool;
    channel.publish = {};
    channel.acceptedSave = false;
    auto previous = channel.query.execution();
    auto error = perform(channel, std::min<size_t>({QueryLimits::candidateBytes, pool - std::min(pool, used),
                                                  global - std::min(global, used + legacyBytes)}));
    auto &header = completed.header;
    header.flags = error == Error::None ? 2 : error == Error::Cancelled ? 4 : 3;
    header.error = static_cast<uint8_t>(error);
    completed.outcome = header.flags - 1;
    const auto op = channel.request.operation;
    QueryText::Diagnostic issue{};
    switch (error)
    {
    case Error::None:
    case Error::Cancelled: break;
    case Error::Parameter: issue = {144, "PARAM", "Match SQL slots or clear pending bindings."}; break;
    case Error::BindValue: issue = {144, "BIND", "Invalid parameter value. Abandon the transfer."}; break;
    case Error::Dirty: issue = {144, "DIRTY", "Revert pending edits before replacing or closing."}; break;
    case Error::InvalidValue: issue = {144, "VALUE", "Invalid edit value. Abandon the transfer."}; break;
    case Error::Permission: issue = QueryText::local(135); break;
    case Error::Missing: issue = QueryText::local(170); break;
    case Error::Conflict:
        issue = {144, "CONFLICT", op == Operation::Execute ? "Name exists or cannot be created." :
                 "Select each column only once."};
        break;
    case Error::CatalogSyntax: issue = {144, "CATALOG", "Check command and repeated DROP name."}; break;
    case Error::Spool: issue = {144, "STORAGE", "Cannot access result storage."}; break;
    case Error::Request: issue = QueryText::local(op >= Operation::Field ? 132 : 144); break;
    case Error::Position: issue = QueryText::local(171); break;
    case Error::Unsupported: issue = QueryText::local(146); break;
    case Error::Limit: issue = {144, "QUOTA", "Statement or result exceeds the service limit."}; break;
    case Error::Busy:
        issue = {144, "BUSY", channel.database == "@catalog" ? "Release all database users and results." :
                 "Finish the pending operation first."};
        break;
    case Error::SQL: issue = {144, "POLICY", "Check statement count, parameters and SQL restrictions."}; break;
    default: issue = QueryText::local(144); break;
    }
    if (opening(op))
    {
        _failedOpen[channel.request.slot] = issue;
        if (error != Error::None)
            channel.reload = false;
    }
    if (saving(op))
    {
        if (!channel.acceptedSave)
            completed.outcome = 0;
        else
        {
            if (channel.query.execution().uncertain)
                completed.outcome = 4;
            channel.sqlOutcome = completed.outcome;
            channel.execution = channel.request;
            channel.sqlState = header.flags;
            channel.sqlCode = completed.sqlite;
            issue = {};
        }
    }
    else if (op == Operation::Execute || (op == Operation::Reload && channel.reload))
    {
        const auto &attempt = channel.query.execution();
        bool rejected = channel.edit.streaming() || channel.rawRow || channel.bindIndex ||
                        error == Error::Parameter || error == Error::Request ||
                        channel.errorsOnly || channel.database.starts_with("@") ||
                        (op == Operation::Reload && !completed.sqlite) || attempt.rejected || !attempt.code;
        if (channel.diagnostics && error != Error::None && error != Error::Storage && error != Error::Cancelled && rejected)
        {
            if (attempt.engine && completed.sqlite)
                issue.extended = attempt.extended;
            channel.query.restoreExecution(previous);
            completed.outcome = 0;
        }
        else
        {
            if (op == Operation::Execute)
                ReadQuery::Bindings{}.swap(channel.values);
            if (op == Operation::Execute && !(channel.config & 2) && error == Error::Storage)
                completed.outcome = 4;
            channel.sqlOutcome = completed.outcome;
            channel.execution = channel.request;
            channel.sqlState = header.flags;
            channel.sqlCode = completed.sqlite;
            issue = {};
        }
    }
    else if (op == Operation::Meta || op == Operation::Config)
        completed.sqlite = channel.sqlCode;
    if (op != Operation::Meta)
        channel.issue = issue;
    header.offset = channel.edit.streaming() ? channel.edit.offset() : channel.prefix.size();
    header.size = 32;
    bool transaction = channel.query.transaction();
    bool pendingInput = channel.bindIndex || !channel.prefix.empty() || channel.edit.active() || channel.poisoned;
    completed.idleMinutes = !pendingInput && !transaction ? _cleanMinutes : _uploadMinutes;
    completed.config = channel.config;
    completed.flags = transaction ? 32 : pendingInput || channel.rawRow || channel.dirty() ? 0 : 16;
    if (channel.dirty())
        completed.flags |= 8;
    if (channel.confirmedClient && executing(channel.request.operation) &&
        channel.publish == Channel::Publication::Ordinary)
        completed.available = 1;
    if (auto result = channel.query.result())
    {
        completed.flags |= result->count ? 4 : 6;
        completed.position = channel.query.position();
        completed.count = result->count;
        completed.columns = channel.projection.order.empty() ? result->columns : channel.projection.order.size();
        if (channel.publish == Channel::Publication::Temporary && channel.request.operation < Operation::Meta)
        {
            completed.position = channel.selected;
            completed.columns = channel.selectedCount;
        }
        completed.column = result->count ? 1 : 0;
    }
}

void QueryProtocol::deliver()
{
    auto &channel = _channels[_active];
    channel.busy = false;
    if (_active == control)
    {
        _challenge = _next;
        _session = channel.completed.header.session;
        channel.status = channel.completed;
        for (uint8_t idx = 0; idx < control; ++idx)
        {
            auto &old = _channels[idx];
            old.request = old.stream = {};
            old.status = {};
            old.unconfirmed = false;
            old.busy = old.open = old.expired = false;
            old.last.clear();
            old.row.clear();
            old.temporary.clear();
            old.expiry = Clock::time_point::max();
        }
        _active = idle;
        return;
    }
    // START fences a late completion and all queued requests from the previous host.
    if (_channels[control].busy)
    {
        _active = control;
        return;
    }
    channel.status = channel.completed;
    auto op = channel.request.operation;
    channel.unconfirmed = (op == Operation::Execute && (channel.config & QueryText::asyncSql)) ||
                          (!(channel.config & 2) && (op == Operation::Execute || saving(op) ||
                          (op == Operation::Reload && channel.reload)));
    if (!channel.status.header.error)
    {
        if (opening(channel.request.operation))
            channel.open = true;
        if (channel.request.operation == Operation::Close)
            channel.open = false;
        if (channel.request.operation == Operation::Abandon)
            channel.temporary.clear();
        if (channel.publish == Channel::Publication::Temporary)
        {
            channel.temporaryStream = channel.request;
            channel.temporary = std::move(channel.candidate);
        }
        else if (channel.publish == Channel::Publication::Ordinary ||
                 channel.request.operation == Operation::Position || !channel.open)
        {
            channel.temporary.clear();
            channel.stream = channel.request;
            channel.row = channel.query.takeRow();
        }
    }
    channel.status.header.total = (op == Operation::Raw || op == Operation::Seek) ? channel.raw.size() :
        channel.publish == Channel::Publication::Temporary
        ? channel.temporary.size() : channel.row.size();
    channel.touch();
    for (unsigned step = 1; step < control; ++step)
    {
        auto idx = (_active + step) % control;
        if (_channels[idx].busy)
        {
            _active = idx;
            return;
        }
    }
    _active = idle;
}

QueryProtocol::Error QueryProtocol::select(Channel &channel, std::string_view body)
{
    if (body.size() != 6 || (!channel.prefix.empty() && channel.upload != Operation::List))
        return Error::Request;
    std::string list;
    list.swap(channel.prefix);
    u32le_t position{};
    u16le_t action{};
    std::memcpy(&position, body.data(), sizeof(position));
    std::memcpy(&action, body.data()+4, sizeof(action));
    auto result = channel.query.result();
    if (!result || !position || position > result->count)
        return Error::Position;

    QueryProjection projection;
    auto op = channel.request.operation;
    bool temporary = op == Operation::Field || !action;
    if (op == Operation::Field)
    {
        const auto &visible = channel.projection.order;
        if (!list.empty())
            return Error::Request;
        if (!action || action > (visible.empty() ? result->columns : visible.size()))
            return Error::Position;
        projection.order.push_back(visible.empty() ? action-1 : visible[action-1]);
    }
    else if (action == 2 && op == Operation::Fields)
    {
        if (!list.empty())
            return Error::Request;
    }
    else
    {
        if (action > 1)
            return Error::Request;
        using Lookup = QueryProjection::Error;
        switch (projection.resolve(*result, list, op == Operation::Name))
        {
        case Lookup::Syntax: return Error::Request;
        case Lookup::Ordinal: return Error::Position;
        case Lookup::Missing: return Error::Missing;
        case Lookup::Duplicate: return Error::Conflict;
        case Lookup::None: break;
        }
    }
    if (temporary)
    {
        ByteBuffer typed;
        if (result->effective(position, typed).is_error())
            return Error::Storage;
        channel.candidate.clear();
        if (QueryText::render(typed, channel.candidate, projection, true) != SQLITE_OK)
            return Error::Limit;
        channel.selected = position;
        channel.selectedCount = projection.order.size();
        channel.publish = Channel::Publication::Temporary;
    }
    else
    {
        int code = channel.query.selectRow(position, [&](const auto &typed, auto &row) {
            return QueryText::renderRow(typed, row, projection, channel.config);
        });
        if (code != SQLITE_OK)
            return code == SQLITE_TOOBIG ? Error::Limit : Error::Storage;
        channel.projection = std::move(projection);
        channel.publish = Channel::Publication::Ordinary;
    }
    return Error::None;
}

QueryProtocol::Error QueryProtocol::inspect(Channel &channel, std::string_view body, size_t budget)
{
    if (!channel.prefix.empty())
        return Error::Busy;
    if (body.size() < 7)
        return Error::Request;
    uint8_t category = body[0], property = body[1], flags = body[6];
    u16le_t position{}, delivered{};
    std::memcpy(&position, body.data()+2, 2);
    std::memcpy(&delivered, body.data()+4, 2);
    auto result = channel.query.result();
    bool eof = flags & 2, boundary = flags & 128;
    bool advanced = boundary && !eof && (channel.config & 1);
    auto published = channel.query.position();
    if (channel.rawRow)
    {
        if (position != channel.rawRow || delivered > channel.raw.size() ||
            flags != (delivered == channel.raw.size() ? 64 : 0))
            return Error::Position;
    }
    else if ((flags & ~0xc2) || (boundary && !(flags & 64)) ||
        position != published + advanced || position > (result ? result->count : 0) ||
        (eof && (!result || position != result->count)) ||
        (!position && (delivered || boundary || eof != (result != nullptr))) ||
        (position && eof && !boundary) ||
        (boundary && delivered != channel.row.size()) ||
        (!boundary && position && delivered >= channel.row.size()))
        return Error::Position;

    if (channel.request.operation == Operation::Raw)
    {
        u16le_t ordinal{};
        std::memcpy(&ordinal, body.data(), 2);
        const auto &order = channel.projection.order;
        if (!position || eof || !ordinal || ordinal > (order.empty() ? result->columns : order.size()))
            return Error::Position;
        if (budget < Channel::rawCharge)
            return Error::Limit;
        ByteBuffer typed;
        if (result->effective(position, typed).is_error())
            return Error::Spool;
        auto code = QueryText::pin(typed, order.empty() ? ordinal-1 : order[ordinal-1], channel.raw);
        if (code != QueryText::Error::None)
            return code == QueryText::Error::Unsupported ? Error::Unsupported : Error::Spool;
        channel.pin = channel.request;
        channel.rawRow = position;
        channel.rawColumn = ordinal;
        return Error::None;
    }
    auto suffix = body.substr(7);
    if (channel.database == "@system" && category != 7 && category != 8 && category != 6 && category != 5)
        return Error::Unsupported;
    if (channel.errorsOnly && category != 9)
        return Error::Unsupported;
    if (channel.request.operation == Operation::Config)
    {
        if (!suffix.empty() || (category == 1 && property))
            return Error::Request;
        if (category == 2)
        {
            if (channel.database == "@catalog" && (property & 16))
                return Error::Unsupported;
            if ((property & QueryText::binaryRows) && ((property & 32) || channel.database.starts_with("@")))
                return Error::Unsupported;
            if ((property & QueryText::asyncSql) && channel.database.starts_with("@"))
                return Error::Unsupported;
            if (property & ~(channel.asyncEnabled ? 63 : channel.binaryEnabled ? 59 : channel.diagnostics ? 51 : 35))
                return Error::Unsupported;
            if ((property & 2) && !(channel.config & 2))
                return Error::Permission;
            uint8_t config = property | (channel.config & 2);
            if (((config ^ channel.config) & 41) && position && !eof)
            {
                int code = channel.query.selectRow(position, [&](const auto &typed, auto &row) {
                    return QueryText::renderRow(typed, row, channel.projection, config);
                });
                if (code != SQLITE_OK)
                    return code == SQLITE_TOOBIG ? Error::Limit : Error::Storage;
                channel.publish = Channel::Publication::Ordinary;
            }
            channel.config = config;
            return Error::None;
        }
        if (category != 1)
            return Error::Unsupported;
        category = 6;
        property = 7;
    }

    QueryText::Cursor cursor{position, delivered, flags, channel.config, channel.sqlState,
                             channel.database, channel.query.transaction(), channel.sqlOutcome, channel.editing, channel.saving, channel.rawRow ? channel.rawColumn : uint16_t{}};
    using Issue = QueryText::Error;
    ByteBuffer response;
    Issue resultCode;
    if (channel.discovery && (category == 7 || category == 8))
    {
        size_t used = 0, active = 0;
        for (const auto &other : _channels)
        {
            used += other.query.bytes()+other.extraCharge();
            active += other.query.result() != nullptr;
        }
        uint64_t minutes = channel.query.transaction() ? _uploadMinutes : _cleanMinutes;
        resultCode = QueryText::discover(category, property, suffix,
            {active, used, result ? result->used : 0, minutes*60000, channel.database == "@system", _handler,
             channel.editing, channel.saving, result ? result->editBytes : 0, channel.reload, channel.binding,
             channel.rawEnabled, channel.streamEnabled, channel.binaryEnabled, channel.query.limits(), channel.asyncEnabled, channel.cancelEnabled}, response);
    }
    else if (channel.reload && ((category == 1 && (property == 10 || property == 12)) ||
                                (category == 4 && property == 10)))
    {
        if (!suffix.empty())
            return Error::Request;
        resultCode = QueryText::provenance(result, channel.query.execution(), category, property, response);
    }
    else if (channel.diagnostics && (category == 4 || category == 5 || category == 9))
    {
        auto issue = channel.issue;
        if (category != 4)
        {
            if (suffix.empty())
                return Error::Request;
            uint8_t local = suffix.front();
            if (local > 1 && local < 128)
                return Error::Request;
            suffix.remove_prefix(1);
            if (category == 9)
            {
                if (!channel.errorsOnly)
                    return Error::Unsupported;
                if (suffix.empty() || suffix[0] < '0' || suffix[0] > '9')
                    return Error::Request;
                if (suffix[0] > '7')
                    return Error::Position;
                issue = _failedOpen[suffix[0]-'0'];
                suffix.remove_prefix(1);
                if (!suffix.empty())
                {
                    if (!suffix.starts_with(",i="))
                        return Error::Request;
                    suffix.remove_prefix(1);
                }
            }
            if (local)
                issue = QueryText::local(local);
            if (category == 9 && issue.native == 170)
                issue = {170, "MISSING_DB", "Database unavailable. Check the configured alias."};
        }
        resultCode = QueryText::diagnostics(category, property, suffix, channel.query.execution(),
                                            channel.sqlOutcome, issue, response, channel.saving);
    }
    else
        resultCode = QueryText::inspect(result, channel.projection, cursor, category, property, suffix, response);
    switch (resultCode)
    {
    case Issue::Request: return Error::Request;
    case Issue::Position: return Error::Position;
    case Issue::Unsupported: return Error::Unsupported;
    case Issue::Limit: return Error::Limit;
    case Issue::Storage: return Error::Storage;
    case Issue::None: break;
    }
    channel.candidate = std::move(response);
    channel.publish = Channel::Publication::Temporary;
    return Error::None;
}

bool QueryProtocol::owns(std::string_view name) const
{
    return std::ranges::any_of(_channels, [&](const auto &channel) { return channel.database == name; });
}

QueryProtocol::Error QueryProtocol::catalogCommand(Channel &channel, size_t budget)
{
    auto text = normalize(channel.prefix);
    std::string_view rest(text);
    auto word = [&]() {
        while (rest.starts_with(' '))
            rest.remove_prefix(1);
        auto token = rest.substr(0, rest.find(' '));
        rest.remove_prefix(token.size());
        return token;
    };
    auto verb = word();
    auto object = word();
    if (verb == "list" && object == "databases" && word().empty())
    {
        std::vector<std::string> names;
        if (_catalog.list(names).is_error())
            return Error::Limit;
        for (const char *alias : {"books", "archive"})
        {
            Channel probe;
            if (open(probe, alias) == Error::None)
                names.emplace_back(alias);
        }
        std::sort(names.begin(), names.end());
        int code = channel.query.publishNames(names, budget, [&](const auto &row, auto &out) {
            return QueryText::render(row, out, {}, channel.config & 32);
        });
        if (code != SQLITE_OK)
            return code == SQLITE_TOOBIG ? Error::Limit : Error::Spool;
        channel.projection.order.clear();
        channel.publish = Channel::Publication::Ordinary;
        return Error::None;
    }
    auto name = word();
    bool drop = verb == "drop";
    if (object != "database" || (!drop && verb != "create") || !DatabaseCatalog::valid(name) ||
        (drop && (word() != "confirm" || word() != name)) || !word().empty())
        return Error::CatalogSyntax;
    if ((channel.config & 2) || !_permissions.administer || _catalog.reserved(name))
        return Error::Permission;
    if (drop && (owns(name) || (_catalog.peerOwns && _catalog.peerOwns(name))))
        return Error::Busy;
    auto change = drop ? _catalog.remove(name) : _catalog.create(name);
    switch (change)
    {
    case DatabaseCatalog::Change::Complete: return Error::None;
    case DatabaseCatalog::Change::Limit: return Error::Limit;
    case DatabaseCatalog::Change::Rejected: return drop ? Error::Missing : Error::Conflict;
    default: return Error::Storage;
    }
}

size_t QueryProtocol::Channel::extraCharge() const
{
    return (rawRow ? rawCharge : 0) + (reload ? provenance : 0) + (dirty() || edit.active() ? ResultSnapshot::editLimit : 0) +
           (bindIndex ? staging : 0) + std::max<size_t>(bindIndex, values.size()) * ResultSnapshot::bindCharge;
}

QueryProtocol::Error QueryProtocol::bindCommand(Channel &channel, std::string_view body, size_t budget)
{
    if (!channel.binding || channel.errorsOnly || channel.database.starts_with("@"))
        return Error::Unsupported;
    auto op = channel.request.operation;
    ByteBuffer value;
    if (op == Operation::Bind || op == Operation::ClearBinds)
    {
        if (!channel.prefix.empty())
            return Error::Busy;
        if (op == Operation::ClearBinds)
        {
            if (!body.empty())
                return Error::Request;
            ReadQuery::Bindings{}.swap(channel.values);
            return Error::None;
        }
        if (body.size() != 2 || static_cast<uint8_t>(body[1]) > 4)
            return Error::Request;
        uint8_t index = body[0];
        if (!index || index > QueryLimits::maxBindings)
            return Error::Position;
        size_t growth = index > channel.values.size() ? index-channel.values.size() : 0;
        if (growth*ResultSnapshot::bindCharge + Channel::staging > budget)
            return Error::Limit;
        channel.bindIndex = index;
        channel.bindType = body[1];
        if (channel.bindType)
        {
            channel.prefix.reserve(16384);
            return Error::None;
        }
        value = {'N',0,0};
    }
    else
    {
        if (!channel.bindIndex || channel.poisoned)
            return Error::Busy;
        channel.poisoned = true;
        auto &input = channel.prefix;
        bool blob = channel.bindType == 4;
        if (channel.request.offset != input.size() || input.size()+body.size() > (blob ? 4+QueryLimits::fieldBytes : 16384))
            return Error::BindValue;
        if (!blob && std::ranges::any_of(body, [](unsigned char c) { return c < 32 || c > 126; }))
            return Error::BindValue;
        input.append(body);
        u32le_t length{};
        if (blob && input.size() >= 4)
        {
            std::memcpy(&length,input.data(),4);
            if (length > QueryLimits::fieldBytes || input.size() > 4U+length)
                return Error::BindValue;
        }
        if (op == Operation::BindPart)
        {
            if (body.empty())
                return Error::BindValue;
            channel.poisoned = false;
            return Error::None;
        }
        value.reserve(4099);
        if (blob)
        {
            if (input.size() != 4U+length)
                return Error::BindValue;
            value.push_back('B');
            value.insert(value.end(),input.begin(),input.begin()+2);
            value.insert(value.end(),input.begin()+4,input.end());
        }
        else if (QueryEdits::decode(input,"NIFT"[channel.bindType],value,false) != QueryEdits::Result::Pending)
            return Error::BindValue;
    }
    if (channel.values.size() < channel.bindIndex)
        channel.values.resize(channel.bindIndex);
    channel.values[channel.bindIndex-1] = std::move(value);
    channel.bindIndex = 0;
    channel.poisoned = false;
    std::string{}.swap(channel.prefix);
    return Error::None;
}

QueryProtocol::Error QueryProtocol::editCommand(Channel &channel, std::string_view body, size_t budget)
{
    auto op = channel.request.operation;
    bool value = op == Operation::ValuePart || op == Operation::Value;
    auto result = channel.query.result();
    bool stream = op == Operation::StreamWrite;
    if (_policy && _policy->revision && (channel.config & 2) && (op == Operation::Edit || stream || op == Operation::Finish))
        return Error::Permission;
    if (!channel.editing || (stream && !channel.streamEnabled) || channel.database.starts_with("@"))
    {
        if (channel.upload == Operation::List)
            channel.prefix.clear();
        return Error::Unsupported;
    }
    if (!result)
    {
        if (channel.upload == Operation::List)
            channel.prefix.clear();
        return Error::Position;
    }
    auto render = [&](const ByteBuffer &typed, ByteBuffer &row) {
        ByteBuffer full;
        if (QueryText::renderRow(typed, full, {}, channel.config) != SQLITE_OK)
            return SQLITE_TOOBIG;
        return QueryText::renderRow(typed, row, channel.projection, channel.config);
    };
    using State = QueryEdits::Result;
    State state;
    bool suppress = false;
    if (op == Operation::Finish)
    {
        if (!body.empty())
            return Error::Request;
        state = channel.edit.finishStream(channel.query, render);
        if (state == State::Invalid)
            return Error::Busy;
        if (state != State::Changed && state != State::Unchanged)
        {
            channel.poisoned = true;
            return state == State::Storage ? Error::Spool : Error::Limit;
        }
    }
    else if (value)
    {
        if (!channel.edit.active() || channel.poisoned)
            return Error::Busy;
        if (channel.prefix.size()+body.size() > QueryEdits::maxInput)
        {
            channel.poisoned = true;
            return Error::Limit;
        }
        if (channel.request.offset != channel.prefix.size() ||
            std::any_of(body.begin(), body.end(), [](unsigned char c){ return c < 32 || c > 126; }))
        {
            channel.poisoned = true;
            return Error::InvalidValue;
        }
        if (channel.prefix.empty() && op == Operation::ValuePart)
            channel.prefix.reserve(QueryEdits::maxInput);
        channel.prefix.append(body);
        if (op == Operation::ValuePart)
            return Error::None;
        state = channel.edit.value(channel.query, channel.prefix, render);
        std::string{}.swap(channel.prefix);
    }
    else
    {
        if (body.size() != 6 || (!channel.prefix.empty() && channel.upload != Operation::List))
            return Error::Request;
        std::string list;
        list.swap(channel.prefix);
        u32le_t position{};
        u16le_t action{};
        std::memcpy(&position, body.data(), 4);
        std::memcpy(&action, body.data()+4, 2);
        bool all = op == Operation::Revert && action == 3;
        suppress = all && !position;
        if (!suppress && (!position || position != channel.query.position()))
            return Error::Position;
        QueryProjection targets;
        if (op == Operation::Edit && action)
        {
            const auto &order = channel.projection.order;
            if (!list.empty())
                return Error::Request;
            if (action > (order.empty() ? result->columns : order.size()))
                return Error::Position;
            targets.order.push_back(order.empty() ? action-1 : order[action-1]);
        }
        else if (op == Operation::Revert && (action == 2 || all))
        {
            if (!list.empty())
                return Error::Request;
        }
        else
        {
            if (!stream && action != (op == Operation::Revert ? 1 : 0))
                return Error::Request;
            using Lookup = QueryProjection::Error;
            switch (targets.resolve(*result, list, op == Operation::Edit))
            {
            case Lookup::Missing: return Error::Missing;
            case Lookup::Duplicate: return Error::Conflict;
            case Lookup::Ordinal: return Error::Position;
            case Lookup::Syntax: return Error::Request;
            case Lookup::None: break;
            }
            if ((stream || op == Operation::Revert) && targets.order.size() != 1)
                return Error::Request;
        }
        if (op == Operation::Revert)
            state = channel.edit.revert(channel.query, action, targets.order.empty() ? 0 : targets.order.front(), render);
        else
        {
            if (!channel.dirty() && budget < ResultSnapshot::editLimit)
                return Error::Limit;
            if (stream)
            {
                uint8_t mode = body[4], type = body[5];
                if ((mode != 1 && mode != 2) || (type != 3 && type != 4))
                    return Error::Request;
                state = channel.edit.beginStream(channel.query, std::move(targets),
                                                 type == 3 ? 'T' : 'B', mode == 2);
                if (state == State::Storage)
                    return Error::Spool;
                return state == State::Pending ? Error::None : Error::InvalidValue;
            }
            // More targets would alias the resident BIND transfer state.
            if (targets.order.size() > QueryLimits::maxEditTargets)
                return Error::Limit;
            channel.edit.begin(position, std::move(targets));
            state = State::Pending;
        }
    }
    if (state == State::Pending)
    {
        channel.completed.available = 1 + channel.edit.remaining();
        return Error::None;
    }
    channel.edit.clear();
    if (state == State::Changed && suppress)
        channel.query.takeRow();
    else if (state == State::Changed)
    {
        channel.publish = Channel::Publication::Ordinary;
        channel.completed.available = 1;
    }
    if (state == State::Changed || state == State::Unchanged)
        return Error::None;
    channel.poisoned = value;
    if (state == State::Storage)
        return Error::Spool;
    return state == State::Limit ? Error::Limit : Error::InvalidValue;
}

std::optional<ReadQuery::Access> QueryProtocol::aliasAccess(const std::string &canonical,
    const std::string &fileName, bool confirmed, size_t scanLimit) const
{
    // A console-managed file can be dropped independently. Never open it as an alias.
    if (!_root.empty())
    {
        std::error_code error;
        auto target = std::filesystem::canonical(fileName, error);
        if (error)
            return std::nullopt;
        auto root = std::filesystem::weakly_canonical(_root, error);
        if (error)
            return std::nullopt;
        if (target.parent_path() == root && normalize(target.filename().string()).starts_with("fuji-"))
            return std::nullopt;
        auto collision = "fuji-" + canonical + ".db";
        if (std::filesystem::exists(root, error))
        {
            std::filesystem::directory_iterator entry(root, error);
            size_t scanned = 0;
            for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
                if (++scanned > scanLimit || normalize(entry->path().filename().string()) == collision)
                    return std::nullopt;
        }
        if (error)
            return std::nullopt;
    }
    auto access = ReadQuery::Access::ReadOnly;
    if (_access == ReadQuery::Access::Disposable && canonical == "books" &&
        confirmed)
    {
        std::filesystem::path file(fileName);
        std::error_code error;
        if (file.is_absolute() && file.filename() == "books-demo.db" &&
            std::filesystem::canonical(file, error) == file && !error &&
            std::filesystem::is_regular_file(file, error) && !error &&
            std::filesystem::hard_link_count(file, error) == 1 && !error)
            access = ReadQuery::Access::Disposable;
    }
    return access;
}

void QueryProtocol::describe(DatabaseMonitor::Snapshot &out) const
{
    out.query = true;
    out.rows = _limits.rows;
    out.columns = _limits.columns;
    out.idleMinutes = _cleanMinutes;
    out.uploadMinutes = _uploadMinutes;
    out.managed = _permissions.managed;
    out.managedWrites = _permissions.writable;
    out.administer = _permissions.administer;
    out.books = !_path.empty();
    out.archive = !_archive.empty();
    std::error_code error;
    if (out.books && std::filesystem::is_regular_file(_path, error))
    {
        auto policy = aliasAccess("books", _path, true, DatabaseCatalog::scanLimit);
        out.booksAvailable = policy.has_value();
        out.booksWrites = policy == ReadQuery::Access::Disposable;
    }
    if (out.archive && std::filesystem::path(_archive).is_absolute() && std::filesystem::is_regular_file(_archive, error))
        out.archiveAvailable = aliasAccess("archive", _archive, false, DatabaseCatalog::scanLimit).has_value();
}
