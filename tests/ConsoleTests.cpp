#include "DatabaseService.h"
#include <doctest/doctest.h>
#include "ConsoleSession.h"
#include "QuerySave.h"
#include <filesystem>
#include <random>

namespace
{
using State = ConsoleSession::State;
using Error = ConsoleSession::Error;

void put(ByteBuffer &buffer, uint16_t value)
{
    u16le_t le{};
    le = value;
    buffer.insert(buffer.end(), le.bytes, le.bytes + 2);
}

struct Console
{
    std::string path = "console-" + std::to_string(std::random_device{}()) + ".db";
    ConsoleSession session;
    ByteBuffer frame;

    explicit Console(ConsoleSession::Access access = ConsoleSession::Access::ReadOnly)
        : session(path.c_str(), access)
    {
        sqlite3 *db = nullptr;
        REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
        REQUIRE(sqlite3_exec(db, "CREATE TABLE t(id INTEGER PRIMARY KEY,x);INSERT INTO t(x) VALUES('a'),('b'),('c')",
                             nullptr, nullptr, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_close(db) == SQLITE_OK);
    }
    ~Console()
    {
        session.clear();
        std::filesystem::remove(path);
    }

    ConsoleSession::Status send(char op, uint16_t handle = 0, ByteBuffer body = {})
    {
        auto old = session.status();
        frame.assign(old.nonce.begin(), old.nonce.end());
        put(frame, old.id + 1);
        frame.push_back(op);
        put(frame, handle);
        frame.insert(frame.end(), body.begin(), body.end());
        REQUIRE(session.submit(frame).is_success());
        REQUIRE(session.submit(frame).is_success());
        REQUIRE(session.pending());
        session.process();
        session.deliver();
        REQUIRE(session.submit(frame).is_success());
        REQUIRE_FALSE(session.pending());
        return session.status();
    }

    ConsoleSession::Status query(std::string sql, std::string name = "r", ByteBuffer args = {})
    {
        ByteBuffer body{static_cast<uint8_t>(name.size())};
        body.insert(body.end(), name.begin(), name.end());
        put(body, sql.size());
        body.insert(body.end(), sql.begin(), sql.end());
        body.insert(body.end(), args.begin(), args.end());
        return send('X', 0, body);
    }
};
}

TEST_CASE("Console retries, seek, replacement and session fencing")
{
    Console c;
    auto a = c.query("SELECT x,id FROM t ORDER BY id");
    REQUIRE(a.state == State::Complete);
    auto stale = c.frame;
    auto b = c.query("SELECT 2.3,NULL,'',x'aa'", "b");
    CHECK(c.session.submit(stale).is_error());
    CHECK(c.send('N', a.handle).index == 2);
    CHECK((a.capabilities & 8) != 0);
    CHECK(c.send('G', a.handle, {1,0}).index == 2);
    CHECK(c.send('G', a.handle, {0,0}).error == Error::Object);
    CHECK(c.send('G', a.handle).error == Error::Request);
    CHECK(c.send('R', a.handle).index == 2);
    auto conflict = c.frame;
    conflict[10] = 'B';
    CHECK(c.session.submit(conflict).is_error());
    CHECK(c.send('R', b.handle).index == 1);
    CHECK(c.send('J', a.handle, {4,0}).error == Error::Object);
    CHECK(c.query("SELECT FROM").state == State::Failed);
    CHECK(c.send('R', a.handle).index == 2);
    CHECK(c.query("SELECT x FROM t WHERE 0").index == 0);
    CHECK(c.send('R', a.handle).error == Error::Object);
    CHECK(c.send('D', b.handle).state == State::Complete);
    CHECK(c.send('D', b.handle).error == Error::Object);
    CHECK(c.send('Z').state == State::Idle);
    CHECK(c.session.submit(stale).is_error());
    CHECK(c.send('R', b.handle).state == State::Failed);
}

TEST_CASE("Console SQL restrictions, limits and cached pages")
{
    Console c;
    for (auto sql : {"ATTACH ':memory:' AS x", "PRAGMA writable_schema=ON",
                    "SELECT load_extension('x')", "DELETE FROM t", "SELECT 1; SELECT 2"})
        CHECK(c.query(sql).state == State::Failed);
    CHECK(c.query("WITH RECURSIVE x(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM x) SELECT n FROM x").error == Error::Quota);
    CHECK(c.query("WITH RECURSIVE x(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM x) SELECT sum(n) FROM x").error == Error::Interrupted);
    CHECK(c.query("SELECT :v", "r", {1,'v','T',1,0,'x'}).state == State::Complete);
    auto large = c.query("SELECT printf('%4096s','x')");
    auto row = c.send('R', large.handle);
    REQUIRE(row.length == 4099);
    std::array<uint8_t, 256> page{}, replay{};
    CHECK(c.session.page(16, page).is_success());
    CHECK(page[2] == 'x');
    CHECK(c.session.page(16, replay).is_success());
    CHECK(page == replay);
    CHECK(c.session.page(17, page).is_error());
    CHECK(c.query("SELECT printf('%4097s','x')").error == Error::Quota);
    CHECK(c.send('R', large.handle).state == State::Complete);
}

TEST_CASE("Console disposable transactions and replay preserve exactly one mutation")
{
    Console c(ConsoleSession::Access::Disposable);
    auto sql = [&](const char *statement) {
        auto reply = c.query(statement, "");
        std::array<uint8_t, 256> data{};
        if (reply.length)
            REQUIRE(c.session.page(0, data).is_success());
        INFO(reinterpret_cast<const char *>(data.data()));
        REQUIRE(reply.state == State::Complete);
        return data;
    };
    auto before = c.query("SELECT x FROM t ORDER BY id");
    sql("CREATE TABLE z(id INTEGER PRIMARY KEY, x TEXT)");
    sql("CREATE INDEX zx ON z(x)");
    auto insert = sql("INSERT INTO z(x) VALUES('one')");
    CHECK(insert[3] == '1');
    CHECK(insert[7] == '1');
    CHECK(c.query("SELECT * FROM z", "z").count == 1);
    sql("BEGIN");
    sql("DELETE FROM z");
    sql("ROLLBACK");
    CHECK(c.query("SELECT * FROM z", "z").count == 1);
    sql("ALTER TABLE z ADD COLUMN flag INTEGER");
    CHECK(sql("UPDATE t SET x='new' WHERE id=1")[3] == '1');
    CHECK(c.send('R', before.handle).state == State::Complete);
    std::array<uint8_t, 256> data{};
    CHECK(c.session.page(0, data).is_success());
    CHECK(data[3] == 'a');
    sql("DROP TABLE z");
    CHECK(c.query("DROP TABLE z").state == State::Failed);
    sql("BEGIN");
    sql("DELETE FROM t");
    c.send('Z');
    CHECK(c.query("SELECT * FROM t").count == 3);
    CHECK(c.query("SELECT x FROM t WHERE x='new'").count == 1);
}

TEST_CASE("Console catalog confines names and protects active snapshots and transactions")
{
    namespace fs = std::filesystem;
    auto root = fs::absolute("catalog-" + std::to_string(std::random_device{}()));
    REQUIRE(fs::create_directory(root));
    fs::permissions(root, fs::perms::owner_all);
    Console c(ConsoleSession::Access::Disposable);
    c.session.clear();
    ConsoleSession managed(c.path.c_str(), ConsoleSession::Access::Disposable, root.string().c_str());
    auto send = [&](char op, std::string value, unsigned handle = 0) {
        auto old = managed.status();
        ByteBuffer frame(old.nonce.begin(), old.nonce.end());
        put(frame, old.id + 1);
        frame.push_back(op);
        put(frame, handle);
        if (op == 'X')
        {
            frame.push_back(0);
            put(frame, value.size());
        }
        frame.insert(frame.end(), value.begin(), value.end());
        REQUIRE(managed.submit(frame).is_success());
        managed.process();
        managed.deliver();
        REQUIRE(managed.submit(frame).is_success());
        CHECK_FALSE(managed.pending());
        return managed.status();
    };
    CHECK(send('C', "../bad").state == State::Failed);
    CHECK(send('K', "demo").state == State::Failed);
    CHECK(send('C', "scratch").state == State::Complete);
    CHECK(send('C', "scratch").state == State::Failed);
    std::error_code ec;
    auto link = root / "fuji-link.db";
    fs::create_symlink(root / "fuji-scratch.db", link, ec);
    if (!ec)
    {
        CHECK(send('U', "link").state == State::Failed);
        CHECK(send('K', "link").state == State::Failed);
        fs::remove(link);
    }
    CHECK(send('U', "scratch").state == State::Complete);
    CHECK(send('X', "CREATE TABLE a(id)").state == State::Complete);
    CHECK(send('X', "BEGIN").state == State::Complete);
    CHECK(send('U', "demo").state == State::Failed);
    CHECK(send('X', "ROLLBACK").state == State::Complete);
    auto snap = send('X', "SELECT * FROM a");
    REQUIRE(snap.state == State::Complete);
    CHECK(send('U', "demo").state == State::Complete);
    CHECK(send('K', "scratch").state == State::Failed);
    CHECK(send('D', "", snap.handle).state == State::Complete);
    CHECK(send('U', "scratch").state == State::Complete);
    CHECK(send('X', "INSERT INTO a VALUES(1)").state == State::Complete);
    CHECK(send('U', "demo").state == State::Complete);
    CHECK(send('K', "scratch").state == State::Complete);
    CHECK(fs::remove(root));
}

TEST_CASE("Console abort is fenced and retries never restart cancelled SQL")
{
    Console c;
    auto status = c.session.status();
    ByteBuffer frame(status.nonce.begin(), status.nonce.end());
    put(frame, 1);
    ByteBuffer identity = frame;
    frame.push_back('X');
    put(frame, 0);
    frame.push_back(0);
    put(frame, 8);
    std::string sql = "SELECT 1";
    frame.insert(frame.end(), sql.begin(), sql.end());
    REQUIRE(c.session.submit(frame).is_success());
    CHECK(c.session.abortRequest(identity).is_success());
    c.session.process();
    c.session.deliver();
    CHECK(c.session.status().error == Error::Interrupted);
    CHECK(c.session.submit(frame).is_success());
    CHECK_FALSE(c.session.pending());
    c.send('Z');
    CHECK(c.session.abortRequest(identity).is_error());
}

TEST_CASE("Console rejects exhausted slots and oversized labels before replacement")
{
    Console c;
    auto r = c.query("SELECT x FROM t");
    REQUIRE(r.state == State::Complete);
    for (int i = 0; i < 7; ++i)
        CHECK(c.query("SELECT 1", "s" + std::to_string(i)).state == State::Complete);
    CHECK(c.query("SELECT 1", "extra").error == Error::Quota);
    CHECK(c.query("SELECT 1 AS " + std::string(256, 'a')).error == Error::Quota);
    CHECK(c.send('R', r.handle).state == State::Complete);
    CHECK(c.query("SELECT 1").state == State::Complete);
}

TEST_CASE("Worker expiry fences stale requests and rolls back an unfinished transaction")
{
    using namespace std::chrono_literals;
    Console c;
    auto console = std::make_unique<ConsoleSession>(c.path.c_str(), ConsoleSession::Access::Disposable, nullptr, 100ms);
    DatabaseService service(nullptr, std::move(console));
    ConsoleSession::Status status;
    REQUIRE(service.inspect(status).is_success());
    auto nonce = status.nonce;
    ByteBuffer frame;
    for (std::string sql : {"BEGIN", "DELETE FROM t"})
    {
        frame.assign(nonce.begin(), nonce.end());
        put(frame, status.id + 1);
        frame.push_back('X');
        put(frame, 0);
        frame.push_back(0);
        put(frame, sql.size());
        frame.insert(frame.end(), sql.begin(), sql.end());
        REQUIRE(service.submit(frame).is_success());
        for (int i = 0; i < 500; ++i)
        {
            REQUIRE(service.inspect(status).is_success());
            if (status.state != State::Busy)
                break;
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(status.state == State::Complete);
    }
    std::this_thread::sleep_for(250ms);
    REQUIRE(service.inspect(status).is_success());
    CHECK(status.nonce != nonce);
    CHECK(service.submit(frame).is_error());
    CHECK(c.query("SELECT * FROM t").count == 3);
}

TEST_CASE("Console edits are shared by handle, while read-only connections cannot save")
{
    Console c;
    auto r = c.query("SELECT id,x FROM t ORDER BY id");
    REQUIRE((r.capabilities & 16) != 0);
    CHECK(c.send('W', r.handle, {2,0,1,1,'T',1,0,'z'}).index == 2);
    CHECK(c.send('W', r.handle, {1,0,1,1,'I',1,0,'x'}).error == Error::Request);
    CHECK(c.send('W', r.handle, {1,0,1,1,'T',2,0,'z'}).error == Error::Request);
    CHECK(c.send('W', r.handle, {1,0,1,0,'I',1,0,'3'}).error == Error::Object);
    CHECK(c.send('R', r.handle).index == 2);
    std::array<uint8_t, 256> page{};
    REQUIRE(c.session.page(0, page).is_success());
    CHECK(page[7] == 'z');
    CHECK(c.send('V', r.handle, {0,0}).error == Error::Request);
    CHECK(c.send('G', r.handle, {1,0}).index == 2);
}

TEST_CASE("Console save uses the source key and preserves edits after rollback")
{
    Console c(ConsoleSession::Access::Disposable);
    auto r = c.query("SELECT x FROM t WHERE id>:v ORDER BY id DESC", "r", {1,'v','I',1,0,'1'});
    REQUIRE(r.count == 2);
    auto edit = [&](uint8_t pos, uint8_t ch) {
        CHECK(c.send('W', r.handle, {pos,0,0,0,'T',1,0,ch}).state == State::Complete);
    };
    auto stored = [&](char ch) {
        auto q = c.query("SELECT x FROM t WHERE id=3", "verify");
        REQUIRE(c.send('R', q.handle).state == State::Complete);
        std::array<uint8_t, 256> page{};
        REQUIRE(c.session.page(0, page).is_success());
        CHECK(page[3] == ch);
    };
    edit(1, 'd');
    edit(2, 'e');
    stored('c');
    REQUIRE(c.query("BEGIN", "").state == State::Complete);
    CHECK(c.send('V', r.handle, {1,0}).error == Error::Request);
    REQUIRE(c.query("ROLLBACK", "").state == State::Complete);
    REQUIRE(c.query("UPDATE t SET x='q' WHERE id=2", "").state == State::Complete);
    CHECK(c.send('V', r.handle, {0,0}).error == Error::Object);
    stored('c');
    REQUIRE(c.send('V', r.handle, {1,0}).state == State::Complete);
    stored('d');
    edit(1, 'f');
    edit(1, 'd');
    REQUIRE(c.send('V', r.handle, {1,0}).state == State::Complete);
    std::array<uint8_t, 256> count{};
    REQUIRE(c.session.page(0, count).is_success());
    CHECK(count[0] == 0);
    REQUIRE(c.query("DROP TABLE t", "").state == State::Complete);
    CHECK(c.send('V', r.handle, {0,0}).error == Error::Object);
}

TEST_CASE("Replacement makes earlier console handles stale despite identical keys and values")
{
    Console c(ConsoleSession::Access::Disposable);
    auto old = c.query("SELECT x FROM t ORDER BY id", "old");
    sqlite3 *other = nullptr;
    REQUIRE(sqlite3_open(c.path.c_str(), &other) == SQLITE_OK);
    REQUIRE(sqlite3_exec(other, "BEGIN;DELETE FROM t;INSERT INTO t VALUES(1,'a'),(2,'b'),(3,'c');COMMIT",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
    QuerySave::invalidateGeneration(QuerySave::identity(other));
    REQUIRE(sqlite3_close(other) == SQLITE_OK);
    auto fresh = c.query("SELECT x FROM t ORDER BY id", "fresh");
    REQUIRE(c.send('R', old.handle).state == State::Complete);
    REQUIRE(c.send('W', old.handle, {1,0,0,0,'T',1,0,'d'}).state == State::Complete);
    CHECK(c.send('V', old.handle, {1,0}).error == Error::Object);
    CHECK(c.send('V', old.handle, {0,0}).error == Error::Object);
    REQUIRE(c.send('W', fresh.handle, {1,0,0,0,'T',1,0,'e'}).state == State::Complete);
    CHECK(c.send('V', fresh.handle, {1,0}).state == State::Complete);
}

TEST_CASE("Console rejects updates through ambiguous projections")
{
    Console c(ConsoleSession::Access::Disposable);
    for (auto sql : {"SELECT DISTINCT x FROM t", "SELECT x FROM t UNION SELECT x FROM t",
                     "SELECT x FROM t JOIN (SELECT 1)", "SELECT upper(x) AS x FROM t",
                     "SELECT x FROM t GROUP BY x", "SELECT x FROM t JOIN t AS other USING(x)"})
    {
        auto r = c.query(sql);
        REQUIRE(r.state == State::Complete);
        REQUIRE(c.send('W', r.handle, {1,0,0,0,'T',1,0,'z'}).state == State::Complete);
        CHECK(c.send('V', r.handle, {0,0}).error == Error::Object);
    }
}

TEST_CASE("Joined edits track hidden keys, column aliases and shared sources")
{
    Console c(ConsoleSession::Access::Disposable);
    REQUIRE(c.query("CREATE TABLE u(k INTEGER PRIMARY KEY, t_id INTEGER, label TEXT NOT NULL)", "").state == State::Complete);
    REQUIRE(c.query("INSERT INTO u VALUES (20,1,'p'), (30,1,'q'), (40,2,'r')", "").state == State::Complete);
    auto r = c.query("SELECT a.label AS x, b.x AS label FROM u AS a INNER JOIN t b ON b.id=a.t_id "
                     "WHERE a.k>:n ORDER BY a.k DESC", "r", {1,'n','I',1,0,'0'});
    REQUIRE(r.count == 3);
    auto edit = [&](uint8_t index, uint8_t field, uint8_t value) {
        CHECK(c.send('W', r.handle, {index,0,0,field,'T',1,0,value}).state == State::Complete);
    };
    auto check = [&](uint16_t handle, uint8_t row, char left, char right) {
        REQUIRE(c.send('G', handle, {row,0}).state == State::Complete);
        std::array<uint8_t, 256> page{};
        REQUIRE(c.session.page(0, page).is_success());
        CHECK(page[3] == left);
        CHECK(page[7] == right);
    };
    edit(2, 0, 'Q');
    edit(2, 1, 'A');
    edit(3, 1, 'X');
    CHECK(c.send('V', r.handle, {0,0}).error == Error::Object);
    CHECK(c.send('V', r.handle, {2,0}).error == Error::Object);
    check(c.query("SELECT u.label,t.x FROM u,t WHERE u.t_id=t.id AND u.k=30", "verify").handle, 1, 'q', 'a');
    edit(3, 1, 'A');
    REQUIRE(c.send('V', r.handle, {0,0}).state == State::Complete);
    check(r.handle, 3, 'p', 'A');
    check(r.handle, 2, 'Q', 'A');
    check(c.query("SELECT u.label,t.x FROM u,t WHERE u.t_id=t.id AND u.k=30", "verify").handle, 1, 'Q', 'A');
    edit(3, 1, 'Z');
    REQUIRE(c.query("UPDATE u SET t_id=2 WHERE k=20", "").state == State::Complete);
    CHECK(c.send('V', r.handle, {3,0}).error == Error::Object);
    check(r.handle, 3, 'p', 'Z');
    check(c.query("SELECT u.label,t.x FROM u,t WHERE u.t_id=t.id AND u.k=30", "verify").handle, 1, 'Q', 'A');
}

TEST_CASE("Joined saves reject ambiguous sources and roll back both tables on failure")
{
    Console c(ConsoleSession::Access::Disposable);
    REQUIRE(c.query("CREATE TABLE u(k INTEGER PRIMARY KEY, ref INTEGER, label TEXT NOT NULL)", "").state == State::Complete);
    REQUIRE(c.query("INSERT INTO u VALUES (10,1,'p')", "").state == State::Complete);
    for (auto sql : {"SELECT t.x FROM t LEFT JOIN u ON t.id=u.ref",
                     "SELECT t.x,t.x AS other FROM t JOIN u ON t.id=u.ref",
                     "SELECT t.x FROM t JOIN t AS b ON t.id=b.id",
                     "SELECT upper(t.x) AS x FROM t JOIN u ON t.id=u.ref"})
    {
        auto q = c.query(sql);
        REQUIRE(q.state == State::Complete);
        REQUIRE(c.send('W', q.handle, {1,0,0,0,'T',1,0,'z'}).state == State::Complete);
        CHECK(c.send('V', q.handle, {1,0}).error == Error::Object);
    }
    auto shortJoin = c.query("SELECT x,label FROM t JOIN u ON id=ref");
    REQUIRE(c.send('W', shortJoin.handle, {1,0,0,1,'T',1,0,'q'}).state == State::Complete);
    CHECK(c.send('V', shortJoin.handle, {1,0}).state == State::Complete);
    auto r = c.query("SELECT t.x,u.label,u.ref FROM t,u WHERE t.id=u.ref");
    REQUIRE(r.count == 1);
    CHECK(c.send('W', r.handle, {1,0,0,2,'I',1,0,'2'}).error == Error::Object);
    REQUIRE(c.send('W', r.handle, {1,0,0,0,'T',1,0,'Z',1,'N',0,0}).state == State::Complete);
    CHECK(c.send('V', r.handle, {1,0}).error == Error::SQL);
    auto q = c.query("SELECT x FROM t WHERE id=1", "verify");
    REQUIRE(c.send('R', q.handle).state == State::Complete);
    std::array<uint8_t, 256> page{};
    REQUIRE(c.session.page(0, page).is_success());
    CHECK(page[3] == 'a');
    REQUIRE(c.send('W', r.handle, {1,0,0,1,'T',1,0,'P'}).state == State::Complete);
    CHECK(c.send('V', r.handle, {1,0}).state == State::Complete);
}
