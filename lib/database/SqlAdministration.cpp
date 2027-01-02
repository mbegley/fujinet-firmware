#include "TableRebuild.h"
#ifdef FN_REBUILD_TEST
#include "SqlRebuild.h"
#endif
#include "DatabaseService.h"
#include <algorithm>
#include "Schema.h"

using Access = SqlSettings::Access;

void DatabaseService::configureStore(SqlStore store)
{
    std::lock_guard lock(_mutex);
    _store = std::move(store);
    if (_console)
    {
        _console->_policy = &_store.active;
        attachPolicy(_console->catalog());
    }
}

void DatabaseService::attachPolicy(DatabaseCatalog &catalog)
{
    catalog.protectedName = [this](std::string_view name) {
        return _store.active.access(std::string(name)) != Access::Write;
    };
    using Change = DatabaseCatalog::Change;
    catalog.lifecycle = [this](std::string_view name, bool creating) -> std::optional<Change> {
        if (!_store.saved.rules.contains(std::string(name)))
            return {};
        SqlChange job;
        job.settings.revision = _store.saved.revision;
        job.action = creating ? "create" : "drop";
        if (creating)
            job.destination = name;
        else
        {
            job.name = name;
            job.identity = _store.active.identity(job.name);
        }
        auto result = _store.lifecycle(job);
        if (result == SqlStore::Result::Saved)
            return Change::Complete;
        if (result == SqlStore::Result::Failed)
            return Change::Rejected;
        _store.damaged = true;
        return Change::Uncertain;
    };
}

