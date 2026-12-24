#pragma once

#include "ReadQuery.h"

// One explicit transfer on a worker-owned result. No SQL connection access.
class QueryEdits
{
public:
    enum class Result { Pending, Changed, Unchanged, Invalid, Limit, Storage };
    static constexpr size_t maxInput = 4*QueryLimits::fieldBytes+2;
    static constexpr size_t scratch = 128*1024;
    static Result decode(std::string_view input, uint8_t tag, ByteBuffer &out, bool editing);
    bool active() const { return !_order.empty(); }
    size_t remaining() const { return _order.size()-_values.size(); }
    void clear() { *this = {}; }
    void begin(uint16_t position, QueryProjection targets);
    bool streaming() const { return _stream; }
    size_t offset() const { return streaming() ? _values.front().size()-3 : 0; }
    Result beginStream(ReadQuery &query, QueryProjection targets, uint8_t tag, bool append);
    Result beginWindow(uint16_t length);
    Result appendFragment(std::string_view bytes);
    Result finishStream(ReadQuery &query, const ReadQuery::Renderer &render);
    Result value(ReadQuery &query, std::string_view input, const ReadQuery::Renderer &render);
    Result revert(ReadQuery &query, unsigned action, unsigned column, const ReadQuery::Renderer &render);

private:
    bool _stream = false;
    uint16_t _expected = 0;
    uint16_t _position = 0;
    std::vector<uint8_t> _order;
    std::vector<ByteBuffer> _values;
    Result apply(ReadQuery &query, const ReadQuery::Renderer &render, unsigned revert);
};
