#pragma once

#include "global_types.h"
#include <array>
#include <cstdio>
#include <memory>
#include <map>
#include <string>

class ResultSnapshot
{
public:
    static constexpr size_t quota = 4 * 1024 * 1024;
    static constexpr size_t maxRow = 8192;

    struct Column
    {
        std::string label, declared, database, table, origin;
    };
    std::vector<Column> metadata;
    size_t metadataBytes = 0;
    struct Edit {
        ByteBuffer saved, pending;
    };
    std::map<uint16_t, Edit> edits;
    static constexpr size_t editLimit = 256 * 1024;
    size_t editBytes = 0;
    struct Source
    {
        std::string table, alias, key, link;
        std::vector<int64_t> keys;
    };
    std::vector<Source> sources;
    struct Generation {};
    std::shared_ptr<const Generation> generation;
    std::string fileIdentity;
    bool transactional = false;
    int schemaVersion = -1;
    unsigned hidden = 0;
    std::vector<int64_t> links;
    using Bindings = std::vector<ByteBuffer>;
    static constexpr size_t bindCharge = 4608;
    Bindings originBindings;
    std::string originSql;
    static constexpr unsigned maxQueryColumns = 32;
    std::array<unsigned, maxQueryColumns> owner{};
    std::vector<std::string> fields;
    std::string name, database;
    uint16_t handle = 0, count = 0, index = 0, columns = 0;
    size_t used = 0;
    void replaceSpool(ResultSnapshot &other) noexcept;
    success_is_true append(const ByteBuffer &row);
    success_is_true flush();
    success_is_true effective(uint16_t position, ByteBuffer &row) const;
    bool changed(uint16_t position, unsigned column) const;
    success_is_true readRow(uint16_t position, ByteBuffer &row) const;

private:
    // Anonymous files keep both the payload and the seek index outside exported roots.
    using File = std::unique_ptr<FILE, int (*)(FILE *)>;
    File _rows{std::tmpfile(), std::fclose};
    File _offsets{std::tmpfile(), std::fclose};
};
