#pragma once

#include "ResultSnapshot.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <sqlite3.h>

struct QueryLimits
{
    static constexpr unsigned maxRows = 32768;
    static constexpr unsigned maxColumns = ResultSnapshot::maxQueryColumns;
    static constexpr unsigned maxBindings = 16;
    static constexpr size_t fieldBytes = 4096;
    static constexpr unsigned maxEditTargets = 16;
    static constexpr size_t candidateBytes = 1024 * 1024;
    static constexpr size_t poolBytes = 2 * candidateBytes;
    uint16_t rows = 4096, columns = 16;

    static std::optional<QueryLimits> parse(const char *rows, const char *columns);
};

// Worker-owned. The adapter renders typed rows before publication.
class ReadQuery
{
public:
    using Bindings = ResultSnapshot::Bindings;
    using Renderer = std::function<int(const ByteBuffer &, ByteBuffer &)>;
    ~ReadQuery();
    enum class Access { ReadOnly, Disposable };
    struct Detail
    {
        uint16_t row, column;
        const char *symbol, *message;
    };
    struct Execution
    {
        std::string sql;
        std::optional<int64_t> changes, insertId;
        int code = 0, extended = 0;
        int64_t micros = 0;
        std::array<char, 128> message{};
        bool hasResult = false, engine = false, truncated = false;
        bool rejected = false;
        std::optional<uint16_t> saved;
        std::vector<Detail> details;
        unsigned detected = 0;
        bool validated = false, uncertain = false, cancelled = false;
        void report(unsigned row, unsigned column, const char *symbol, const char *message);
    };
    int open(const std::string &path, Access access = Access::ReadOnly);
    bool transaction() const { return _connection && !sqlite3_get_autocommit(_connection); }
    void restoreExecution(const Execution &previous) { _execution = previous; }
    const Execution &execution() const { return _execution; }
    void close();
    int rollbackForAdministration();
    void restrictWrites() { _access = Access::ReadOnly; }
    enum class Spelling { Compact, SourceMask, ParameterMask };
    static std::string normalizeSql(std::string_view input, Spelling spelling = Spelling::Compact);
    void setLimits(QueryLimits limits) { _limits = limits; }
    QueryLimits limits() const { return _limits; }
    void enableBinding(bool enabled) { _binding = enabled; }
    void enableReload(bool enabled) { _reload = enabled; }
    void enableSave(bool enabled) { _save = enabled; }
    int save(uint16_t position, size_t budget, const Renderer &render, bool &changed);
    int execute(const std::string &sql, size_t budget, Renderer render, const Bindings &values = {},
                const std::atomic_bool *cancel = nullptr);
    ResultSnapshot *result() { return _result.get(); }
    void replaceRow(ByteBuffer row) { _row = std::move(row); }
    const ResultSnapshot *result() const { return _result.get(); }
    int publishNames(const std::vector<std::string> &names, size_t budget, Renderer render);
    int selectRow(uint32_t position, Renderer render);
    uint32_t position() const { return _position; }
    ByteBuffer takeRow() { return std::move(_row); }
    size_t bytes() const { return _result ? _result->used + _result->metadataBytes : 0; }

private:
    QueryLimits _limits;
    bool _binding = false, _reload = false, _save = false, _internal = false, _persisting = false;
    Execution _execution;
    Access _access = Access::ReadOnly;
    int _action = 0;
    std::optional<int64_t> _insert;
    static int authorize(void *, int, const char *, const char *, const char *, const char *);
    void captureError(int code);
    struct Control;
    int run(const std::string &, size_t, const Renderer &, const Bindings &, Control &);
    static int progress(void *context);
    sqlite3 *_connection = nullptr;
    std::unique_ptr<ResultSnapshot> _result;
    uint32_t _position = 0;
    ByteBuffer _row;
    std::chrono::steady_clock::time_point _deadline;
    unsigned _ticks = 0;
};

// Empty order means the full result. Entries are zero-based snapshot columns.
struct QueryProjection
{
    enum class Error { None, Syntax, Missing, Duplicate, Ordinal };
    std::vector<uint8_t> order;
    Error resolve(const ResultSnapshot &result, std::string_view selectors, bool singleName);
};
