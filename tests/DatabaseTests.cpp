#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "fnDatabase.h"
#include "DatabaseService.h"
#include "QuerySave.h"
#include "ImportRow.h"
#include "QueryText.h"
#include <algorithm>
#include <filesystem>
#include <random>

namespace
{
constexpr std::string_view startBody{"\x01\x00\x01\x00\x12\x00\x00\x00", 8};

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
        service.configureQuery(fixture.path.c_str(), nullptr);
        QueryProtocol::Frame reply;
        size_t size{};
        REQUIRE(service.queryRead('H', 1, reply, size).is_success());
        QueryProtocol::Header header;
        header.operation = QueryProtocol::Operation::Start;
        header.slot = 8;
        header.sequence = 1;
        header.flags = 3;
        header.size = 8;
        header.total = 8;
        std::copy_n(reply.begin()+4, 8, header.session.begin());
        ByteBuffer start(sizeof(header)+8);
        std::copy(startBody.begin(), startBody.end(), start.begin()+sizeof(header));
        std::memcpy(start.data(), &header, sizeof(header));
        REQUIRE(service.queryWrite('T', start).is_success());
        auto deadline = std::chrono::steady_clock::now() + 1s;
        do
        {
            REQUIRE(service.queryRead('U', 8, reply, size).is_success());
            if (reply[30] == 2)
                break;
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now() < deadline);
        CHECK(reply[30] == 2);
        CHECK(service.status().state == State::Ready);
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

TEST_CASE("Text metadata follows the projected snapshot and delivered framing")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(a TEXT); INSERT INTO t VALUES('a,b')");
    ReadQuery query;
    REQUIRE(query.open(fixture.path) == SQLITE_OK);
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    REQUIRE(query.execute("SELECT a AS Label, NULL AS LABEL, 1.0, x'009b', '', 'é', '\\N' FROM t "
                          "UNION ALL SELECT 1, 2, 3, 4, 5, 6, 7", 65536, csv) == SQLITE_OK);
    sqlite3 *writer = nullptr;
    REQUIRE(sqlite3_open(fixture.path.c_str(), &writer) == SQLITE_OK);
    REQUIRE(sqlite3_exec(writer, "UPDATE t SET a='changed'", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(writer) == SQLITE_OK);

    QueryProjection view;
    QueryText::Cursor cursor{1, 4, 0, 2, 2, "books"};
    ByteBuffer out;
    using Issue = QueryText::Error;
    auto check = [&](int category, int property, std::string_view selector, std::string expected) {
        INFO(category << "." << property << " " << selector);
        REQUIRE(QueryText::inspect(query.result(), view, cursor, category, property, selector, out) == Issue::None);
        CHECK(std::string(out.begin(), out.end()) == expected+'\x9b');
    };
    check(3, 5, "", "Label");
    check(3, 6, "", "TEXT");
    check(3, 6, "c=3", "\\N");
    check(3, 8, "", "\\N");
    check(3, 7, "r=2", "INTEGER");
    check(3, 7, "c=2", "NULL");
    check(3, 7, "c=3", "REAL");
    check(3, 7, "c=4", "BLOB");
    check(3, 7, "c=5", "TEXT");
    check(3, 10, "", "3");
    check(3, 11, "", "5");
    check(3, 12, "", "1");
    check(3, 10, "c=2", "0");
    check(3, 10, "c=3", "1");
    check(3, 11, "c=3", "3");
    check(3, 11, "c=4", "6");
    check(3, 11, "c=5", "2");
    check(3, 10, "c=6", "2");
    check(3, 11, "c=6", "8");
    check(3, 11, "c=7", "3");
    check(2, 2, "", "10");
    check(2, 3, "", std::to_string(query.takeRow().size()));
    view.order = {1, 0};
    cursor.delivered = 0;
    check(3, 2, "", "2\x9b" "0\x9b" "LABEL\x9b" "Label");
    check(1, 11, "", "7");
    check(3, 1, "", "2");
    check(2, 2, "", "3");
    check(2, 3, "", "9");
    CHECK(QueryText::inspect(query.result(), view, cursor, 3, 17, "r=1", out) == Issue::Request);
    CHECK(QueryText::inspect(query.result(), view, cursor, 3, 2, "s=3", out) == Issue::Position);
    CHECK(QueryText::inspect(query.result(), view, cursor, 3, 2, "n=33", out) == Issue::Request);
    view.order.clear();
    REQUIRE(query.execute("SELECT printf('%.4096c',char(34)) AS wide", 65536, {}) == SQLITE_OK);
    cursor.flags = 0xc2;
    check(3, 4, "", "0");
    check(3, 5, "c=1", "wide");
    check(3, 10, "c=1", "4096");
    check(2, 2, "", "4096");
    CHECK(QueryText::inspect(query.result(), view, cursor, 2, 3, "", out) == Issue::Limit);
    cursor.flags = 0;
    std::string longLabel(1893, '\t');
    longLabel.append(1100, '\1');
    REQUIRE(query.execute("SELECT 1 AS \"" + longLabel + "\",2 AS \"\\N\"", 65536, csv) == SQLITE_OK);
    check(3, 2, "s=2,n=32", "1\x9b" "0\x9b" "\\\\N");
    REQUIRE(QueryText::inspect(query.result(), view, cursor, 3, 2, "", out) == Issue::None);
    CHECK(out.size() == 8191);
    CHECK(out[0] == '1');
    CHECK(out[2] == '2');
    REQUIRE(query.execute("SELECT 1 AS \"" + std::string(2048, '\1') + "\"", 65536, csv) == SQLITE_OK);
    CHECK(QueryText::inspect(query.result(), view, cursor, 3, 2, "", out) == Issue::Limit);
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
    REQUIRE(protocol.read('H', 1, response, length).is_success());
    CHECK(length == 32);
    CHECK(response[12] == 1);
    CHECK(response[13] == 32);
    CHECK(response[14] == 1);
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
    auto start = send(startBody);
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
    protocol.expire(protocol.expiry());
    protocol.clearExpired();
    CHECK(protocol.receive(prefix).is_error());
    CHECK(protocol.read('Y', 0, response, length).is_error());
    REQUIRE(protocol.read('U', 0, response, length).is_success());
    CHECK(response[31] == 13);
    REQUIRE(protocol.read('H', 1, response, length).is_success());
    header = {};
    header.operation = Operation::Start;
    header.slot = 8;
    header.sequence = 1;
    header.flags = 3;
    std::copy_n(response.begin()+4, 8, header.session.begin());
    send(startBody);
    CHECK(protocol.receive(start).is_error());
    CHECK(protocol.receive(opened).is_error());
}

TEST_CASE("Q snapshots retain types, origin and labels independently of CSV")
{
    Fixture fixture;
    fixture.create("CREATE TABLE books(id INTEGER PRIMARY KEY); INSERT INTO books VALUES(9007199254740993)");
    ReadQuery query;
    REQUIRE(query.open(fixture.path) == SQLITE_OK);
    REQUIRE(query.execute("SELECT id AS MiXeD,1.0000000000000002,NULL,'',x'',0,'\\N',"
                          "cast(x'c29b00222c' AS TEXT),x'009b' FROM books "
                          "UNION ALL SELECT '2',0,0,0,0,0,0,0,0", 65536, nullptr) == SQLITE_OK);
    auto result = query.result();
    REQUIRE(result->metadata.size() == 9);
    CHECK(result->metadata[0].label == "MiXeD");
    ByteBuffer row;
    REQUIRE(result->readRow(1, row).is_success());
    ByteBuffer expected;
    auto field = [&](char tag, std::string_view value) {
        expected.push_back(tag);
        expected.push_back(value.size());
        expected.push_back(0);
        expected.insert(expected.end(), value.begin(), value.end());
    };
    field('I', "9007199254740993");
    field('F', "1.0000000000000002");
    field('N', "");
    field('T', "");
    field('B', "");
    field('I', "0");
    field('T', "\\N");
    field('T', std::string_view("\xc2\x9b\0\",", 5));
    field('B', std::string_view("\0\x9b", 2));
    CHECK(row == expected);
    sqlite3 *writer = nullptr;
    REQUIRE(sqlite3_open(fixture.path.c_str(), &writer) == SQLITE_OK);
    REQUIRE(sqlite3_exec(writer, "UPDATE books SET id=1", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(writer) == SQLITE_OK);
    REQUIRE(result->readRow(1, row).is_success());
    CHECK(row == expected);
    REQUIRE(result->readRow(2, row).is_success());
    CHECK(row.front() == 'T');
    auto copy = [](const ByteBuffer &typed, ByteBuffer &out) {
        out = typed;
        return SQLITE_OK;
    };
    REQUIRE(query.selectRow(2, copy) == SQLITE_OK);
    CHECK(query.position() == 2);
    CHECK(query.selectRow(1, [](const ByteBuffer &, ByteBuffer &) { return SQLITE_IOERR; }) == SQLITE_IOERR);
    CHECK(query.selectRow(0, copy) == SQLITE_RANGE);
    CHECK(query.selectRow(3, copy) == SQLITE_RANGE);
    CHECK(query.position() == 2);
    CHECK(query.takeRow() == row);
    REQUIRE(query.selectRow(1, copy) == SQLITE_OK);
    CHECK(query.takeRow() == expected);
    CHECK(query.execute("SELECT id FROM books", 1, nullptr) == SQLITE_TOOBIG);
    CHECK(query.result() == result);
    REQUIRE(query.execute("SELECT id AS KeyName FROM books WHERE 0", 1024, nullptr) == SQLITE_OK);
    result = query.result();
    CHECK(result->count == 0);
    REQUIRE(result->metadata.size() == 1);
    CHECK(result->metadata[0].label == "KeyName");
    CHECK(result->metadata[0].declared == "INTEGER");
    CHECK(result->metadata[0].table == "books");
    CHECK(result->metadata[0].origin == "id");
}

TEST_CASE("Eight independent Q slots share admission, expiry and a reset fence")
{
    Fixture fixture;
    fixture.create("CREATE TABLE books(id INTEGER); WITH RECURSIVE t(n) AS (VALUES(1) UNION ALL "
                   "SELECT n+1 FROM t WHERE n<240) INSERT INTO books SELECT n FROM t");
    using Op = QueryProtocol::Operation;
    QueryProtocol protocol(fixture.path.c_str(), nullptr);
    QueryProtocol::Frame reply;
    size_t size{};
    QueryProtocol::Header header;
    header.flags = 3;
    auto queue = [&](uint8_t slot, Op op, unsigned seq, std::string_view body, unsigned generation = 1) {
        header.slot = slot;
        header.operation = op;
        header.sequence = seq;
        header.generation = slot == 8 ? 0 : generation;
        header.total = body.size();
        header.size = body.size();
        ByteBuffer frame(sizeof(header));
        std::memcpy(frame.data(), &header, sizeof(header));
        frame.insert(frame.end(), body.begin(), body.end());
        REQUIRE(protocol.receive(frame).is_success());
        return frame;
    };
    auto start = [&] {
        REQUIRE(protocol.read('H', 1, reply, size).is_success());
        std::copy_n(reply.begin()+4, 8, header.session.begin());
        queue(8, Op::Start, 1, startBody);
    };
    auto complete = [&](uint8_t slot, unsigned error = 0) {
        REQUIRE(protocol.pending());
        protocol.process(ResultSnapshot::quota);
        protocol.deliver();
        REQUIRE(protocol.read('U', slot, reply, size).is_success());
        INFO("slot " << int(slot) << " error " << int(reply[31]) << " sqlite " << int(reply[56]));
        REQUIRE(reply[30] == (error ? 3 : 2));
        REQUIRE(reply[31] == error);
    };
    start();
    complete(8);
    std::copy_n(reply.begin()+4, 8, header.session.begin());
    queue(0, Op::OpenBind, 1, std::string_view("\xc2\0books",7));
    for (int i = 1; i < 8; ++i)
        queue(i, Op::Open, 1, "\002BoOkS");
    for (int i = 0; i < 8; ++i)
    {
        complete(i);
        queue(i, Op::Execute, 2, "SELECT " + std::to_string(i));
    }
    for (int i = 0; i < 8; ++i)
    {
        complete(i);
        REQUIRE(protocol.read('Y', i*4096, reply, size).is_success());
        CHECK(reply[2] == i);
        CHECK(reply[32] == '0'+i);
    }
    queue(7, Op::Execute, 3, "SELECT printf('%04000d',id),printf('%01000d',id) FROM books");
    complete(7, 4);
    REQUIRE(protocol.read('Y', 7*4096, reply, size).is_success());
    CHECK(reply[32] == '7');
    const char *large = "SELECT printf('%04000d',id) FROM books";
    for (int i = 0; i < 3; ++i)
    {
        queue(i, Op::Execute, 3, large);
        complete(i, i == 2 ? 4 : 0);
    }
    REQUIRE(protocol.read('Y', 0, reply, size).is_success());
    auto beforeReload = reply;
    queue(0, Op::Reload, 4, "");
    complete(0, 4);
    CHECK(reply[60] == 0);
    REQUIRE(protocol.read('Y', 0, reply, size).is_success());
    CHECK(reply == beforeReload);
    REQUIRE(protocol.read('Y', 8192, reply, size).is_success());
    CHECK(reply[32] == '2');
    queue(4, Op::Execute, 3, "SELECT NULL,'\\N',x'',x'009b',cast(x'c29b00222c' AS TEXT)");
    complete(4);
    REQUIRE(protocol.read('Y', 4*4096, reply, size).is_success());
    const std::string csv = "\\N,\\\\N,\\B,\\B009B,\"\\xC2\\x9B\\x00\"\",\"\x9b";
    CHECK(std::equal(csv.begin(), csv.end(), reinterpret_cast<const char *>(reply.data()+32)));
    auto fragment = queue(5, Op::Append, 3, "SELECT ");
    complete(5);
    fragment.back() = 'X';
    CHECK(protocol.receive(fragment).is_error());
    auto deadline = protocol.expiry();
    protocol.expire(deadline - std::chrono::milliseconds(1));
    REQUIRE(protocol.receive(fragment).is_error());
    fragment.back() = ' ';
    REQUIRE(protocol.receive(fragment).is_success());
    protocol.expire(protocol.expiry());
    CHECK(protocol.receive(fragment).is_error());
    CHECK(protocol.read('Y', 5*4096, reply, size).is_error());
    CHECK(protocol.read('Y', 6*4096, reply, size).is_success());
    auto reopened = queue(5, Op::Open, 1, "\002BOOKS", 2);
    protocol.expire(protocol.expiry() + std::chrono::seconds(1));
    protocol.clearExpired();
    complete(5);
    CHECK(protocol.receive(fragment).is_error());
    CHECK(protocol.read('Y', 5*4096, reply, size).is_error());
    queue(6, Op::Execute, 3, "SELECT 'abc' UNION ALL SELECT 'def' UNION ALL SELECT 'ghi'");
    complete(6);
    CHECK(reply[36] == 1);
    CHECK(reply[40] == 3);
    auto move = queue(6, Op::Position, 4, std::string_view("\2\0\0\0", 4));
    REQUIRE(protocol.receive(move).is_success());
    complete(6);
    CHECK(reply[36] == 2);
    REQUIRE(protocol.receive(move).is_success());
    CHECK_FALSE(protocol.pending());
    move[32] = 3;
    CHECK(protocol.receive(move).is_error());
    REQUIRE(protocol.read('Y', 6*4096, reply, size).is_success());
    CHECK(reply[3] == 7);
    CHECK(reply[32] == 'd');
    auto selected = reply;
    queue(6, Op::Position, 5, std::string_view("\4\0\0\0", 4));
    complete(6, 11);
    CHECK(reply[36] == 2);
    REQUIRE(protocol.read('Y', 6*4096, reply, size).is_success());
    CHECK(reply == selected);
    auto part = queue(4, Op::List, 4, "#5,#2,#1,#3,#4");
    complete(4);
    part.back() = '3';
    CHECK(protocol.receive(part).is_error());
    queue(4, Op::Execute, 5, "SELECT 123");
    complete(4, 1);
    const std::string_view preview("\1\0\0\0\0\0", 6);
    auto request = queue(4, Op::Fields, 6, preview);
    complete(4);
    REQUIRE(protocol.receive(request).is_success());
    CHECK_FALSE(protocol.pending());
    CHECK(reply[46] == 5);
    REQUIRE(protocol.read('Y', 4*4096+2048, reply, size).is_success());
    const std::string fields = "\\xC2\\x9B\\x00\",\x9b\\\\N\x9b\\N\x9b\\B\x9b\\B009B\x9b";
    CHECK(std::equal(fields.begin(), fields.end(), reinterpret_cast<const char *>(reply.data()+32)));
    REQUIRE(protocol.read('Y', 4*4096, reply, size).is_success());
    CHECK(std::equal(csv.begin(), csv.end(), reinterpret_cast<const char *>(reply.data()+32)));
    queue(4, Op::List, 7, "#4,#3");
    complete(4);
    queue(4, Op::Fields, 8, std::string_view("\1\0\0\0\1\0",6));
    complete(4);
    REQUIRE(protocol.read('Y', 4*4096, reply, size).is_success());
    CHECK(std::string_view(reinterpret_cast<const char *>(reply.data()+32), 9) == "\\B009B,\\B");
    CHECK(protocol.read('Y', 4*4096+2048, reply, size).is_error());
    auto metadata = queue(4, Op::Meta, 9, std::string_view("\3\4\1\0\1\0\0", 7));
    complete(4);
    REQUIRE(protocol.read('Y', 4*4096+2048, reply, size).is_success());
    CHECK(reply[32] == '2');
    REQUIRE(protocol.receive(metadata).is_success());
    CHECK_FALSE(protocol.pending());
    metadata[36] = 2;
    CHECK(protocol.receive(metadata).is_error());
    queue(4, Op::Meta, 10, std::string_view("\3\4\2\0\1\0\0", 7));
    complete(4, 11);
    auto config = queue(4, Op::Config, 11, std::string_view("\2\x20\1\0\1\0\0", 7));
    complete(4);
    CHECK(reply[33] == 34);
    REQUIRE(protocol.receive(config).is_success());
    CHECK_FALSE(protocol.pending());
    REQUIRE(protocol.read('Y', 4*4096, reply, size).is_success());
    CHECK(reply[3] == 70);
    CHECK(reply[38] == 155);
    REQUIRE(protocol.read('Y', 6*4096, reply, size).is_success());
    CHECK(reply == selected);
    // Keep both large snapshots charged while competing for the staging reserve.
    queue(0, Op::Bind, 5, "\1\1");
    complete(0);
    queue(0, Op::BindFinal, 6, "7");
    complete(0);
    queue(2, Op::Execute, 4, "SELECT printf('%04000d',id) FROM books LIMIT 18");
    complete(2);
    queue(0, Op::Bind, 7, "\x10\x03");
    complete(0, 4);
    queue(0, Op::Execute, 8, "SELECT ?");
    complete(0);
    REQUIRE(protocol.read('Y', 0, reply, size).is_success());
    CHECK(reply[32] == '7');
    queue(0, Op::Bind, 9, "\x10\x03");
    complete(0);
    queue(0, Op::Abandon, 10, "");
    complete(0);
    queue(0, Op::Guard, 11, "");
    complete(0);
    auto late = queue(6, Op::Position, 6, std::string_view("\3\0\0\0", 4));
    queue(7, Op::Close, 4, "");
    protocol.process(0);
    start();
    protocol.deliver();
    CHECK(protocol.read('Y', 6*4096, reply, size).is_error());
    complete(8);
    CHECK_FALSE(protocol.pending());
    CHECK(protocol.receive(late).is_error());
    QueryProtocol restarted(fixture.path.c_str(), nullptr);
    CHECK(restarted.receive(late).is_error());
    CHECK(restarted.receive(reopened).is_error());
    CHECK(protocol.read('Y', 6*4096, reply, size).is_error());
}

TEST_CASE("Selectors compare full SQLite labels and change order atomically")
{
    using Error = QueryProjection::Error;
    ResultSnapshot result;
    for (auto name : {"Title", "Author", "a,b", "a\"b", "a\\b", "#1", "Été", "a b", "DELETE FROM Books"})
    {
        ResultSnapshot::Column column;
        column.label = name;
        result.metadata.push_back(column);
    }
    result.columns = result.metadata.size();
    QueryProjection projection;
    for (auto name : {"title", "TITLE", "Title", "\"tITle\""})
    {
        CHECK(projection.resolve(result, name, true) == Error::None);
        CHECK(projection.order == std::vector<uint8_t>{0});
    }
    REQUIRE(projection.resolve(result,
        R"(author,"a,b","a""b","a\\b","#1","\xC3\x89Té","a b","DELETE FROM Books",#1)", false) == Error::None);
    auto full = projection.order;
    CHECK(full == std::vector<uint8_t>{1,2,3,4,5,6,7,8,0});
    CHECK(projection.resolve(result, "\"été\"", false) == Error::Missing);
    CHECK(projection.resolve(result, "Title,TITLE", false) == Error::Duplicate);
    CHECK(projection.resolve(result, "#1,Title", false) == Error::Duplicate);
    CHECK(projection.resolve(result, "#1", true) == Error::Syntax);
    CHECK(projection.resolve(result, "#0", false) == Error::Ordinal);
    CHECK(projection.resolve(result, "#10", false) == Error::Ordinal);
    CHECK(projection.resolve(result, std::string_view("\"Title\0x\"",9), true) == Error::Syntax);
    for (auto bad : {"", "Title,", "Title, Author", "\"Title", "\"Title\\x00\"", "\"Title\\q\""})
        CHECK(projection.resolve(result, bad, false) == Error::Syntax);
    CHECK(result.metadata.front().label == "Title");
    result.metadata[1].label = "TITLE";
    for (auto name : {"title", "TITLE", "Title", "\"Title\""})
        CHECK(projection.resolve(result, name, true) == Error::Missing);
    CHECK(projection.order == full);
    REQUIRE(projection.resolve(result, "#2,#1", false) == Error::None);
    CHECK(projection.order == std::vector<uint8_t>{1,0});
}

TEST_CASE("Staged values preserve typed baseline and enforce the edit budget")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(x); INSERT INTO t VALUES(1)");
    ReadQuery query;
    REQUIRE(query.open(fixture.path) == SQLITE_OK);
    auto render = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    REQUIRE(query.execute("SELECT '1984',0,0.0,NULL,x''", 65536, render) == SQLITE_OK);
    using State = QueryEdits::Result;
    auto result = query.result();
    auto set = [&](uint8_t column, std::string_view value, State expected = State::Changed) {
        QueryEdits edit;
        QueryProjection targets;
        targets.order.push_back(column);
        edit.begin(query.position(), targets);
        INFO(value.substr(0,32));
        REQUIRE(edit.value(query, value, render) == expected);
    };
    set(0,"1984",State::Unchanged);
    set(0,"\\I1984");
    CHECK(result->changed(1,0));
    set(0,"1984",State::Unchanged);
    set(0,"\\T1984");
    CHECK(result->editBytes == 0);
    set(1,"-9223372036854775808");
    set(1," +9223372036854775807 ");
    for (auto bad : {"", "+", "--1", "+-1", "1.0", "1e0", "9223372036854775808", "-9223372036854775809"})
        set(1,bad,State::Invalid);
    set(2,"-0");
    CHECK(result->changed(1,2));
    set(2,"-0.0",State::Unchanged);
    set(2," 1.25E+1 ");
    for (auto bad : {"NaN", "inf", "1.2a", "1e400", "1e-999", "1.0.1"})
        set(2,bad,State::Invalid);
    set(3,"",State::Invalid);
    set(3,"\\T");
    set(3,"\\N");
    set(4,"\\B",State::Unchanged);
    for (auto bad : {"", "00", "\\B0", "\\B0g"})
        set(4,bad,State::Invalid);
    set(4,"\\B009b");
    set(0,"\\\\N");
    set(0," \\xC3\\xA9\\x00\\x9B\\xff ");
    for (auto bad : {"\\", "\\Nextra", "\\x2", "\\xgg"})
        set(0,bad,State::Invalid);
    auto row = query.takeRow();
    CHECK(std::string(row.begin(),row.end()) == " \\xC3\\xA9\\x00\\x9B\\xFF ,9223372036854775807,12.5,\\N,\\B009B\x9b");
    QueryEdits undo;
    REQUIRE(undo.revert(query,3,0,render) == State::Changed);
    CHECK(result->edits.empty());
    set(0,std::string(4097,'a'),State::Limit);
    set(0,std::string(4096,','),State::Changed);
    set(3,std::string("\\T")+std::string(4096,'b'),State::Limit);
    CHECK_FALSE(result->changed(1,3));
    REQUIRE(undo.revert(query,3,0,render) == State::Changed);

    REQUIRE(query.execute("SELECT '' FROM (SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4) a,"
                          "(SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3 UNION ALL SELECT 4) b,"
                          "(SELECT 1 UNION ALL SELECT 2) c", 65536, render) == SQLITE_OK);
    result = query.result();
    for (unsigned i = 1; i <= 32; ++i)
    {
        REQUIRE(query.selectRow(i,render) == SQLITE_OK);
        set(0,std::string(4096,'x'),i == 32 ? State::Limit : State::Changed);
    }
    CHECK(result->edits.size() == 31);
    CHECK(result->editBytes <= ResultSnapshot::editLimit-QueryEdits::scratch);
    REQUIRE(undo.revert(query,3,0,render) == State::Unchanged);
    CHECK(result->editBytes == 0);
}

TEST_CASE("Saved snapshot uses captured identities and reconciles shared fields")
{
    Fixture fixture;
    fixture.create("CREATE TABLE a(id INTEGER PRIMARY KEY,n TEXT,z TEXT);INSERT INTO a VALUES(-1,'A','Z'),(3,'A','K');"
                   "CREATE TABLE b(id INTEGER PRIMARY KEY,k INTEGER REFERENCES a(id),p INTEGER UNIQUE CHECK(p>0),v);"
                   "INSERT INTO b VALUES(5,-1,1,NULL),(7,-1,2,NULL);");
    ReadQuery query;
    query.enableSave(true);
    REQUIRE(query.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    auto sql = [&](std::string text) {
        INFO(text);
        REQUIRE(query.execute(text, 1024*1024, csv) == SQLITE_OK);
    };
    auto row = [&](int index) {
        REQUIRE(query.selectRow(index,csv) == SQLITE_OK);
        auto bytes = query.takeRow();
        return std::string(bytes.begin(),bytes.end()-1);
    };
    auto edit = [&](int index, uint8_t column, std::string_view value) {
        row(index);
        QueryEdits stage;
        QueryProjection target;
        target.order.push_back(column);
        stage.begin(index,target);
        REQUIRE(stage.value(query,value,csv) == QueryEdits::Result::Changed);
    };
    auto revert = [&] {
        QueryEdits stage;
        stage.revert(query,3,0,csv);
        REQUIRE(query.result()->edits.empty());
    };
    auto save = [&](int count, int expected = SQLITE_OK, int index = 0, size_t budget = 1024*1024) {
        bool changed = false;
        INFO(query.execution().code);
        int rc = query.save(index,budget,csv,changed);
        REQUIRE(rc == expected);
        if (rc == SQLITE_OK)
            CHECK(query.execution().saved == count);
        else
            CHECK_FALSE(query.execution().saved.has_value());
    };
    for (auto text : {"SELECT DISTINCT n FROM a","SELECT n FROM a GROUP BY n","SELECT count(*) FROM a",
                      "SELECT n FROM a UNION ALL SELECT n FROM a","SELECT * FROM a x JOIN a y ON x.id=y.id",
                      "SELECT b.p FROM b LEFT JOIN a ON b.k=a.id","SELECT * FROM (SELECT * FROM b)"})
    {
        sql(text);
        CHECK(query.result()->sources.empty());
    }
    sql("SELECT n AS x,n AS y FROM a");
    CHECK(std::string(QuerySave::reason(*query.result(),0)) == "DUPLICATE");
    sql("SELECT n AS label FROM a ORDER BY id DESC LIMIT 1 OFFSET 1");
    REQUIRE(query.result()->sources.size() == 1);
    CHECK(query.result()->sources[0].keys[0] == -1);
    edit(1,0,"B");
    save(1);
    edit(1,0,"C");
    revert();
    CHECK(row(1) == "B");
    save(0);
    edit(1,0,"C");
    edit(1,0,"B");
    CHECK(query.result()->edits.empty());
    sql("SELECT * FROM a ORDER BY id");
    CHECK(row(1) == "-1,B,Z");
    CHECK(row(2) == "3,A,K");
    std::string join = "SELECT a.n AS name,b.p,a.z,b.k,b.id,p*2 AS doubled FROM b INNER JOIN a ON b.k=a.id ORDER BY b.id";
    sql(join);
    REQUIRE(query.result()->sources.size() == 2);
    CHECK(query.result()->columns == 6);
    edit(1,0,"Bob");
    edit(2,0,"Sue");
    row(1);
    save(0,SQLITE_MISMATCH,1);
    CHECK(query.execution().detected == 1);
    edit(2,0,"Bob");
    edit(2,2,"M");
    row(1);
    save(1,SQLITE_OK,1);
    CHECK(row(2) == "Bob,2,M,-1,7,4");
    CHECK(query.result()->edits.size() == 1);
    revert();
    CHECK(row(2) == "Bob,2,Z,-1,7,4");
    edit(1,0,"R");
    edit(2,0,"R");
    save(2);
    edit(1,3,"3");
    edit(1,4,"12");
    edit(2,5,"13");
    save(0,SQLITE_MISMATCH);
    CHECK(query.execution().detected == 3);
    CHECK(query.execution().validated);
    revert();
    edit(1,1,"\\T10");
    edit(2,1,"10");
    save(0,SQLITE_CONSTRAINT);
    CHECK(query.execution().extended == SQLITE_CONSTRAINT_UNIQUE);
    CHECK(query.result()->edits.size() == 2);
    edit(2,1,"0");
    save(0,SQLITE_CONSTRAINT);
    edit(2,1,"11");
    save(0,SQLITE_TOOBIG,0,134840);
    save(2);
    CHECK(row(1) == "R,10,Z,-1,5,2");
    sql("SELECT p,v FROM b ORDER BY id");
    CHECK(row(1) == "10,\\N");
    for (auto input : {"\\I9223372036854775807","\\T123","\\R12.5","\\B","\\B009B","\\Tfoo\\x00bar","\\N"})
    {
        edit(1,1,input);
        auto current = row(1);
        save(1);
        sql("SELECT p,v FROM b ORDER BY id");
        CHECK(row(1) == current);
    }
    sql("SELECT k FROM b ORDER BY id");
    edit(1,0,"99");
    save(0,SQLITE_CONSTRAINT);
    CHECK(query.execution().extended == SQLITE_CONSTRAINT_FOREIGNKEY);
    revert();
    sql(join);
    edit(1,0,"Changed");
    sql("UPDATE b SET k=3 WHERE id=5");
    save(0,SQLITE_NOTFOUND);
    revert();
    sql("SELECT p,v FROM b ORDER BY id");
    edit(1,0,"12");
    sql("UPDATE b SET v='other' WHERE id=5");
    save(0,SQLITE_NOTFOUND);
    sql("DELETE FROM b WHERE id=5");
    save(0,SQLITE_NOTFOUND);
    sql("ALTER TABLE b ADD COLUMN other TEXT");
    save(0,SQLITE_SCHEMA);
    revert();
    CHECK(query.execute("SELECT ?",65536,csv) != SQLITE_OK);
    sql("SELECT p FROM b");
    edit(1,0,"15");
    save(1);
    CHECK(row(1) == "15");
    auto identity = query.result()->fileIdentity;
    sql("DELETE FROM b WHERE id=7");
    sql("INSERT INTO b(id,k,p) VALUES(7,-1,15)");
    QuerySave::invalidateGeneration(identity);
    edit(1,0,"16");
    save(0,SQLITE_SCHEMA,1);
    save(0,SQLITE_SCHEMA);
    revert();
    sql("SELECT p FROM b");
    CHECK(row(1) == "15");
    edit(1,0,"16");
    save(1);
}

TEST_CASE("Save bounds validation, rejects trigger effects and rolls back fanout")
{
    Fixture fixture;
    fixture.create("CREATE TABLE parent(id INTEGER PRIMARY KEY,n TEXT UNIQUE);"
                   "CREATE TABLE t(id INTEGER PRIMARY KEY,k INTEGER REFERENCES parent(id),"
                   "name TEXT REFERENCES parent(n) ON UPDATE CASCADE);"
                   "INSERT INTO parent VALUES(1,'x');"
                   "WITH RECURSIVE seq(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM seq WHERE x<40)"
                   "INSERT INTO t SELECT x,1,'x' FROM seq;"
                   "CREATE TRIGGER t_change AFTER UPDATE ON t BEGIN UPDATE parent SET n='z'; END;");
    ReadQuery q;
    q.enableSave(true);
    REQUIRE(q.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    auto edit = [&](int row, std::string_view value) {
        REQUIRE(q.selectRow(row,csv) == SQLITE_OK);
        QueryEdits stage;
        QueryProjection target;
        target.order.push_back(0);
        stage.begin(row,target);
        REQUIRE(stage.value(q,value,csv) == QueryEdits::Result::Changed);
    };
    bool changed = false;
    REQUIRE(q.execute("SELECT id FROM t",65536,csv) == SQLITE_OK);
    for (int i=1; i<=40; ++i)
        edit(i,"99");
    CHECK(q.save(0,1024*1024,csv,changed) == SQLITE_MISMATCH);
    auto &summary = q.execution();
    CHECK(summary.detected == 40);
    CHECK(summary.details.size() == 32);
    CHECK(summary.validated);
    CHECK(summary.truncated);
    ByteBuffer out;
    using Error = QueryText::Error;
    REQUIRE(QueryText::diagnostics(5,10,"d=2,i=32",summary,2,{},out,true) == Error::None);
    CHECK(std::string(out.begin(),out.end()).starts_with("32,1,PRIMARY_KEY,"));
    CHECK(QueryText::diagnostics(5,10,"d=2,i=33",summary,2,{},out,true) == Error::Position);
    QueryEdits undo;
    undo.revert(q,3,0,csv);
    REQUIRE(q.execute("SELECT name FROM t",65536,csv) == SQLITE_OK);
    edit(1,"\\N");
    CHECK(q.save(0,1024*1024,csv,changed) != SQLITE_OK);
    undo.revert(q,3,0,csv);
    REQUIRE(q.execute("SELECT n FROM parent",65536,csv) == SQLITE_OK);
    edit(1,"y");
    CHECK(q.save(0,1024*1024,csv,changed) != SQLITE_OK);
    undo.revert(q,3,0,csv);
    REQUIRE(q.execute("UPDATE t SET name=NULL",65536,csv) != SQLITE_OK);
    q.close();
    sqlite3 *db = nullptr;
    REQUIRE(sqlite3_open(fixture.path.c_str(), &db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(db,"DROP TRIGGER t_change; UPDATE t SET name=NULL",nullptr,nullptr,nullptr) == SQLITE_OK);
    sqlite3_close(db);
    REQUIRE(q.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
    REQUIRE(q.execute("SELECT p.n FROM parent p JOIN t ON p.id=t.k",65536,csv) == SQLITE_OK);
    edit(1,std::string(4096,'z'));
    auto used = q.bytes();
    CHECK(q.save(1,160000,csv,changed) == SQLITE_TOOBIG);
    CHECK(q.bytes() == used);
    CHECK(q.result()->edits.size() == 1);
    REQUIRE(q.save(1,1024*1024,csv,changed) == SQLITE_OK);
    CHECK(q.bytes() == used+40*4095);
    CHECK(q.result()->editBytes == 0);
    REQUIRE(q.selectRow(40,csv) == SQLITE_OK);
    CHECK(q.takeRow().size() == 4097);
    q.close();
    CHECK(q.bytes() == 0);
}

TEST_CASE("SQL provenance follows SQLite quoting, whitespace and comment boundaries")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT);INSERT INTO t VALUES(1,'a -- union /*');");
    ReadQuery q;
    q.enableSave(true);
    q.enableReload(true);
    REQUIRE(q.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    auto compare = [&](std::string input, std::string compact) {
        INFO(input);
        CHECK(ReadQuery::normalizeSql(input) == compact);
        REQUIRE(q.execute(input,65536,csv) == SQLITE_OK);
        CHECK(q.result()->originSql == input);
        CHECK(q.execution().sql == compact);
        auto row = q.takeRow();
        auto count = q.result()->count;
        auto sources = q.result()->sources.size();
        REQUIRE(q.execute(compact,65536,csv) == SQLITE_OK);
        CHECK(q.takeRow() == row);
        CHECK(q.result()->count == count);
        CHECK(q.result()->sources.size() == sources);
    };
    compare(" -- pre\r still\nSELECT\t\r\n\f  1-/**/-2   -- eof","SELECT 1- -2");
    compare("SELECT 'War  and  Peace', 'it''s /* */ --' /* /* */  ; -- eof",
            "SELECT 'War  and  Peace', 'it''s /* */ --' ;");
    compare(R"(SELECT 1 AS "a""  --", 2 AS `b``  /*`, 3 AS [--  ])",
            R"(SELECT 1 AS "a""  --", 2 AS `b``  /*`, 3 AS [--  ])");
    compare("SELECT  1 /* unfinished", "SELECT 1");
    compare("SELECT/**/v/**/FROM t WHERE v='a -- union /*' -- eof",
            "SELECT v FROM t WHERE v='a -- union /*'");
    REQUIRE(q.result()->sources.size() == 1);
    compare("SELECT v -- line\n FROM t", "SELECT v FROM t");
    REQUIRE(q.result()->sources.size() == 1);
    std::string padded = "SELECT v FROM t /*";
    padded.resize(4094,'x');
    compare(padded+"*/", "SELECT v FROM t");
    REQUIRE(q.result()->sources.size() == 1);
    compare("SELECT/**/DISTINCT v FROM t","SELECT DISTINCT v FROM t");
    CHECK(q.result()->sources.empty());
    CHECK(ReadQuery::normalizeSql("SELECT 'bad  --") == "SELECT 'bad  --");
    CHECK(ReadQuery::normalizeSql("SELECT 1 /*") == "SELECT 1 /*");
    CHECK(ReadQuery::normalizeSql("SELECT\v1") == "SELECT\v1");
    for (auto input : {"","-- only","/* only */", "SELECT 1 /*","SELECT 'bad  --", "SELECT ?",
                       "SELECT 1; -- hide\n DELETE FROM t", "UP/**/DATE t SET v=1",
                       "UPDATE/**/OR/**/REPLACE t SET v=1", "SELECT/**/load_extension('x')",
                       "UPDATE t SET v=2 RETURNING v"})
    {
        INFO(input);
        CHECK(q.execute(input,65536,csv) != SQLITE_OK);
        CHECK(q.result()->originSql == "SELECT DISTINCT v FROM t");
    }
    REQUIRE(q.execute("-- prefix\nUPDATE/**/t SET v=3",65536,csv) == SQLITE_OK);
    CHECK(q.execution().changes == 1);
    CHECK(q.execution().sql == "UPDATE t SET v=3");
}

TEST_CASE("Fresh read rebuilds metadata, schema proof and membership before publication")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,v INTEGER);INSERT INTO t VALUES(1,1),(2,2);");
    ReadQuery q;
    q.enableReload(true);
    q.enableSave(true);
    REQUIRE(q.open(fixture.path,ReadQuery::Access::Disposable) == SQLITE_OK);
    auto peer = [&](const char *sql) {
        sqlite3 *db = nullptr;
        REQUIRE(sqlite3_open(fixture.path.c_str(),&db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db,sql,nullptr,nullptr,nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_close(db) == SQLITE_OK);
    };
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed,row,{},false); };
    auto run = [&](std::string text, int expected = SQLITE_OK, size_t budget = 65536) {
        INFO(text);
        REQUIRE(q.execute(text,budget,csv) == expected);
    };
    auto row = [&](unsigned pos) {
        REQUIRE(q.selectRow(pos,csv) == SQLITE_OK);
        auto bytes = q.takeRow();
        return std::string(bytes.begin(),bytes.end()-1);
    };
    run("SELECT v*2 FROM t WHERE v>2 ORDER BY v DESC");
    CHECK(q.result()->count == 0);
    peer("UPDATE t SET v=5 WHERE id=1;INSERT INTO t VALUES(3,4);DELETE FROM t WHERE id=2");
    run(q.result()->originSql);
    CHECK(q.result()->count == 2);
    CHECK(row(1) == "10");
    CHECK(row(2) == "8");
    auto old = q.result();
    peer("DELETE FROM t");
    run(old->originSql,SQLITE_TOOBIG,1);
    REQUIRE(q.result() == old);
    CHECK(q.position() == 2);
    CHECK(row(2) == "8");
    run(old->originSql);
    CHECK(q.position() == 0);
    CHECK(q.result()->columns == 1);
    run("SELECT count(*) FROM t");
    CHECK(row(1) == "0");
    peer("INSERT INTO t VALUES(4,7)");
    run(q.result()->originSql);
    CHECK(row(1) == "1");
    run("SELECT v FROM t");
    peer("ALTER TABLE t RENAME COLUMN v TO cost");
    run(q.result()->originSql,SQLITE_ERROR);
    CHECK(row(1) == "7");
    run("SELECT * FROM t");
    peer("ALTER TABLE t ADD COLUMN name TEXT DEFAULT 'A'");
    run(q.result()->originSql);
    CHECK(row(1) == "4,7,A");
    peer("ALTER TABLE t DROP COLUMN cost");
    run(q.result()->originSql);
    CHECK(row(1) == "4,A");
    CHECK(q.result()->metadata[1].label == "name");
    peer("DROP TABLE t");
    run(q.result()->originSql,SQLITE_ERROR);
    CHECK(row(1) == "4,A");
    peer("CREATE TABLE t(x);INSERT INTO t VALUES(9)");
    run(q.result()->originSql);
    CHECK(q.result()->sources.empty());
    CHECK(row(1) == "9");
    peer("DROP TABLE t;CREATE TABLE t(id INTEGER PRIMARY KEY,n);INSERT INTO t VALUES(77,10)");
    run("BEGIN");
    run("UPDATE t SET n=11");
    run(q.result()->originSql);
    CHECK(q.transaction());
    CHECK(row(1) == "77,11");
    CHECK(q.result()->sources.empty());
    run("ROLLBACK");
    run(q.result()->originSql);
    CHECK(row(1) == "77,10");
    REQUIRE(q.result()->sources.size() == 1);
    CHECK(q.result()->sources[0].keys[0] == 77);
    run("SELECT count(*) FROM t a,t b");
    CHECK(row(1) == "1");
    peer("WITH RECURSIVE nums(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM nums WHERE i<1500) "
         "INSERT INTO t(n) SELECT i FROM nums");
    run(q.result()->originSql,SQLITE_INTERRUPT);
    CHECK(row(1) == "1");
}

TEST_CASE("Q parameter markers agree with SQLite and bound snapshots own their values")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT);INSERT INTO t VALUES(1,'one'),(2,'two');"
                   "CREATE TABLE a(id INTEGER PRIMARY KEY,k INTEGER);INSERT INTO a VALUES(3,2)");
    ReadQuery q;
    q.enableBinding(true);
    q.enableReload(true);
    q.enableSave(true);
    REQUIRE(q.open(fixture.path,ReadQuery::Access::Disposable) == SQLITE_OK);
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed,row,{},false); };
    auto cell = [](char tag, std::string_view input) {
        ByteBuffer out;
        REQUIRE(QueryEdits::decode(input,tag,out,false) == QueryEdits::Result::Pending);
        return out;
    };
    auto number = [&](int n) { return cell('I',std::to_string(n)); };
    auto run = [&](std::string sql, ReadQuery::Bindings values, int expected = SQLITE_OK) {
        INFO(sql);
        REQUIRE(q.execute(sql,1024*1024,csv,values) == expected);
        auto bytes = q.takeRow();
        if (!bytes.empty())
            bytes.pop_back();
        return std::string(bytes.begin(),bytes.end());
    };
    auto reload = [&] { return run(q.result()->originSql,q.result()->originBindings); };
    auto one = number(1), two = number(2);
    CHECK(run("SELECT ?,?1,:b,?2,:b,?03,?1",{one,two,number(3)}) == "1,1,2,2,2,3,1");
    CHECK(run("SELECT ?2,?1,:X,:x",{one,two,one,two}) == "2,1,1,2");
    CHECK(run("SELECT '?4''@bad' AS [?$],? AS `?5`,x'3F' AS \"?1\" /* ? */ -- :unused",{two}) ==
          "?4'@bad,2,\\B3F");
    for (auto sql : {"SELECT ?", "SELECT ?0", "SELECT ?17", "SELECT ?99999999999", "SELECT :1",
                     "SELECT :a$b","SELECT :abc::def","SELECT @a","SELECT $x","SELECT #1"})
        run(sql,{},SQLITE_RANGE);
    run("SELECT ?2",{one,two},SQLITE_RANGE);
    run("SELECT ?1,?2",{{},two},SQLITE_RANGE);
    run("SELECT 1",{one},SQLITE_RANGE);
    run("SELECT ?",{one,two},SQLITE_RANGE);
    std::string markers = "SELECT ";
    ReadQuery::Bindings all;
    for (int n = 1; n <= 16; ++n)
    {
        if (n > 1)
            markers += "+";
        markers += "?"+std::to_string(n);
        all.push_back(number(n));
    }
    CHECK(run(markers,all) == "136");
    run("SELECT ?; DELETE FROM t",{one},SQLITE_AUTH);
    run("SELECT load_extension(?)",{one},SQLITE_ERROR);
    CHECK(run("SELECT ?,?",{cell('I',"-9223372036854775808"),cell('I',"9223372036854775807")}) ==
          "-9223372036854775808,9223372036854775807");
    for (auto bad : {"9223372036854775808","-9223372036854775809","1.0","1x","+-1",""})
    {
        ByteBuffer output;
        CHECK(QueryEdits::decode(bad,'I',output,false) == QueryEdits::Result::Invalid);
    }
    for (auto bad : {"inf","NaN","1e999","1x","1e-999"})
    {
        ByteBuffer output;
        CHECK(QueryEdits::decode(bad,'F',output,false) == QueryEdits::Result::Invalid);
    }
    CHECK(run("SELECT hex(?1),typeof(?2),typeof(?3),typeof(?4),typeof(?5)",
              {cell('T',"\\xC3\\xA9\\x00\\t\\n\\r\\\\"),cell('T',""),{'B',0,0},{'N',0,0},cell('F',"19.95")}) ==
          "C3A900090A0D5C,text,blob,null,real");
    CHECK(reload() == "C3A900090A0D5C,text,blob,null,real");
    CHECK(run("SELECT ?,?,?",{cell('T',"null"),cell('T',"\\\\N"),cell('T',"1984")}) == "null,\\\\N,1984");
    std::string attack = "O'Connor'); DELETE FROM t -- /* */";
    CHECK(run("SELECT ?",{cell('T',attack)}) == attack);
    CHECK(q.execution().sql == "SELECT ?");
    CHECK(run("SELECT count(*) FROM t",{}) == "2");
    CHECK(run("SELECT v FROM t WHERE id=?1",{two}) == "two");
    REQUIRE(q.result()->sources.size() == 1);
    CHECK(q.result()->sources[0].keys[0] == 2);
    run("UPDATE t SET v=?1 WHERE id=?2",{cell('T',"changed"),two});
    CHECK(reload() == "changed");
    CHECK(run("SELECT t.v FROM t JOIN a ON t.id=a.k WHERE a.id=:id",{number(3)}) == "changed");
    REQUIRE(q.result()->sources.size() == 2);
    CHECK(q.result()->sources[0].keys[0] == 2);
    CHECK(q.result()->sources[1].keys[0] == 3);
    CHECK(run("SELECT v FROM t ORDER BY id LIMIT ? OFFSET ?",{one,one}) == "changed");
    CHECK(run("SELECT v FROM t WHERE id=?",{number(9)}) == "");
    CHECK(q.result()->count == 0);
    run("INSERT INTO t VALUES(?,?)",{number(9),cell('T',"nine")});
    CHECK(reload() == "nine");
    run("DELETE FROM t WHERE id=?",{number(9)});
    CHECK(reload() == "");
    auto old = q.result();
    CHECK(q.execute("SELECT ?",1,csv,{one}) == SQLITE_TOOBIG);
    CHECK(q.result() == old);
    run("DROP TABLE t",{});
    run(old->originSql,old->originBindings,SQLITE_ERROR);
    CHECK(q.result() == old);
    CHECK(old->originBindings[0] == number(9));
}

