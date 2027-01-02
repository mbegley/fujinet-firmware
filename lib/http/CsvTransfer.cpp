#if defined(FN_ENABLE_DATABASE) && defined(__linux__)
#include "CsvTransfer.h"
#include "DatabaseMonitor.h"
#include "ImportValues.h"
#include "ImportSource.h"
#include "Schema.h"
#include "fnPassword.h"
#include "fnSession.h"
#include "mongoose.h"
#include <cJSON.h>
#include <array>
#include <atomic>
#include <charconv>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace
{
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using View = std::string_view;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
constexpr View prefix = "/api/v1/sql/transfer/";
constexpr size_t block = 4096;
using Digest = std::array<unsigned char,32>;

std::string hex(const auto &bytes)
{
    std::string result;
    for (unsigned char b : bytes)
    {
        result += "0123456789abcdef"[b/16];
        result += "0123456789abcdef"[b%16];
    }
    return result;
}

std::string json(cJSON *value)
{
    std::unique_ptr<char,decltype(&cJSON_free)> text(cJSON_PrintUnformatted(value), cJSON_free);
    if (!text)
        throw std::bad_alloc();
    return text.get();
}

struct Descriptor
{
    int fd = -1;
    ~Descriptor() { closeFile(); }
    void closeFile()
    {
        if (fd >= 0)
            ::close(std::exchange(fd,-1));
    }
    Descriptor() = default;
    Descriptor(const Descriptor &) = delete;
};

bool same(int fd, int other, bool directory)
{
    struct stat a{}, b{};
    return !fstat(fd,&a) && !fstat(other,&b) && a.st_dev==b.st_dev && a.st_ino==b.st_ino &&
        a.st_uid==geteuid() && (a.st_mode & 07777)==(directory ? 0700 : 0600) &&
        (directory ? S_ISDIR(a.st_mode) : S_ISREG(a.st_mode) && !a.st_nlink);
}

constexpr int directoryFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
constexpr auto child = ".csv-preview";

int openRoot(const std::string &root)
{
    Descriptor current;
    current.fd = open("/",directoryFlags);
    size_t start = 1;
    while (start < root.size() && current.fd >= 0)
    {
        auto end = root.find('/',start);
        int next = openat(current.fd,root.substr(start,end-start).c_str(),directoryFlags);
        current.closeFile();
        current.fd = next;
        if (end==std::string::npos)
            break;
        start = end+1;
    }
    return std::exchange(current.fd,-1);
}

struct Source final : Import::Source
{
    Descriptor root, folder, writer, reader;
    SqlStore store;
    mg_sha256_ctx hash{};
    Digest digest{};
    size_t size = 0, received = 0;

    bool valid() const
    {
        if (!store.safeRoot(store.active.root))
            return false;
        Descriptor check, nested;
        check.fd = openRoot(store.active.root);
        nested.fd = openat(check.fd,child,directoryFlags);
        return same(root.fd,check.fd,true) && same(folder.fd,nested.fd,true);
    }

    bool hasSpace() const
    {
        constexpr uint64_t reserve = 16ULL * 1024 * 1024;
        struct statvfs space{};
        return !fstatvfs(folder.fd,&space) && space.f_frsize &&
            space.f_bavail > (reserve + size - received) / space.f_frsize;
    }

    std::string create(SqlStore config, size_t length)
    {
        store = std::move(config);
        size = length;
        if (!store.safeRoot(store.active.root))
            return "storage";
        root.fd = openRoot(store.active.root);
        if (!same(root.fd,root.fd,true) || (mkdirat(root.fd,child,0700) && errno!=EEXIST))
            return "storage";
        folder.fd = openat(root.fd,child,directoryFlags);
        if (!valid() || flock(folder.fd,LOCK_EX|LOCK_NB))
            return "storage";
        if (!hasSpace())
            return "space";
        writer.fd = openat(folder.fd,".",O_TMPFILE|O_EXCL|O_RDWR|O_CLOEXEC,0600);
        if (!same(writer.fd,writer.fd,false))
            return "anonymous-file";
        mg_sha256_init(&hash);
        return {};
    }

    std::string writeBlock(size_t offset, View bytes)
    {
        if (!valid())
            return "storage";
        if (offset < received)
        {
            std::array<char,block> buffer;
            if (pread(writer.fd,buffer.data(),bytes.size(),offset)!=ssize_t(bytes.size()))
                return "read";
            return bytes==View(buffer.data(),bytes.size()) ? "" : "changed-replay";
        }
        if (!hasSpace())
            return "space";
        if (pwrite(writer.fd,bytes.data(),bytes.size(),offset)!=ssize_t(bytes.size()))
            return "write";
        mg_sha256_update(&hash,reinterpret_cast<const unsigned char *>(bytes.data()),bytes.size());
        received += bytes.size();
        return {};
    }

    bool intact() const
    {
        struct stat info{};
        return valid() && same(reader.fd,reader.fd,false) && !fstat(reader.fd,&info) &&
            info.st_size==off_t(size);
    }

    size_t length() const override { return size; }
    std::string sha256() const override { return hex(digest); }

    std::string prefixBytes() const override
    {
        std::string bytes(std::min(size,size_t(65536)),0);
        if (pread(reader.fd,bytes.data(),bytes.size(),0)!=ssize_t(bytes.size()))
            return {};
        return bytes;
    }

    std::string scan(const std::atomic<bool> &cancel, const Consume &consume) const override
    {
        if (!intact())
            return "source";
        mg_sha256_ctx context;
        mg_sha256_init(&context);
        for (size_t offset=0; offset<size; offset+=block)
        {
            if (cancel.load())
                return "cancelled";
            std::array<unsigned char,block> bytes;
            size_t n = std::min(block,size-offset);
            if (pread(reader.fd,bytes.data(),n,offset)!=ssize_t(n))
                return "read";
            mg_sha256_update(&context,bytes.data(),n);
            consume(View(reinterpret_cast<char *>(bytes.data()),n));
        }
        Digest actual;
        mg_sha256_final(actual.data(),&context);
        return actual==digest && intact() ? "" : "source";
    }

    std::string seal(const std::atomic<bool> &cancel)
    {
        if (received!=size || fdatasync(writer.fd))
            return "sync";
        reader.fd = open(("/proc/self/fd/"+std::to_string(writer.fd)).c_str(),O_RDONLY|O_CLOEXEC);
        if (!same(writer.fd,reader.fd,false))
            return "source";
        writer.closeFile();
        mg_sha256_final(digest.data(),&hash);
        return scan(cancel,[](View){});
    }
};

struct Options
{
    Csv::Encoding encoding{};
    std::string delimiter, settings;
    bool header = false;
    std::vector<std::string> tokens;
};

std::string preview(const Import::Source &source, const Options &options, const std::atomic<bool> &cancel,
                    std::string &output)
{
    auto sampleBytes = source.prefixBytes();
    if (sampleBytes.empty())
        return "read";
    auto suggestion = Csv::suggest(sampleBytes,options.encoding,sampleBytes.size()==source.length());
    char separator = options.delimiter=="auto" ? suggestion.delimiter : options.delimiter.front();
    Import::Sample sample(options.header,options.tokens);
    Csv::Row names;
    size_t records = 0;
    Csv::Reader parser(separator,options.encoding,[&](const Csv::Row &row, Csv::Location location) {
        if (!records++ && options.header)
            names = row;
        return sample.observe(row,location);
    },source.length());
    auto error = Csv::Error::None;
    auto failure = source.scan(cancel,[&](View bytes) {
        if (error==Csv::Error::None)
            error = parser.feed(bytes);
    });
    if (!failure.empty())
        return failure;
    if (error==Csv::Error::None)
        error = parser.finish();
    Json result(cJSON_CreateObject(),cJSON_Delete);
    auto *root = result.get();
    cJSON_AddRawToObject(root,"settings",options.settings.c_str());
    cJSON_AddNumberToObject(root,"version",Import::ruleVersion);
    cJSON_AddStringToObject(root,"sha256",source.sha256().c_str());
    cJSON_AddStringToObject(root,"delimiter",std::string(1,separator).c_str());
    cJSON_AddBoolToObject(root,"ambiguous",options.delimiter=="auto" && suggestion.ambiguous);
    cJSON_AddNumberToObject(root,"records",records-(names.empty()?0:1));
    cJSON_AddNumberToObject(root,"sampled",sample.sampled());
    if (error!=Csv::Error::None)
    {
        constexpr const char *errors[] = {"","settings","finished","file size","record size","field size",
            "column count","inconsistent width","encoding","NUL","quotation","cancelled"};
        auto where = parser.position();
        cJSON_AddStringToObject(root,"error",errors[static_cast<unsigned>(error)]);
        cJSON_AddNumberToObject(root,"offset",where.offset);
        cJSON_AddNumberToObject(root,"line",where.line);
        cJSON_AddNumberToObject(root,"record",where.record);
    }
    auto *columns = cJSON_AddArrayToObject(root,"columns");
    size_t i = 0;
    for (auto &column : sample.columns())
    {
        auto *item = cJSON_CreateObject();
        cJSON_AddItemToArray(columns,item);
        if (!names.empty())
            cJSON_AddStringToObject(item,"original",names[i].text.c_str());
        cJSON_AddStringToObject(item,"name",column.name.c_str());
        cJSON_AddStringToObject(item,"type",column.type==Import::Type::Text ? "TEXT" :
            column.type==Import::Type::Real ? "REAL" : "INTEGER");
        ++i;
    }
    auto *rows = cJSON_AddArrayToObject(root,"rows");
    for (auto &row : sample.preview())
    {
        auto *cells = cJSON_CreateArray();
        cJSON_AddItemToArray(rows,cells);
        for (auto &cell : row)
        {
            auto *entry = cJSON_CreateObject();
            cJSON_AddItemToArray(cells,entry);
            cJSON_AddStringToObject(entry,"text",cell.text.c_str());
            cJSON_AddBoolToObject(entry,"quoted",cell.quoted);
            cJSON_AddBoolToObject(entry,"truncated",cell.truncated);
            cJSON_AddBoolToObject(entry,"null",!cell.quoted && !cell.truncated &&
                std::find(options.tokens.begin(),options.tokens.end(),cell.text)!=options.tokens.end());
        }
    }
    output = json(root);
    return output.size()>262144 ? "result-size" : "";
}

struct Command
{
    std::string operation, data;
    size_t offset = 0, total = 0;
    Options options;
    SqlStore store;
};

struct Reply
{
    int status;
    std::string body = "{}";
};

class Transfer
{
    std::mutex mutex;
    std::condition_variable wake;
    std::optional<Command> pending;
    std::atomic<bool> cancel{};
    bool stopping = false, active = false, running = false;
    std::string id, owner, phase, reason, output;
    size_t received = 0, total = 0;
    uint64_t epoch = 0;
    Clock::time_point deadline, limit;
    std::thread thread;

    void run()
    {
        std::unique_ptr<Source> source;
        Import::SourcePin sealed;
        std::unique_lock lock(mutex);
        while (!stopping)
        {
            wake.wait_for(lock,1s,[&]{ return stopping || pending || cancel.load(); });
            if (stopping)
                break;
            if (!active)
                continue;
            if (Clock::now()>=deadline || epoch!=DatabaseMonitor::transferEpoch() || cancel.load())
            {
                phase = "cancelling";
                lock.unlock();
                source.reset();
                sealed.reset();
                lock.lock();
                phase = cancel ? "cancelled" : "expired";
                output.clear();
                pending.reset();
                cancel = false;
                active = false;
                continue;
            }
            if (!pending)
                continue;
            Command job = std::move(*pending);
            pending.reset();
            running = true;
            lock.unlock();
            std::string failure, result;
            try
            {
                if (job.operation=="begin")
                {
                    source = std::make_unique<Source>();
                    failure = source->create(std::move(job.store),job.total);
                }
                else if (job.operation=="chunk")
                    failure = source->writeBlock(job.offset,job.data);
                else if (job.operation=="finalize")
                {
                    failure = source->seal(cancel);
                    if (failure.empty())
                        sealed = std::move(source);
                }
                else
                    failure = preview(*sealed,job.options,cancel,result);
            }
            catch (const std::bad_alloc &)
            {
                failure = "memory";
            }
            lock.lock();
            running = false;
            if (cancel)
                continue;
            if (!failure.empty())
            {
                reason = std::move(failure);
                phase = "failed";
                active = false;
                lock.unlock();
                source.reset();
                sealed.reset();
                lock.lock();
                continue;
            }
            received = sealed ? sealed->length() : source->received;
            output = std::move(result);
            phase = job.operation=="preview" ? "result" : job.operation=="finalize" ? "ready" : "receiving";
        }
    }

public:
    Transfer() : thread(&Transfer::run,this) {}
    ~Transfer()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            cancel = true;
            wake.notify_one();
        }
        thread.join();
    }

    void checkSession()
    {
        std::lock_guard lock(mutex);
        if (active && (fnPassword.is_set() ? !fnPassword.check_session(owner) : !owner.empty()))
        {
            cancel = true;
            wake.notify_one();
        }
    }

    Reply submit(Command job, const std::string &token, const std::string &key)
    {
        std::lock_guard lock(mutex);
        auto now = Clock::now();
        auto &op = job.operation;
        if (op=="begin")
        {
            if (active)
                return {409};
            epoch = DatabaseMonitor::transferEpoch();
            auto info = DatabaseMonitor::current(true);
            if (info.state==DatabaseMonitor::State::Busy)
                return {503,"{\"admitted\":false,\"reason\":\"busy\"}"};
            if (!info.lifecycle || epoch!=DatabaseMonitor::transferEpoch())
                return {503};
            if (job.total > info.store.active.csvMiB * 1024ULL * 1024)
                return {413};
            job.store = std::move(info.store);
            std::array<unsigned char,16> bytes;
            if (getrandom(bytes.data(),bytes.size(),GRND_NONBLOCK)!=ssize_t(bytes.size()))
                return {503};
            id = hex(bytes);
            owner = token;
            total = job.total;
            received = 0;
            reason.clear();
            phase = "allocating";
            limit = now+2h;
            active = true;
        }
        else
        {
            if (id.empty() || key!=id || token!=owner)
                return {404};
            if (now>=deadline || epoch!=DatabaseMonitor::transferEpoch())
                return {410};
            if (op=="status")
            {
                auto seconds = std::chrono::duration_cast<std::chrono::seconds>(deadline-now).count();
                return {200,"{\"phase\":\""+phase+"\",\"reason\":\""+reason+"\",\"received\":"+
                    std::to_string(received)+",\"total\":"+std::to_string(total)+",\"expiresIn\":"+
                    std::to_string(seconds)+",\"result\":"+(output.empty()?"null":output)+"}"};
            }
            if (op=="cancel")
            {
                if (active)
                {
                    phase = "cancelling";
                    cancel = true;
                    output.clear();
                    wake.notify_one();
                }
                return {202};
            }
            if (!active || running || pending || cancel)
                return {409};
            if (op=="chunk" && phase=="receiving" && job.offset<=received && job.offset<total &&
                job.offset%block==0 && job.data.size()==std::min(block,total-job.offset))
                phase = "writing";
            else if (op=="finalize" && phase=="receiving" && received==total)
                phase = "sealing";
            else if (op=="preview" && (phase=="ready" || phase=="result"))
                phase = "previewing";
            else
                return {409};
        }
        output.clear();
        deadline = std::min(limit,now+5min);
        pending.emplace(std::move(job));
        wake.notify_one();
        return {202,"{\"id\":\""+id+"\"}"};
    }
};

