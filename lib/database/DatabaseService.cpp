#include "TableRebuild.h"
#ifdef FN_REBUILD_TEST
#include "SqlRebuild.h"
#endif
#include "DatabaseService.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>

DatabaseService::DatabaseService(const char *path, std::chrono::milliseconds idle)
    : DatabaseService(path, nullptr, idle)
{
}

DatabaseService::DatabaseService(const char *path, std::unique_ptr<ConsoleSession> console, std::chrono::milliseconds idle)
    : _path(path ? path : ""), _idle(idle), _console(std::move(console)), _worker(&DatabaseService::run, this)
{
}

// Invalidate staged input on settings admission, including a later rejected change.
static std::atomic<uint64_t> storageEpoch{};

uint64_t DatabaseMonitor::transferEpoch()
{
    return storageEpoch.load();
}

DatabaseService::~DatabaseService()
{
    shutdown();
}

void DatabaseService::shutdown()
{
    {
        std::lock_guard lock(_mutex);
        _stop = true;
        ++storageEpoch;
        if (_monitor->job && _monitor->job->object=="rebuild")
            TableRebuild::cancel(_monitor->job->id);
        _monitor->result = {};
        _monitor->result.state = DatabaseMonitor::State::Stopped;
        if (_console)
            _console->interrupt();
        cancel();
    }
    if (_worker.joinable())
        _worker.join();
}

void DatabaseService::touch()
{
    _expires = Clock::now() + _idle;
}

success_is_true DatabaseService::open(std::string_view name)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || _blocked || _path.empty() || name != "demo")
        RETURN_ERROR_AS_FALSE();
    if (_status.state == State::Closed)
    {
        ++_epoch;
        _status.state = State::Opening;
        _changed.notify_one();
    }
    else if (_status.state != State::Opening && _status.state != State::Idle)
        RETURN_ERROR_AS_FALSE();
    touch();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true DatabaseService::execute(uint16_t id, std::string_view sql)
{
    std::lock_guard lock(_mutex);
    if (_changing || _blocked || !id || sql != fnDatabase::query || id < _status.request)
        RETURN_ERROR_AS_FALSE();
    // With exactly one allowed statement, equal IDs imply identical payloads.
    if (id != _status.request)
    {
        if (_status.state != State::Idle && _status.state != State::Done)
            RETURN_ERROR_AS_FALSE();
        _status = {};
        _status.state = State::Busy;
        _status.request = id;
        _replay.length = 0;
        _pending = true;
        _finished = false;
        _changed.notify_one();
    }
    touch();
    RETURN_SUCCESS_AS_TRUE();
}

DatabaseService::Status DatabaseService::status()
{
    std::lock_guard lock(_mutex);
    touch();
    Status snapshot = _status;
    snapshot.maximum = 256;
    return snapshot;
}

success_is_true DatabaseService::read(uint16_t sequence, Chunk &out)
{
    std::lock_guard lock(_mutex);
    if (sequence == _status.sequence && _status.state == State::Ready)
    {
        // Commit the replay copy before the bus can lose the response.
        _replay = _queue[_head];
        _queue[_head].length = 0;
        _head = (_head + 1) % _queue.size();
        --_count;
        _status.sequence = sequence + 1;
        publish();
        _changed.notify_one();
    }
    else if (!_replay.length || sequence + 1 != _status.sequence)
        RETURN_ERROR_AS_FALSE();
    out = _replay;
    touch();
    RETURN_SUCCESS_AS_TRUE();
}

void DatabaseService::publish()
{
    size_t bytes = _count ? _queue[_head].length : 0;
    if (!_finished && bytes < 256)
        bytes = 0;
    _status.available = bytes;
    _status.flags = (_finished ? 1 : 0) | (bytes ? 2 : 0);
    _status.state = bytes ? State::Ready : (_finished ? State::Done : State::Busy);
}

void DatabaseService::close()
{
    std::lock_guard lock(_mutex);
    if (_status.state != State::Closed && _status.state != State::Closing)
        cancel();
}

