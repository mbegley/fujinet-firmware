#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "fnDatabase.h"
#include "DatabaseService.h"
#include <algorithm>
#include <filesystem>
#include <random>

namespace
{
struct Fixture
{
    std::string path = "database-" + std::to_string(std::random_device{}()) + ".db";

    void create(const char *sql)
    {
        REQUIRE_FALSE(std::filesystem::exists(path));
        sqlite3 *db = nullptr;
        REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_close(db) == SQLITE_OK);
    }

    ~Fixture() { std::filesystem::remove(path); }
};
}

TEST_CASE("Missing storage stays absent and a persistent fixture reopens read-only")
{
    Fixture fixture;
    fnDatabase db;
    CHECK(db.open(fixture.path.c_str()) == SQLITE_CANTOPEN);
    fixture.create("CREATE TABLE test(id INTEGER PRIMARY KEY, message TEXT);"
                   "INSERT INTO test VALUES(1,'Hello from FujiNet')");
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(db.open(fixture.path.c_str()) == SQLITE_OK);
        int rows = 0;
        auto check = [](void *context, sqlite3_stmt *stmt) {
            ++*static_cast<int *>(context);
            CHECK(sqlite3_db_readonly(sqlite3_db_handle(stmt), "main") == 1);
            CHECK(std::string_view(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))) == "Hello from FujiNet");
            return SQLITE_OK;
        };
        CHECK(db.scan(nullptr, check, &rows) == SQLITE_OK);
        CHECK(rows == 1);
        CHECK(db.close() == SQLITE_OK);
    }
}


namespace
{
using State = DatabaseService::State;
using Error = DatabaseService::Error;
using namespace std::chrono_literals;

DatabaseService::Status waitFor(DatabaseService &service, State state)
{
    auto deadline = std::chrono::steady_clock::now() + 2s;
    auto status = service.status();
    while (status.state != state && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(1ms);
        status = service.status();
    }
    REQUIRE(status.state == state);
    return status;
}

void startQuery(DatabaseService &service)
{
    CHECK(service.open("../demo").is_error());
    REQUIRE(service.open("demo").is_success());
    REQUIRE(service.open("demo").is_success());
    waitFor(service, State::Idle);
    CHECK(service.execute(0, fnDatabase::query).is_error());
    CHECK(service.execute(1, "ATTACH 'file' AS other").is_error());
    REQUIRE(service.execute(1, fnDatabase::query).is_success());
    REQUIRE(service.execute(1, fnDatabase::query).is_success());
}

size_t drain(DatabaseService &service)
{
    size_t total = 0;
    auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto status = service.status();
        if (status.state == State::Error || status.state == State::Done)
            return total;
        if (status.state != State::Ready)
        {
            std::this_thread::sleep_for(1ms);
            continue;
        }
        DatabaseService::Chunk chunk;
        REQUIRE(service.read(status.sequence, chunk).is_success());
        CHECK(chunk.length == static_cast<uint16_t>(status.available));
        total += chunk.length;
    }
    FAIL("producer stalled");
    return total;
}
}

TEST_CASE("READ replays one frozen chunk across retries and DONE")
{
    for (unsigned size : {256, 512, 600, 4098})
    {
        Fixture fixture;
        std::string sql = "CREATE TABLE test(id,message); INSERT INTO test VALUES(1,'" +
                          std::string(size - 2, 'a') + "')";
        fixture.create(sql.c_str());
        DatabaseService service(fixture.path.c_str());
        startQuery(service);
        DatabaseService::Chunk chunk;
        uint16_t sequence = 0;
        std::vector<uint8_t> bytes;
        while (bytes.size() < size)
        {
            auto status = waitFor(service, State::Ready);
            REQUIRE(static_cast<uint16_t>(status.sequence) == sequence);
            CHECK(service.read(sequence + 1, chunk).is_error());
            CHECK(service.execute(2, fnDatabase::query).is_error());
            REQUIRE(service.read(sequence, chunk).is_success());
            REQUIRE(chunk.length == std::min<size_t>(256, size - bytes.size()));
            bytes.insert(bytes.end(), chunk.bytes.begin(), chunk.bytes.begin() + chunk.length);
            CHECK(service.execute(1, fnDatabase::query).is_success());
            CHECK(service.execute(1, "SELECT 1").is_error());
            DatabaseService::Chunk replay;
            REQUIRE(service.read(sequence++, replay).is_success());
            CHECK(replay.length == chunk.length);
            CHECK(replay.bytes == chunk.bytes);
        }
        auto done = waitFor(service, State::Done);
        CHECK(done.flags == 1);
        CHECK(static_cast<uint16_t>(done.available) == 0);
        CHECK(static_cast<uint16_t>(done.sequence) == sequence);
        u16le_t prefix{};
        std::memcpy(&prefix, bytes.data(), 2);
        CHECK(static_cast<uint16_t>(prefix) == size - 2);
        CHECK(std::all_of(bytes.begin() + 2, bytes.end(), [](uint8_t c) { return c == 'a'; }));
        CHECK(service.execute(65535, fnDatabase::query).is_success());
        CHECK(service.execute(1, fnDatabase::query).is_error());
        CHECK(service.read(sequence, chunk).is_error());
        service.close();
        service.close();
        waitFor(service, State::Closed);
    }
}

