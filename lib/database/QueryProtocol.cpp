#include "QueryProtocol.h"
#include "DatabaseCatalog.h"
#include <algorithm>
#include <charconv>
#include <cstdlib>

namespace
{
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

int render(const ByteBuffer &typed, ByteBuffer &row, const QueryProjection &projection, bool fields)
{
    constexpr char hex[] = "0123456789ABCDEF";
    QueryProtocol::Bytes input(typed);
    struct Cell { uint8_t type; QueryProtocol::Bytes bytes; };
    std::array<Cell, 16> cells{};
    size_t count = 0;
    while (!input.empty())
    {
        if (input.size() < 3)
            return SQLITE_CORRUPT;
        uint8_t type = input.front();
        u16le_t length{};
        std::memcpy(&length, input.data()+1, 2);
        input = input.subspan(3);
        if (length > input.size() || count == cells.size())
            return SQLITE_CORRUPT;
        cells[count++] = {type, input.first(length)};
        input = input.subspan(length);
    }
    const auto &order = projection.order;
    size_t visible = order.empty() ? count : order.size();
    for (size_t i = 0; i < visible; ++i)
    {
        size_t index = order.empty() ? i : order[i];
        if (index >= count)
            return SQLITE_CORRUPT;
        auto [type, bytes] = cells[index];
        const auto *data = bytes.data();
        size_t length = bytes.size();
        if (i)
            row.push_back(fields ? 0x9b : ',');
        if (type == 'N')
            row.insert(row.end(), {'\\', 'N'});
        else if (type == 'F')
        {
            row.insert(row.end(), data, data+length);
            std::string_view number(reinterpret_cast<const char *>(data), length);
            if (number.find_first_of(".eE") == std::string_view::npos)
                row.insert(row.end(), {'.','0'});
        }
        else
        {
            bool blob = type == 'B';
            bool quoted = !fields && !blob && (!length || std::memchr(data, ',', length) ||
                                    std::memchr(data, '"', length));
            if (quoted)
                row.push_back('"');
            if (blob)
                row.insert(row.end(), {'\\','B'});
            for (size_t pos = 0; pos < length; ++pos)
            {
                uint8_t byte = data[pos];
                if (blob || byte < 32 || byte > 126)
                {
                    if (!blob)
                    {
                        row.push_back('\\');
                        if (byte == 9 || byte == 10 || byte == 13)
                        {
                            row.push_back(byte == 9 ? 't' : byte == 10 ? 'n' : 'r');
                            continue;
                        }
                        row.push_back('x');
                    }
                    row.push_back(hex[byte / 16]);
                    row.push_back(hex[byte % 16]);
                }
                else
                {
                    if ((!fields && byte == '"') || byte == '\\')
                        row.push_back(byte);
                    row.push_back(byte);
                }
            }
            if (quoted)
                row.push_back('"');
        }
        if (row.size() >= ResultSnapshot::maxRow)
            return SQLITE_TOOBIG;
    }
    row.push_back(0x9b);
    return SQLITE_OK;
}
}