void DatabaseService::cancel()
{
    ++_epoch;
    _status = {};
    _status.state = State::Closing;
    _pending = false;
    _finished = false;
    _count = 0;
    _replay.length = 0;
    _changed.notify_one();
}

void DatabaseService::fail(Error error, int rc)
{
    uint16_t request = _status.request;
    _status = {};
    _status.request = request;
    _status.state = State::Error;
    _status.error = error;
    _status.sqlite = static_cast<uint16_t>(rc);
    _count = 0;
    _replay.length = 0;
}

bool DatabaseService::current(const Scan &scan) const
{
    return _epoch == scan.epoch && _status.request == scan.request;
}

int DatabaseService::progress(void *context)
{
    auto &scan = *static_cast<Scan *>(context);
    std::lock_guard lock(scan.owner._mutex);
    if (!scan.owner.current(scan))
        return 1;
    if (++scan.ticks >= 10000 || Clock::now() >= scan.deadline)
    {
        scan.error = Error::Timeout;
        return 1;
    }
    return 0;
}

int DatabaseService::row(void *context, sqlite3_stmt *stmt)
{
    auto &scan = *static_cast<Scan *>(context);
    int type = sqlite3_column_type(stmt, 0);
    if (type != SQLITE_TEXT && type != SQLITE_NULL)
    {
        scan.error = Error::Type;
        return SQLITE_MISMATCH;
    }
    const auto *text = sqlite3_column_text(stmt, 0);
    if (type == SQLITE_TEXT && !text)
        return SQLITE_NOMEM;
    size_t length = sqlite3_column_bytes(stmt, 0);
    if (length > 4096 || scan.total + length + 2 > 65536)
    {
        scan.error = Error::Limit;
        return SQLITE_TOOBIG;
    }
    for (size_t i = 0; i < length; ++i)
        if (text[i] < 32 || text[i] > 126)
        {
            scan.error = Error::Encoding;
            return SQLITE_MISMATCH;
        }
    scan.total += length + 2;
    u16le_t prefix{};
    prefix = type == SQLITE_NULL ? 0xffff : static_cast<uint16_t>(length);
    int rc = scan.owner.append(scan, prefix.bytes, sizeof(prefix));
    return rc == SQLITE_OK ? scan.owner.append(scan, text, length) : rc;
}

int DatabaseService::append(Scan &scan, const uint8_t *data, size_t length)
{
    std::unique_lock lock(_mutex);
    while (length && current(scan))
    {
        auto now = Clock::now();
        if (now >= scan.deadline)
        {
            scan.error = Error::Timeout;
            return SQLITE_INTERRUPT;
        }
        size_t tail = (_head + _count + _queue.size() - 1) % _queue.size();
        if (!_count || _queue[tail].length == 256)
        {
            if (_count == _queue.size())
            {
                if (now >= _expires)
                    cancel();
                else
                {
                    // A stalled v0 reader must not monopolize the only worker.
                    auto wake = serviceClients(lock);
                    if (current(scan) && _count == _queue.size() &&
                        !(_query && _query->pending()) && !(_console && _console->pending()))
                        _changed.wait_until(lock, std::min(wake, _expires));
                }
                scan.deadline += Clock::now() - now;
                continue;
            }
            tail = (_head + _count++) % _queue.size();
            _queue[tail].length = 0;
        }
        Chunk &chunk = _queue[tail];
        size_t n = std::min(length, chunk.bytes.size() - chunk.length);
        std::copy_n(data, n, chunk.bytes.data() + chunk.length);
        chunk.length += n;
        data += n;
        length -= n;
        publish();
    }
    return current(scan) ? SQLITE_OK : SQLITE_INTERRUPT;
}

success_is_true DatabaseService::abortRequest(ConsoleSession::Bytes identity)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || _blocked || !_console)
        RETURN_ERROR_AS_FALSE();
    return _console->abortRequest(identity);
}

success_is_true DatabaseService::submit(ConsoleSession::Bytes request)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || _blocked || !_console || _console->submit(request).is_error())
        RETURN_ERROR_AS_FALSE();
    _changed.notify_one();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true DatabaseService::inspect(ConsoleSession::Status &status)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || !_console)
        RETURN_ERROR_AS_FALSE();
    status = _console->status();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true DatabaseService::page(uint16_t number, std::array<uint8_t, 256> &data)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || _blocked || !_console)
        RETURN_ERROR_AS_FALSE();
    return _console->page(number, data);
}

