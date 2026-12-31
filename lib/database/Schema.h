#pragma once

#include "SqlSettings.h"
#include <string_view>

namespace Schema
{
inline bool validUtf8(std::string_view value)
{
    unsigned remaining = 0, code = 0, minimum = 0;
    for (unsigned char byte : value)
    {
        if (remaining)
        {
            if ((byte & 0xc0) != 0x80)
                return false;
            code = code * 64 + (byte & 63);
            if (!--remaining && (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff)))
                return false;
        }
        else if (byte >= 128)
        {
            if (byte < 194 || byte > 244)
                return false;
            remaining = byte < 224 ? 1 : byte < 240 ? 2 : 3;
            minimum = remaining == 1 ? 128 : remaining == 2 ? 2048 : 65536;
            code = byte & (63 >> remaining);
        }
    }
    return remaining == 0;
}

enum class Stage { Inspect, Preview, Apply };
void run(const SqlSettings &settings, const SqlChange &job, SqlOutcome &out,
         Stage stage, std::string &stamp);
}
