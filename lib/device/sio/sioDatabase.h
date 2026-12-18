#pragma once

#include "bus.h"
#include "DatabaseService.h"

class sioDatabase final : public virtualDevice
{
public:
    explicit sioDatabase(const char *path) : _service(path) {}
    void sio_process(const FujiSIOPacket &packet) override;
    void sio_status(const FujiSIOPacket &packet) override;
    void shutdown() override;

private:
    enum class Command : uint8_t { Open = 'O', Execute = 'X', Status = 'S', Read = 'R', Close = 'C' };
    void receive(const FujiSIOPacket &packet);
    void read(const FujiSIOPacket &packet);
    void close(const FujiSIOPacket &packet);
    DatabaseService _service;
};