namespace
{
bool enabled(const char *key)
{
    auto value = std::getenv(key);
    return value && std::string_view(value) == "1";
}

QueryProtocol::Permissions permissions()
{
    bool admin = enabled("FUJINET_QUERY_CATALOG");
    bool write = enabled("FUJINET_QUERY_MANAGED_WRITES");
    return {admin || write || enabled("FUJINET_QUERY_MANAGED"), admin, write};
}
}

bool DatabaseService::queryEnabled(const char *path)
{
    return (path && *path) || enabled("FUJINET_QUERY_ERRORS") || permissions().managed;
}

void DatabaseService::configureQuery(const char *path, const char *root)
{
    std::lock_guard lock(_mutex);
    if (!_query && (queryEnabled(path) || (_store.active.enabled && (_store.saved.enabled || _store.active.managed))))
    {
        auto archive = std::getenv("FUJINET_QUERY_ARCHIVE_DB");
        if (_console)
        {
            _console->catalog().protect(_path);
            if (archive)
                _console->catalog().protect(archive);
        }
        auto limits = QueryLimits::parse(std::getenv("FUJINET_QUERY_MAX_ROWS"),
                                         std::getenv("FUJINET_QUERY_MAX_COLUMNS"));
        if (!_store.file.empty() && limits)
            limits = QueryLimits{static_cast<uint16_t>(_store.active.rows), static_cast<uint16_t>(_store.active.columns)};
        _invalidLimits = !limits;
        if (!limits)
        {
            std::fprintf(stderr, "Q disabled: invalid FUJINET_QUERY_MAX_ROWS or FUJINET_QUERY_MAX_COLUMNS\n");
            return;
        }
        const char *writes = std::getenv("FUJINET_QUERY_WRITES");
        auto access = writes && std::string_view(writes) == "disposable"
            ? ReadQuery::Access::Disposable : ReadQuery::Access::ReadOnly;
        _query = std::make_unique<QueryProtocol>(path ? path : "", root,
            path && *path ? archive : nullptr, access, *limits);
        _query->configure(permissions());
        if (!_store.file.empty())
        {
            auto &active = _store.active;
            _query->configure({active.managed, active.catalog, active.writes});
            _query->_cleanMinutes = active.idle;
            _query->_uploadMinutes = active.upload;
            _query->_policy = &active;
            attachPolicy(_query->catalog());
        }
        _query->catalog().protect(_path);
        if (archive && (!path || !*path))
            _query->catalog().protect(archive);
        if (_console)
        {
            // Both callbacks run on the sole database worker, including the subsequent unlink.
            _console->catalog().peerOwns = [this](auto name) { return _query->owns(name); };
            _query->catalog().peerOwns = [this](auto name) { return _console->owns(name); };
        }
    }
}

success_is_true DatabaseService::queryWrite(char command, QueryProtocol::Bytes data)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || _blocked || !_query)
        RETURN_ERROR_AS_FALSE();
    if (command == 'K')
        return _query->acknowledge(data);
    if (command != 'T' || _query->receive(data).is_error())
        RETURN_ERROR_AS_FALSE();
    _changed.notify_one();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true DatabaseService::queryRead(char command, uint16_t aux, QueryProtocol::Frame &data, size_t &size)
{
    std::lock_guard lock(_mutex);
    if (_stop || _changing || !_query)
        RETURN_ERROR_AS_FALSE();
    return _query->read(command, aux, data, size);
}

