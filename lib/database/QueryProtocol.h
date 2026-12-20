#pragma once

#include "ReadQuery.h"
#include <array>
#include <span>

class QueryProtocol
{
public:
    using Clock = std::chrono::steady_clock;
    using Bytes = std::span<const uint8_t>;
    using Frame = std::array<uint8_t, 256>;
    using Token = std::array<uint8_t, 8>;
    enum class Operation : uint8_t { Start = 1, Open, Close, Execute, Append = 8, Abandon };
    struct Header
    {
        uint8_t major = 2, minor = 0, slot = 0;
        Operation operation{};
        Token session{};
        u32le_t generation{}, sequence{}, offset{}, total{};
        u16le_t size{};
        uint8_t flags = 0, error = 0;
    };
    static_assert(sizeof(Header) == 32);

    explicit QueryProtocol(const char *path, const char *root);
    success_is_true receive(Bytes data);
    success_is_true read(char command, uint16_t aux, Frame &frame, size_t &size);
    success_is_true acknowledge(Bytes data);
    bool pending() const { return _busy; }
    Clock::time_point expiry() const { return _expiry; }
    void expire();
    void process(size_t legacyBytes);
    void deliver();
    void clear();

private:
    enum class Error : uint8_t { None, Request, SQL, Missing, Limit, Cancelled, Storage,
                                 Busy, Dirty, Conflict, Permission, Position, Unsupported, Stale };
    struct Status
    {
        Header header;
        uint8_t flags = 16, config = 2;
        u16le_t available{};
        u32le_t position{}, count{};
        u16le_t column{}, columns{};
        Token echo{};
        u32le_t sqlite{};
        uint8_t outcome = 0, minor = 0;
        u16le_t idleMinutes{};
    };
    static_assert(sizeof(Status) == 64);
    void touch();
    uint16_t _cleanMinutes, _uploadMinutes;
    Error perform(size_t budget);
    std::string _path, _root, _prefix;
    ReadQuery _query;
    Token _challenge{}, _session{}, _next{};
    Header _request{}, _stream{};
    ByteBuffer _last, _start, _row;
    Status _status{}, _started{}, _completed{};
    bool _busy = false, _open = false, _expired = false;
    Clock::time_point _expiry = Clock::time_point::max();
};