TEST_CASE("An interrupted SQLite write reports the actual transaction state")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,v);"
                   "WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<500) "
                   "INSERT INTO t SELECT x,0 FROM n");
    // Arm cancellation inside sqlite3_step, after the worker's pre-step checkpoint.
    static std::atomic_bool stop{false};
    auto install = +[](sqlite3 *db, char **, const sqlite3_api_routines *) {
        sqlite3_commit_hook(db, [](void *) {
            stop = true;
            return 0;
        }, nullptr);
        return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, [](unsigned, void *, void *, void *sql) {
            if (std::string_view(static_cast<char *>(sql)) == "UPDATE t SET v=v+1")
                stop = true;
            return 0;
        }, nullptr);
    };
    auto extension = reinterpret_cast<void (*)()>(install);
    REQUIRE(sqlite3_auto_extension(extension) == SQLITE_OK);
    ReadQuery query;
    auto rc = query.open(fixture.path, ReadQuery::Access::Disposable);
    REQUIRE(sqlite3_cancel_auto_extension(extension) == 1);
    REQUIRE(rc == SQLITE_OK);
    constexpr auto budget = QueryLimits::candidateBytes;
    REQUIRE(query.execute("BEGIN", budget, {}) == SQLITE_OK);
    REQUIRE(query.execute("UPDATE t SET v=7 WHERE id=1", budget, {}) == SQLITE_OK);
    stop = true;
    REQUIRE(query.execute("ROLLBACK", budget, {}, {}, &stop) == SQLITE_INTERRUPT);
    CHECK(query.transaction());
    CHECK_FALSE(query.execution().engine);
    stop = false;
    REQUIRE(query.execute("UPDATE t SET v=v+1", budget, {}, {}, &stop) == SQLITE_INTERRUPT);
    CHECK(query.execution().cancelled);
    CHECK(query.execution().engine);
    CHECK(query.execution().extended == SQLITE_INTERRUPT);
    CHECK_FALSE(query.transaction());
    REQUIRE(query.execute("SELECT id FROM t WHERE v<>0", budget, {}) == SQLITE_OK);
    CHECK(query.result()->count == 0);
    stop = false;
    REQUIRE(query.execute("UPDATE t SET v=3", budget, {}, {}, &stop) == SQLITE_OK);
    CHECK(stop.load());
    CHECK_FALSE(query.execution().cancelled);
    CHECK(query.execution().changes == 500);
    REQUIRE(query.execute("SELECT id FROM t WHERE v=3", budget, {}) == SQLITE_OK);
    CHECK(query.result()->count == 500);
}