QueryProtocol::QueryProtocol(const char *path, const char *root, const char *archive)
    : _cleanMinutes(idleSetting("FUJINET_QUERY_IDLE_MINUTES", 60)),
      _uploadMinutes(std::min(_cleanMinutes, idleSetting("FUJINET_QUERY_UPLOAD_MINUTES", 5))),
      _path(path), _root(root ? root : ""), _archive(archive ? archive : ""),
      _challenge(freshToken())
{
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

void QueryProtocol::expire()
{
    auto earliest = expiry();
    if (earliest == Clock::time_point::max())
        return;
    for (uint8_t idx = 0; idx < control; ++idx)
    {
        auto &channel = _channels[idx];
        if (channel.expiry != earliest)
            continue;
        _cleanup = idx;
        channel.expiry = Clock::time_point::max();
        channel.expired = true;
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
    config = 2;
    projection.order.clear();
    candidate.clear();
    upload = {};
    database.clear();
    prefix.clear();
}

void QueryProtocol::clearExpired()
{
    if (_cleanup < control)
        _channels[_cleanup].clear();
    _cleanup = idle;
}

void QueryProtocol::clear()
{
    for (auto &channel : _channels)
        channel.clear();
}

success_is_true QueryProtocol::receive(Bytes data)
{
    if (data.size() < sizeof(Header) || data.size() > 256)
        RETURN_ERROR_AS_FALSE();
    Header header;
    std::memcpy(&header, data.data(), sizeof(header));
    if (header.major != 2 || header.minor || header.error || header.flags != 3 ||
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
    if (channel.busy)
        RETURN_ERROR_AS_FALSE();
    if (start)
    {
        if (header.session != _challenge || header.generation || header.sequence != 1 ||
            header.offset || header.size != 8 || data[32] || data[33])
            RETURN_ERROR_AS_FALSE();
    }
    else
    {
        if (header.session != _session || _session == Token{} || !header.sequence || !header.generation)
            RETURN_ERROR_AS_FALSE();
        if (header.operation == Operation::Open)
        {
            if (channel.open || header.generation != channel.request.generation + 1 || header.sequence != 1)
                RETURN_ERROR_AS_FALSE();
        }
        else if (!channel.open || header.generation != channel.request.generation ||
                 header.sequence != channel.request.sequence + 1)
            RETURN_ERROR_AS_FALSE();
    }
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
    if (channel.busy || channel.expired || channel.last.empty() || data[30] != 1 || data[31] ||
        std::memcmp(data.data(), &channel.request, 20) ||
        std::any_of(data.begin()+20, data.begin()+30, [](uint8_t byte){ return byte != 0; }))
        RETURN_ERROR_AS_FALSE();
    channel.touch();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true QueryProtocol::read(char command, uint16_t aux, Frame &frame, size_t &size)
{
    frame.fill(0);
    if (command == 'H' && !aux)
    {
        frame[0] = 'Q';
        frame[1] = 'D';
        frame[2] = 2;
        std::copy(_challenge.begin(), _challenge.end(), frame.begin()+4);
        frame[12] = 127;
        frame[20] = control;
        u16le_t maximum{};
        maximum = frame.size();
        std::memcpy(frame.data()+22, &maximum, sizeof(maximum));
        frame[24] = 1;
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
            channel.touch();
        size = sizeof(status);
        std::memcpy(frame.data(), &status, size);
        RETURN_SUCCESS_AS_TRUE();
    }
    unsigned slot = aux / 4096;
    if (command != 'Y' || slot >= control)
        RETURN_ERROR_AS_FALSE();
    auto &channel = _channels[slot];
    bool temporary = aux & 0x800;
    const auto &row = temporary ? channel.temporary : channel.row;
    size_t offset = (aux % 2048) * 224U;
    if (channel.busy || offset >= row.size())
        RETURN_ERROR_AS_FALSE();
    Header header = temporary ? channel.temporaryStream : channel.stream;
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
    if (!DatabaseCatalog::valid(canonical))
        return Error::Missing;
    const std::string *path = nullptr;
    if (canonical == "books")
        path = &_path;
    if (canonical == "archive" && !_archive.empty() && std::filesystem::path(_archive).is_absolute())
        path = &_archive;
    if (!path)
        return Error::Missing;

    // A console-managed file can be dropped independently. Never open it as an alias.
    if (!_root.empty())
    {
        std::error_code error;
        auto target = std::filesystem::canonical(*path, error);
        if (error)
            return Error::Missing;
        auto root = std::filesystem::weakly_canonical(_root, error);
        if (error)
            return Error::Missing;
        if (target.parent_path() == root && normalize(target.filename().string()).starts_with("fuji-"))
            return Error::Missing;
        auto collision = "fuji-" + canonical + ".db";
        if (std::filesystem::exists(root, error))
        {
            std::filesystem::directory_iterator entry(root, error);
            for (; !error && entry != std::filesystem::directory_iterator(); entry.increment(error))
                if (normalize(entry->path().filename().string()) == collision)
                    return Error::Missing;
        }
        if (error)
            return Error::Missing;
    }
    if (channel.query.open(*path) != SQLITE_OK)
        return Error::Missing;
    channel.database = canonical;
    return Error::None;
}

QueryProtocol::Error QueryProtocol::perform(Channel &channel, size_t budget)
{
    std::string_view body(reinterpret_cast<const char *>(channel.last.data()+sizeof(Header)), channel.request.size);
    if (channel.request.operation != Operation::Execute && channel.request.operation != Operation::Append &&
        channel.request.operation != Operation::List &&
        channel.request.offset)
        return Error::Request;
    switch (channel.request.operation)
    {
    case Operation::Start:
        clear();
        _next = freshToken();
        channel.completed.echo = channel.request.session;
        channel.completed.header.session = freshToken();
        return Error::None;
    case Operation::Open:
        if (body.empty() || (body.front() & ~35))
            return Error::Unsupported;
        channel.config = body.front() | 2;
        return open(channel, body.substr(1));
    case Operation::Position:
    {
        u32le_t position{};
        if (body.size() != sizeof(position) || !channel.prefix.empty())
            return Error::Request;
        std::memcpy(&position, body.data(), sizeof(position));
        int code = channel.query.selectRow(position, [&](const auto &typed, auto &row) {
            return render(typed, row, channel.projection, channel.config & 32);
        });
        if (code == SQLITE_RANGE)
            return Error::Position;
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
        channel.prefix.clear();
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
    if (channel.request.operation != Operation::Execute)
        return Error::None;
    int code = channel.query.execute(channel.prefix, budget, [&](const auto &typed, auto &row) {
        return render(typed, row, {}, channel.config & 32);
    });
    if (code == SQLITE_OK)
        channel.projection.order.clear();
    channel.prefix.clear();
    channel.completed.sqlite = code;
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
    auto &channel = _channels[_active];
    auto &completed = channel.completed;
    completed = {};
    completed.header = channel.request;
    size_t used = 0;
    for (const auto &other : _channels)
        used += other.query.bytes();
    constexpr size_t pool = 2 * 1024 * 1024;
    constexpr size_t global = ResultSnapshot::quota + pool;
    channel.publish = {};
    auto error = perform(channel, std::min<size_t>({1024 * 1024, pool - std::min(pool, used),
                                                  global - std::min(global, used + legacyBytes)}));
    auto &header = completed.header;
    header.flags = error == Error::None ? 2 : 3;
    header.error = static_cast<uint8_t>(error);
    header.offset = channel.prefix.size();
    header.size = 32;
    completed.outcome = header.flags - 1;
    completed.idleMinutes = channel.prefix.empty() ? _cleanMinutes : _uploadMinutes;
    completed.config = channel.config;
    completed.flags = channel.prefix.empty() ? 16 : 0;
    if (auto result = channel.query.result())
    {
        completed.flags |= result->count ? 4 : 6;
        completed.position = channel.query.position();
        completed.count = result->count;
        completed.columns = channel.projection.order.empty() ? result->columns : channel.projection.order.size();
        if (channel.publish == Channel::Publication::Temporary)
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
    if (!channel.status.header.error)
    {
        if (channel.request.operation == Operation::Open)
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
                 channel.request.operation == Operation::Execute ||
                 channel.request.operation == Operation::Position || !channel.open)
        {
            channel.temporary.clear();
            channel.stream = channel.request;
            channel.row = channel.query.takeRow();
        }
    }
    channel.status.header.total = channel.publish == Channel::Publication::Temporary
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
        if (result->readRow(position, typed).is_error())
            return Error::Storage;
        channel.candidate.clear();
        if (render(typed, channel.candidate, projection, true) != SQLITE_OK)
            return Error::Limit;
        channel.selected = position;
        channel.selectedCount = projection.order.size();
        channel.publish = Channel::Publication::Temporary;
    }
    else
    {
        int code = channel.query.selectRow(position, [&](const auto &typed, auto &row) {
            return render(typed, row, projection, channel.config & 32);
        });
        if (code != SQLITE_OK)
            return code == SQLITE_TOOBIG ? Error::Limit : Error::Storage;
        channel.projection = std::move(projection);
        channel.publish = Channel::Publication::Ordinary;
    }
    return Error::None;
}
