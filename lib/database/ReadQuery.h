#pragma once

#include "ResultSnapshot.h"
#include <chrono>
#include <sqlite3.h>

// Worker-owned. The adapter renders typed rows before publication.
class ReadQuery
{
public:
    using Renderer = int (*)(const ByteBuffer &, ByteBuffer &);
    ~ReadQuery();
    int open(const std::string &path);
    void close();
    int execute(const std::string &sql, size_t budget, Renderer render);
    const ResultSnapshot *result() const { return _result.get(); }
    ByteBuffer takeFirst() { return std::move(_first); }
    size_t bytes() const { return _result ? _result->used + _result->metadataBytes : 0; }

private:
    static int progress(void *context);
    sqlite3 *_connection = nullptr;
    std::unique_ptr<ResultSnapshot> _result;
    ByteBuffer _first;
    std::chrono::steady_clock::time_point _deadline;
    unsigned _ticks = 0;
};
