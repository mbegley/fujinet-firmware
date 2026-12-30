#pragma once

#include "QueryText.h"
#include "QueryEdits.h"
#include "DatabaseCatalog.h"
#include "DatabaseMonitor.h"
#include <array>
#include <atomic>
#include <span>

class QueryProtocol
{
public:
    using Clock = std::chrono::steady_clock;
    using Bytes = std::span<const uint8_t>;
    using Frame = std::array<uint8_t, 256>;
    using Token = std::array<uint8_t, 8>;
    enum class Operation : uint8_t { Start = 1, Open, Close, Execute, Position = 7, Append = 8, Abandon, OpenConfirmed, ValuePart, Value, OpenSave, OpenReload,
                                     OpenBind, BindPart, BindFinal, ClearBinds, OpenRaw, OpenStream, StreamPart, OpenBinary, OpenAsync, OpenCancel,
                                     Field = 65, Name, Fields, List, Meta, Config, Guard, Bind = 74, Edit, EditFields, Revert, Save, SaveAll, Reload, Raw, Seek = 83, StreamWrite = 85, WriteChunk, Finish = 87 };
    static constexpr uint64_t requiredFeatures = 0x3fffffffffULL;
    static std::string_view profileError(uint16_t profile, uint64_t features);
    struct Header
    {
        uint8_t major = 3, minor = 0, slot = 0;
        Operation operation{};
        Token session{};
        u32le_t generation{}, sequence{}, offset{}, total{};
        u16le_t size{};
        uint8_t flags = 0, error = 0;
    };
    static_assert(sizeof(Header) == 32);

    explicit QueryProtocol(const char *path, const char *root, const char *archive = nullptr,
                           ReadQuery::Access access = ReadQuery::Access::ReadOnly, QueryLimits limits = {});
    struct Permissions
    {
        bool managed = false, administer = false, writable = false;
    };
    void configure(Permissions permissions) { _permissions = permissions; }
    void describe(DatabaseMonitor::Snapshot &out) const;
    DatabaseCatalog &catalog() { return _catalog; }
    bool owns(std::string_view name) const;
    success_is_true receive(Bytes data);
    success_is_true read(char command, uint16_t aux, Frame &frame, size_t &size);
    success_is_true acknowledge(Bytes data);
    bool pending() const { return _active != idle; }
    Clock::time_point expiry() const;
    void expire(Clock::time_point now);
    void clearExpired();
    void process(size_t legacyBytes);
    void deliver();
    void clear();

private:
    enum class Error : uint8_t { None, Request, SQL, Missing, Limit, Cancelled, Storage,
                                 Busy, Dirty, Conflict, Permission, Position, Unsupported, Stale, Full, CatalogSyntax, Spool, InvalidValue, Validation, Parameter, BindValue };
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
    static constexpr uint8_t control = 8, idle = 9;
    struct Channel
    {
        // Only the worker touches these while the request is in flight.
        ReadQuery query;
        std::string database, prefix;
        Status completed{};
        uint8_t config = 2, sqlState = 0, sqlOutcome = 0;
        int sqlCode = 0;
        bool confirmedClient = false, diagnostics = false, errorsOnly = false;
        bool reload = false, saving = false, acceptedSave = false, discovery = false, editing = false, poisoned = false;
        QueryEdits edit;
        bool cancelEnabled = false;
        bool binding = false, rawEnabled = false, streamEnabled = false, binaryEnabled = false, asyncEnabled = false;
        static constexpr size_t rawCharge = 48 * 1024;
        Header pin{};
        ByteBuffer raw;
        uint16_t rawRow = 0, rawColumn = 0;
        uint8_t bindIndex = 0, bindType = 0;
        ReadQuery::Bindings values;
        static constexpr size_t staging = 32 * 1024;
        // Two execution histories, replay copy, proof scratch and two escaped replies.
        static constexpr size_t provenance = 40 * 1024;
        size_t extraCharge() const;
        bool dirty() const { return query.result() && !query.result()->edits.empty(); }
        QueryText::Diagnostic issue{};
        Header execution{};

        QueryProjection projection;
        Operation upload{};
        enum class Publication { None, Ordinary, Temporary };
        Publication publish{};
        ByteBuffer candidate;
        uint32_t selected{};
        uint16_t selectedCount{};

        Header request{}, stream{}, temporaryStream{};
        bool unconfirmed = false;
        ByteBuffer temporary;
        ByteBuffer last, row;
        Status status{};
        Clock::time_point expiry = Clock::time_point::max();
        std::atomic_bool busy{false};
        bool open = false, expired = false;
        // Freeze eligibility at acceptance. Only the cancel flag changes while busy.
        bool cancellable = false;
        std::atomic_bool cancelRequested{false};
        void touch();
        void clear();
    };
    std::array<QueryText::Diagnostic, control> _failedOpen{};
    friend class DatabaseService;
    QueryLimits _limits;
    const SqlSettings *_policy = nullptr;
    uint16_t _cleanMinutes, _uploadMinutes;
    Error inspect(Channel &channel, std::string_view body, size_t budget);
    Error select(Channel &channel, std::string_view body);
    Error execute(Channel &channel, const std::string &sql, size_t budget);
    Error bindCommand(Channel &channel, std::string_view body, size_t budget);
    Error perform(Channel &channel, size_t budget);
    std::optional<ReadQuery::Access> aliasAccess(const std::string &canonical, const std::string &fileName,
                                                 bool confirmed, size_t scanLimit) const;
    Error open(Channel &channel, std::string_view name);
    Error editCommand(Channel &channel, std::string_view body, size_t budget);
    Error catalogCommand(Channel &channel, size_t budget);
    DatabaseCatalog _catalog;
    Permissions _permissions;
    std::string _handler;
    ReadQuery::Access _access;
    std::string _path, _root, _archive;
    Token _challenge{}, _session{}, _next{};
    std::array<Channel, control+1> _channels;
    uint8_t _active = idle, _cleanup = idle;
};
