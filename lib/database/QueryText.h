#pragma once

#include "ReadQuery.h"

namespace QueryText
{
struct Field
{
    uint8_t tag;
    size_t raw, start, end;
};
using Geometry = std::array<Field, QueryLimits::maxColumns>;
constexpr uint8_t asyncSql = 4;
constexpr uint8_t binaryRows = 8;
int renderRow(const ByteBuffer &typed, ByteBuffer &row, const QueryProjection &projection, uint8_t config,
              Geometry *geometry = nullptr);
int render(const ByteBuffer &typed, ByteBuffer &row, const QueryProjection &projection, bool fields,
           Geometry *geometry = nullptr);

struct Cursor
{
    uint16_t position, delivered;
    uint8_t flags, config, state;
    std::string_view database;
    bool transaction = false;
    uint8_t outcome = 0;
    bool editing = false, saving = false;
    uint16_t rawColumn = 0;
};
enum class Error { None, Request, Position, Unsupported, Limit, Storage };
Error pin(const ByteBuffer &typed, size_t index, ByteBuffer &bytes);
Error provenance(const ResultSnapshot *result, const ReadQuery::Execution &execution,
                 uint8_t category, uint8_t property, ByteBuffer &response);
Error inspect(const ResultSnapshot *result, const QueryProjection &projection, Cursor cursor,
              uint8_t category, uint8_t property, std::string_view suffix, ByteBuffer &response);

struct Diagnostic
{
    uint8_t native = 0;
    const char *symbol = nullptr, *message = nullptr;
    int extended = 0;
    bool truncated = false;
};
struct Resources
{
    size_t active, used, snapshot;
    uint64_t idle;
    bool system;
    std::string_view handler;
    bool editing = false, saving = false;
    size_t editBytes = 0;
    bool reload = false, binding = false, raw = false, stream = false, binary = false;
    QueryLimits limits{};
    bool asyncEnabled = false, cancelEnabled = false;
};
Error discover(uint8_t category, uint8_t property, std::string_view suffix, Resources resources, ByteBuffer &out);
Diagnostic local(uint8_t native);
Diagnostic failure(const ReadQuery::Execution &execution);
Error diagnostics(uint8_t category, uint8_t property, std::string_view suffix,
                  const ReadQuery::Execution &execution, uint8_t outcome,
                  Diagnostic request, ByteBuffer &response, bool saving = false);
}
