#pragma once

#include "ResultSnapshot.h"
#include <chrono>
#include <functional>
#include <sqlite3.h>

// Worker-owned. The adapter renders typed rows before publication.
class ReadQuery
{
public:
    using Renderer = std::function<int(const ByteBuffer &, ByteBuffer &)>;
    ~ReadQuery();
    int open(const std::string &path);
    void close();
    int execute(const std::string &sql, size_t budget, Renderer render);
    const ResultSnapshot *result() const { return _result.get(); }
    int selectRow(uint32_t position, Renderer render);
    uint32_t position() const { return _position; }
    ByteBuffer takeRow() { return std::move(_row); }
    size_t bytes() const { return _result ? _result->used + _result->metadataBytes : 0; }

private:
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
