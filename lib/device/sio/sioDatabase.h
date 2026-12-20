#pragma once

#include "bus.h"
#include "DatabaseService.h"

class sioDatabase final : public virtualDevice
{
public:
    static void registerConfigured();
    sioDatabase(const char *path, std::unique_ptr<ConsoleSession> console) : _service(path, std::move(console)) {}
    void sio_process(const FujiSIOPacket &packet) override;
    void sio_status(const FujiSIOPacket &packet) override;
    void shutdown() override;

private:
    enum class Command : uint8_t { Open = 'O', Execute = 'X', Status = 'S', Read = 'R', Close = 'C',
                                   Abort = 'A', Submit = 'Q', Inspect = 'I', Page = 'P',
                                   Hello = 'H', Transfer = 'T', Poll = 'U', Fetch = 'Y', Confirm = 'K' };
    void query(const FujiSIOPacket &packet);
    void abortRequest(const FujiSIOPacket &packet);
    void submit(const FujiSIOPacket &packet);
    void inspect(const FujiSIOPacket &packet);
    void page(const FujiSIOPacket &packet);
    void receive(const FujiSIOPacket &packet);
    void read(const FujiSIOPacket &packet);
    void close(const FujiSIOPacket &packet);
    DatabaseService _service;
};
