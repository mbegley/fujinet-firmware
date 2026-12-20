#include "QueryProtocol.h"
#include "DatabaseCatalog.h"
#include <algorithm>
#include <charconv>
#include <cmath>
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

int encodeRow(sqlite3_stmt *statement, ByteBuffer &row)
{
    constexpr char hex[] = "0123456789ABCDEF";
    for (int idx = 0; idx < sqlite3_column_count(statement); ++idx)
    {
        if (idx)
            row.push_back(',');
        int type = sqlite3_column_type(statement, idx);
        if (type == SQLITE_NULL)
            row.insert(row.end(), {'\\', 'N'});
        else if (type == SQLITE_FLOAT)
        {
            double value = sqlite3_column_double(statement, idx);
            char number[64];
            auto end = std::to_chars(number, number + sizeof(number), value, std::chars_format::general);
            if (!std::isfinite(value) || end.ec != std::errc{})
                return SQLITE_MISMATCH;
            row.insert(row.end(), number, end.ptr);
            if (std::string_view(number, end.ptr-number).find_first_of(".eE") == std::string_view::npos)
                row.insert(row.end(), {'.','0'});
        }
        else
        {
            bool blob = type == SQLITE_BLOB;
            const auto *data = blob ? static_cast<const uint8_t *>(sqlite3_column_blob(statement, idx))
                                    : sqlite3_column_text(statement, idx);
            int length = sqlite3_column_bytes(statement, idx);
            if (!data && (!blob || length))
                return SQLITE_NOMEM;
            if (length > 4096)
                return SQLITE_TOOBIG;
            bool quoted = !blob && (!length || std::memchr(data, ',', length) ||
                                    std::memchr(data, '"', length));
            if (quoted)
                row.push_back('"');
            if (blob)
                row.insert(row.end(), {'\\','B'});
            for (int pos = 0; pos < length; ++pos)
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
                    if (byte == '"' || byte == '\\')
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

QueryProtocol::QueryProtocol(const char *path, const char *root)
    : _cleanMinutes(idleSetting("FUJINET_QUERY_IDLE_MINUTES", 60)),
      _uploadMinutes(std::min(_cleanMinutes, idleSetting("FUJINET_QUERY_UPLOAD_MINUTES", 5))),
      _path(path), _root(root ? root : ""), _challenge(freshToken())
{
}

void QueryProtocol::touch()
{
    if (!_busy && _open)
        _expiry = Clock::now() + std::chrono::minutes(_status.idleMinutes);
}

void QueryProtocol::expire()
{
    _expiry = Clock::time_point::max();
    _expired = true;
    _open = false;
    _row.clear();
    _status = {};
    _status.header = _request;
    _status.header.flags = 3;
    _status.header.error = static_cast<uint8_t>(Error::Stale);
    _status.flags = 16;
}

void QueryProtocol::clear()
{
    _query.close();
    _prefix.clear();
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
    if (_expired && !start)
        RETURN_ERROR_AS_FALSE();
    if (std::ranges::equal(data, _last) || (start && std::ranges::equal(data, _start)))
    {
        touch();
        RETURN_SUCCESS_AS_TRUE();
    }
    if (_busy)
        RETURN_ERROR_AS_FALSE();
    if (start)
    {
        if (header.slot != 8 || header.session != _challenge || header.generation ||
            header.sequence != 1 || header.offset || header.size != 8 || data[32] || data[33])
            RETURN_ERROR_AS_FALSE();
    }
    else
    {
        if (header.slot || header.session != _session || _session == Token{} ||
            !header.sequence || !header.generation || _expired)
            RETURN_ERROR_AS_FALSE();
        if (header.operation == Operation::Open)
        {
            if (_open || header.generation != _request.generation + 1 || header.sequence != 1)
                RETURN_ERROR_AS_FALSE();
        }
        else if (!_open || header.generation != _request.generation ||
                 header.sequence != _request.sequence + 1)
            RETURN_ERROR_AS_FALSE();
    }
    _request = header;
    _last.assign(data.begin(), data.end());
    _busy = true;
    _expiry = Clock::time_point::max();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true QueryProtocol::acknowledge(Bytes data)
{
    if (_busy || _expired || _last.empty() || data.size() != sizeof(Header) || data[30] != 1 || data[31] ||
        std::memcmp(data.data(), &_request, 20) ||
        std::any_of(data.begin()+20, data.begin()+30, [](uint8_t byte){ return byte != 0; }))
        RETURN_ERROR_AS_FALSE();
    touch();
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
        frame[12] = 3;
        frame[20] = 1;
        u16le_t maximum{};
        maximum = frame.size();
        std::memcpy(frame.data()+22, &maximum, sizeof(maximum));
        frame[24] = 1;
        size = 32;
        RETURN_SUCCESS_AS_TRUE();
    }
    if (command == 'U' && (aux == 8 || aux == 0))
    {
        Status status = aux ? _started : _status;
        if (_busy && _request.slot == aux)
        {
            status = {};
            status.header = _request;
            status.header.flags = 1;
            status.flags = 0;
        }
        else if (!aux)
            touch();
        size = sizeof(status);
        std::memcpy(frame.data(), &status, size);
        RETURN_SUCCESS_AS_TRUE();
    }
    if (command != 'Y' || _busy || aux >= 4096)
        RETURN_ERROR_AS_FALSE();
    size_t offset = aux * 224U;
    if (offset >= _row.size())
        RETURN_ERROR_AS_FALSE();
    Header header = _stream;
    header.offset = offset;
    header.total = _row.size();
    header.size = std::min<size_t>(224, _row.size()-offset);
    header.flags = offset + header.size == _row.size();
    std::memcpy(frame.data(), &header, sizeof(header));
    std::copy_n(_row.begin()+offset, header.size, frame.begin()+sizeof(header));
    size = frame.size();
    touch();
    RETURN_SUCCESS_AS_TRUE();
}

QueryProtocol::Error QueryProtocol::perform(size_t budget)
{
    std::string_view body(reinterpret_cast<const char *>(_last.data()+sizeof(Header)), _request.size);
    if (_request.operation != Operation::Execute && _request.operation != Operation::Append &&
        _request.offset)
        return Error::Request;
    switch (_request.operation)
    {
    case Operation::Start:
        clear();
        _next = freshToken();
        _completed.echo = _request.session;
        _completed.header.session = freshToken();
        return Error::None;
    case Operation::Open:
        if (body.empty() || (body.front() != 0 && body.front() != 2))
            return Error::Unsupported;
        if (body.substr(1) != "books" || !DatabaseCatalog(_root.c_str()).lookup("books").empty())
            return Error::Missing;
        return _query.open(_path) == SQLITE_OK ? Error::None : Error::Missing;
    case Operation::Close:
        if (!body.empty())
            return Error::Request;
        clear();
        return Error::None;
    case Operation::Abandon:
        if (!body.empty())
            return Error::Request;
        _prefix.clear();
        return Error::None;
    case Operation::Append:
    case Operation::Execute:
        break;
    default:
        return Error::Unsupported;
    }
    if (_request.offset != _prefix.size() || _prefix.size()+body.size() > 4096 ||
        std::any_of(body.begin(), body.end(), [](unsigned char byte){ return byte < 32 || byte > 126; }))
        return Error::Request;
    _prefix.append(body);
    if (_request.operation == Operation::Append)
        return Error::None;
    int code = _query.execute(_prefix, encodeRow, budget);
    _prefix.clear();
    _completed.sqlite = code;
    if (code == SQLITE_TOOBIG)
        return Error::Limit;
    if (code == SQLITE_AUTH || code == SQLITE_READONLY)
        return Error::Permission;
    return code == SQLITE_OK ? Error::None : Error::SQL;
}

void QueryProtocol::process(size_t legacyBytes)
{
    _completed = {};
    _completed.header = _request;
    size_t used = legacyBytes + (_query.result() ? _query.result()->used : 0);
    constexpr size_t global = ResultSnapshot::quota + 2 * 1024 * 1024;
    auto error = perform(std::min<size_t>(1024 * 1024, global - std::min(global, used)));
    auto &header = _completed.header;
    header.flags = error == Error::None ? 2 : 3;
    header.error = static_cast<uint8_t>(error);
    header.offset = _prefix.size();
    header.size = 32;
    header.total = _query.first().size();
    _completed.outcome = header.flags - 1;
    _completed.idleMinutes = _prefix.empty() ? _cleanMinutes : _uploadMinutes;
    _completed.flags = _prefix.empty() ? 16 : 0;
    if (auto result = _query.result())
    {
        _completed.flags |= result->count ? 4 : 6;
        _completed.position = result->count ? 1 : 0;
        _completed.count = result->count;
        _completed.columns = result->columns;
        _completed.column = result->count ? 1 : 0;
    }
}

void QueryProtocol::deliver()
{
    _busy = false;
    if (_request.operation == Operation::Start)
    {
        _challenge = _next;
        _session = _completed.header.session;
        _started = _completed;
        _start = _last;
        _status = {};
        _open = _expired = false;
        _row.clear();
        return;
    }
    _status = _completed;
    if (!_status.header.error)
    {
        if (_request.operation == Operation::Open)
            _open = true;
        if (_request.operation == Operation::Close)
            _open = false;
        if (_request.operation == Operation::Execute || !_open)
        {
            _stream = _request;
            _row = _query.first();
        }
    }
    touch();
}
