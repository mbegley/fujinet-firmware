#if defined(BUILD_ATARI) && !defined(ESP_PLATFORM)

#include "sioDatabase.h"
#include "debug.h"
#include "fnConfig.h"
#include <cstdlib>
#include <filesystem>

namespace
{
// The bus shutdown hook runs at exit, after function-local statics are destroyed.
std::unique_ptr<sioDatabase> database;
}

void sioDatabase::registerConfigured()
{
    const char *demo = std::getenv("FUJINET_DEMO_DB");
    const char *books = std::getenv("FUJINET_CONSOLE_DB");
    const char *writes = std::getenv("FUJINET_CONSOLE_WRITES");
    if (writes && *writes && (!books || !*books))
        Debug_println("Database writes disabled: console database missing");
    SqlStore store;
    store.load(Config.get_general_config_path(), Config.get_general_SD_path());
    auto root = store.active.root;
    auto enabled = store.active.enabled;
    if (database || SYSTEM_BUS.hasDevice(FUJI_DEVICEID::DATABASE))
        return;

    std::unique_ptr<ConsoleSession> session;
    if (enabled && books && *books)
    {
        std::filesystem::path path(books);
        auto access = ConsoleSession::Access::ReadOnly;
        if (writes && std::string_view(writes) == "disposable" &&
            path.is_absolute() && path.filename() == "books-demo.db")
            access = ConsoleSession::Access::Disposable;
        else if (writes && *writes)
            Debug_println("Database writes disabled: check mode and disposable database path");
        session = std::make_unique<ConsoleSession>(books, access, root.c_str());
    }
    database = std::make_unique<sioDatabase>(enabled ? demo : nullptr, std::move(session));
    database->_service.configureStore(std::move(store));
    if (enabled)
    {
        database->_service.configureQuery(books, root.c_str());
        SYSTEM_BUS.addDevice(database.get(), FUJI_DEVICEID::DATABASE);
    }
    database->_service.registerMonitor();
}

void sioDatabase::sio_process(const FujiSIOPacket &packet)
{
    static constexpr struct
    {
        Command command;
        void (sioDatabase::*handler)(const FujiSIOPacket &);
    } handlers[] = {
        {Command::Hello, &sioDatabase::query},
        {Command::Transfer, &sioDatabase::query},
        {Command::Poll, &sioDatabase::query},
        {Command::Fetch, &sioDatabase::query},
        {Command::Confirm, &sioDatabase::query},
        {Command::Abort, &sioDatabase::abortRequest},
        {Command::Submit, &sioDatabase::submit},
        {Command::Inspect, &sioDatabase::inspect},
        {Command::Page, &sioDatabase::page},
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

void sioDatabase::query(const FujiSIOPacket &packet)
{
    QueryProtocol::Frame data;
    uint16_t aux = packet.frame.aux12;
    char command = static_cast<char>(packet.command());
    if (command == 'T' || command == 'K')
    {
        if (aux < 32 || aux > data.size() || (command == 'K' && aux != 32))
            return SYSTEM_BUS.transaction_error();
        SYSTEM_BUS.transaction_accept(TRANS_STATE::WILL_GET);
        auto count = SYSTEM_BUS.transaction_get(data.data(), aux);
        if (count.is_error() || static_cast<size_t>(count) != aux ||
            _service.queryWrite(command, {data.data(), aux}).is_error())
            return SYSTEM_BUS.transaction_error();
        return SYSTEM_BUS.transaction_success();
    }
    size_t size = 0;
    if (_service.queryRead(command, aux, data, size).is_error())
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::NO_GET);
    SYSTEM_BUS.transaction_send(data.data(), size);
}

void sioDatabase::abortRequest(const FujiSIOPacket &packet)
{
    uint8_t identity[10];
    if (packet.frame.aux12 != sizeof(identity))
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::WILL_GET);
    if (SYSTEM_BUS.transaction_get(identity, sizeof(identity)).is_error() ||
        _service.abortRequest(identity).is_error())
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_success();
}

void sioDatabase::submit(const FujiSIOPacket &packet)
{
    size_t length = packet.frame.aux12;
    uint8_t data[512];
    if (length < 13 || length > sizeof(data))
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::WILL_GET);
    if (SYSTEM_BUS.transaction_get(data, length).is_error() ||
        _service.submit({data, length}).is_error())
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_success();
}

void sioDatabase::inspect(const FujiSIOPacket &packet)
{
    ConsoleSession::Status status;
    if (packet.frame.aux12 || _service.inspect(status).is_error())
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::NO_GET);
    SYSTEM_BUS.transaction_send(&status, sizeof(status));
}

void sioDatabase::page(const FujiSIOPacket &packet)
{
    std::array<uint8_t, 256> data;
    if (_service.page(packet.frame.aux12, data).is_error())
        return SYSTEM_BUS.transaction_error();
    SYSTEM_BUS.transaction_accept(TRANS_STATE::NO_GET);
    SYSTEM_BUS.transaction_send(data.data(), data.size());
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
