#include "ResultSnapshot.h"

success_is_true ResultSnapshot::append(const ByteBuffer &row)
{
    if (!_rows || !_offsets)
        RETURN_ERROR_AS_FALSE();
    long position = std::ftell(_rows.get());
    u16le_t length{};
    length = static_cast<uint16_t>(row.size());
    if (position < 0 || std::fwrite(&position, sizeof(position), 1, _offsets.get()) != 1 ||
        std::fwrite(&length, sizeof(length), 1, _rows.get()) != 1 ||
        std::fwrite(row.data(), 1, row.size(), _rows.get()) != row.size())
        RETURN_ERROR_AS_FALSE();
    used += sizeof(position) + sizeof(length) + row.size();
    ++count;
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true ResultSnapshot::flush()
{
    if (!_rows || !_offsets || std::fflush(_rows.get()) || std::fflush(_offsets.get()))
        RETURN_ERROR_AS_FALSE();
    RETURN_SUCCESS_AS_TRUE();
}

success_is_true ResultSnapshot::readRow(uint16_t position, ByteBuffer &row) const
{
    long offset = 0;
    u16le_t length{};
    if (!position || position > count ||
        std::fseek(_offsets.get(), (position - 1) * sizeof(offset), SEEK_SET) ||
        std::fread(&offset, sizeof(offset), 1, _offsets.get()) != 1 ||
        std::fseek(_rows.get(), offset, SEEK_SET) ||
        std::fread(&length, sizeof(length), 1, _rows.get()) != 1 || length > maxRow + 3 * metadata.size())
        RETURN_ERROR_AS_FALSE();
    row.resize(length);
    if (std::fread(row.data(), 1, row.size(), _rows.get()) != row.size())
        RETURN_ERROR_AS_FALSE();
    RETURN_SUCCESS_AS_TRUE();
}

void ResultSnapshot::replaceSpool(ResultSnapshot &other) noexcept
{
    _rows.swap(other._rows);
    _offsets.swap(other._offsets);
    std::swap(used, other.used);
    edits.swap(other.edits);
    std::swap(editBytes, other.editBytes);
}
