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
    out << "FN-SQL-1 " << s.revision << ' ' << s.enabled << ' ' << s.managed << ' '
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
    if (!(in >> magic >> s.revision >> s.enabled >> s.managed >> s.writes >> s.catalog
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
    return revision < 2147483647 && rows && rows <= QueryLimits::maxRows && columns && columns <= QueryLimits::maxColumns &&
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
    if (root.empty())
        return true;
    if (!DatabaseCatalog(root.c_str()).privateRoot())
        return false;
    for (const auto &path : {sd, std::string("data"), file})
    {
        std::error_code ec;
        auto other = fs::weakly_canonical(fs::absolute(path.empty() ? "SD" : path, ec), ec);
        if (ec || other.empty() || other == root || other.string().starts_with(root + "/") ||
            root.starts_with(other.string() + "/"))
            return false;
    }
    return true;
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