TEST_CASE("Worker cancellation preserves the published snapshot and distinguishes VM limits")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY);"
                   "WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<1500) "
                   "INSERT INTO t SELECT x FROM n");
    ReadQuery query;
    query.enableReload(true);
    REQUIRE(query.open(fixture.path) == SQLITE_OK);
    constexpr auto budget = QueryLimits::candidateBytes;
    REQUIRE(query.execute("SELECT 42", budget, {}) == SQLITE_OK);
    auto previous = query.result();
    auto charge = query.bytes();
    std::atomic_bool stop{false};
    auto cancelDuringRender = [&](const ByteBuffer &, ByteBuffer &) {
        stop = true;
        return SQLITE_OK;
    };
    for (auto sql : {"SELECT 1", "SELECT id FROM t", "SELECT 1 UNION ALL SELECT count(*) FROM t a,t b"})
    {
        stop = false;
        REQUIRE(query.execute(sql, budget, cancelDuringRender, {}, &stop) == SQLITE_INTERRUPT);
        CHECK(query.execution().cancelled);
        CHECK(query.execution().extended == (std::strstr(sql, "UNION") ? SQLITE_INTERRUPT : 0));
        CHECK(query.result() == previous);
        CHECK(query.bytes() == charge);
        CHECK(query.position() == 1);
    }
    stop = false;
    CHECK(query.execute("SELECT count(*) FROM t a,t b", budget, {}, {}, &stop) == SQLITE_INTERRUPT);
    CHECK_FALSE(query.execution().cancelled);
    CHECK(query.execution().engine);
    CHECK(query.result() == previous);
    stop = true;
    CHECK(query.execute(" SELECT   2 ", budget, {}, {}, &stop) == SQLITE_INTERRUPT);
    CHECK(query.execution().cancelled);
    CHECK_FALSE(query.execution().engine);
    CHECK(query.execution().code == 0);
    CHECK(query.execution().sql == "SELECT 2");
    CHECK(query.execute("SELECT 3", budget, {}) == SQLITE_OK);
    CHECK_FALSE(query.execution().cancelled);
}

