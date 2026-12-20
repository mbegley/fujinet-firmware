#pragma once

#include "ResultSnapshot.h"
#include <chrono>
#include <sqlite3.h>

// Worker-owned. The caller supplies its own row representation.
class ReadQuery
{
public:
    using Encoder = int (*)(sqlite3_stmt *, ByteBuffer &);
    ~ReadQuery();
    int open(const std::string &path);
    void close();
    int execute(const std::string &sql, Encoder encode, size_t budget);
    const ResultSnapshot *result() const { return _result.get(); }
    const ByteBuffer &first() const { return _first; }

private:
    static int progress(void *context);
    sqlite3 *_connection = nullptr;
    std::unique_ptr<ResultSnapshot> _result;
    ByteBuffer _first;
    std::chrono::steady_clock::time_point _deadline;
    unsigned _ticks = 0;
};