TEST_CASE("No rows, NULL, empty text and a prefix split after one byte")
{
    Fixture fixture;
    fixture.create("CREATE TABLE test(id,message); INSERT INTO test VALUES(1,printf('%253s','x')),"
                   "(1,NULL),(1,'')");
    DatabaseService service(fixture.path.c_str());
    startQuery(service);
    waitFor(service, State::Ready);
    DatabaseService::Chunk chunk;
    REQUIRE(service.read(0, chunk).is_success());
    CHECK(chunk.bytes[255] == 255);
    waitFor(service, State::Ready);
    REQUIRE(service.read(1, chunk).is_success());
    CHECK(chunk.length == 3);
    CHECK(chunk.bytes[0] == 255);
    CHECK(chunk.bytes[1] == 0);
    CHECK(chunk.bytes[2] == 0);

    Fixture empty;
    empty.create("CREATE TABLE test(id,message)");
    DatabaseService other(empty.path.c_str());
    startQuery(other);
    CHECK(static_cast<uint16_t>(waitFor(other, State::Done).sequence) == 0);
    CHECK(other.read(0, chunk).is_error());
}

TEST_CASE("Field type, character and size failures invalidate data")
{
    for (auto [value, error] : {std::pair{"123", Error::Type}, {"x'01'", Error::Type},
                                {"char(0)", Error::Encoding}, {"printf('%4097s','')", Error::Limit}})
    {
        Fixture fixture;
        std::string sql = std::string("CREATE TABLE test(id,message); INSERT INTO test VALUES(1,") + value + ")";
        fixture.create(sql.c_str());
        DatabaseService service(fixture.path.c_str());
        startQuery(service);
        auto status = waitFor(service, State::Error);
        CHECK(status.error == error);
        CHECK(static_cast<uint16_t>(status.request) == 1);
        CHECK(status.flags == 0);
    }
}

TEST_CASE("Stream budget includes prefixes and a full queue is cancellable")
{
    for (int extra : {0, 1})
    {
        Fixture fixture;
        std::string sql = "CREATE TABLE test(id,message); WITH RECURSIVE n(i) AS "
                          "(VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<16) "
                          "INSERT INTO test SELECT 1,printf('%*s',4094+(i=16)*" +
                          std::to_string(extra) + ",'') FROM n";
        fixture.create(sql.c_str());
        DatabaseService service(fixture.path.c_str());
        startQuery(service);
        waitFor(service, State::Ready);
        service.close();
        waitFor(service, State::Closed);
        startQuery(service);
        auto total = drain(service);
        if (extra)
            CHECK(service.status().error == Error::Limit);
        else
        {
            CHECK(total == 65536);
            CHECK(service.status().state == State::Done);
        }
    }
}

TEST_CASE("Idle session expires and missing database fails asynchronously")
{
    Fixture fixture;
    DatabaseService service(fixture.path.c_str(), 100ms);
    REQUIRE(service.open("demo").is_success());
    CHECK(waitFor(service, State::Error).error == Error::Open);
    service.close();
    waitFor(service, State::Closed);
    fixture.create("CREATE TABLE test(id,message); INSERT INTO test VALUES(1,printf('%4096s',''))");
    startQuery(service);
    waitFor(service, State::Ready);
    std::this_thread::sleep_for(250ms);
    CHECK(service.status().state == State::Closed);
}

TEST_CASE("A late type failure invalidates the replay cache and partial stream")
{
    Fixture fixture;
    fixture.create("CREATE TABLE test(id,message); INSERT INTO test VALUES(1,printf('%4096s','')),"
                   "(1,42)");
    DatabaseService service(fixture.path.c_str());
    startQuery(service);
    DatabaseService::Chunk chunk;
    uint16_t sequence = 0;
    auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        auto status = service.status();
        if (status.state == State::Error)
            break;
        if (status.state == State::Ready && service.read(sequence, chunk).is_success())
            ++sequence;
    }
    REQUIRE(sequence > 0);
    CHECK(service.status().error == Error::Type);
    CHECK(service.read(sequence - 1, chunk).is_error());
    CHECK(service.execute(2, fnDatabase::query).is_error());
}

TEST_CASE("A busy close can be retried after statement cleanup")
{
    Fixture fixture;
    fixture.create("CREATE TABLE test(id,message); INSERT INTO test VALUES(1,'x')");
    fnDatabase db;
    REQUIRE(db.open(fixture.path.c_str()) == SQLITE_OK);
    auto attempt = [](void *context, sqlite3_stmt *) {
        CHECK(static_cast<fnDatabase *>(context)->close() == SQLITE_BUSY);
        return SQLITE_ABORT;
    };
    CHECK(db.scan(nullptr, attempt, &db) == SQLITE_ABORT);
    CHECK(db.close() == SQLITE_OK);
}