void DatabaseService::administer(const SqlChange &job, SqlOutcome &out)
{
    out.state = "stale";
    if (_store.damaged || _store.restart || job.settings.revision != _store.saved.revision)
        return;
    auto next = job.settings;
    next.rules = _store.saved.rules;
    if (job.preserveCsvLimit)
        next.csvMiB = _store.saved.csvMiB;
    const auto &old = _store.active;
    const bool schema =
#ifdef FN_REBUILD_TEST
        job.action == "rebuild" ||
#endif
        job.action == "inspect" || job.action == "preview" || job.action == "apply";
    const bool rebuild = job.object=="rebuild";
    auto runRebuild = [&]() {
        TableRebuild::reserved = job.name;
        auto yield = [&]() {
            std::unique_lock lock(_mutex);
            _changing = false;
            if (!_stop)
                serviceClients(lock);
            if (_stop)
                TableRebuild::cancel(job.id);
        };
        TableRebuild::run(old,job,out,yield,_schemaStamp);
        TableRebuild::reserved = {};
        std::lock_guard lock(_mutex);
        _changing = true;
    };
    auto issueTicket = [&]() {
        uint64_t token{};
        sqlite3_randomness(sizeof(token), &token);
        out.ticket = std::to_string(token);
        _schemaPlan = job;
        _schemaPlan.action = "apply";
        _schemaPlan.ticket = out.ticket;
        _schemaExpiry = Clock::now() + std::chrono::seconds(30);
    };
    const bool lifecycle = !schema && !job.action.empty();
    auto eligible = [&] {
        auto fresh = describe();
        if (!fresh.lifecycle)
            return false;
        auto &catalog = _query ? _query->catalog() : _console->catalog();
        if (!job.name.empty())
        {
            auto entry = fresh.entries.find(job.name);
            if (entry == fresh.entries.end() || job.identity.empty() || entry->second.identity != job.identity ||
                !catalog.available(job.name, false))
                return false;
            auto rule = old.rules.find(job.name);
            if (rule != old.rules.end() && rule->second.identity != job.identity)
                return false;
        }
        return job.destination.empty() || catalog.available(job.destination, true, job.action == "rename");
    };
    if (schema || lifecycle)
    {
        if (!eligible())
        {
            out.state = "unavailable";
            return;
        }
#ifdef FN_REBUILD_TEST
        if (job.action == "rebuild")
        {
            SqlRebuild::run(old, job, out, {});
            if (out.state != "eligible")
                return;
            out.state = "stale";
        }
        else
#endif
        if (schema && !(rebuild && job.action=="preview"))
        {
            if (job.action == "inspect")
            {
                std::string unused;
                Schema::run(old, job, out, Schema::Stage::Inspect, unused);
                return;
            }
            if (job.action == "preview")
            {
                _schemaPlan = {};
                Schema::run(old, job, out, Schema::Stage::Preview, _schemaStamp);
                if (out.state == "preview")
                    issueTicket();
                return;
            }
            auto input = job;
            input.id = _schemaPlan.id;
            input.confirmation.clear();
            if (input != _schemaPlan || Clock::now() >= _schemaExpiry)
                return;
        }
        next = _store.saved;
    }
    else if (!job.name.empty())
    {
        auto fresh = describe();
        auto entry = fresh.entries.find(job.name);
        if (entry == fresh.entries.end() || job.identity.empty() || entry->second.identity != job.identity)
            return;
        next = _store.saved;
        next.rules[job.name] = {job.identity, job.access};
    }
    out.reason = _store.rootIssue(next.root);
    if (!next.valid() || !out.reason.empty() || next.rules.size() > 16)
    {
        out.state = "invalid";
        return;
    }
    ++next.revision;
    std::vector<std::string> sources;
    auto desired = next.effective(sources);
    bool restart = desired.enabled != old.enabled || desired.root != old.root;
    bool drain = old.enabled && !desired.enabled;
    bool rootChange = old.enabled && desired.root != old.root;
    auto restriction = [&](const std::string &name) {
        if (schema || lifecycle)
            return !job.name.empty() && name == job.name ? Access::Disabled : Access::Write;
        if (drain)
            return Access::Disabled;
        if (rootChange && (name == "@catalog" || (!name.starts_with("@") && name != "books" && name != "archive")))
            return Access::Disabled;
        if (name == "@catalog")
            return !desired.managed ? Access::Disabled : !desired.catalog ? Access::Read : Access::Write;
        if (name.empty() || name.starts_with("@") || name == "books" || name == "archive")
            return Access::Write;
        if (!desired.managed)
            return Access::Disabled;
        return std::min(desired.access(name), desired.writes ? Access::Write : Access::Read);
    };
    auto consoleAccess = [&](const std::string &name) {
        if (schema || lifecycle)
            return !job.name.empty() && name == job.name ? Access::Disabled : Access::Write;
        if (drain || (rootChange && name != "demo"))
            return Access::Disabled;
        return name == "demo" ? Access::Write : desired.access(name);
    };
    auto affected = [&](auto &ch) {
        auto level = restriction(ch.database);
        return ch.open && (level == Access::Disabled || (level == Access::Read && !(ch.config & 2)));
    };
    auto staged = [](auto &ch) {
        return ch.bindIndex || !ch.prefix.empty() || ch.edit.active() || ch.poisoned;
    };
    if (_query)
    {
        for (auto &ch : _query->_channels)
        {
            if (!affected(ch))
                continue;
            ++out.connections;
            out.receipts += ch.unconfirmed || ch.status.outcome == 4 || ch.query.execution().uncertain;
            out.transactions += ch.query.transaction();
            out.dirty += ch.dirty();
            out.uploads += staged(ch);
        }
    }
    if (_console)
    {
        auto &c = *_console;
        if (c._db && consoleAccess(c._database) != Access::Write)
        {
            ++out.connections;
            out.transactions += !sqlite3_get_autocommit(c._db);
        }
        for (auto &item : c._objects)
            if (item && consoleAccess(item->database) != Access::Write)
            {
                if (lifecycle)
                    ++out.connections;
                for (const auto &[index, edit] : item->edits)
                    out.dirty += !edit.pending.empty();
            }
    }
    if (rebuild && job.action=="preview")
    {
        _schemaPlan = {};
        runRebuild();
        if (out.state=="preview")
            issueTicket();
        else if (out.state=="uncertain")
            _store.damaged = true;
        return;
    }
    if (out.receipts)
    {
        out.state = "unresolved";
        return;
    }
    const bool conflict = out.destructive() || (lifecycle && out.connections);
    if (conflict || !job.confirmation.empty())
    {
        auto confirmed = job;
        confirmed.id = _preview.id;
        if (job.confirmation.empty() || confirmed != _preview || _activity != _previewActivity ||
            Clock::now() >= _previewExpires)
        {
            out.state = "conflict";
            if (!conflict)
                return;
            uint64_t token{};
            sqlite3_randomness(sizeof(token), &token);
            out.confirmation = std::to_string(token);
            _preview = job;
            _preview.confirmation = out.confirmation;
            _previewActivity = _activity;
            _previewExpires = Clock::now() + std::chrono::seconds(30);
            return;
        }
    }
    if (!job.name.empty() && old.identity(job.name) != job.identity)
        return;
    if ((lifecycle || schema) && !eligible())
        return;
    if (rebuild)
    {
        TableRebuild::run(old,job,out,{},_schemaStamp);
        if (out.state=="uncertain")
            _store.damaged = true;
        if (out.state!="eligible")
            return;
    }
    if (schema)
    {
        _schemaPlan = {};
        _preview = {};
        out.discarded = conflict;
    }
    else if (!lifecycle)
    {
        auto result = _store.persist(next);
        if (result != SqlStore::Result::Saved)
        {
            _store.damaged = result == SqlStore::Result::Uncertain;
            out.state = _store.damaged ? "uncertain" : "failed";
            return;
        }
        _store.saved = next;
        _store.restart = restart;
        _store.blocked = drain;
        if (rootChange)
        {
            desired.managed = desired.writes = desired.catalog = false;
            if (_console)
                _console->_catalogPaused = true;
        }
    }
    if (_query)
    {
        auto &q = *_query;
        if (!schema)
            q.configure({desired.managed, desired.catalog, desired.writes});
        q._cleanMinutes = desired.idle;
        q._uploadMinutes = desired.upload;
        q._limits.rows = desired.rows;
        q._limits.columns = desired.columns;
        for (auto &ch : q._channels)
        {
            if (!ch.open)
                continue;
            if (schema && (!affected(ch) || !(ch.dirty() || staged(ch) || ch.query.transaction())))
                continue;
            auto limits = q._limits;
            if (!ch.binaryEnabled)
            {
                limits.rows = std::min(limits.rows, QueryLimits{}.rows);
                limits.columns = std::min(limits.columns, QueryLimits{}.columns);
            }
            ch.query.setLimits(limits);
            ch.status.idleMinutes = staged(ch) || ch.query.transaction() ? desired.upload : desired.idle;
            if (!affected(ch))
                continue;
            if (restriction(ch.database) == Access::Disabled || staged(ch) || ch.dirty() || ch.query.transaction())
            {
                if (ch.query.rollbackForAdministration() != SQLITE_OK)
                    _store.damaged = true;
                ch.clear();
                ch.open = false;
                ch.expired = true;
                ch.expiry = Clock::time_point::max();
                ch.row.clear();
                ch.temporary.clear();
                ch.status = {};
                ch.status.header = ch.request;
                ch.status.header.flags = 3;
                ch.status.header.error = static_cast<uint8_t>(QueryProtocol::Error::Stale);
            }
            else
            {
                ch.config |= 2;
                ch.status.config = ch.config;
                ch.query.restrictWrites();
            }
        }
    }
    if (_console)
    {
        auto &c = *_console;
        for (auto &item : c._objects)
        {
            if (!item)
                continue;
            if (schema && item->transactional && item->database == job.name)
                item->schemaVersion = -1;
            if (schema && std::none_of(item->edits.begin(), item->edits.end(), [](const auto &entry) {
                    return !entry.second.pending.empty();
                }))
                continue;
            auto level = consoleAccess(item->database);
            if (level == Access::Disabled)
                item.reset();
            else if (level == Access::Read)
            {
                item->sources.clear();
                for (auto &[index, edit] : item->edits)
                    edit.pending.clear();
            }
        }
        auto level = consoleAccess(c._database);
        if (level != Access::Write && (!schema || (c._db && !sqlite3_get_autocommit(c._db))))
        {
            c._restricted = true;
            if (c._db && (level == Access::Disabled || !sqlite3_get_autocommit(c._db)))
            {
                sqlite3_progress_handler(c._db, 0, nullptr, nullptr);
                sqlite3_set_authorizer(c._db, nullptr, nullptr);
                if (!sqlite3_get_autocommit(c._db) && sqlite3_exec(c._db, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK)
                    _store.damaged = true;
                if (sqlite3_close_v2(c._db) != SQLITE_OK)
                    _store.damaged = true;
                c._db = nullptr;
                c._database.clear();
            }
        }
    }
    if (schema)
    {
        if (_store.damaged)
            out.state = "uncertain";
#ifdef FN_REBUILD_TEST
        else if (job.action == "rebuild")
        {
            SqlRebuild::reserved = job.name;
            auto yield = [&]() {
                std::unique_lock lock(_mutex);
                _changing = false;
                if (!_stop && std::getenv("SQL_REBUILD_TEST_PACE"))
                    _changed.wait_for(lock, std::chrono::milliseconds(5));
                if (!_stop)
                    serviceClients(lock);
                if (_stop)
                    SqlRebuild::cancel(job.id);
            };
            SqlRebuild::run(old, job, out, yield);
            SqlRebuild::reserved = {};
            std::lock_guard lock(_mutex);
            _changing = true;
        }
#endif
        else if (rebuild)
            runRebuild();
        else
            Schema::run(old, job, out, Schema::Stage::Apply, _schemaStamp);
        if (out.state == "uncertain")
            _store.damaged = true;
        return;
    }
    if (lifecycle)
    {
        out.discarded = conflict;
        _preview = {};
        auto result = _store.damaged ? SqlStore::Result::Uncertain : _store.lifecycle(job);
        if (result == SqlStore::Result::Uncertain)
            _store.damaged = true;
        out.state = _store.damaged ? "uncertain" : result == SqlStore::Result::Saved ? "complete" : "failed";
        return;
    }
    desired.enabled = old.enabled;
    desired.root = old.root;
    _store.active = std::move(desired);
    _preview = {};
    out.state = _store.damaged ? "uncertain" : restart ? "restart" : "complete";
}
