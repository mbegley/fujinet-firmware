#pragma once

#include "DatabaseCatalog.h"
#include "ResultSnapshot.h"
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <sqlite3.h>
#include "SqlSettings.h"

class ConsoleSession
{
public:
    using Clock = std::chrono::steady_clock;
    using Bytes = std::span<const uint8_t>;
    enum class Access { ReadOnly, Disposable };
    enum class State : uint8_t { Idle, Busy, Complete, Failed };
    enum class Error : uint8_t { None, Request, SQL, Object, Quota, Interrupted, Storage };
    struct Status
    {
        uint8_t version = 1, capabilities = 1 | 8 | 16;
        State state = State::Idle;
        Error error = Error::None;
        std::array<uint8_t, 8> nonce{};
        u16le_t id{}, handle{}, count{}, index{}, columns{}, length{}, code{}, elapsed{};
        u32le_t reserved{};
    };
    static_assert(sizeof(Status) == 32);

    explicit ConsoleSession(const char *path, Access access, const char *root = nullptr,
                            Clock::duration idle = std::chrono::minutes(10));
    ~ConsoleSession();
    success_is_true submit(Bytes request);
    success_is_true abortRequest(Bytes identity);
    Status status();
    success_is_true page(uint16_t number, std::array<uint8_t, 256> &data);
    void interrupt() { _cancel = true; }

    // The service mutex protects the mailbox. Only the worker touches SQLite and snapshots.
    bool pending() const { return _status.state == State::Busy; }
    Clock::time_point expiry() const { return _expires; }
    void process();
    bool writable() const { return _access == Access::Disposable; }
    DatabaseCatalog &catalog() { return _catalog; }
    bool owns(std::string_view name) const;
    void deliver();
    void clear();
    void expire();
    size_t spoolBytes() const;

private:
    void renew();
    void execute(Bytes body);
    void manage(char op, std::string_view name);
    void navigate(char op, uint16_t handle, Bytes body);
    static int encode(sqlite3_stmt *stmt, int i, ByteBuffer &row);
    sqlite3_stmt *withKey(sqlite3_stmt *stmt, ResultSnapshot &result, Bytes params);
    void edit(ResultSnapshot &result, uint16_t position, Bytes fields);
    void save(ResultSnapshot &result, uint16_t position);
    int saveRows(ResultSnapshot &result, uint16_t position, std::map<uint16_t, ResultSnapshot::Edit> &staged,
                 size_t &bytes, uint16_t &count);
    void describe(const ResultSnapshot &result);
    void fail(Error error, std::string_view message, int code = 0);
    void sqlError(int code);
    int connect();
    int bind(sqlite3_stmt *statement, Bytes params);
    void materialize(sqlite3_stmt *statement, std::string_view name, Bytes params);
    static int authorize(void *, int, const char *, const char *, const char *, const char *);
    static int progress(void *);

    const std::string _path;
    friend class DatabaseService;
    const SqlSettings *_policy = nullptr;
    bool _restricted = false, _catalogPaused = false;
    const Access _access;
    DatabaseCatalog _catalog;
    std::string _database = "demo";
    const Clock::duration _idle;
    Clock::time_point _expires = Clock::time_point::max();
    Status _status{};
    std::array<uint8_t, 512> _request{};
    size_t _size = 0;
    ByteBuffer _response;
    std::atomic<bool> _cancel{false};

    Status _outcome{};
    ByteBuffer _output;
    sqlite3 *_db = nullptr;
    Clock::time_point _deadline{};
    unsigned _ticks = 0;
    std::array<std::unique_ptr<ResultSnapshot>, 8> _objects{};
    bool _readingSchema = false, _rolledBack = false;
    int schemaVersion();
    int _mutation = 0;
    bool _inserted = false;
    int64_t _rowid = 0;
};