TEST_CASE("Confirmed SQL survives lost responses without re-executing mutations")
{
    namespace fs = std::filesystem;
    using Op = QueryProtocol::Operation;
    Fixture fixture;
    auto dir = fs::temp_directory_path()/fixture.path;
    REQUIRE(fs::create_directory(dir));
    struct Cleanup
    {
        fs::path dir;
        ~Cleanup() { std::error_code error; fs::remove_all(dir, error); }
    } cleanup{dir};
    fs::permissions(dir, fs::perms::owner_all);
    fixture.path = (fs::canonical(dir)/"books-demo.db").string();
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,v INTEGER UNIQUE);INSERT INTO t VALUES(1,5);"
                   "CREATE TABLE child(id REFERENCES t(id));CREATE TABLE log(n);"
                   "CREATE TRIGGER log_insert AFTER INSERT ON log BEGIN UPDATE t SET v=99; END;");
    auto value = [&](const char *sql = "SELECT v FROM t WHERE id=1") {
        sqlite3 *db = nullptr;
        REQUIRE(sqlite3_open_v2(fixture.path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        sqlite3_stmt *stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
        int n = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return n;
    };
    QueryProtocol protocol(fixture.path.c_str(), dir.string().c_str(), fixture.path.c_str(), ReadQuery::Access::Disposable);
    QueryProtocol::Frame reply{};
    QueryProtocol::Token token{};
    size_t length{};
    unsigned seq[8]{}, gen[8]{};
    auto packet = [&](unsigned slot, Op op, std::string_view text, unsigned offset = 0) {
        QueryProtocol::Header h;
        h.flags = 3;
        h.operation = op;
        h.slot = slot;
        h.session = token;
        h.sequence = slot == 8 ? 1 : ++seq[slot];
        h.generation = slot == 8 ? 0 : gen[slot];
        h.offset = offset;
        h.total = text.size();
        h.size = text.size();
        ByteBuffer bytes(sizeof(h));
        std::memcpy(bytes.data(), &h, sizeof(h));
        bytes.insert(bytes.end(), text.begin(), text.end());
        return bytes;
    };
    auto start = [&] {
        REQUIRE(protocol.read('H', 1, reply, length).is_success());
        std::copy_n(reply.begin()+4, 8, token.begin());
        auto bytes = packet(8, Op::Start, startBody);
        REQUIRE(protocol.receive(bytes).is_success());
        protocol.process(0);
        protocol.deliver();
        REQUIRE(protocol.read('U', 8, reply, length).is_success());
        std::copy_n(reply.begin()+4, 8, token.begin());
        std::fill_n(gen, 8, 0);
        std::fill_n(seq, 8, 0);
        return bytes;
    };
    auto run = [&](ByteBuffer bytes, unsigned error = 0) {
        INFO("slot " << int(bytes[2]) << " operation " << int(bytes[3]));
        REQUIRE(protocol.receive(bytes).is_success());
        REQUIRE(protocol.receive(bytes).is_success());
        protocol.process(0);
        REQUIRE(protocol.receive(bytes).is_success());
        protocol.deliver();
        REQUIRE(protocol.read('U', bytes[2], reply, length).is_success());
        REQUIRE(reply[31] == error);
        auto terminal = reply;
        REQUIRE(protocol.receive(bytes).is_success());
        CHECK_FALSE(protocol.pending());
        REQUIRE(protocol.read('U', bytes[2], reply, length).is_success());
        CHECK(reply == terminal);
        bytes.back() ^= 1;
        CHECK(protocol.receive(bytes).is_error());
    };
    auto confirm = [&](ByteBuffer bytes) {
        bytes.resize(32);
        std::fill(bytes.begin()+20, bytes.end(), 0);
        bytes[30] = 1;
        REQUIRE(protocol.acknowledge(bytes).is_success());
        REQUIRE(protocol.acknowledge(bytes).is_success());
    };
    auto open = [&](unsigned slot, Op op = Op::OpenConfirmed, std::string_view name = "\x20" "books") {
        seq[slot] = 0;
        ++gen[slot];
        run(packet(slot, op, name));
    };
    auto sql = [&](std::string_view text, unsigned error = 0, unsigned slot = 0) {
        INFO(text);
        auto bytes = packet(slot, Op::Execute, text);
        run(bytes, error);
        confirm(bytes);
        return bytes;
    };
    protocol.configure({true, true, true});
    // START before dispatch must discard even the first selected slot.
    for (bool dispatched : {false, true})
    {
        start();
        open(0);
        open(1);
        auto first = packet(0, Op::Execute, "UPDATE t SET v=v+1");
        auto second = packet(1, Op::Execute, "UPDATE t SET v=v+10");
        REQUIRE(protocol.receive(first).is_success());
        REQUIRE(protocol.receive(second).is_success());
        if (dispatched)
            protocol.process(0);
        REQUIRE(protocol.read('H', 1, reply, length).is_success());
        std::copy_n(reply.begin()+4, 8, token.begin());
        auto reset = packet(8, Op::Start, startBody);
        REQUIRE(protocol.receive(reset).is_success());
        REQUIRE(protocol.receive(reset).is_success());
        CHECK(protocol.read('U', 0, reply, length).is_error());
        CHECK(protocol.receive(first).is_error());
        if (!dispatched)
            protocol.process(0);
        protocol.deliver();
        if (protocol.pending())
        {
            protocol.process(0);
            protocol.deliver();
        }
        REQUIRE(protocol.read('U', 8, reply, length).is_success());
        CHECK(reply[30] == 2);
        CHECK(protocol.receive(reset).is_success());
        CHECK_FALSE(protocol.pending());
        CHECK(protocol.receive(first).is_error());
        CHECK(protocol.receive(second).is_error());
        CHECK(protocol.read('Y', 0, reply, length).is_error());
        REQUIRE(value() == (dispatched ? 6 : 5));
    }
    start();
    open(0);
    sql("UPDATE t SET v=5");
    {
        start();
        open(1, Op::OpenCancel, std::string_view("\xc2\0@system", 9));
        auto resource = [&](unsigned property) {
            std::string body(7, 0);
            body[0] = 7;
            body[1] = property;
            run(packet(1, Op::Meta, body));
            REQUIRE(protocol.read('Y', 6144, reply, length).is_success());
            return std::stoi(std::string(reinterpret_cast<char *>(reply.data()+32), reply[28]));
        };
        auto baseline = resource(19);
        for (unsigned cycle = 0; cycle < 8; ++cycle)
        {
            open(0, Op::OpenCancel, std::string_view("\xc4\0books", 7));
            sql("SELECT v FROM t");
            CHECK(resource(6) == 1);
            CHECK(resource(19) > baseline);
            if (cycle % 2)
            {
                run(packet(0, Op::Edit, std::string_view("\1\0\0\0\1\0", 6)));
                run(packet(0, Op::Value, "9"));
                REQUIRE((reply[32] & 8) != 0);
            }
            else
                sql("BEGIN");
            auto last = cycle % 2 ? packet(0, Op::Meta, std::string_view("\1\1\1\0\0\0\0", 7)) :
                                    packet(0, Op::Execute, "UPDATE t SET v=v+1");
            run(last);
            if (cycle % 2)
                REQUIRE(protocol.read('Y', 2048, reply, length).is_success());
            REQUIRE(protocol.read('U', 1, reply, length).is_success());
            auto deadline = protocol.expiry();
            protocol.expire(deadline - std::chrono::milliseconds(1));
            REQUIRE(protocol.read('U', 0, reply, length).is_success());
            CHECK(reply[31] == 0);
            CHECK(protocol.expiry() >= deadline);
            REQUIRE(protocol.read('U', 1, reply, length).is_success());
            protocol.expire(protocol.expiry() + std::chrono::milliseconds(1));
            CHECK(protocol.receive(last).is_error());
            CHECK(protocol.read('Y', 0, reply, length).is_error());
            CHECK(protocol.read('Y', 2048, reply, length).is_error());
            last.resize(32);
            std::fill(last.begin()+20, last.end(), 0);
            for (auto action : {1, 2})
            {
                last[30] = action;
                CHECK(protocol.acknowledge(last).is_error());
            }
            protocol.clearExpired();
            CHECK(resource(6) == 0);
            CHECK(resource(19) == baseline);
            CHECK(value() == 5);
        }
    }
    {
        start();
        REQUIRE(protocol.read('H', 1, reply, length).is_success());
        CHECK(reply[14] == 1);
        open(0, Op::OpenCancel, std::string_view("\xc4\0books",7));
        open(1, Op::OpenAsync, std::string_view("\xc6\0books",7));
        auto cancel = [](ByteBuffer bytes) {
            bytes.resize(32);
            std::fill(bytes.begin()+20, bytes.end(), 0);
            bytes[30] = 2;
            return bytes;
        };
        auto peer = packet(1, Op::Execute, "SELECT 42");
        REQUIRE(protocol.receive(peer).is_success());
        CHECK(protocol.acknowledge(cancel(peer)).is_error());
        auto update = packet(0, Op::Execute, "UPDATE t SET v=v+1");
        REQUIRE(protocol.receive(update).is_success());
        auto k = cancel(update);
        for (unsigned i = 0; i < k.size(); ++i)
        {
            auto bad = k;
            bad[i] ^= 1;
            CHECK(protocol.acknowledge(bad).is_error());
        }
        CHECK(protocol.acknowledge(QueryProtocol::Bytes(k).first(31)).is_error());
        REQUIRE(protocol.acknowledge(k).is_success());
        REQUIRE(protocol.receive(update).is_success());
        REQUIRE(protocol.acknowledge(k).is_success());
        protocol.process(0);
        protocol.deliver();
        REQUIRE(protocol.read('U', 1, reply, length).is_success());
        CHECK(reply[30] == 2);
        confirm(peer);
        REQUIRE(protocol.read('U', 0, reply, length).is_success());
        CHECK(reply[30] == 1);
        protocol.process(0);
        protocol.deliver();
        REQUIRE(protocol.read('U', 0, reply, length).is_success());
        CHECK(reply[30] == 4);
        CHECK(reply[31] == 5);
        CHECK(reply[34] == 0);
        CHECK(reply[60] == 3);
        CHECK(value() == 5);
        REQUIRE(protocol.acknowledge(k).is_success());
        CHECK(protocol.read('Y', 0, reply, length).is_error());
        confirm(update);
        CHECK(protocol.acknowledge(k).is_error());
        auto race = [&](std::string_view text, bool early, bool transaction) {
            INFO(text);
            auto bytes = packet(0, Op::Execute, text);
            REQUIRE(protocol.receive(bytes).is_success());
            CHECK(protocol.acknowledge(k).is_error());
            auto request = cancel(bytes);
            if (early)
                REQUIRE(protocol.acknowledge(request).is_success());
            protocol.process(0);
            REQUIRE(protocol.acknowledge(request).is_success());
            protocol.deliver();
            REQUIRE(protocol.acknowledge(request).is_success());
            REQUIRE(protocol.read('U', 0, reply, length).is_success());
            CHECK(reply[30] == (early ? 4 : 2));
            CHECK(reply[60] == (early ? 3 : 1));
            CHECK(bool(reply[32] & 32) == transaction);
            confirm(bytes);
        };
        race("BEGIN", true, false);
        race("BEGIN", false, true);
        race("UPDATE t SET v=v+1", false, true);
        race("ROLLBACK", true, true);
        race("COMMIT", true, true);
        CHECK(value() == 5);
        race("COMMIT", false, false);
        CHECK(value() == 6);
        race("BEGIN", false, true);
        race("UPDATE t SET v=v+1", false, true);
        race("ROLLBACK", false, false);
        CHECK(value() == 6);
        race("CREATE TABLE test_cancel(x)", true, false);
        race("CREATE TABLE test_cancel(x)", false, false);
        race("INSERT INTO test_cancel VALUES(1)", true, false);
        CHECK(value("SELECT count(*) FROM test_cancel") == 0);
        race("INSERT INTO test_cancel VALUES(1)", false, false);
        CHECK(value("SELECT count(*) FROM test_cancel") == 1);
        race("DROP TABLE test_cancel", false, false);
        race("UPDATE t SET v=5", false, false);
        auto pending = packet(0, Op::Execute, "SELECT 1");
        REQUIRE(protocol.receive(pending).is_success());
        REQUIRE(protocol.acknowledge(cancel(pending)).is_success());
        REQUIRE(protocol.read('H', 1, reply, length).is_success());
        std::copy_n(reply.begin()+4, 8, token.begin());
        REQUIRE(protocol.receive(packet(8, Op::Start, startBody)).is_success());
        CHECK(protocol.acknowledge(cancel(pending)).is_error());
        protocol.process(0);
        protocol.deliver();
        protocol.process(0);
        protocol.deliver();
        CHECK(protocol.acknowledge(cancel(pending)).is_error());
    }
    {
        start();
        REQUIRE(protocol.read('H', 1, reply, length).is_success());
        CHECK(reply[14] == 1);
        open(0, Op::OpenAsync, std::string_view("\xc6\0books",7));
        open(1, Op::OpenAsync, std::string_view("\xc4\0books",7));
        auto first = packet(0, Op::Execute, "SELECT 1");
        auto second = packet(1, Op::Execute, "SELECT 2");
        REQUIRE(protocol.receive(first).is_success());
        REQUIRE(protocol.receive(second).is_success());
        auto next = packet(0, Op::Close, "");
        auto ack = first;
        ack.resize(32);
        std::fill(ack.begin()+20, ack.end(), 0);
        ack[30] = 1;
        auto observeProfile = [&] {
            auto deadline = protocol.expiry();
            QueryProtocol::Frame observed{};
            REQUIRE(protocol.read('H', 1, observed, length).is_success());
            CHECK(observed[14] == 1);
            REQUIRE(protocol.read('H', 0, observed, length).is_success());
            CHECK(observed[14] == 0);
            CHECK(protocol.expiry() == deadline);
        };
        for (int phase = 0; phase < 2; ++phase)
        {
            observeProfile();
            REQUIRE(protocol.read('U', 0, reply, length).is_success());
            CHECK(reply[30] == 1);
            CHECK(std::equal(first.begin(), first.begin()+20, reply.begin()));
            CHECK(protocol.receive(first).is_success());
            CHECK(protocol.receive(next).is_error());
            CHECK(protocol.acknowledge(ack).is_error());
            CHECK(protocol.read('Y', 0, reply, length).is_error());
            if (!phase)
                protocol.process(0);
        }
        protocol.deliver();
        observeProfile();
        REQUIRE(protocol.read('U', 0, reply, length).is_success());
        CHECK(reply[30] == 2);
        CHECK(protocol.read('Y', 0, reply, length).is_error());
        CHECK(protocol.receive(next).is_error());
        ack[16] ^= 1;
        CHECK(protocol.acknowledge(ack).is_error());
        confirm(first);
        CHECK(protocol.read('Y', 0, reply, length).is_success());
        REQUIRE(protocol.read('U', 1, reply, length).is_success());
        CHECK(reply[30] == 1);
        protocol.process(0);
        protocol.deliver();
        confirm(second);
        --seq[0]; // Reuse the rejected CLOSE sequence.
        for (auto slot : {0, 1})
        {
            for (bool refused : {false, true})
            {
                auto operation = packet(slot, Op::Execute, refused ? "SELECT ?" : "SELECT absent_column");
                run(operation, refused ? 19 : 2);
                CHECK(reply[60] == (refused ? 0 : 2));
                auto close = packet(slot, Op::Close, "");
                CHECK(protocol.receive(close).is_error());
                CHECK(protocol.read('Y', slot * 4096, reply, length).is_error());
                confirm(operation);
                --seq[slot];
            }
            run(packet(slot, Op::Close, ""));
        }
    }
    {
        start();
        const std::string_view books("\xca\0books",7);
        const std::string_view config("\2\12\0\0\0\0\0",7);
        open(0, Op::OpenStream, std::string_view("\xc2\0books",7));
        run(packet(0, Op::Config, config), 12);
        run(packet(0, Op::Close, ""));
        for (auto op : {Op::OpenStream, Op::OpenBinary})
        {
            ++gen[0];
            seq[0] = 0;
            run(packet(0, op, op == Op::OpenStream ? books : std::string_view("\xea\0books",7)), 12);
        }
        open(0, Op::OpenBinary, books);
        run(packet(0, Op::Execute, "SELECT NULL,-1,1.5,'1984',X'009BFF'"));
        const ByteBuffer golden{
            5,0, 0,0,0,0,0,
            1,8,0,0,0, 255,255,255,255,255,255,255,255,
            2,8,0,0,0, 0,0,0,0,0,0,248,63,
            3,4,0,0,0, '1','9','8','4', 4,3,0,0,0, 0,155,255};
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        CHECK(reply[28] == golden.size());
        CHECK(std::equal(golden.begin(),golden.end(),reply.begin()+32));
        auto page = reply;
        run(packet(0, Op::Execute, "SELECT zeroblob(4096),zeroblob(4085)"), 4);
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        CHECK(reply == page);
        run(packet(0, Op::Execute, "SELECT zeroblob(4096),zeroblob(4084)"));
        REQUIRE(protocol.read('Y', 36, reply, length).is_success());
        CHECK(reply[28] == 128);
        CHECK(reply[30] == 1);
        run(packet(0, Op::Config, std::string_view("\2\2\1\0\0\0\0",7)), 4);
        CHECK(reply[33] == 10);
        ByteBuffer out;
        for (ByteBuffer corrupt : {ByteBuffer{'F',3,0,'n','a','n'}, ByteBuffer{'I',1,0,'-'},
                                   ByteBuffer{'N',1,0,0}, ByteBuffer{'B',2,0,1}, ByteBuffer{'?',0,0}})
            CHECK(QueryText::renderRow(corrupt,out,{},8)==SQLITE_CORRUPT);
    }
    {
        start();
        const std::string_view books("\xc2\0books",7);
        const std::string_view append("\1\0\0\0\2\3",6);
        const std::string_view replace("\1\0\0\0\1\4",6);
        const std::string_view one("\1\0",2);
        open(0, Op::OpenRaw, books);
        run(packet(0, Op::StreamWrite, append), 12);
        run(packet(0, Op::Close, ""));
        open(0, Op::OpenStream, books);
        run(packet(0, Op::Execute, "SELECT 'old' AS v"));
        auto target = [&] { run(packet(0, Op::List, "#1")); };
        target();
        auto over = packet(0, Op::StreamWrite, append);
        REQUIRE(protocol.receive(over).is_success());
        protocol.process(6*1024*1024);
        protocol.deliver();
        REQUIRE(protocol.read('U', 0, reply, length).is_success());
        CHECK(reply[31] == 4);
        target();
        run(packet(0, Op::StreamWrite, append));
        CHECK(reply[20] == 3);
        CHECK((reply[32] & 16) == 0);
        run(packet(0, Op::Save, ""), 7);
        run(packet(0, Op::Execute, "SELECT 1"), 7);
        run(packet(0, Op::WriteChunk, one, 3));
        run(packet(0, Op::Finish, "", 3), 7);
        run(packet(0, Op::StreamPart, "!", 3));
        CHECK(reply[20] == 4);
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        CHECK(reply[28] == 4);
        run(packet(0, Op::Finish, "", 4));
        CHECK((reply[32] & 8) != 0);
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        CHECK(std::string(reply.begin()+32,reply.begin()+36) == "old!");
        for (unsigned off : {0,1})
        {
            target();
            run(packet(0, Op::StreamWrite, replace));
            run(packet(0, Op::WriteChunk, one));
            auto stale = packet(0, Op::StreamPart, "ab", off);
            stale[12]++;
            REQUIRE(protocol.receive(stale).is_error());
            stale[12]--;
            run(stale, off ? 1 : 17);
            run(packet(0, Op::Finish, ""), 7);
            run(packet(0, Op::Abandon, ""));
            CHECK((reply[32] & 8) != 0);
        }
        target();
        run(packet(0, Op::StreamWrite, append));
        CHECK(reply[20] == 4);
        protocol.expire(protocol.expiry());
        protocol.clearExpired();
        CHECK(protocol.read('Y', 0, reply, length).is_error());
        open(0, Op::OpenStream, books);
        run(packet(0, Op::Execute, "SELECT NULL"));
        target();
        run(packet(0, Op::StreamWrite, replace));
        start();
        CHECK(protocol.read('Y', 0, reply, length).is_error());
    }
    {
        start();
        const std::string_view books("\xc0\0books",7);
        const std::string_view field("\1\0\1\0\0\0\0",7);
        open(0, Op::OpenBind, books);
        run(packet(0, Op::Raw, field), 12);
        run(packet(0, Op::Close, ""));
        open(0, Op::OpenRaw, books);
        run(packet(0, Op::Raw, field), 11);
        sql("SELECT CAST(v AS TEXT) FROM t");
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        auto row = reply;
        auto over = packet(0, Op::Raw, field);
        REQUIRE(protocol.receive(over).is_success());
        protocol.process(6*1024*1024);
        protocol.deliver();
        REQUIRE(protocol.read('U', 0, reply, length).is_success());
        CHECK(reply[31] == 4);
        CHECK(protocol.read('Y', 1024, reply, length).is_error());
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        CHECK(reply == row);
        run(packet(0, Op::Raw, field));
        CHECK((reply[32] & 16) == 0);
        REQUIRE(protocol.read('Y', 1024, reply, length).is_success());
        auto pinned = reply;
        CHECK(pinned[32] == '5');
        CHECK(pinned[28] == 1);
        open(1, Op::OpenRaw, books);
        sql("UPDATE t SET v=6", 0, 1);
        CHECK(value() == 6);
        run(packet(0, Op::Seek, "1"));
        CHECK(reply[34] == 1);
        run(packet(0, Op::Seek, "4294967295"), 11);
        run(packet(0, Op::Seek, "4294967296"), 1);
        run(packet(0, Op::Guard, ""), 7);
        run(packet(0, Op::Raw, field), 7);
        run(packet(0, Op::Finish, "x"), 1);
        REQUIRE(protocol.read('Y', 1024, reply, length).is_success());
        CHECK(reply == pinned);
        run(packet(0, Op::Finish, ""));
        CHECK(protocol.read('Y', 1024, reply, length).is_error());
        REQUIRE(protocol.read('Y', 0, reply, length).is_success());
        CHECK(reply == row);
        sql("UPDATE t SET v=5", 0, 1);
        run(packet(0, Op::Raw, field));
        REQUIRE(protocol.read('Y', 1024, reply, length).is_success());
        start();
        CHECK(protocol.read('Y', 1024, reply, length).is_error());
        open(0, Op::OpenRaw, books);
        sql("SELECT 'expires'");
        run(packet(0, Op::Raw, field));
        protocol.expire(protocol.expiry());
        CHECK(protocol.read('Y', 1024, reply, length).is_error());
        protocol.clearExpired();
        ByteBuffer invalid{1}, previous{'a'};
        CHECK(QueryText::pin(invalid, 0, previous) == QueryText::Error::Storage);
        CHECK(previous == ByteBuffer{'a'});
    }
    {
        start();
        open(0,Op::OpenBind,std::string_view("\xc0\0books",7));
        auto bind = [&](std::string_view text) {
            run(packet(0,Op::Bind,"\1\1"));
            CHECK((reply[32] & 16) == 0);
            run(packet(0,Op::BindFinal,text));
            CHECK((reply[32] & 16) != 0);
        };
        run(packet(0,Op::Bind,"\1\3"));
        std::string encoded;
        for (unsigned i = 0; i < 4096; ++i)
            encoded += "\\x61";
        for (size_t pos = 0; pos < encoded.size(); pos += 224)
        {
            auto part = std::string_view(encoded).substr(pos,224);
            run(packet(0,pos+part.size() == encoded.size() ? Op::BindFinal : Op::BindPart,part,pos));
        }
        sql("SELECT length(?1)");
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(std::string_view(reinterpret_cast<const char *>(reply.data()+32),4) == "4096");
        run(packet(0,Op::Bind,"\1\4"));
        run(packet(0,Op::BindFinal,std::string_view("\1\0\0\0",4)),20);
        run(packet(0,Op::Abandon,""));
        run(packet(0,Op::Bind,"\1\4"));
        run(packet(0,Op::BindFinal,std::string_view("\0\0\0\0X",5)),20);
        run(packet(0,Op::Abandon,""));
        run(packet(0,Op::Bind,"\1\4"));
        run(packet(0,Op::BindPart,std::string_view("\1\x10\0\0",4)),20);
        run(packet(0,Op::Abandon,""));
        run(packet(0,Op::Bind,std::string_view("\1\0",2)));
        sql("SELECT typeof(?)");
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(std::string_view(reinterpret_cast<const char *>(reply.data()+32),4) == "null");
        bind("1");
        run(packet(0,Op::Bind,"\1\3"));
        run(packet(0,Op::BindPart,"ab"));
        protocol.expire(protocol.expiry());
        protocol.clearExpired();
        open(0,Op::OpenBind,std::string_view("\xc0\0books",7));
        sql("SELECT ?",19);
        bind("1");
        run(packet(0,Op::Bind,"\1\1"));
        run(packet(0,Op::BindPart,"2"));
        run(packet(0,Op::BindFinal,"3",2),20);
        run(packet(0,Op::ClearBinds,""),7);
        run(packet(0,Op::Abandon,""));
        sql("SELECT ?3",19);
        CHECK(reply[60] == 0);
        sql("UPDATE t SET v=v+?");
        CHECK(value() == 6);
        sql("UPDATE t SET v=v+?",19);
        CHECK(value() == 6);
        bind("1");
        sql("INSERT INTO t VALUES(?,7)",2);
        CHECK(reply[60] == 2);
        sql("SELECT ?",19);
        bind("1");
        sql("SELECT ? FROM missing",2);
        CHECK(reply[60] == 2);
        sql("SELECT ?",19);
        run(packet(0,Op::Bind,"\1\4"));
        run(packet(0,Op::BindPart,std::string_view("\2\0",2)));
        run(packet(0,Op::BindFinal,std::string_view("\0\0\0\xff",4),2));
        sql("SELECT hex(?)");
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(std::string_view(reinterpret_cast<const char *>(reply.data()+32),4) == "00FF");
        sql("UPDATE t SET v=5");
        open(1,Op::OpenReload,std::string_view("\xc2\0books",7));
        run(packet(1,Op::Bind,"\1\1"),12);
        open(2,Op::OpenBind,std::string_view("\xc2\0@system",9));
        run(packet(2,Op::Bind,"\1\1"),12);
        open(3,Op::OpenBind,std::string_view("\xc2\0@errors",9));
        run(packet(3,Op::Bind,"\1\1"),12);
        open(4,Op::OpenBind,std::string_view("\xc2\0@catalog",10));
        run(packet(4,Op::Bind,"\1\1"),12);
        open(5,Op::OpenBind,std::string_view("\xc2\0books",7));
        run(packet(5,Op::Bind,"\1\1"));
        run(packet(5,Op::BindFinal,"1"));
        run(packet(5,Op::Execute,"DELETE FROM t WHERE id=?"),10);
        CHECK(reply[60] == 0);
        run(packet(5,Op::Execute,"SELECT ?"));
        bind("1");
        start();
        open(0,Op::OpenBind,std::string_view("\xc0\0books",7));
        sql("SELECT ?",19);
    }
    {
        start();
        open(0,Op::OpenReload,std::string_view("\xc0\0books",7));
        auto reload = [&](unsigned error = 0) {
            auto bytes = packet(0,Op::Reload,"");
            run(bytes,error);
            CHECK(protocol.receive(packet(0,Op::Reload,"")).is_error());
            --seq[0];
            confirm(bytes);
        };
        reload(11);
        CHECK(reply[60] == 0);
        sql("SELECT v FROM t");
        sql("UPDATE t SET v=6");
        reload();
        CHECK(reply[34] == 1);
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(reply[3] == 80);
        CHECK(reply[32] == '6');
        sql("UPDATE t SET v=5");
        run(packet(0,Op::Append,"SELECT "));
        reload(7);
        run(packet(0,Op::Abandon,""));
        open(1,Op::OpenSave,std::string_view("\xc2\0books",7));
        run(packet(1,Op::Reload,""),12);
        open(2,Op::OpenReload,std::string_view("\xc2\0@system",9));
        run(packet(2,Op::Reload,""),12);
        open(3,Op::OpenReload,std::string_view("\xc2\0@errors",9));
        run(packet(3,Op::Reload,""),12);
        open(4,Op::OpenReload,std::string_view("\xc2\0@catalog",10));
        run(packet(4,Op::Execute,"LIST DATABASES"));
        run(packet(4,Op::Reload,""),12);
    }
    {
        start();
        open(0, Op::OpenSave, std::string_view("\xc0\0books",7));
        sql("SELECT v FROM t");
        std::string first("\1\0\0\0\1\0",6);
        auto current = first.substr(0,4);
        auto all = std::string(4,0);
        auto save = [&](Op op, unsigned error = 0) {
            auto request = packet(0,op,op == Op::Save ? current : all);
            run(request,error);
            auto next = packet(0,Op::Guard,"");
            CHECK(protocol.receive(next).is_error());
            --seq[0];
            confirm(request);
            return request;
        };
        save(Op::Save);
        CHECK(reply[60] == 1);
        sql("BEGIN");
        save(Op::SaveAll,7);
        CHECK(reply[60] == 0);
        sql("ROLLBACK");
        run(packet(0,Op::Edit,first));
        run(packet(0,Op::Value,"9"));
        auto applied = save(Op::Save);
        CHECK(value() == 9);
        CHECK(reply[60] == 1);
        CHECK(reply[34] == 0);
        CHECK(protocol.receive(applied).is_success());
        CHECK_FALSE(protocol.pending());
        run(packet(0,Op::Edit,first));
        run(packet(0,Op::Value,"5"));
        save(Op::SaveAll);
        CHECK(value() == 5);
        CHECK(protocol.receive(applied).is_error());
        sql("SELECT total_changes()");
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(reply[32] == '2');
        CHECK(reply[33] == 155);
        sql("SELECT id FROM t");
        run(packet(0,Op::Edit,first));
        run(packet(0,Op::Value,"2"));
        save(Op::Save,18);
        CHECK(reply[60] == 2);
        open(1,Op::OpenSave,std::string_view("\xc2\0books",7));
        run(packet(1,Op::SaveAll,all),10);
        CHECK(reply[60] == 0);
        start();
        CHECK(protocol.receive(applied).is_error());
    }
    {
        start();
        open(0, Op::OpenConfirmed, std::string_view("\xc0\0books",7));
        sql("SELECT v FROM t");
        std::string first("\1\0\0\0\1\0",6);
        run(packet(0,Op::Edit,first));
        CHECK(reply[34] == 2);
        run(packet(0,Op::Position,first.substr(0,4)),7);
        run(packet(0,Op::ValuePart,"1"));
        auto last = packet(0,Op::Value,"2",1);
        run(last);
        CHECK(reply[32] == 12);
        CHECK(reply[34] == 1);
        CHECK(value() == 5);
        run(packet(0,Op::Guard,""),8);
        sql("BEGIN");
        CHECK(reply[32] == 44);
        sql("UPDATE t SET v=9");
        sql("SELECT 1 WHERE 0",8);
        CHECK(reply[60] == 0);
        CHECK(protocol.receive(last).is_error());
        auto undo = first;
        undo[4] = 3;
        run(packet(0,Op::Revert,undo));
        CHECK(reply[32] == 36);
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(reply[32] == '5');
        run(packet(0,Op::Guard,""),7);
        sql("SELECT v FROM t");
        REQUIRE(protocol.read('Y',0,reply,length).is_success());
        CHECK(reply[32] == '9');
        sql("ROLLBACK");
        run(packet(0,Op::Guard,""));
        run(packet(0,Op::Edit,first));
        run(packet(0,Op::Value,"42"));
        protocol.expire(protocol.expiry());
        protocol.clearExpired();
        CHECK_FALSE(protocol.owns("books"));
        CHECK(value() == 5);
        open(0, Op::OpenConfirmed, std::string_view("\xc0\0books",7));
        sql("SELECT v FROM t");
        run(packet(0,Op::Edit,first));
        run(packet(0,Op::Value,"99"));
        start();
        CHECK_FALSE(protocol.owns("books"));
        CHECK(value() == 5);
    }
    {
        start();
        open(0, Op::OpenSave, std::string_view("\xc0\0@catalog",10));
        sql("CREATE DATABASE savepin");
        open(1, Op::OpenSave, std::string_view("\xc0\0savepin",9));
        sql("CREATE TABLE t(id INTEGER PRIMARY KEY,n TEXT)",0,1);
        sql("INSERT INTO t VALUES(1,'old')",0,1);
        sql("SELECT n FROM t",0,1);
        run(packet(1,Op::Edit,std::string("\1\0\0\0\1\0",6)));
        run(packet(1,Op::Value,"saved"));
        auto save = packet(1,Op::SaveAll,std::string(4,0));
        run(save);
        sql("DROP DATABASE savepin CONFIRM savepin",7);
        CHECK(protocol.owns("savepin"));
        start();
        CHECK_FALSE(protocol.owns("savepin"));
        CHECK(protocol.receive(save).is_error());
        open(0, Op::OpenSave, std::string_view("\xc0\0@catalog",10));
        sql("DROP DATABASE savepin CONFIRM savepin");
        start();
        open(0, Op::OpenConfirmed, std::string_view("\x80\0@CaTalog", 10));
        const auto file = dir/"fuji-mail.db";
        auto create = packet(0, Op::Execute, "CREATE DATABASE Mail");
        run(create);
        REQUIRE(fs::exists(file));
        auto blocked = packet(0, Op::Execute, "DROP DATABASE mail CONFIRM mail");
        CHECK(protocol.receive(blocked).is_error());
        --seq[0];
        confirm(create);
        sql("CREATE DATABASE mail", 9);
        sql("DROP DATABASE mail CONFIRM other", 15);
        sql("LIST DATABASES");
        CHECK(reply[40] == 3);
        open(1, Op::OpenConfirmed, std::string_view("\x80\0MAIL", 6));
        open(2, Op::OpenConfirmed, std::string_view("\x80\0mail", 6));
        sql("BEGIN", 0, 1);
        sql("DROP DATABASE mail CONFIRM mail", 7);
        run(packet(2, Op::Close, ""));
        sql("DROP DATABASE mail CONFIRM mail", 7);
        REQUIRE(fs::exists(file));
        run(packet(1, Op::Close, ""));
        auto drop = sql("DROP DATABASE mail CONFIRM MAIL");
        CHECK_FALSE(fs::exists(file));
        CHECK(reply[40] == 3);
        sql("LIST DATABASES");
        CHECK(reply[40] == 2);
        CHECK(protocol.receive(drop).is_error());
        start();
        CHECK(protocol.receive(create).is_error());
        open(0, Op::OpenConfirmed, std::string_view("\x80\0@catalog", 10));
        sql("CREATE DATABASE mail");
        ++gen[1];
        run(packet(1, Op::OpenConfirmed, std::string_view("\0\0mail", 6)), 3);
        CHECK_FALSE(protocol.owns("mail"));
        open(1, Op::OpenConfirmed, std::string_view("\x80\0mail", 6));
        sql("SELECT 1", 0, 1);
        auto begin = packet(1, Op::Execute, "BEGIN");
        run(begin);
        sql("DROP DATABASE mail CONFIRM mail", 7);
        protocol.expire(protocol.expiry());
        protocol.clearExpired();
        CHECK_FALSE(protocol.owns("mail"));
        CHECK(protocol.acknowledge(begin).is_error());
        sql("DROP DATABASE mail CONFIRM mail");
        sql("CREATE DATABASE mail");
        open(2, Op::OpenConfirmed, std::string_view("\x80\0mail", 6));
        CHECK(protocol.owns("mail"));
        start();
        CHECK_FALSE(protocol.owns("mail"));
        open(0, Op::OpenConfirmed, std::string_view("\x80\0@catalog", 10));
        sql("DROP DATABASE mail CONFIRM mail");
        CHECK_FALSE(fs::exists(file));
    }
    // Negotiated diagnostics survive rejected requests and inspections.
    {
        start();
        open(0, Op::OpenConfirmed, std::string_view("\x10\0books", 7));
        auto inspect = [&](unsigned category, unsigned property, std::string_view suffix,
                           std::string expected, unsigned error = 0, unsigned slot = 0, unsigned flags = 0) {
            std::string body(category == 4 ? 7 : 8, 0);
            body[0] = category;
            body[1] = property;
            body[6] = flags;
            run(packet(slot, Op::Meta, body.append(suffix)), error);
            if (error)
                return;
            REQUIRE(protocol.read('Y', 2048+4096*slot, reply, length).is_success());
            expected += '\x9b';
            CHECK(std::string(reinterpret_cast<char *>(reply.data()+32), expected.size()) == expected);
        };
        inspect(4, 1, "", "\\N");
        inspect(4, 7, "", "0");
        inspect(5, 6, "", "0");
        inspect(5, 10, "i=1", "", 11);
        sql("BEGIN");
        inspect(4, 2, "", "\\N");
        inspect(4, 4, "", "0");
        sql("CREATE TABLE ids(id INTEGER PRIMARY KEY)");
        inspect(4, 3, "", "\\N");
        for (int n = 0; n < 2; ++n)
        {
            sql("INSERT INTO ids VALUES(-9223372036854775808)");
            inspect(4, 2, "", "1");
            inspect(4, 3, "", "-9223372036854775808");
            sql("INSERT OR IGNORE INTO ids VALUES(-9223372036854775808)");
            inspect(4, 2, "", "0");
            inspect(4, 3, "", "\\N");
            sql("DELETE FROM ids");
            inspect(4, 2, "", "1");
            sql("UPDATE ids SET id=7");
            inspect(4, 2, "", "0");
        }
        sql("CREATE TABLE keys(id INTEGER PRIMARY KEY) WITHOUT ROWID");
        sql("INSERT INTO keys VALUES(1)");
        inspect(4, 3, "", "\\N");
        sql("INSERT INTO child VALUES(99)", 2);
        inspect(4, 2, "", "\\N");
        inspect(4, 8, "", "144");
        inspect(5, 4, "d=2", "19");
        inspect(5, 5, "d=2", "787");
        inspect(5, 10, "d=2,i=1", "\\N,\\N,CONSTRAINT,Foreign key constraint failed.");
        inspect(5, 9, "d=2", "0");
        inspect(5, 10, "d=2,i=2", "", 11);
        inspect(5, 1, "d=3", "", 1);
        sql("INSERT INTO ids VALUES(?)", 2);
        CHECK(reply[60] == 0);
        inspect(5, 1, "", "POLICY");
        inspect(5, 4, "", "1");
        inspect(5, 1, "d=2", "CONSTRAINT");
        sql("ROLLBACK");
        inspect(5, 6, "", "0");
        inspect(4, 9, "", "\\N");
        sql("SELECT * FROM " + std::string(160, 'x'), 2);
        inspect(5, 8, "d=2", "1");
        inspect(5, 3, "d=2", "Table not found. Check the database and table name.");
        sql("INSERT INTO t VALUES(2,3),(3,4)", 10);
        inspect(5, 2, "", "135");
        sql("SELECT 1 WHERE 0");
        inspect(4, 4, "", "1", 0, 0, 2);
        inspect(5, 6, "d=2", "0", 0, 0, 2);
        ++gen[1];
        run(packet(1, Op::OpenConfirmed, std::string_view("\0\0absent", 8)), 3);
        open(2, Op::OpenConfirmed, std::string_view("\0\0@errors", 9));
        inspect(9, 2, "1", "170", 0, 2);
        inspect(9, 10, "1,i=1", "\\N,\\N,MISSING_DB,Database unavailable. Check the configured alias.", 0, 2);
        run(packet(2, Op::Execute, "SELECT 1"), 12);
        inspect(9, 2, "1", "170", 0, 2);
        start();
        open(2, Op::OpenConfirmed, std::string_view("\0\0@errors", 9));
        inspect(9, 6, "1", "0", 0, 2);
    }
    auto first = start();
    for (unsigned i = 0; i < 8; ++i)
    {
        open(i);
        REQUIRE(reply[33] == 32);
        sql("UPDATE t SET v=v+1", 0, i);
        CHECK(value() == 6+int(i));
    }
    run(packet(0, Op::Append, "UPDATE "));
    auto update = packet(0, Op::Execute, "t SET v=v+1", 7);
    run(update);
    CHECK(value() == 14);
    auto next = packet(0, Op::Execute, "INSERT INTO t VALUES(2,21)");
    CHECK(protocol.receive(next).is_error());
    confirm(update);
    run(next);
    confirm(next);
    CHECK(value("SELECT count(*) FROM t") == 2);
    CHECK(protocol.receive(update).is_error());
    sql("CREATE TABLE extra(id INTEGER PRIMARY KEY)");
    sql("ALTER TABLE extra ADD COLUMN name TEXT");
    sql("CREATE INDEX by_name ON extra(name)");
    sql("DROP INDEX by_name");
    sql("DROP TABLE extra");
    sql("DELETE FROM t WHERE id=2");
    CHECK(value("SELECT count(*) FROM t") == 1);
    for (auto bad : {"INSERT INTO t VALUES(2,20) RETURNING id", "UPDATE t SET v=9 WHERE 0 RETURNING v",
                     "DELETE FROM t RETURNING id", "REPLACE INTO t VALUES(1,1)", "INSERT INTO t SELECT 2,3",
                     "WITH x AS (SELECT 1) UPDATE t SET v=0", "UPDATE OR FAIL t SET v=3",
                     "INSERT OR REPLACE INTO t VALUES(1,3)", "INSERT INTO log VALUES(1)",
                     "PRAGMA user_version=1", "ATTACH ':memory:' AS other", "VACUUM INTO 'forbidden'",
                     "CREATE VIEW vv AS SELECT * FROM t", "SAVEPOINT s", "UPDATE t SET v=?",
                     "UPDATE t SET v=1; DELETE FROM t", "UPDATE t SET v=1; garbage", "SELECT readfile('x')"})
    {
        INFO(bad);
        auto bytes = packet(0, Op::Execute, bad);
        REQUIRE(protocol.receive(bytes).is_success());
        protocol.process(0);
        protocol.deliver();
        REQUIRE(protocol.read('U', 0, reply, length).is_success());
        REQUIRE(reply[30] == 3);
        confirm(bytes);
        CHECK(value() == 14);
        CHECK(value("SELECT count(*) FROM t") == 1);
    }
    sql("BEGIN");
    CHECK((reply[32] & 48) == 32);
    CHECK(reply[62] == 5);
    sql("UPDATE t SET v=v+1");
    sql("UPDATE t SET v=3", 2, 1);
    CHECK(reply[56] == SQLITE_BUSY);
    CHECK(value() == 14);
    sql("INSERT INTO child VALUES(42)", 2);
    CHECK((reply[32] & 48) == 32);
    sql("ROLLBACK");
    CHECK(value() == 14);
    sql("BEGIN");
    sql("UPDATE t SET v=4");
    sql("INSERT OR ROLLBACK INTO t VALUES(1,3)", 2);
    CHECK((reply[32] & 48) == 0);
    CHECK(value() == 14);
    sql("BEGIN");
    sql("UPDATE t SET v=v+1");
    sql("COMMIT");
    CHECK(value() == 15);
    for (auto end : {Op::Close, Op::Start, Op::Abandon})
    {
        sql("BEGIN");
        auto old = sql("UPDATE t SET v=v+1");
        if (end == Op::Close)
            run(packet(0, end, ""));
        else if (end == Op::Start)
            start();
        else
        {
            auto pending = packet(0, Op::Execute, "UPDATE t SET v=v+1");
            run(pending);
            protocol.expire(protocol.expiry());
            protocol.clearExpired();
            CHECK(protocol.receive(pending).is_error());
        }
        CHECK(value() == 15);
        open(0);
        CHECK(protocol.receive(old).is_error());
    }
    sql("BEGIN");
    sql("UPDATE t SET v=v+1");
    auto commit = packet(0, Op::Execute, "COMMIT");
    REQUIRE(protocol.receive(commit).is_success());
    protocol.process(0);
    CHECK(value() == 16);
    REQUIRE(protocol.read('H', 1, reply, length).is_success());
    std::copy_n(reply.begin()+4, 8, token.begin());
    REQUIRE(protocol.receive(packet(8, Op::Start, startBody)).is_success());
    protocol.deliver();
    protocol.process(0);
    protocol.deliver();
    CHECK(protocol.receive(commit).is_error());
    CHECK(protocol.receive(first).is_error());
    CHECK(value() == 16);
    start();
    open(0, Op::Open);
    CHECK(reply[33] == 34);
    sql("DELETE FROM t", 10);
    open(1, Op::OpenConfirmed, "\x22" "books");
    CHECK(reply[33] == 34);
    sql("DELETE FROM t", 10, 1);
    open(2, Op::OpenConfirmed, "\x20" "archive");
    CHECK(reply[33] == 34);
    sql("DELETE FROM t", 10, 2);
    CHECK(value() == 16);
}

TEST_CASE("Disposable execution facts stay statement-local and shutdown rolls back")
{
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT);"
                   "CREATE TABLE n(id TEXT PRIMARY KEY) WITHOUT ROWID;");
    {
        ReadQuery query;
        REQUIRE(query.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
        auto sql = [&](const char *text) {
            INFO(text);
            REQUIRE(query.execute(text, 65536, {}) == SQLITE_OK);
            return query.execution();
        };
        auto insert = sql("INSERT INTO t VALUES(42,'first')");
        CHECK(insert.changes.value() == 1);
        CHECK(insert.insertId.value() == 42);
        auto ignored = sql("INSERT OR IGNORE INTO t VALUES(42,'second')");
        CHECK(ignored.changes.value() == 0);
        CHECK_FALSE(ignored.insertId.has_value());
        CHECK_FALSE(sql("INSERT INTO n VALUES('a')").insertId.has_value());
        CHECK_FALSE(sql("UPDATE t SET v='third'").insertId.has_value());
        CHECK_FALSE(sql("CREATE TABLE ddl(n)").changes.has_value());
        REQUIRE(query.execute("INSERT INTO t VALUES(42,'dup')", 65536, {}) == SQLITE_CONSTRAINT);
        const auto &failure = query.execution();
        CHECK(failure.extended == SQLITE_CONSTRAINT_PRIMARYKEY);
        CHECK(failure.message[0] != 0);
        CHECK_FALSE(failure.insertId.has_value());
        CHECK_FALSE(failure.changes.has_value());
        auto result = sql("SELECT * FROM t");
        CHECK(result.hasResult);
        CHECK_FALSE(result.changes.has_value());
        CHECK_FALSE(sql("BEGIN").changes.has_value());
        sql("DELETE FROM t");
        CHECK(query.transaction());
    }
    ReadQuery reader;
    REQUIRE(reader.open(fixture.path) == SQLITE_OK);
    REQUIRE(reader.execute("SELECT * FROM t", 65536, {}) == SQLITE_OK);
    CHECK(reader.result()->count == 1);
    CHECK(reader.execute("WITH vals AS (SELECT 1) DELETE FROM t", 65536, {}) == SQLITE_AUTH);
    CHECK(reader.execute("REPLACE INTO t VALUES(42,'bad')", 65536, {}) == SQLITE_AUTH);
}