TEST_CASE("Fixed query refuses a view and a missing table")
{
    for (auto schema : {"CREATE VIEW test AS SELECT 1 AS id, 'x' AS message",
                        "CREATE TABLE other(id,message)"})
    {
        Fixture fixture;
        fixture.create(schema);
        DatabaseService service(fixture.path.c_str());
        startQuery(service);
        CHECK(waitFor(service, State::Error).error == Error::Query);
    }
}

TEST_CASE("Query protocol fences generations and preserves the last published row")
{
    Fixture fixture;
    fixture.create("CREATE TABLE books(id INTEGER PRIMARY KEY);INSERT INTO books VALUES(1)");
    QueryProtocol protocol(fixture.path.c_str(), nullptr);
    using Operation = QueryProtocol::Operation;
    using Frame = QueryProtocol::Frame;
    Frame response{};
    size_t length = 0;
    REQUIRE(protocol.read('H', 0, response, length).is_success());
    CHECK(length == 32);
    CHECK(response[12] == 3);
    QueryProtocol::Header header;
    header.operation = Operation::Start;
    header.slot = 8;
    header.sequence = 1;
    header.flags = 3;
    std::copy_n(response.begin()+4, 8, header.session.begin());
    auto send = [&](std::string_view body)
    {
        header.total = body.size();
        header.size = body.size();
        ByteBuffer frame(sizeof(header));
        std::memcpy(frame.data(), &header, sizeof(header));
        frame.insert(frame.end(), body.begin(), body.end());
        REQUIRE(protocol.receive(frame).is_success());
        REQUIRE(protocol.receive(frame).is_success());
        REQUIRE(protocol.pending());
        protocol.process(0);
        protocol.deliver();
        REQUIRE(protocol.receive(frame).is_success());
        CHECK_FALSE(protocol.pending());
        REQUIRE(protocol.read('U', header.slot, response, length).is_success());
        CHECK(length == 64);
        return frame;
    };
    auto start = send(std::string(8, 0));
    CHECK(std::equal(header.session.begin(), header.session.end(), response.begin()+48));
    std::copy_n(response.begin()+4, 8, header.session.begin());
    header.slot = 0;
    header.generation = 1;
    header.operation = Operation::Open;
    auto opened = send("\002books");
    REQUIRE(response[30] == 2);
    header.operation = Operation::Execute;
    header.sequence = 2;
    auto original = send("SELECT id,'a,b',NULL,'',x'ff',1.0 FROM books");
    REQUIRE(response[30] == 2);
    CHECK(protocol.receive(opened).is_error());
    original.back() = 'X';
    CHECK(protocol.receive(original).is_error());
    REQUIRE(protocol.read('Y', 0, response, length).is_success());
    CHECK(length == 256);
    Frame first = response;
    const std::string expected = "1,\"a,b\",\\N,\"\",\\BFF,1.0\x9b";
    CHECK(std::equal(expected.begin(), expected.end(), reinterpret_cast<const char *>(first.data()+32)));
    CHECK(protocol.read('Y', 1, response, length).is_error());
    for (auto sql : {"DELETE FROM books", "BEGIN", "PRAGMA user_version", "ATTACH ':memory:' AS other",
                     "SELECT 1;SELECT 2", "SELECT :param", "SELECT load_extension('test')",
                     "WITH x AS (SELECT 1) UPDATE books SET id=2 RETURNING id",
                     "SELECT zeroblob(4097)", "SELECT 1 FROM books,books,books WHERE",
                     "WITH RECURSIVE x(y) AS (SELECT 0 UNION ALL SELECT y+1 FROM x) SELECT y FROM x"})
    {
        header.sequence = header.sequence + 1;
        send(sql);
        CHECK(response[30] == 3);
        REQUIRE(protocol.read('Y', 0, response, length).is_success());
        CHECK(first == response);
    }
    header.sequence = header.sequence + 1;
    send("SELECT count(*) FROM books");
    CHECK(response[30] == 2);
    REQUIRE(protocol.read('Y', 0, response, length).is_success());
    CHECK(response[32] == '1');
    header.sequence = header.sequence + 1;
    header.operation = Operation::Append;
    auto prefix = send("SELECT ");
    header.sequence = header.sequence + 1;
    header.operation = Operation::Execute;
    send("42");
    CHECK(response[30] == 3);
    header.offset = 7;
    header.sequence = header.sequence + 1;
    send("42");
    CHECK(response[30] == 2);
    REQUIRE(protocol.read('Y', 0, response, length).is_success());
    CHECK(response[32] == '4');
    CHECK(response[33] == '2');
    protocol.expire();
    protocol.clear();
    CHECK(protocol.receive(prefix).is_error());
    CHECK(protocol.read('Y', 0, response, length).is_error());
    REQUIRE(protocol.read('U', 0, response, length).is_success());
    CHECK(response[31] == 13);
    REQUIRE(protocol.read('H', 0, response, length).is_success());
    header = {};
    header.operation = Operation::Start;
    header.slot = 8;
    header.sequence = 1;
    header.flags = 3;
    std::copy_n(response.begin()+4, 8, header.session.begin());
    send(std::string(8, 0));
    CHECK(protocol.receive(start).is_error());
    CHECK(protocol.receive(opened).is_error());
}
