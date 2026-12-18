#pragma once

#include "global_types.h"
#include <cstdio>
#include <memory>
#include <string>

class ResultSnapshot
{
public:
    static constexpr size_t quota = 4 * 1024 * 1024;
    static constexpr size_t maxRow = 8192;

    std::string name, database;
    uint16_t handle = 0, count = 0, index = 0, columns = 0;
    size_t used = 0;
    success_is_true append(const ByteBuffer &row);
    success_is_true seek(uint16_t position, ByteBuffer &row);

private:
    // Anonymous files keep both the payload and the seek index outside exported roots.
    using File = std::unique_ptr<FILE, int (*)(FILE *)>;
    File _rows{std::tmpfile(), std::fclose};
    File _offsets{std::tmpfile(), std::fclose};
};