TEST_CASE("Confirmed OPEN checks the disposable path independently of caller flags")
{
    namespace fs = std::filesystem;
    Fixture fixture;
    fixture.create("CREATE TABLE test(id INTEGER)");
    auto file = fs::canonical(fixture.path);
    auto dir = file.parent_path()/("dir-"+fixture.path);
    REQUIRE(fs::create_directory(dir));
    struct Cleanup
    {
        fs::path dir;
        ~Cleanup() { std::error_code error; fs::remove_all(dir, error); }
    } cleanup{dir};
    auto attempt = [&](fs::path path, ReadQuery::Access access, int error, bool managed = false) {
        auto root = dir.string();
        QueryProtocol protocol(path.string().c_str(), managed ? root.c_str() : nullptr, nullptr, access);
        QueryProtocol::Frame reply{};
        size_t size{};
        QueryProtocol::Header h;
        h.slot = 8;
        h.flags = 3;
        h.sequence = 1;
        h.operation = QueryProtocol::Operation::Start;
        REQUIRE(protocol.read('H', 1, reply, size).is_success());
        auto run = [&](std::string_view body) {
            std::copy_n(reply.begin()+4, 8, h.session.begin());
            h.total = body.size();
            h.size = body.size();
            ByteBuffer bytes(sizeof(h));
            std::memcpy(bytes.data(), &h, sizeof(h));
            bytes.insert(bytes.end(), body.begin(), body.end());
            REQUIRE(protocol.receive(bytes).is_success());
            protocol.process(0);
            protocol.deliver();
            REQUIRE(protocol.read('U', h.slot, reply, size).is_success());
        };
        run(startBody);
        h.operation = QueryProtocol::Operation::OpenConfirmed;
        h.slot = 0;
        h.generation = 1;
        run("\x20" "books");
        REQUIRE(reply[31] == error);
        if (!error)
            CHECK(reply[33] == 34);
    };
    auto access = ReadQuery::Access::Disposable;
    auto target = dir/"books-demo.db";
    attempt(file, access, 0);
    attempt(target, access, 3);
    CHECK_FALSE(fs::exists(target));
    std::error_code error;
    fs::create_symlink(file, target, error);
    if (!error)
    {
        attempt(target, access, 3);
        fs::remove(target);
    }
    fs::copy_file(file, target);
    attempt(target, ReadQuery::Access::ReadOnly, 0);
    attempt(fs::relative(target), access, 0);
    fs::copy_file(file, dir/"Fuji-BOOKS.db");
    attempt(target, access, 3, true);
}