Transfer *live = nullptr;

View view(mg_str value)
{
    return value.len ? View(value.buf,value.len) : View{};
}

View header(mg_http_message &request, const char *key)
{
    auto *field = mg_http_get_header(&request,key);
    return field ? view(*field) : View{};
}

std::optional<size_t> number(View text)
{
    size_t value;
    if (text.empty() || (text.size()>1 && text.front()=='0'))
        return {};
    auto end = text.data()+text.size();
    auto parsed = std::from_chars(text.data(),end,value);
    if (parsed.ec!=std::errc{} || parsed.ptr!=end)
        return {};
    return value;
}

int framing(mg_http_message &request)
{
    if (request.head.len>4096 || request.headers[MG_MAX_HTTP_HEADERS-1].name.len)
        return 431;
    for (auto &field : request.headers)
    {
        if (!field.name.len)
            break;
        if (view(field.name).find_first_of(" \t")!=View::npos ||
            mg_http_get_header(&request,std::string(view(field.name)).c_str())!=&field.value)
            return 400;
    }
    if (mg_http_get_header(&request,"Transfer-Encoding") || mg_http_get_header(&request,"Content-Encoding"))
        return 415;
    auto op = view(request.uri).substr(prefix.size());
    if (request.query.len || (op!="begin" && op!="status" && op!="chunk" && op!="finalize" &&
        op!="cancel" && op!="preview"))
        return 404;
    if (view(request.method)!=(op=="status" ? "GET" : "POST"))
        return 405;
    auto length = number(header(request,"Content-Length"));
    if (op=="status")
        return !mg_http_get_header(&request,"Content-Length") || length==0 ? 0 : 400;
    if (!length || !*length)
        return 400;
    if (*length>(op=="chunk" ? block : 2048))
        return 413;
    if (header(request,"Content-Type")!=(op=="chunk" ? "application/octet-stream" : "application/json"))
        return 415;
    return 0;
}