DatabaseService::Clock::time_point DatabaseService::serviceClients(std::unique_lock<std::mutex> &lock)
{
    if (_query && _query->pending())
    {
        lock.unlock();
        _query->process(_console ? _console->spoolBytes() : 0);
        lock.lock();
        _query->deliver();
        ++_activity;
    }
    if (_query && Clock::now() >= _query->expiry())
    {
        ++_activity;
        _query->expire(Clock::now());
        lock.unlock();
        _query->clearExpired();
        lock.lock();
    }
    if (_console && _console->pending())
    {
        lock.unlock();
        _console->process();
        lock.lock();
        _console->deliver();
        ++_activity;
    }
    if (_console && Clock::now() >= _console->expiry())
    {
        ++_activity;
        _console->expire();
        lock.unlock();
        _console->clear();
        lock.lock();
    }
    auto expiry = _console ? _console->expiry() : Clock::time_point::max();
    return _query ? std::min(expiry, _query->expiry()) : expiry;
}

void DatabaseService::run()
{
    fnDatabase db;
    std::unique_lock lock(_mutex);
    while (!_stop)
    {
        auto expiry = serviceClients(lock);
        if (_store.damaged)
            _blocked = true;
        if (_stop)
            break;
        if ((_query && _query->pending()) || (_console && _console->pending()))
        {
            if (!_pending && _status.state != State::Opening && _status.state != State::Closing)
                continue;
        }
        if (_monitor->job && !_pending && _status.state != State::Opening && _status.state != State::Closing)
        {
            _changing = _monitor->job->action != "inspect";
            auto job = *_monitor->job;
            SqlOutcome outcome;
            outcome.id = job.id;
            bool late = Clock::now() - _monitor->submitted > std::chrono::seconds(5);
            lock.unlock();
            if (late)
                outcome.state = "expired";
            else
                administer(job, outcome);
            lock.lock();
            _blocked = _store.blocked || _store.damaged;
            _changing = false;
#ifdef FN_REBUILD_TEST
            if (job.action == "rebuild")
                SqlRebuild::finish(outcome);
#endif
            if (job.object=="rebuild")
                TableRebuild::finish(outcome);
            _monitor->history.emplace_back(std::move(job), std::move(outcome));
            if (_monitor->history.size() > 8)
                _monitor->history.pop_front();
            _monitor->job.reset();
            _monitor->published = {};
            _monitor->pending = true;
            continue;
        }
        if (_monitor->pending && !_pending && _status.state != State::Opening && _status.state != State::Closing)
        {
            lock.unlock();
            auto result = describe();
            lock.lock();
            if (!_stop)
            {
                _monitor->result = std::move(result);
                _monitor->published = Clock::now();
                _monitor->pending = false;
            }
            continue;
        }
        State state = _status.state;
        if (state == State::Closed || _status.error == Error::Cleanup)
        {
            _changed.wait_until(lock, expiry);
            continue;
        }
        if (state != State::Opening && state != State::Closing && !_pending)
        {
            if (Clock::now() >= _expires)
                cancel();
            else
                _changed.wait_until(lock, std::min(expiry, _expires));
            continue;
        }

        Scan scan{*this, _epoch, _status.request, Clock::now() + std::chrono::seconds(2)};
        _pending = false;
        lock.unlock();
        int rc;
        if (state == State::Opening)
            rc = db.open(_path.c_str());
        else if (state == State::Closing)
            rc = db.close();
        else
            rc = db.scan(progress, row, &scan);
        lock.lock();

        if (!current(scan))
            continue;
        if (state == State::Opening || state == State::Closing)
        {
            if (rc == SQLITE_OK)
                _status.state = state == State::Opening ? State::Idle : State::Closed;
            else
                fail(state == State::Opening ? Error::Open : Error::Cleanup, rc);
        }
        else if (rc != SQLITE_OK)
            fail(rc == SQLITE_TOOBIG ? Error::Limit : scan.error, rc);
        else if (Clock::now() >= scan.deadline)
            fail(Error::Timeout, SQLITE_INTERRUPT);
        else
        {
            _finished = true;
            publish();
        }
    }
    lock.unlock();
    if (_query)
        _query->clear();
    if (_console)
        _console->clear();
}

namespace
{
std::atomic<std::weak_ptr<DatabaseMonitor>> registeredMonitor;
}

void DatabaseService::registerMonitor()
{
    registeredMonitor.store(_monitor);
}