TEST_CASE("Diagnostic scalars and detail CSV use separate escaping")
{
    ByteBuffer bytes;
    ReadQuery::Execution execution;
    QueryText::Diagnostic issue{144, "REQUEST", "x,\"q\"\\N\n"};
    auto check = [&](unsigned property, std::string_view suffix, std::string expected) {
        REQUIRE(QueryText::diagnostics(5, property, suffix, execution, 0, issue, bytes) == QueryText::Error::None);
        expected += '\x9b';
        CHECK(std::string(bytes.begin(), bytes.end()) == expected);
    };
    check(3, "", "x,\"q\"\\\\N\\n");
    check(10, "i=1", "\\N,\\N,REQUEST,\"x,\"\"q\"\"\\\\N\\n\"");
    execution.micros = 1999;
    REQUIRE(QueryText::diagnostics(4, 5, "", execution, 1, {}, bytes) == QueryText::Error::None);
    CHECK(bytes == ByteBuffer{49, 155});
}

TEST_CASE("Managed file identity, sidecars, alias reservations and catalog limit")
{
    namespace fs = std::filesystem;
    using Change = DatabaseCatalog::Change;
    Fixture fixture;
    auto dir = fs::canonical(fs::temp_directory_path())/fixture.path;
    REQUIRE(fs::create_directory(dir));
    struct Cleanup
    {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir, ec); }
    } cleanup{dir};
    DatabaseCatalog catalog(dir.string().c_str());
    fs::permissions(dir, fs::perms::all);
    CHECK(catalog.create("a") == Change::Rejected);
    fs::permissions(dir, fs::perms::owner_all);
    fs::create_directory_symlink(dir, dir/"alias");
    DatabaseCatalog link((dir/"alias").string().c_str());
    CHECK_FALSE(link.privateRoot());
    for (auto name : {"books","archive","demo","../bad","@system","A","", "abcdefghij1234567"})
        CHECK(catalog.create(name) == Change::Rejected);
    auto file = dir/"fuji-a.db";
    auto other = dir/"Fuji-A.DB";
    fixture.path = other.string();
    fixture.create("CREATE TABLE foreign_table(id)");
    CHECK(catalog.create("a") == Change::Rejected);
    fs::rename(other,file);
    CHECK(catalog.lookup("a").empty());
    CHECK(catalog.remove("a") == Change::Rejected);
    REQUIRE(fs::remove(file));
    fs::create_symlink(other, file);
    CHECK(catalog.create("a") == Change::Rejected);
    CHECK(catalog.remove("a") == Change::Rejected);
    REQUIRE(fs::remove(file));
    auto journal = dir/"fuji-a.db-journal";
    fs::create_symlink(other, journal);
    CHECK(catalog.create("a") == Change::Rejected);
    REQUIRE(fs::remove(journal));
    REQUIRE(catalog.create("a") == Change::Complete);
    fs::create_hard_link(file, dir/"hard");
    CHECK(catalog.lookup("a").empty());
    CHECK(catalog.remove("a") == Change::Rejected);
    fs::remove(dir/"hard");
    fs::copy_file(file, other);
    CHECK(catalog.lookup("a").empty());
    CHECK(catalog.remove("a") == Change::Rejected);
    fs::remove(other);
    fs::copy_file(file,journal);
    CHECK(catalog.remove("a") == Change::Rejected);
    fs::remove(journal);
    for (unsigned i = 1; i < 16; ++i)
        REQUIRE(catalog.create("a"+std::to_string(i)) == Change::Complete);
    CHECK(catalog.create("over") == Change::Limit);
    ReadQuery owner;
    REQUIRE(owner.open(file.string(), ReadQuery::Access::Disposable) == SQLITE_OK);
    REQUIRE(owner.execute("BEGIN EXCLUSIVE", 65536, {}) == SQLITE_OK);
    CHECK(catalog.create("locked") == Change::Limit);
    CHECK_FALSE(fs::exists(dir/"fuji-locked.db"));
    owner.close();
    CHECK_FALSE(fs::exists(dir/"fuji-over.db"));
    catalog.protect(file.string());
    CHECK(catalog.remove("a") == Change::Rejected);
    CHECK(catalog.lookup("a").empty());
    CHECK(fs::exists(file));
}