int parse(Command &job, View body)
{
    // Limit nesting before cJSON descends into an untrusted document.
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (char c : body)
    {
        if (escaped)
            escaped = false;
        else if (quoted && c=='\\')
            escaped = true;
        else if (c=='"')
            quoted = !quoted;
        else if (!quoted && (c=='[' || c=='{') && ++depth>2)
            return 400;
        else if (!quoted && (c==']' || c=='}'))
        {
            if (!depth)
                return 400;
            --depth;
        }
    }
    if (body.find('\0')!=View::npos || body.find("\\u0000")!=View::npos || !Schema::validUtf8(body))
        return 400;
    std::string bytes(body);
    Json data(cJSON_ParseWithOpts(bytes.c_str(),nullptr,true),cJSON_Delete);
    if (!cJSON_IsObject(data.get()))
        return 400;
    auto field = [&](const char *name){ return cJSON_GetObjectItemCaseSensitive(data.get(),name); };
    auto text = [&](const char *name)->View {
        return cJSON_IsString(field(name)) ? field(name)->valuestring : "";
    };
    int count = cJSON_GetArraySize(data.get());
    if (job.operation=="begin")
    {
        auto *size = field("size");
        auto name = text("name");
        if (count!=2 || name.empty() || name.size()>128 || name.find_first_of("\r\n")!=View::npos ||
            !cJSON_IsNumber(size) || size->valuedouble<1)
            return 400;
        if (size->valuedouble>Csv::maxFile)
            return 413;
        job.total = size->valueint;
        return job.total==size->valuedouble ? 0 : 400;
    }
    if (job.operation!="preview")
        return count ? 400 : 0;
    auto &options = job.options;
    auto encoding = text("encoding");
    if (encoding=="latin1")
        options.encoding = Csv::Encoding::Latin1;
    else if (encoding=="cp1252")
        options.encoding = Csv::Encoding::Windows1252;
    else if (encoding!="utf8")
        return 400;
    auto d = text("delimiter");
    auto *tokens = field("nullTokens");
    if (count!=4 || !cJSON_IsBool(field("header")) || !cJSON_IsArray(tokens) ||
        cJSON_GetArraySize(tokens)>8 || (d!="auto" && d!="\t" &&
        (d.size()!=1 || d.front()<32 || d.front()>126 || d.front()=='"')))
        return 400;
    options.header = cJSON_IsTrue(field("header"));
    options.delimiter = d;
    for (auto *item=tokens->child; item; item=item->next)
    {
        if (!cJSON_IsString(item) || View(item->valuestring).size()>32)
            return 400;
        options.tokens.emplace_back(item->valuestring);
    }
    options.settings = json(data.get());
    return 0;
}

