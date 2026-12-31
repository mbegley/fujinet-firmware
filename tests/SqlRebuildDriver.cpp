// Only linked into a disposable Linux test executable. Commands arrive via a local pipe.
#include <sqlite3.h>
#include <cstdlib>
#include "DatabaseMonitor.h"
#include "SqlRebuild.h"
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <thread>

extern "C" int __real_main(int, char **);
extern "C" int __wrap_main(int argc, char **argv)
{
    std::jthread controller([](std::stop_token stop) {
        pollfd input{0, POLLIN, 0};
        while (!stop.stop_requested())
        {
            if (poll(&input,1,50)<=0)
                continue;
            std::string line, action;
            if (!std::getline(std::cin,line) || line.size()>1024)
                return;
            std::istringstream stream(line);
            SqlChange job;
            stream >> action >> job.id;
            std::ostringstream reply;
            if (action=="start" && stream >> job.name >> job.identity >> job.settings.revision >> job.version
                >> std::quoted(job.table) >> std::quoted(job.target) >> std::quoted(job.confirmation))
            {
                job.action = "rebuild";
                reply << DatabaseMonitor::enqueue(std::move(job));
            }
            else if (action=="cancel")
                reply << static_cast<int>(SqlRebuild::cancel(job.id));
            else
            {
                auto s = SqlRebuild::status();
                reply << s.id << ' ' << static_cast<int>(s.phase) << ' ' << s.rows << ' ' << s.bytes << ' '
                      << s.instructions << ' ' << s.peakSliceUs << ' ' << s.commitUs << ' ' << s.cacheBytes << ' ' << s.outcome;
            }
            std::cerr << "PROOF " << reply.str() << std::endl;
        }
    });
    return __real_main(argc,argv);
}

// Inject errors only inside the test worker's reserved transaction.
extern "C" int __real_sqlite3_exec(sqlite3 *, const char *, sqlite3_callback, void *, char **);
extern "C" int __wrap_sqlite3_exec(sqlite3 *db, const char *sql, sqlite3_callback callback, void *data, char **error)
{
    const auto *stage = std::getenv("SQL_REBUILD_FAULT");
    if (stage && !SqlRebuild::reserved.empty() && sql)
    {
        std::string_view statement(sql), fault(stage);
        if ((fault=="rollback" && statement=="ROLLBACK") ||
            (fault=="index" && statement.starts_with("CREATE UNIQUE INDEX")) ||
            (fault=="replace" && statement.starts_with("ALTER TABLE")))
            return SQLITE_IOERR;
        if (fault=="full" && statement.starts_with("DROP TABLE"))
            return SQLITE_FULL;
    }
    return __real_sqlite3_exec(db,sql,callback,data,error);
}
