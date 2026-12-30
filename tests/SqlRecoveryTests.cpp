// Linux-only subprocess test. Link flags are in lib/database/README.md.
#include "DatabaseCatalog.h"
#include "SqlSettings.h"
#include <cassert>
#include <sys/stat.h>
#include "sqlite3.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

#ifdef NDEBUG
#error SQL recovery assertions must be enabled
#endif

namespace fs = std::filesystem;
namespace
{
int stopAt = 0, step = 0;
enum class Fault { Before, After, IO };
enum class Scenario { Normal, Truncated, MissingRoot, Replacement, NoBirthTime, Initialization };
Scenario scenario = Scenario::Normal;
Fault fault = Fault::After;

template<class F>
int intercept(F call)
{
    if (!stopAt || ++step != stopAt)
        return call();
    if (fault == Fault::Before)
        _exit(41);
    if (fault == Fault::IO)
    {
        errno = EIO;
        return -1;
    }
    int result = call();
    assert(result == 0);
    _exit(42);
}
}

extern "C"
{
int __real_statx(int, const char *, int, unsigned, struct statx *);
int __wrap_statx(int dir, const char *path, int flags, unsigned mask, struct statx *info)
{
    int result = __real_statx(dir, path, flags, mask, info);
    if (!result && scenario == Scenario::NoBirthTime)
        info->stx_mask &= ~STATX_BTIME;
    return result;
}
using Callback = int (*)(void *, int, char **, char **);
int __real_sqlite3_exec(sqlite3 *, const char *, Callback, void *, char **);
int __wrap_sqlite3_exec(sqlite3 *db, const char *sql, Callback cb, void *data, char **error)
{
    if (scenario == Scenario::Initialization && std::string_view(sql).starts_with("PRAGMA application_id="))
        return SQLITE_IOERR;
    return __real_sqlite3_exec(db, sql, cb, data, error);
}
int __real_fsync(int);
int __real_rename(const char *, const char *);
int __real_renameat2(int, const char *, int, const char *, unsigned);
int __real_unlink(const char *);
int __real_unlinkat(int, const char *, int);
ssize_t __real_write(int, const void *, size_t);

int __wrap_fsync(int fd)
{
    return intercept([&] { return __real_fsync(fd); });
}
int __wrap_rename(const char *a, const char *b)
{
    return intercept([&] { return __real_rename(a, b); });
}
int __wrap_renameat2(int a, const char *b, int c, const char *d, unsigned flags)
{
    assert(flags == RENAME_NOREPLACE);
    if (scenario != Scenario::Normal)
    {
        assert(__real_renameat2(a, b, c, d, flags) == 0);
        _exit(42);
    }
    return intercept([&] { return __real_renameat2(a, b, c, d, flags); });
}
int __wrap_unlink(const char *path)
{
    return intercept([&] { return __real_unlink(path); });
}
int __wrap_unlinkat(int dir, const char *path, int flags)
{
    return intercept([&] { return __real_unlinkat(dir, path, flags); });
}
ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    if (!stopAt || n < 3 || std::string_view(static_cast<const char *>(buf), 3) != "FN-")
        return __real_write(fd, buf, n);
    ssize_t written = -1;
    intercept([&] {
        written = __real_write(fd, buf, n);
        return written == static_cast<ssize_t>(n) ? 0 : -1;
    });
    return written;
}
}

int main()
{
    using Access = SqlSettings::Access;
    unsigned checks = 0, fenced = 0;
    for (std::string action : {"create", "rename", "drop"})
    {
        for (auto mode : {Fault::Before, Fault::After, Fault::IO})
        {
            // The extra restart cases interrupt immediately after the first move.
            int extra = mode != Fault::After || action == "drop" ? 0 :
                        action == "rename" ? 3 : 5;
            for (int i = 1 - extra; i < 30; ++i)
            {
                const auto test = i <= 0 ? static_cast<Scenario>(1 - i) : Scenario::Normal;
                char temp[] = "/tmp/fn-sql-XXXXXX";
                assert(mkdtemp(temp));
                fs::path base(temp);
                auto root = base/"private";
                fs::create_directory(root);
                fs::permissions(root, fs::perms::owner_all);
                auto config = (base/"config").string();
                auto sd = (base/"sd").string();
                DatabaseCatalog catalog(root.c_str());
                assert(catalog.create("other") == DatabaseCatalog::Change::Complete);
                SqlStore store;
                store.load(config, sd);
                SqlSettings settings;
                settings.root = root;
                settings.enabled = true;
                settings.revision = 1;
                SqlChange job;
                job.action = action;
                job.settings.revision = 1;
                if (action != "create")
                {
                    assert(catalog.create("source") == DatabaseCatalog::Change::Complete);
                    job.name = "source";
                    job.identity = settings.identity(job.name);
                    assert(!job.identity.empty());
                    settings.rules[job.name] = {job.identity, Access::Read};
                }
                if (action != "drop")
                    job.destination = "target";
                auto other = settings.identity("other");
                assert(store.persist(settings) == SqlStore::Result::Saved);
                SqlStore running;
                running.load(config, sd);
                assert(!running.damaged);
                auto child = fork();
                assert(child >= 0);
                if (!child)
                {
                    scenario = test;
                    fault = mode;
                    stopAt = i > 0 ? i : 0;
                    auto result = running.lifecycle(job);
                    _exit(result == SqlStore::Result::Saved ? 0 : 43);
                }
                int status;
                assert(waitpid(child, &status, 0) == child && WIFEXITED(status));
                int code = WEXITSTATUS(status);
                assert(code == 0 || code == 41 || code == 42 || code == 43);
                if (test == Scenario::Truncated)
                    std::ofstream(config + ".sql.intent") << "truncated";
                if (test == Scenario::MissingRoot)
                    fs::rename(root, base/"missing");
                if (test == Scenario::Replacement)
                {
                    fs::rename(root/"fuji-target.db", root/"original");
                    std::ofstream(root/"fuji-target.db") << "replacement";
                }
                SqlStore restart;
                restart.load(config, sd);
                if (test != Scenario::Normal)
                    assert(restart.damaged);
                if (test == Scenario::MissingRoot)
                    fs::rename(base/"missing", root);
                if (test == Scenario::Replacement)
                    assert(fs::file_size(root/"fuji-target.db") == 11);
                assert(settings.identity("other") == other);
                if (restart.damaged)
                {
                    assert(!restart.active.enabled && code != 0);
                    ++fenced;
                }
                else if (restart.saved.revision == 1)
                {
                    assert(code != 0 && restart.saved == settings);
                    assert(settings.identity("source") == job.identity);
                    assert(settings.identity("target").empty());
                }
                else
                {
                    assert(restart.saved.revision == 2 && settings.identity("source").empty());
                    assert(!restart.saved.rules.contains("source"));
                    if (action == "rename")
                    {
                        assert(settings.identity("target") == job.identity);
                        assert(restart.active.access("target") == Access::Read);
                    }
                    if (action == "create")
                        assert(!catalog.lookup("target").empty());
                    if (action == "drop")
                        assert(settings.identity("target").empty());
                }
                fs::remove_all(base);
                ++checks;
                if (!code)
                    break;
                assert(i < 29);
            }
        }
    }
    std::cout << checks << " recovery cases, " << fenced << " fenced\n";
}
