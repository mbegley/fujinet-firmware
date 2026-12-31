#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

struct SqlSettings
{
    enum class Access { Disabled, Read, Write };
    struct Rule
    {
        std::string identity;
        Access access;
        bool operator==(const Rule &) const = default;
    };
    unsigned revision = 0;
    bool enabled = false, managed = false, writes = false, catalog = false;
    unsigned rows = 4096, columns = 16, idle = 60, upload = 5;
    std::string root;
    std::map<std::string, Rule> rules;
    bool operator==(const SqlSettings &) const = default;
    bool valid() const;
    Access access(const std::string &name) const;
    std::string identity(const std::string &name) const;
    SqlSettings effective(std::vector<std::string> &sources) const;
};

struct SqlChange;
struct SqlStore
{
    enum class Result { Saved, Failed, Uncertain };
    std::string file, sd;
    SqlSettings saved, active;
    std::vector<std::string> sources;
    bool damaged = false, restart = false, blocked = false;
    void load(std::string config, std::string storage);
    bool safeRoot(const std::string &root) const;
    Result lifecycle(const SqlChange &job);
    void recover();
    Result persist(const SqlSettings &next) const;
};

struct SqlChange
{
    SqlSettings settings;
    std::string id, name, identity, confirmation, action, destination;
    SqlSettings::Access access{};
    std::string ddl, table, object, ticket, target;
    unsigned version = 0;
    bool operator==(const SqlChange &) const = default;
};

struct SqlOutcome
{
    std::string id, state, confirmation;
    std::shared_ptr<const std::string> detail;
    std::string ticket;
    unsigned connections = 0, dirty = 0, transactions = 0, uploads = 0, receipts = 0;
    bool discarded = false;
    bool destructive() const { return dirty || transactions || uploads; }
};
