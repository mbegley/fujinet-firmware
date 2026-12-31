#pragma once

#include "fnDatabase.h"
#include "DatabaseMonitor.h"
#include "QueryProtocol.h"
#include "ConsoleSession.h"
#include "global_types.h"
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>

class DatabaseService
{
public:
    enum class State : uint8_t { Closed, Opening, Idle, Busy, Ready, Done, Error, Closing };
    enum class Error : uint8_t { None, Open, Query, Type, Limit, Encoding, Timeout, Cleanup };

    struct Status
    {
        uint8_t version = 0;
        State state = State::Closed;
        Error error = Error::None;
        uint8_t flags = 0;
        u16le_t request{}, available{}, maximum{}, sqlite{}, sequence{}, reserved{};
    };
    static_assert(sizeof(Status) == 16);

    struct Chunk
    {
        std::array<uint8_t, 256> bytes{};
        size_t length = 0;
    };

    explicit DatabaseService(const char *path, std::chrono::milliseconds idle = std::chrono::seconds(30));
    DatabaseService(const char *path, std::unique_ptr<ConsoleSession> console,
                    std::chrono::milliseconds idle = std::chrono::seconds(30));
    ~DatabaseService();
    static bool queryEnabled(const char *path);
    void configureQuery(const char *path, const char *root);
    success_is_true queryWrite(char command, QueryProtocol::Bytes data);
    success_is_true queryRead(char command, uint16_t aux, QueryProtocol::Frame &data, size_t &size);
    success_is_true abortRequest(ConsoleSession::Bytes identity);
    success_is_true submit(ConsoleSession::Bytes request);
    success_is_true inspect(ConsoleSession::Status &status);
    success_is_true page(uint16_t number, std::array<uint8_t, 256> &data);
    success_is_true open(std::string_view name);
    success_is_true execute(uint16_t id, std::string_view sql);
    success_is_true read(uint16_t sequence, Chunk &out);
    Status status();
    void close();
    void shutdown();
    void registerMonitor();
    void configureStore(SqlStore store);
    std::weak_ptr<DatabaseMonitor> monitor() const { return _monitor; }

private:
    using Clock = std::chrono::steady_clock;
    struct Scan
    {
        DatabaseService &owner;
        uint64_t epoch;
        uint16_t request;
        Clock::time_point deadline;
        unsigned ticks = 0;
        uint32_t total = 0;
        Error error = Error::Query;
    };

    Clock::time_point serviceClients(std::unique_lock<std::mutex> &lock);
    void run();
    void touch();
    void cancel();
    void fail(Error error, int rc);
    bool current(const Scan &scan) const;
    static int progress(void *context);
    static int row(void *context, sqlite3_stmt *stmt);
    int append(Scan &scan, const uint8_t *data, size_t length);
    void publish();

    const std::string _path;
    const Clock::duration _idle;
    const std::shared_ptr<DatabaseMonitor> _monitor = std::make_shared<DatabaseMonitor>();
    std::mutex &_mutex = _monitor->mutex;
    std::condition_variable &_changed = _monitor->changed;
    SqlStore _store;
    bool _changing = false, _blocked = false;
    uint64_t _activity = 0, _previewActivity = 0;
    SqlChange _preview, _schemaPlan;
    std::string _schemaStamp;
    Clock::time_point _schemaExpiry{};

    Clock::time_point _previewExpires{};
    void administer(const SqlChange &job, SqlOutcome &out);
    void attachPolicy(DatabaseCatalog &catalog);
    bool _invalidLimits = false;
    DatabaseMonitor::Snapshot describe();
    Clock::time_point _expires{};
    uint64_t _epoch = 0;
    Status _status{};
    std::array<Chunk, 4> _queue{};
    size_t _head = 0;
    size_t _count = 0;
    Chunk _replay{};
    bool _pending = false;
    bool _finished = false;
    bool _stop = false;
    std::unique_ptr<ConsoleSession> _console;
    std::unique_ptr<QueryProtocol> _query;
    std::thread _worker;
};