TEST_CASE("Discovery distinguishes supported features, permissions, limits and unknowns")
{
    using Error = QueryText::Error;
    ByteBuffer out;
    QueryText::Resources data{3, 12345, 555, 3932100000ULL, false, "1.8.0"};
    auto check = [&](unsigned category, unsigned property, std::string selector, std::string value) {
        REQUIRE(QueryText::discover(category, property, selector, data, out) == Error::None);
        value += '\x9b';
        CHECK(std::string(out.begin(), out.end()) == value);
    };
    for (unsigned id = 0; id < 50; ++id)
    {
        bool supported = id <= 12 || (id >= 14 && id <= 18) || (id >= 20 && id <= 23) ||
                         id == 44 || id == 45 || id == 47;
        check(8,1,"f="+std::to_string(id),supported ? "1" : "0");
    }
    check(8,6,"s=24,n=2","2\x9b" "0\x9b" "45\x9b" "47");
    check(8,4,"","1.0.0");
    check(8,5,"","1.8.0");
    check(7,6,"","3");
    check(7,9,"","\\N");
    check(7,12,"","555");
    check(7,19,"","12345");
    check(7,22,"","128");
    check(7,23,"","3932100000");
    for (auto key : {"f=1,f=2","f=-1","s=1","f=1,",""})
        CHECK(QueryText::discover(8,1,key,data,out) == Error::Request);
    CHECK(QueryText::discover(7,13,"",data,out) == Error::Unsupported);
    CHECK(QueryText::discover(7,17,"",data,out) == Error::Unsupported);
}