DatabaseMonitor::Snapshot DatabaseMonitor::current(bool transfer)
{
    auto monitor = registeredMonitor.load().lock();
    return monitor ? monitor->request(transfer) : Snapshot{};
}

DatabaseMonitor::Snapshot DatabaseMonitor::request(bool transfer)
{
    std::unique_lock lock(mutex, std::try_to_lock);
    if (lock.owns_lock())
    {
        if (transfer && job && job->action.empty())
            return {};
        if (result.state == State::Stopped)
            return result;
        if ((result.state == State::Running || published != std::chrono::steady_clock::time_point{}) && std::chrono::steady_clock::now() - published < std::chrono::seconds(1))
            return result;
        if (!pending)
        {
            pending = true;
            changed.notify_one();
        }
    }
    Snapshot busy;
    busy.state = State::Busy;
    return busy;
}

DatabaseMonitor::Snapshot DatabaseService::describe()
{
    DatabaseMonitor::Snapshot out;
    out.store = _store;
    for (const auto &item : _monitor->history)
        out.outcomes.push_back(item.second);
    out.state = !_store.file.empty() && !_store.active.enabled ?
        DatabaseMonitor::State::Unconfigured : DatabaseMonitor::State::Running;
    out.demo = !_path.empty();
    out.invalidLimits = _invalidLimits;
    DatabaseCatalog *catalog = nullptr;
    if (_console)
    {
        out.console = true;
        out.consoleWrites = _console->writable();
        out.consoleCatalog = _console->catalog().configured();
        if (out.consoleCatalog)
            catalog = &_console->catalog();
    }
    if (_query)
    {
        _query->describe(out);
        if (out.managed)
            catalog = &_query->catalog();
    }
    if (!catalog && _query && _query->catalog().configured() && _store.safeRoot(_store.active.root))
        catalog = &_query->catalog();
    using Catalog = DatabaseMonitor::Catalog;
    if (catalog)
    {
        if (!catalog->configured())
            out.catalog = Catalog::Missing;
        else if (!catalog->privateRoot())
            out.catalog = Catalog::Invalid;
        else if (catalog->list(out.names, DatabaseCatalog::scanLimit).is_error())
        {
            out.names.clear();
            out.catalog = Catalog::Limit;
        }
        else
            out.catalog = Catalog::Ready;
    }
    out.lifecycle = out.catalog == Catalog::Ready && _store.active.enabled && !_store.restart &&
        !_store.damaged && _store.safeRoot(_store.active.root);
    for (const auto &name : out.names)
    {
        out.entries[name] = {_store.active.identity(name), _store.active.access(name)};
        if (!out.entries[name].identity.empty())
            out.summaries[name] = DatabaseCatalog::summary(std::filesystem::path(_store.active.root) / ("fuji-" + name + ".db"));
    }
    if (out.demo)
        out.summaries["demo"] = DatabaseCatalog::summary(_path);
    if (out.booksAvailable)
        out.summaries["books"] = DatabaseCatalog::summary(_query->_path);
    if (out.archiveAvailable)
        out.summaries["archive"] = DatabaseCatalog::summary(_query->_archive);
    return out;
}

int DatabaseMonitor::enqueue(SqlChange change)
{
    auto monitor = registeredMonitor.load().lock();
    if (!monitor)
        return 503;
    std::unique_lock lock(monitor->mutex, std::try_to_lock);
    if (!lock.owns_lock() || monitor->result.state == State::Stopped)
        return 503;
    for (const auto &item : monitor->history)
        if (item.first.id == change.id)
            return item.first == change ? 200 : 409;
    if (monitor->job)
        return *monitor->job == change ? 202 : 409;
#ifdef FN_REBUILD_TEST
    if (change.action == "rebuild" && SqlRebuild::queue(change.id) != SqlRebuild::Admission::Accepted)
        return 409;
#endif
    if (change.object=="rebuild" && TableRebuild::queue(change.id)!=TableRebuild::Admission::Accepted)
        return 409;
    if (change.action.empty())
        ++storageEpoch;
    monitor->job = std::move(change);
    monitor->submitted = std::chrono::steady_clock::now();
    monitor->changed.notify_one();
    return 202;
}
