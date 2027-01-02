#include "SqlSettings.h"
#include "DatabaseCatalog.h"
#include "ReadQuery.h"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
uint32_t checksum(std::string_view bytes)
{
    uint32_t value = 2166136261u;
    for (unsigned char c : bytes)
        value = (value ^ c) * 16777619u;
    return value;
}

std::string encode(const SqlSettings &s)
{
    std::ostringstream out;
    // Keep default settings byte-identical for pending lifecycle checksums.
    if (s.csvMiB == 256)
        out << "FN-SQL-1 ";
    else
        out << "FN-SQL-2 " << s.csvMiB << ' ';
    out << s.revision << ' ' << s.enabled << ' ' << s.managed << ' '
        << s.writes << ' ' << s.catalog << ' ' << s.rows << ' ' << s.columns << ' '
        << s.idle << ' ' << s.upload << ' ' << std::quoted(s.root) << ' ' << s.rules.size() << '\n';
    for (const auto &[name, rule] : s.rules)
        out << name << ' ' << rule.identity << ' ' << static_cast<int>(rule.access) << '\n';
    return out.str() + std::to_string(checksum(out.str())) + "\n";
}

#ifdef __linux__
std::optional<SqlSettings> readSettings(const std::string &file)
{
    int fd = open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? std::optional(SqlSettings{}) : std::nullopt;
    struct stat st{};
    char bytes[8192];
    ssize_t n = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
        st.st_uid == geteuid() && !(st.st_mode & 077) && st.st_size < sizeof(bytes))
        n = read(fd, bytes, sizeof(bytes));
    close(fd);
    if (n <= 0 || n != st.st_size)
        return {};
    std::string data(bytes, n);
    std::istringstream in(data);
    SqlSettings s;
    std::string magic;
    unsigned count;
    if (!(in >> magic) || (magic == "FN-SQL-2" && !(in >> s.csvMiB)) ||
        !(in >> s.revision >> s.enabled >> s.managed >> s.writes >> s.catalog
          >> s.rows >> s.columns >> s.idle >> s.upload >> std::quoted(s.root) >> count)
        || count > 16 || !s.revision)
        return {};
    for (unsigned i = 0; i < count; ++i)
    {
        std::string name, key;
        unsigned access;
        if (!(in >> name >> key >> access) || !DatabaseCatalog::valid(name) || access > 2 ||
            key.size() > 128 || !s.rules.emplace(name, SqlSettings::Rule{key, SqlSettings::Access(access)}).second)
            return {};
    }
    if (!s.valid() || encode(s) != data)
        return {};
    return s;
}
#endif
}

bool SqlSettings::valid() const
{
    return csvMiB && csvMiB <= 512 && revision < 2147483647 && rows && rows <= QueryLimits::maxRows && columns && columns <= QueryLimits::maxColumns &&
        idle && idle <= 65535 && upload && upload <= 65535 && root.size() <= 512 &&
        std::none_of(root.begin(), root.end(), [](unsigned char c) { return c < 32; }) &&
        (managed || (!writes && !catalog)) && (!enabled || !managed || !root.empty());
}

std::string SqlSettings::identity(const std::string &name) const
{
#ifdef __linux__
    struct statx info{};
    auto path = fs::path(root) / ("fuji-" + name + ".db");
    if (!root.empty() && !statx(AT_FDCWD, path.c_str(), AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_BTIME, &info)
        && (info.stx_mask & STATX_BTIME) && S_ISREG(info.stx_mode) && info.stx_nlink == 1 && info.stx_uid == geteuid())
    {
        std::ostringstream out;
        out << info.stx_dev_major << '-' << info.stx_dev_minor << '-' << info.stx_ino << '-'
            << info.stx_btime.tv_sec << '-' << info.stx_btime.tv_nsec;
        return out.str();
    }
#endif
    return {};
}

SqlSettings::Access SqlSettings::access(const std::string &name) const
{
    auto rule = rules.find(name);
    if (rule == rules.end())
        return Access::Write;
    return identity(name) == rule->second.identity ? rule->second.access : Access::Disabled;
}

