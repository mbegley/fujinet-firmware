#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace Csv
{
constexpr size_t maxFile = 512 * 1024 * 1024;
constexpr size_t maxRecord = 16384;
constexpr size_t maxField = 4096;
constexpr size_t maxColumns = 16;

enum class Encoding { Utf8, Latin1, Windows1252 };
enum class Error { None, Settings, Finished, FileSize, RecordSize, FieldSize, Columns, Width,
                   Encoding, Nul, Quote, Cancelled };
struct Field
{
    std::string text;
    bool quoted = false;
};
struct Location
{
    size_t offset = 0, line = 1, record = 1;
};
using Row = std::vector<Field>;
using Consumer = std::function<Error(const Row &, Location)>;

class Reader
{
public:
    Reader(char delimiter, Encoding encoding, Consumer consume, size_t byteLimit = maxFile);
    Error feed(std::string_view chunk);
    Error finish();
    Location position() const { return _position; }

private:
    enum class State { Start, Plain, Quoted, Closed };
    Error accept(unsigned char byte);
    Error append(unsigned char byte);
    Error endField();
    Error endRecord();

    const unsigned char _delimiter;
    const Encoding _encoding;
    Consumer _consume;
    const size_t _byteLimit;
    Location _position, _start;
    Error _error = Error::None;
    State _state = State::Start;
    Row _row;
    Field _field;
    size_t _width = 0, _raw = 0, _decoded = 0;
    bool _cr = false, _finished = false;
    std::string _prefix;
};

struct Suggestion
{
    char delimiter = ',';
    bool ambiguous = true;
};
Suggestion suggest(std::string_view sample, Encoding encoding, bool atEnd);
}