TEST_CASE("Query policy validates startup settings and preserves earlier snapshots at limits")
{
    auto defaults = QueryLimits::parse(nullptr, nullptr);
    REQUIRE(defaults);
    CHECK(defaults->rows == 4096);
    CHECK(defaults->columns == 16);
    for (auto invalid : {"", "0", "-1", "+1", " 1", "2 ", "4x", "999999999999999999999999"})
    {
        CHECK_FALSE(QueryLimits::parse(invalid, nullptr));
        CHECK_FALSE(QueryLimits::parse(nullptr, invalid));
    }
    CHECK_FALSE(QueryLimits::parse("32769", nullptr));
    CHECK_FALSE(QueryLimits::parse(nullptr, "33"));
    REQUIRE(QueryLimits::parse("1", "1"));
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,v TEXT);"
                   "WITH RECURSIVE s(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM s WHERE n<32769)"
                   " INSERT INTO t SELECT n,'x' FROM s;");
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    for (auto limits : {QueryLimits{3,3}, *defaults, QueryLimits{32768,32}})
    {
        ReadQuery query;
        query.setLimits(limits);
        query.enableSave(true);
        REQUIRE(query.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
        auto execute = [&](std::string sql, int code, size_t budget = QueryLimits::candidateBytes) {
            REQUIRE(query.execute(sql, budget, csv) == code);
        };
        std::string sql = "SELECT 1";
        for (int i = 1; i < limits.columns-1; ++i)
            sql += ",1";
        execute(sql, SQLITE_OK);
        execute(sql+",1", SQLITE_OK);
        execute(sql+",1,1", SQLITE_TOOBIG);
        CHECK(query.result()->columns == limits.columns);
        std::string rows = "SELECT v FROM t ORDER BY id LIMIT ";
        execute(rows+std::to_string(limits.rows-1), SQLITE_OK);
        execute(rows+std::to_string(limits.rows), SQLITE_OK);
        auto prior = query.result();
        REQUIRE(prior->count == limits.rows);
        REQUIRE(prior->sources.size() == 1);
        CHECK(prior->sources.front().keys.back() == limits.rows);
        CHECK(prior->used == limits.rows*(sizeof(long)+6));
        REQUIRE(query.selectRow(limits.rows, csv) == SQLITE_OK);
        execute(rows+std::to_string(limits.rows+1), SQLITE_TOOBIG);
        execute(rows+std::to_string(limits.rows), SQLITE_TOOBIG, 4096);
        if (limits.rows == QueryLimits::maxRows)
        {
            // The rows alone fit. Identity storage and its growth peak must fit as well.
            execute(rows+"32768", SQLITE_TOOBIG, 600000);
            execute("SELECT v FROM t WHERE id <= 16385", SQLITE_TOOBIG, 550000);
        }
        CHECK(query.result() == prior);
        CHECK(query.position() == limits.rows);
        CHECK(query.selectRow(limits.rows+1, csv) == SQLITE_RANGE);
        CHECK((query.takeRow() == ByteBuffer{'x',155}));
    }
}

TEST_CASE("Internal wide UPDATE keeps the guest parameter limit independent")
{
    Fixture fixture;
    std::string schema = "CREATE TABLE t(id INTEGER PRIMARY KEY";
    std::string sql = "SELECT ";
    for (unsigned i = 0; i < 32; ++i)
    {
        schema += ",v"+std::to_string(i)+" TEXT DEFAULT 'a'";
        sql += (i ? ",v" : "v")+std::to_string(i);
    }
    fixture.create((schema+");INSERT INTO t DEFAULT VALUES;").c_str());
    ReadQuery query;
    query.setLimits({32768,32});
    query.enableBinding(true);
    query.enableSave(true);
    REQUIRE(query.open(fixture.path, ReadQuery::Access::Disposable) == SQLITE_OK);
    auto csv = [](const auto &typed, auto &row) { return QueryText::render(typed, row, {}, false); };
    REQUIRE(query.execute(sql+" FROM t", QueryLimits::candidateBytes, csv) == SQLITE_OK);
    for (unsigned first : {0,16})
    {
        QueryEdits stage;
        QueryProjection targets;
        for (unsigned i = first; i < first+16; ++i)
            targets.order.push_back(i);
        stage.begin(1,targets);
        for (unsigned i = 0; i < 16; ++i)
            REQUIRE(stage.value(query,"b",csv) == (i == 15 ? QueryEdits::Result::Changed : QueryEdits::Result::Pending));
    }
    bool changed = false;
    REQUIRE(query.save(1, QueryLimits::candidateBytes, csv, changed) == SQLITE_OK);
    REQUIRE(query.execute("SELECT ?17", QueryLimits::candidateBytes, csv) != SQLITE_OK);
    ReadQuery reader;
    REQUIRE(reader.open(fixture.path) == SQLITE_OK);
    REQUIRE(reader.execute("SELECT v0,v16,v31 FROM t", QueryLimits::candidateBytes, csv) == SQLITE_OK);
    CHECK((reader.takeRow() == ByteBuffer{'b',',','b',',','b',155}));
}

TEST_CASE("Q profile discovery and invalid START leave the control lane alone")
{
    Fixture fixture;
    QueryProtocol protocol(fixture.path.c_str(), nullptr);
    QueryProtocol::Frame hello{}, reply{};
    size_t size{};
    for (unsigned i = 0; i < 38; ++i)
        CHECK_FALSE(QueryProtocol::profileError(1, QueryProtocol::requiredFeatures ^ (1ULL << i)).empty());
    REQUIRE(protocol.read('H', 1, hello, size).is_success());
    REQUIRE(size == 32);
    CHECK(hello[2] == 3);
    CHECK(hello[14] == 1);
    CHECK(hello[15] == 0);
    for (auto profile : {0, 2, 257})
    {
        REQUIRE(protocol.read('H', profile, reply, size).is_success());
        CHECK(reply[14] == 0);
        CHECK(reply[15] == 1);
        CHECK(std::string(reply.begin()+16, reply.begin()+32) == "NEED Q PROFILE 1");
    }
    QueryProtocol::Header header;
    header.operation = QueryProtocol::Operation::Start;
    header.slot = 8;
    header.sequence = 1;
    header.flags = 3;
    header.size = 8;
    header.total = 8;
    std::copy_n(hello.begin()+4, 8, header.session.begin());
    ByteBuffer request(sizeof(header)+8);
    std::memcpy(request.data(), &header, sizeof(header));
    std::copy(startBody.begin(), startBody.end(), request.begin()+sizeof(header));
    for (auto &byte : std::span(request).first(sizeof(header)+2))
    {
        byte ^= 1;
        CHECK(protocol.receive(request).is_error());
        byte ^= 1;
        CHECK_FALSE(protocol.pending());
    }
    for (unsigned length : {7, 9})
    {
        auto malformed = request;
        auto changed = header;
        changed.total = length;
        changed.size = length;
        malformed.resize(sizeof(header)+length);
        std::memcpy(malformed.data(), &changed, sizeof(changed));
        CHECK(protocol.receive(malformed).is_error());
        CHECK_FALSE(protocol.pending());
    }
    auto replay = [&] {
        REQUIRE(protocol.receive(request).is_success());
        auto altered = request;
        for (auto &byte : std::span(altered).last(6))
        {
            byte ^= 1;
            CHECK(protocol.receive(altered).is_error());
            byte ^= 1;
        }
    };
    REQUIRE(protocol.receive(request).is_success());
    replay();
    REQUIRE(protocol.read('H', 1, reply, size).is_success());
    CHECK(reply == hello);
    CHECK(protocol.pending());
    protocol.process(0);
    replay();
    REQUIRE(protocol.read('H', 1, reply, size).is_success());
    CHECK(reply == hello);
    protocol.deliver();
    REQUIRE(protocol.read('H', 1, reply, size).is_success());
    CHECK(reply != hello);
    QueryProtocol::Frame terminal{};
    REQUIRE(protocol.read('U', 8, terminal, size).is_success());
    replay();
    CHECK_FALSE(protocol.pending());
    REQUIRE(protocol.read('U', 8, reply, size).is_success());
    CHECK(reply == terminal);

    for (size_t i = sizeof(header)+2; i < request.size(); ++i)
    {
        auto previous = request;
        REQUIRE(protocol.read('H', 1, reply, size).is_success());
        std::copy_n(reply.begin()+4, 8, request.begin()+4);
        std::copy(startBody.begin(), startBody.end(), request.begin()+sizeof(header));
        request[i] ^= 1;
        REQUIRE(protocol.receive(request).is_success());
        replay();
        protocol.process(0);
        replay();
        protocol.deliver();
        replay();
        REQUIRE(protocol.read('U', 8, reply, size).is_success());
        CHECK(reply[30] == 2);
        CHECK(protocol.receive(previous).is_error());
        CHECK_FALSE(protocol.pending());
    }
}

TEST_CASE("SQL monitor coalesces reads and outlives service shutdown safely")
{
    using State = DatabaseMonitor::State;
    CHECK(DatabaseMonitor::current().state == State::Unconfigured);
    std::shared_ptr<DatabaseMonitor> retained;
    {
        DatabaseService service("fixture");
        service.registerMonitor();
        retained = service.monitor().lock();
        REQUIRE(retained);
        REQUIRE(DatabaseMonitor::current().state == State::Busy);
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        auto view = retained->request();
        while (view.state == State::Busy && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            view = retained->request();
        }
        REQUIRE(view.state == State::Running);
        CHECK(view.demo);
        CHECK_FALSE(view.query);
        CHECK(view.names.empty());
        CHECK(service.status().state == DatabaseService::State::Closed);
    }
    CHECK(retained->request().state == State::Stopped);
    CHECK(DatabaseMonitor::current().state == State::Stopped);
    retained.reset();
    CHECK(DatabaseMonitor::current().state == State::Unconfigured);

    DatabaseService stopping(nullptr);
    stopping.registerMonitor();
    CHECK(DatabaseMonitor::current().state == State::Busy);
    stopping.shutdown();
    CHECK(DatabaseMonitor::current().state == State::Stopped);
}

TEST_CASE("CSV mapped row readback detects affinity changes and ambiguous keys")
{
    using namespace Import;
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,x NUMERIC,y TEXT UNIQUE,z INTEGER DEFAULT 9)");
    sqlite3 *db = nullptr;
    REQUIRE(sqlite3_open(fixture.path.c_str(),&db)==SQLITE_OK);
    REQUIRE(sqlite3_exec(db,"BEGIN",nullptr,nullptr,nullptr)==SQLITE_OK);
    {
        Rule integer;
        integer.type = Type::Integer;
        RowWriter writer(db,"t",{{1,"id",integer},{0,"y",{}},{2,"x",integer}});
        Csv::Row row{{"001"},{"42"},{"12"}};
        CHECK(writer.insert(row).state==RowState::Inserted);
        CHECK(writer.insert(row).state==RowState::Constraint);
        row[1].text.clear();
        CHECK(writer.insert(row).state==RowState::Conversion);
        row[1].text = "43";
        CHECK(writer.insert(row).state==RowState::Constraint);
        row[0].text = "002";
        CHECK(writer.insert(row).state==RowState::Inserted);
        RowWriter collision(db,"t",{{0,"y",{}},{1,"Y",{}}});
        CHECK(collision.insert(row).state==RowState::MappingError);
        RowWriter ambiguous(db,"t",{{0,"x",{}}});
        CHECK(ambiguous.insert(row).state==RowState::Readback);
    }
    REQUIRE(sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr)==SQLITE_OK);
    REQUIRE(sqlite3_close(db)==SQLITE_OK);
    {
        REQUIRE(sqlite3_open_v2(fixture.path.c_str(),&db,SQLITE_OPEN_READONLY,nullptr)==SQLITE_OK);
        auto stmt = Persistence::prepare(db,"SELECT count(*) FROM t");
        REQUIRE(stmt);
        REQUIRE(sqlite3_step(stmt.get())==SQLITE_ROW);
        CHECK(sqlite3_column_int(stmt.get(),0)==0);
    }
    REQUIRE(sqlite3_close(db)==SQLITE_OK);
}

TEST_CASE("CSV staged rows stream through one indexed transaction above 16 MiB")
{
    using namespace Import;
    Fixture fixture;
    fixture.create("CREATE TABLE t(id INTEGER PRIMARY KEY,code TEXT UNIQUE,payload TEXT,number REAL,flag INTEGER DEFAULT 7)");
    sqlite3 *db = nullptr;
    REQUIRE(sqlite3_open(fixture.path.c_str(),&db)==SQLITE_OK);
    REQUIRE(sqlite3_exec(db,"BEGIN IMMEDIATE",nullptr,nullptr,nullptr)==SQLITE_OK);
    constexpr size_t count = 18000;
    constexpr size_t length = count * 1024;
    {
        Rule real;
        real.type = Type::Real;
        RowWriter writer(db,"t",{{2,"payload",{}},{0,"code",{}},{1,"number",real}});
        Csv::Reader parser(',',Csv::Encoding::Utf8,[&](const Csv::Row &row, Csv::Location) {
            return writer.insert(row).state==RowState::Inserted ? Csv::Error::None : Csv::Error::Cancelled;
        },length);
        std::string block;
        for (size_t i=0; i<count; ++i)
        {
            block += "0"+std::to_string(100000+i)+",1.25,"+std::string(1010,'x')+"\n";
            if (block.size()==4096)
            {
                REQUIRE(parser.feed(block)==Csv::Error::None);
                block.clear();
            }
        }
        REQUIRE(parser.finish()==Csv::Error::None);
        REQUIRE(parser.position().offset==length);
    }
    REQUIRE(sqlite3_exec(db,"COMMIT",nullptr,nullptr,nullptr)==SQLITE_OK);
    REQUIRE(sqlite3_close(db)==SQLITE_OK);
    REQUIRE(sqlite3_open_v2(fixture.path.c_str(),&db,SQLITE_OPEN_READONLY,nullptr)==SQLITE_OK);
    {
        auto stmt = Persistence::prepare(db,"SELECT count(*) FROM t WHERE typeof(code)='text' AND "
            "code='0'||(99999+id) AND typeof(number)='real' AND number=1.25 AND flag=7 AND length(payload)=1010");
        REQUIRE(stmt);
        REQUIRE(sqlite3_step(stmt.get())==SQLITE_ROW);
        CHECK(sqlite3_column_int(stmt.get(),0)==count);
        auto integrity = Persistence::prepare(db,"PRAGMA integrity_check");
        REQUIRE(integrity);
        REQUIRE(sqlite3_step(integrity.get())==SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char *>(sqlite3_column_text(integrity.get(),0)))=="ok");
    }
    REQUIRE(sqlite3_close(db)==SQLITE_OK);
}
