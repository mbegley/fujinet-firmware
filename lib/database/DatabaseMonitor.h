#pragma once

#include "SqlSettings.h"
#include "DatabaseCatalog.h"
#include <deque>
#include <optional>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Shared with the worker. Readers never retain a service or protocol pointer.
class DatabaseMonitor
{
public:
    enum class State { Unconfigured, Busy, Running, Stopped };
    enum class Catalog { Disabled, Missing, Invalid, Limit, Ready };
    struct Snapshot
    {
        State state = State::Unconfigured;
        Catalog catalog = Catalog::Disabled;
        bool demo = false, console = false, consoleWrites = false, consoleCatalog = false;
        bool query = false, invalidLimits = false;
        bool managed = false, administer = false, managedWrites = false;
        bool books = false, booksAvailable = false, booksWrites = false;
        bool archive = false, archiveAvailable = false;
        unsigned rows = 0, columns = 0, idleMinutes = 0, uploadMinutes = 0;
        std::vector<std::string> names;
        SqlStore store;
        bool lifecycle = false;
        std::map<std::string, DatabaseCatalog::Summary> summaries;
        std::map<std::string, SqlSettings::Rule> entries;
        std::deque<SqlOutcome> outcomes;
    };

    static uint64_t transferEpoch();
    static Snapshot current(bool transfer = false);
    static int enqueue(SqlChange change);
    Snapshot request(bool transfer = false);

private:
    friend class DatabaseService;
    std::mutex mutex;
    std::condition_variable changed;
    bool pending = false;
    std::optional<SqlChange> job;
    std::deque<std::pair<SqlChange, SqlOutcome>> history;
    std::chrono::steady_clock::time_point submitted{};
    Snapshot result;
    std::chrono::steady_clock::time_point published{};
};