Reply dispatch(mg_http_message &request)
{
    if (int error = framing(request))
        return {error};
    std::string token;
    if (fnPassword.is_set())
    {
        auto cookie = header(request,"Cookie");
        if (cookie.empty() || cookie.size()>=2048)
            return {401};
        token = fnSession::cookie_value(std::string(cookie).c_str(),FN_SESSION_COOKIE);
        if (!fnPassword.check_session(token))
            return {401};
    }
    Command job;
    job.operation = view(request.uri).substr(prefix.size());
    if (job.operation!="status")
    {
        auto host = header(request,"Host");
        if (host.empty() || header(request,"Origin")!="http://"+std::string(host) ||
            header(request,"X-FujiNet-SQL")!="1")
            return {403};
        if (number(header(request,"Content-Length"))!=request.body.len)
            return {400};
        if (job.operation=="chunk")
        {
            auto offset = number(header(request,"X-FujiNet-Offset"));
            if (!offset)
                return {400};
            job.offset = *offset;
            job.data = view(request.body);
        }
        else if (int error = parse(job,view(request.body)))
            return {error};
    }
    static Transfer transfer;
    live = &transfer;
    return transfer.submit(std::move(job),token,std::string(header(request,"X-FujiNet-Upload")));
}

void respond(mg_connection *connection, const Reply &reply)
{
    mg_http_reply(connection,reply.status,"Content-Type: application/json\r\nCache-Control: no-store\r\n",
                  "%s",reply.body.c_str());
}
}

bool CsvTransfer::matches(const mg_http_message &request)
{
    return view(request.uri).starts_with(prefix);
}

void CsvTransfer::guard(mg_connection *connection, mg_http_message &request)
{
    // Do not accumulate pipelined preview responses behind a slow reader.
    if (int error = connection->send.len ? 429 : framing(request))
    {
        respond(connection,{error});
        connection->recv.len = 0;
        connection->is_draining = 1;
    }
}

void CsvTransfer::checkSession()
{
    if (live)
        live->checkSession();
}

void CsvTransfer::handle(mg_connection *connection, mg_http_message &request)
{
    try
    {
        respond(connection,dispatch(request));
    }
    catch (const std::exception &)
    {
        respond(connection,{503});
    }
}
#endif
