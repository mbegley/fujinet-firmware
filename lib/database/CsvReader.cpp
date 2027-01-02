#include "CsvReader.h"
#include "Schema.h"
#include <utility>

namespace Csv
{
Reader::Reader(char delimiter, Encoding encoding, Consumer consume, size_t byteLimit)
    : _delimiter(delimiter), _encoding(encoding), _consume(std::move(consume)), _byteLimit(byteLimit)
{
    if (_byteLimit > maxFile || !_consume || (_delimiter != '\t' && (_delimiter < 32 || _delimiter > 126 || _delimiter == '"')) ||
        (encoding != Encoding::Utf8 && encoding != Encoding::Latin1 && encoding != Encoding::Windows1252))
        _error = Error::Settings;
}

Error Reader::append(unsigned char byte)
{
    if (++_raw > maxField)
        return Error::FieldSize;
    auto &text = _field.text;
    if (_encoding == Encoding::Utf8 || byte < 128)
        text += static_cast<char>(byte);
    else
    {
        static constexpr unsigned special[] = {
            0x20ac,0,0x201a,0x192,0x201e,0x2026,0x2020,0x2021,
            0x2c6,0x2030,0x160,0x2039,0x152,0,0x17d,0,
            0,0x2018,0x2019,0x201c,0x201d,0x2022,0x2013,0x2014,
            0x2dc,0x2122,0x161,0x203a,0x153,0,0x17e,0x178
        };
        unsigned code = _encoding == Encoding::Windows1252 && byte < 160 ? special[byte-128] : byte;
        if (!code)
            return Error::Encoding;
        if (code >= 2048)
        {
            text += static_cast<char>(224 + code / 4096);
            text += static_cast<char>(128 + code / 64 % 64);
        }
        else
            text += static_cast<char>(192 + code / 64);
        text += static_cast<char>(128 + code % 64);
    }
    if (text.size() > maxField)
        return Error::FieldSize;
    return _decoded + text.size() > maxRecord ? Error::RecordSize : Error::None;
}

Error Reader::endField()
{
    if (!Schema::validUtf8(_field.text))
        return Error::Encoding;
    _decoded += _field.text.size();
    _row.push_back(std::move(_field));
    _field = {};
    _raw = 0;
    _state = State::Start;
    return Error::None;
}

Error Reader::endRecord()
{
    auto error = endField();
    if (error != Error::None)
        return error;
    if (!_width)
        _width = _row.size();
    if (_width != _row.size())
        return Error::Width;
    error = _consume(_row, _start);
    if (error != Error::None)
        return error;
    _row.clear();
    _decoded = 0;
    ++_position.record;
    _start = {_position.offset + 1, _position.line + 1, _position.record};
    return Error::None;
}

Error Reader::accept(unsigned char byte)
{
    bool paired = _cr && byte == '\n';
    _cr = byte == '\r';
    if (paired && _state != State::Quoted)
    {
        ++_start.offset;
        return Error::None;
    }
    if (!byte)
        return Error::Nul;
    bool newline = _cr || byte == '\n';
    if (newline && _state != State::Quoted)
    {
        auto error = endRecord();
        if (error == Error::None)
            ++_position.line;
        return error;
    }
    if (_position.offset - _start.offset >= maxRecord)
        return Error::RecordSize;
    if (newline && !paired)
        ++_position.line;
    if (_state == State::Quoted)
    {
        if (byte != '"')
            return append(byte);
        _state = State::Closed;
        return Error::None;
    }
    if (byte == _delimiter)
    {
        if (_row.size() + 1 >= maxColumns)
            return Error::Columns;
        return endField();
    }
    if (byte == '"')
    {
        if (_state == State::Plain)
            return Error::Quote;
        bool escaped = _state == State::Closed;
        _field.quoted = true;
        _state = State::Quoted;
        return escaped ? append(byte) : Error::None;
    }
    if (_state == State::Closed)
        return Error::Quote;
    _state = State::Plain;
    return append(byte);
}

Error Reader::feed(std::string_view chunk)
{
    if (_finished)
        return Error::Finished;
    constexpr std::string_view bom = "\xef\xbb\xbf";
    for (unsigned char byte : chunk)
    {
        if (_error != Error::None)
            break;
        if (_position.offset == _byteLimit)
            return _error = Error::FileSize;
        if (_encoding == Encoding::Utf8 && !_position.offset && byte == 0xef)
            _prefix += static_cast<char>(byte);
        else if (!_prefix.empty())
            _prefix += static_cast<char>(byte);
        if (!_prefix.empty())
        {
            if (bom.starts_with(_prefix))
            {
                ++_position.offset;
                if (_prefix == bom)
                {
                    _prefix.clear();
                    _start.offset = _position.offset;
                }
                continue;
            }
            // A non-BOM prefix contains only ordinary high bytes before this byte.
            for (size_t i = 0; i + 1 < _prefix.size(); ++i)
                append(static_cast<unsigned char>(_prefix[i]));
            _state = State::Plain;
            _prefix.clear();
        }
        _error = accept(byte);
        if (_error == Error::None)
            ++_position.offset;
    }
    return _error;
}

Error Reader::finish()
{
    if (_finished)
        return Error::Finished;
    _finished = true;
    if (_error != Error::None)
        return _error;
    if (!_prefix.empty())
        return Error::Encoding;
    if (_state == State::Quoted)
        return Error::Quote;
    return _state == State::Start && _row.empty() ? Error::None : endRecord();
}

Suggestion suggest(std::string_view sample, Encoding encoding, bool atEnd)
{
    Suggestion result;
    unsigned candidates = 0;
    constexpr size_t limit = 65536;
    for (char delimiter : {',','\t',';','|'})
    {
        size_t columns = 0;
        Reader reader(delimiter, encoding, [&](const Row &row, Location) {
            columns = row.size();
            return Error::None;
        });
        if (reader.feed(sample.substr(0,limit)) != Error::None)
            continue;
        if (atEnd && sample.size() <= limit && reader.finish() != Error::None)
            continue;
        if (columns > 1)
        {
            ++candidates;
            result = {delimiter, false};
        }
    }
    return candidates == 1 ? result : Suggestion{};
}
}