SqlSettings SqlSettings::effective(std::vector<std::string> &sources) const
{
    auto s = *this;
    auto env = [&](const char *key) {
        auto v = std::getenv(key);
        if (v)
            sources.emplace_back(key);
        return v;
    };
    auto flag = [&](const char *key, bool fallback = false) {
        auto v = env(key);
        return v ? std::string_view(v) == "1" : fallback;
    };
    auto number = [&](const char *key, unsigned &field, unsigned limit, unsigned fallback) {
        if (auto v = env(key))
        {
            unsigned value{};
            auto end = v + std::char_traits<char>::length(v);
            auto result = std::from_chars(v, end, value);
            field = result.ec == std::errc{} && result.ptr == end && value && value <= limit ? value : fallback;
        }
    };
    if (auto rootOverride = env("FUJINET_CONSOLE_ROOT"))
        s.root = rootOverride;
    s.catalog = flag("FUJINET_QUERY_CATALOG", catalog);
    s.writes = flag("FUJINET_QUERY_MANAGED_WRITES", writes);
    s.managed = flag("FUJINET_QUERY_MANAGED", managed) || s.writes || s.catalog;
    auto demo = env("FUJINET_DEMO_DB");
    auto books = env("FUJINET_CONSOLE_DB");
    env("FUJINET_QUERY_ARCHIVE_DB");
    env("FUJINET_QUERY_WRITES");
    env("FUJINET_CONSOLE_WRITES");
    bool errors = flag("FUJINET_QUERY_ERRORS");
    auto requested = [](const char *key) {
        auto v = std::getenv(key);
        return v && std::string_view(v) == "1";
    };
    s.enabled = enabled || (demo && *demo) || (books && *books) || errors ||
        requested("FUJINET_QUERY_MANAGED") || requested("FUJINET_QUERY_MANAGED_WRITES") ||
        requested("FUJINET_QUERY_CATALOG");
    number("FUJINET_QUERY_MAX_ROWS", s.rows, QueryLimits::maxRows, 0);
    number("FUJINET_QUERY_MAX_COLUMNS", s.columns, QueryLimits::maxColumns, 0);
    number("FUJINET_QUERY_IDLE_MINUTES", s.idle, 65535, 60);
    number("FUJINET_QUERY_UPLOAD_MINUTES", s.upload, 65535, 5);
    s.upload = std::min(s.idle, s.upload);
    return s;
}

bool SqlStore::safeRoot(const std::string &root) const
{
    return rootIssue(root).empty();
}

std::string SqlStore::rootIssue(const std::string &root) const
{
    if (root.empty())
        return {};
    std::error_code error;
    if (!fs::path(root).is_absolute())
        return "absolute";
    if (!fs::is_directory(root, error))
        return "directory";
    if (fs::canonical(root, error) != root || error)
        return "canonical";
    if (!DatabaseCatalog(root.c_str()).privateRoot())
        return "private";
#ifdef __linux__
    if (::access(root.c_str(),R_OK | W_OK | X_OK))
        return "access";
#endif
    for (const auto &path : {sd, std::string("data"), file})
    {
        std::error_code ec;
        auto other = fs::weakly_canonical(fs::absolute(path.empty() ? "SD" : path, ec), ec);
        if (ec || other.empty() || other == root || other.string().starts_with(root + "/") ||
            root.starts_with(other.string() + "/"))
            return "overlap";
    }
    return {};
}

void SqlStore::load(std::string config, std::string storage)
{
    file = config + ".sql";
    sd = storage;
#ifdef __linux__
    auto settings = readSettings(file);
    damaged = !settings;
    if (settings)
        saved = *settings;
#endif
    active = saved.effective(sources);
    if (!saved.root.empty() && saved.root == active.root && !safeRoot(saved.root))
        damaged = true;
    if (!damaged)
        recover();
    if (damaged)
        active = {};
}

