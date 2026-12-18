#if defined(BUILD_ATARI) && !defined(ESP_PLATFORM)

#include "sioDatabase.h"

void sioDatabase::sio_process(const FujiSIOPacket &packet)
{
    static constexpr struct
    {
        Command command;
        void (sioDatabase::*handler)(const FujiSIOPacket &);
    } handlers[] = {
        {Command::Open, &sioDatabase::receive},
        {Command::Execute, &sioDatabase::receive},
        {Command::Status, &sioDatabase::sio_status},
        {Command::Read, &sioDatabase::read},
        {Command::Close, &sioDatabase::close},
    };
    for (const auto &entry : handlers)
        if (entry.command == static_cast<Command>(packet.command()))
            return (this->*entry.handler)(packet);
    SYSTEM_BUS.transaction_error();
}

void sioDatabase::receive(const FujiSIOPacket &packet)
{
    size_t length = packet.frame.aux12;
    bool opening = static_cast<Command>(packet.command()) == Command::Open;
    if (opening ? (length < 1 || length > 31) : (length < 3 || length > 512))
        return SYSTEM_BUS.transaction_error();

    SYSTEM_BUS.transaction_accept(TRANS_STATE::WILL_GET);
    char data[512];
    auto received = SYSTEM_BUS.transaction_get(data, length);
    if (received.is_error() || static_cast<size_t>(received) != length)
        return SYSTEM_BUS.transaction_error();

    std::string_view payload(data, length);
    if (opening)
    {
        if (_service.open(payload).is_error())
            return SYSTEM_BUS.transaction_error();
    }
    else
    {
        u16le_t request{};
        std::memcpy(&request, data, sizeof(request));
        if (_service.execute(request, payload.substr(sizeof(request))).is_error())
            return SYSTEM_BUS.transaction_error();
    }
    SYSTEM_BUS.transaction_success();
}

void sioDatabase::sio_status(const FujiSIOPacket &packet)
{
    if (packet.frame.aux12)
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::NO_GET);
    auto status = _service.status();
    SYSTEM_BUS.transaction_send(&status, sizeof(status));
}

void sioDatabase::read(const FujiSIOPacket &packet)
{
    DatabaseService::Chunk chunk;
    if (_service.read(packet.frame.aux12, chunk).is_error())
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::NO_GET);
    SYSTEM_BUS.transaction_send(chunk.bytes.data(), chunk.length);
}

void sioDatabase::close(const FujiSIOPacket &packet)
{
    if (packet.frame.aux12)
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::NO_GET);
    _service.close();
    SYSTEM_BUS.transaction_success();
}

void sioDatabase::shutdown()
{
    _service.shutdown();
}
#endif
