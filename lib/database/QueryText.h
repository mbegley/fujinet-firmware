#pragma once

#include "ReadQuery.h"

namespace QueryText
{
struct Field
{
    uint8_t tag;
    size_t raw, start, end;
};
using Geometry = std::array<Field, 16>;
int render(const ByteBuffer &typed, ByteBuffer &row, const QueryProjection &projection, bool fields,
           Geometry *geometry = nullptr);

struct Cursor
{
    uint16_t position, delivered;
    uint8_t flags, config, state;
    std::string_view database;
    bool transaction = false;
    uint8_t outcome = 0;
};
enum class Error { None, Request, Position, Unsupported, Limit, Storage };
Error inspect(const ResultSnapshot *result, const QueryProjection &projection, Cursor cursor,
              uint8_t category, uint8_t property, std::string_view suffix, ByteBuffer &response);
}