SqlStore::Result SqlStore::persist(const SqlSettings &next) const
{
#ifdef __linux__
    std::error_code ec;
    auto path = fs::absolute(file, ec);
    if (ec)
        return Result::Failed;
    int dir = open(path.parent_path().c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir < 0)
        return Result::Failed;
    auto tmp = file + ".new";
    auto bytes = encode(next);
    Result result = Result::Failed;
    int fd = open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0)
    {
        auto written = write(fd, bytes.data(), bytes.size());
        int flushed = fsync(fd);
        int closed = close(fd);
        if (written == static_cast<ssize_t>(bytes.size()) && !flushed && !closed &&
            readSettings(tmp) == next && readSettings(file) == saved && !rename(tmp.c_str(), file.c_str()))
            result = fsync(dir) ? Result::Uncertain : Result::Saved;
        else
            unlink(tmp.c_str());
    }
    close(dir);
    return result;
#else
    return Result::Failed;
#endif
}

#ifdef __linux__
namespace
{
constexpr char stage[] = ".lifecycle";

struct Descriptor
{
    int fd;
    ~Descriptor() { if (fd >= 0) close(fd); }
};

struct Intent
{
    std::string action, source, destination, identity, root;
    unsigned revision{}, before{}, after{};
    std::string record() const
    {
        std::ostringstream out;
        out << "FN-CATALOG-1 " << action << ' ' << std::quoted(source) << ' ' << std::quoted(destination)
            << ' ' << identity << ' ' << std::quoted(root) << ' ' << revision << ' ' << before << ' ' << after;
        return out.str() + " " + std::to_string(checksum(out.str())) + "\n";
    }
    SqlSettings proposed(SqlSettings next) const
    {
        auto rule = next.rules.extract(source);
        next.rules.erase(destination);
        if (action == "rename" && !rule.empty())
        {
            rule.key() = destination;
            next.rules.insert(std::move(rule));
        }
        ++next.revision;
        return next;
    }
};

std::string filename(const std::string &name)
{
    return "fuji-" + (name.empty() ? stage : name) + ".db";
}

bool absent(int dir, const std::string &name)
{
    struct stat st{};
    return fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT;
}

bool isolated(int dir, const std::string &entry)
{
    return absent(dir, entry+"-journal") && absent(dir, entry+"-wal") && absent(dir, entry+"-shm");
}

success_is_true syncParent(const std::string &path)
{
    auto parent = fs::path(path).parent_path();
    Descriptor dir{open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    RETURN_SUCCESS_IF(dir.fd >= 0 && !fsync(dir.fd));
}

success_is_true exclusive(const std::string &file, bool initialize)
{
    sqlite3 *db = nullptr;
    int rc = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, nullptr);
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(db, initialize ? "PRAGMA application_id=0x46554a49" :
            "BEGIN EXCLUSIVE;ROLLBACK", nullptr, nullptr, nullptr);
    int closed = sqlite3_close(db);
    RETURN_SUCCESS_IF(rc == SQLITE_OK && closed == SQLITE_OK);
}

success_is_true retire(const std::string &journal)
{
    RETURN_SUCCESS_IF(!unlink(journal.c_str()) && syncParent(journal).is_success());
}
}
#endif

SqlStore::Result SqlStore::lifecycle(const SqlChange &job)
{
#ifdef __linux__
    if (damaged || restart || !active.enabled || active.root.empty() || !safeRoot(active.root) ||
        readSettings(file) != saved || saved.revision != job.settings.revision)
        return Result::Failed;
    const auto journal = file + ".intent";
    Descriptor dir{open(active.root.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)};
    int d = dir.fd;
    Intent intent{job.action, job.name, job.destination, job.identity, active.root, saved.revision};
    const auto from = filename(job.name), to = filename(job.destination);
    if (d < 0 || !absent(d, to) || !isolated(d, to) || !isolated(d, from) ||
        !absent(d, filename("")) || !absent(AT_FDCWD, journal) || !absent(AT_FDCWD, file+".new"))
        return Result::Failed;
    const auto path = active.root + "/" + from;
    if (job.action == "create")
    {
        Descriptor fresh{openat(d, from.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600)};
        if (fresh.fd < 0)
            return Result::Failed;
        intent.identity = active.identity(stage);
        if (intent.identity.empty() || exclusive(path, true).is_error() || fsync(fresh.fd) || fsync(d))
            return Result::Uncertain;
    }
    else if (intent.identity.empty() || active.identity(job.name) != intent.identity || exclusive(path, false).is_error())
        return Result::Failed;

    auto next = intent.proposed(saved);
    intent.before = checksum(encode(saved));
    intent.after = checksum(encode(next));
    auto bytes = intent.record();
    int fd = open(journal.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return Result::Uncertain;
    auto written = write(fd, bytes.data(), bytes.size());
    int flushed = fsync(fd);
    int closed = close(fd);
    if (written != static_cast<ssize_t>(bytes.size()) || flushed || closed || syncParent(journal).is_error())
        return Result::Uncertain;
    if (active.identity(job.name.empty() ? stage : job.name) != intent.identity ||
        !isolated(d, from) || !isolated(d, to) ||
        renameat2(d, from.c_str(), d, to.c_str(), RENAME_NOREPLACE) || fsync(d))
        return Result::Uncertain;
    if (active.identity(job.destination.empty() ? stage : job.destination) != intent.identity ||
        persist(next) != Result::Saved)
        return Result::Uncertain;
    if (job.action == "drop" && (active.identity(stage) != intent.identity || !isolated(d, to) ||
        unlinkat(d, to.c_str(), 0) || fsync(d)))
        return Result::Uncertain;
    if (retire(journal).is_error())
        return Result::Uncertain;
    saved = next;
    active.rules = saved.rules;
    active.revision = saved.revision;
    return Result::Saved;
#else
    return Result::Failed;
#endif
}

void SqlStore::recover()
{
#ifdef __linux__
    const auto journal = file + ".intent";
    const auto hidden = filename("");
    if (absent(AT_FDCWD, journal))
    {
        if (!active.root.empty() && safeRoot(active.root) && !absent(AT_FDCWD, active.root+"/"+hidden))
            damaged = true;
        return;
    }
    damaged = true;
    Descriptor fd{open(journal.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    struct stat st{};
    char buffer[2048];
    if (fd.fd < 0 || fstat(fd.fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_nlink != 1 || (st.st_mode & 077) || st.st_size <= 0 || st.st_size >= sizeof(buffer) ||
        read(fd.fd, buffer, sizeof(buffer)) != st.st_size)
        return;
    std::string bytes(buffer, st.st_size);
    std::istringstream in(bytes);
    Intent intent;
    std::string magic;
    if (!(in >> magic >> intent.action >> std::quoted(intent.source) >> std::quoted(intent.destination)
        >> intent.identity >> std::quoted(intent.root) >> intent.revision >> intent.before >> intent.after)
        || intent.record() != bytes || active.root.empty() || intent.root != active.root || !safeRoot(active.root)
        || (intent.action != "create" && intent.action != "rename" && intent.action != "drop")
        || (intent.action == "create" ? !intent.source.empty() : !DatabaseCatalog::valid(intent.source))
        || (intent.action == "drop" ? !intent.destination.empty() : !DatabaseCatalog::valid(intent.destination)))
        return;

    Descriptor dir{open(active.root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    int d = dir.fd;
    const auto from = filename(intent.source), to = filename(intent.destination);
    if (d < 0 || !isolated(d, from) || !isolated(d, to))
        return;
    bool previous = saved.revision == intent.revision && checksum(encode(saved)) == intent.before;
    bool updated = saved.revision == intent.revision + 1 && checksum(encode(saved)) == intent.after;
    auto matches = [&](const std::string &name) {
        return active.identity(name.empty() ? stage : name) == intent.identity;
    };
    if (previous && matches(intent.source) && absent(d, to))
    {
        if (intent.action == "create" && (unlinkat(d, from.c_str(), 0) || fsync(d)))
            return;
    }
    else if (absent(d, from) && matches(intent.destination))
    {
        if (previous)
        {
            auto next = intent.proposed(saved);
            if (checksum(encode(next)) != intent.after || fsync(d) || persist(next) != Result::Saved)
                return;
            saved = next;
            active.revision = saved.revision;
            active.rules = saved.rules;
        }
        else if (!updated)
            return;
        if (intent.action == "drop" && (exclusive(active.root+"/"+to, false).is_error() ||
            !matches("") || unlinkat(d, to.c_str(), 0) || fsync(d)))
            return;
    }
    else if (!updated || intent.action != "drop" || !absent(d, from) || !absent(d, to))
        return;
    if (!fsync(d) && retire(journal).is_success())
        damaged = false;
#endif
}
