#include "common.hpp"
#include "kernel.hpp"
#include "timeline.hpp"
#include <algorithm>
#include <limits>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <getopt.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using std::string;
namespace fs = std::filesystem;
namespace {
constexpr const char* help = "flashdu " FLASHDU_VERSION R"(   Fast indexed disk usage for Linux
  flashdu [--db FILE] watch ROOT    index one filesystem, then follow changes
  flashdu [--db FILE] scan ROOT     create a point-in-time index and exit
  flashdu [--db FILE] status        show freshness, counters and coverage
  flashdu [--db FILE] [OPTIONS] [PATH ...]   read committed totals (default .)
  flashdu query [OPTIONS] [PATH ...]         explicit query form

  flashdu history [PATH] [--since 24h]      directory totals over time
  flashdu growth [PATH] [--since 24h]       changes by directory
  flashdu forecast [--since 7d]             filesystem space forecast
  flashdu duplicates [PATH] [--min-bytes N] read contents and hash candidates
  flashdu reclaim [PATH ...]                estimate hard-link-aware savings
  flashdu search WORDS... [--scope PATH]    rank names by concept and size
  flashdu metrics [PATH ...]                Prometheus text, paths opt-in
  flashdu report [--node ID]                one private path-free JSON report
  flashdu fleet [FILE ...] [--host ALIAS]   aggregate reports from files or SSH
  flashdu hive --repo ID --commit SHA FILE  convert a committed report to graph JSON
  flashdu kernel [PATH]                     probe Linux notification support

  -s, --summarize          one line per path
  -d, --max-depth N        descend at most N levels
  -a, --all                also list files and symlinks
  -h, --human-readable     use base-1024 units
  -b, --bytes              apparent bytes, excluding directory bodies
      --apparent-size      logical length instead of allocated space
  -B, --block-size N       units such as 1, K, 2MiB or GB (default 1024)
  -k, -m                   use KiB or MiB
  -x, --one-file-system    always on, symlinks never followed within a root
  -0, --null               terminate raw paths with NUL
      --top N              largest N immediate children, including files
      --json               byte counts and distinct item counts as JSON
      --db FILE            default $FLASHDU_DB or $XDG_CACHE_HOME/flashdu/index.db
      --batch-ms N         watch coalescing window (default 100, 1..60000)
      --rescan-sec N       reconciliation interval (default 3600, 0 disables timer)
      --since TIME         age in s, m, h, d or absolute Unix milliseconds
      --min-bytes N        filter by byte count
      --vectors FILE       local text word embeddings for semantic expansion
      --require-live       reject a non-ready local index
      --max-age N          fleet report freshness in seconds (default 120)
      --sample-idle        persist capacity samples even without changes
      --fanotify           add mount-level write hints if permitted
      --fanotify-fs        try one filesystem mark instead of per-directory watches
      --help, --version

Use a separate database for each root. watch runs in the foreground for systemd.
Send SIGHUP to watch to request a fresh walk. Offline queries warn on stderr.
)";
int number(const char* arg, int lo=1, int hi=2147483647) {
    int v;
    auto end = arg + std::strlen(arg);
    auto r = std::from_chars(arg,end,v);
    if (r.ec != std::errc() || r.ptr != end || v < lo || v > hi)
        throw std::runtime_error(string("invalid number: ") + arg);
    return v;
}
string env(const char* name) {
    const auto* value = std::getenv(name);
    return value ? value : "";
}
int64_t decimal(const std::string& value) {
    int64_t n=0;
    auto end=value.data()+value.size();
    auto parsed=std::from_chars(value.data(),end,n);
    if (parsed.ec!=std::errc() || parsed.ptr!=end || n<0)
        throw std::runtime_error("expected a nonnegative integer");
    return n;
}
int64_t block_size(const string& arg) {
    const auto end=arg.find_first_not_of("0123456789");
    int64_t n=end==0 ? 1 : decimal(arg.substr(0,end));
    if (!n || arg.empty()) throw std::runtime_error("invalid block size");
    if (end==string::npos) return n;
    auto unit=arg.substr(end);
    if (unit=="k") unit="K";
    if (unit=="kB") unit="KB";
    if (unit=="kiB") unit="KiB";
    auto power=string("KMGTPE").find(unit.front());
    const auto tail=unit.substr(1);
    if (power==string::npos || (tail!="" && tail!="B" && tail!="iB"))
        throw std::runtime_error("invalid block size suffix");
    auto base=tail=="B" ? 1000 : 1024;
    for (size_t i=0;i<=power;++i) {
        if (n>INT64_MAX/base) throw std::runtime_error("block size too large");
        n*=base;
    }
    return n;
}
int64_t since(string s) {
    if (s.empty()) throw std::runtime_error("missing time");
    auto i=string("smhd").find(s.back());
    if (i==string::npos) return decimal(s);
    s.pop_back();
    constexpr int64_t scales[]={1000,60000,3600000,86400000};
    auto n=decimal(s);
    auto now=now_ms();
    if (n==0 || n>now/scales[i]) throw std::runtime_error("invalid time interval");
    return now-n*scales[i];
}
Options parse(int argc, char** argv) {
    Options o;
    bool threshold_set=false;
    o.db = env("FLASHDU_DB");
    enum { OPT_DB=256, JSON, BATCH, RESCAN, APPARENT, TOP, HELP, VERSION, SINCE, MINBYTES, FAN, FAN_FS, NODE, HOST, REPO, COMMIT, MAXAGE, VECTORS, SCOPE, FRESH, SAMPLE_IDLE };
    static const option longs[] = {
        {"sample-idle",0,nullptr,SAMPLE_IDLE}, {"db",1,nullptr,OPT_DB}, {"json",0,nullptr,JSON},
        {"batch-ms",1,nullptr,BATCH}, {"rescan-sec",1,nullptr,RESCAN},
        {"apparent-size",0,nullptr,APPARENT}, {"top",1,nullptr,TOP},
        {"since",1,nullptr,SINCE}, {"min-bytes",1,nullptr,MINBYTES}, {"fanotify",0,nullptr,FAN},
        {"fanotify-fs",0,nullptr,FAN_FS},
        {"node",1,nullptr,NODE}, {"host",1,nullptr,HOST}, {"repo",1,nullptr,REPO},
        {"commit",1,nullptr,COMMIT}, {"max-age",1,nullptr,MAXAGE}, {"vectors",1,nullptr,VECTORS},
        {"scope",1,nullptr,SCOPE}, {"require-live",0,nullptr,FRESH},
        {"help",0,nullptr,HELP}, {"version",0,nullptr,VERSION},
        {"summarize",0,nullptr,'s'}, {"max-depth",1,nullptr,'d'},
        {"human-readable",0,nullptr,'h'}, {"all",0,nullptr,'a'},
        {"bytes",0,nullptr,'b'}, {"block-size",1,nullptr,'B'},
        {"one-file-system",0,nullptr,'x'}, {"null",0,nullptr,'0'}, {}
    };
    // Return non-options in order, including under POSIXLY_CORRECT.
    int c;
    while ((c=getopt_long(argc,argv,"-sd:ahbB:kmx0",longs,nullptr)) != -1) {
        switch (c) {
        case 1: o.paths.emplace_back(optarg); break;
        case OPT_DB: o.db = optarg; break;
        case JSON: o.json = true; break;
        case BATCH: o.batch_ms = number(optarg,1,60000); break;
        case RESCAN: o.rescan_sec = number(optarg,0); break;
        case APPARENT: o.apparent = true; break;
        case SINCE: o.since_ms=since(optarg); break;
        case MINBYTES: threshold_set=true; o.min_bytes=decimal(optarg); break;
        case SAMPLE_IDLE: o.sample_idle=true; break;
        case FAN: o.fanotify=true; break;
        case FAN_FS: o.fanotify_fs=true; break;
        case NODE: o.node=optarg; break;
        case HOST: o.hosts.emplace_back(optarg); break;
        case REPO: o.repo=optarg; break;
        case COMMIT: o.commit=optarg; break;
        case MAXAGE: o.max_age=number(optarg); break;
        case VECTORS: o.vectors=optarg; break;
        case SCOPE: o.scope=optarg; break;
        case FRESH: o.require_live=true; break;
        case TOP: o.top = number(optarg); break;
        case HELP: std::fputs(help,stdout); std::exit(0);
        case VERSION: std::puts("flashdu " FLASHDU_VERSION); std::exit(0);
        case 's': o.depth = 0; break;
        case 'd': o.depth = number(optarg,0); break;
        case 'a': o.all = true; break;
        case 'h': o.human = true; break;
        case 'b': o.apparent = true; o.block = 1; o.human = false; break;
        case 'B': o.block = block_size(optarg); o.human = false; break;
        case 'k': o.block = 1024; o.human = false; break;
        case 'm': o.block = 1024*1024; o.human = false; break;
        case '0': o.zero = true; break;
        case 'x': break;
        default: throw std::runtime_error("see flashdu --help");
        }
    }
    if (!o.paths.empty()) {
        string cmd = o.paths.front();
        static const std::vector<string> commands={
            "query","watch","scan","status","history","growth","forecast","duplicates","reclaim",
            "search","metrics","report","fleet","hive","kernel"};
        if (std::find(commands.begin(),commands.end(),cmd)!=commands.end()) {
            o.command = cmd;
            o.paths.erase(o.paths.begin());
        }
    }
    while (optind < argc) o.paths.emplace_back(argv[optind++]);
    if (o.command == "scan" || o.command == "watch") {
        if (o.paths.size()!=1 || o.paths[0].empty())
            throw std::runtime_error("provide one directory root");
        o.root = fs::canonical(o.paths[0]).native();
        if (!fs::is_directory(o.root)) throw std::runtime_error("root must be a directory");
    }
    if (o.command=="status" && !o.paths.empty()) throw std::runtime_error("status takes no paths");
    if (o.zero && o.json) throw std::runtime_error("choose either --json or -0");
    if (o.top && o.depth >= 0) throw std::runtime_error("--top conflicts with -s and -d");
    if (o.command=="search" && !threshold_set) o.min_bytes=0;
    if (o.sample_idle && o.command!="watch") throw std::runtime_error("--sample-idle requires watch");
    if (o.fanotify_fs && o.command!="watch") throw std::runtime_error("--fanotify-fs requires watch");
    if (o.fanotify && o.command!="watch") throw std::runtime_error("--fanotify requires watch");
    if (!o.hosts.empty() && o.command!="fleet") throw std::runtime_error("--host requires fleet");
    if (o.command=="fleet" || o.command=="hive" || o.command=="kernel") return o;
    if (o.db.empty()) {
        auto cache = env("XDG_CACHE_HOME");
        if (cache.empty()) {
            auto home = env("HOME");
            if (home.empty()) throw std::runtime_error("use --db FILE when HOME is unset");
            cache = home + "/.cache";
        }
        o.db = cache + "/flashdu/index.db";
    }
    return o;
}

void init(DB& db, const Options& o) {
    // Reject unrelated DBs before selecting WAL or changing any tables.
    {
        Stmt id(db, "PRAGMA application_id");
        id.step();
        if (!id.num(0)) {
            if (Stmt(db,"SELECT 1 FROM sqlite_master LIMIT 1").step())
                throw std::runtime_error("refusing to reuse a non-flashdu database");
        } else {
            if (id.num(0) != 1178883377) throw std::runtime_error("wrong application_id");
            Stmt version(db,"PRAGMA user_version");
            version.step();
            if (version.num(0) < 1 || version.num(0) > 3) throw std::runtime_error("unsupported schema version");
            if (db.get("root") != o.root) throw std::runtime_error("this DB belongs to another root, use --db FILE");
        }
    }
    db.exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA cache_size=-32768;"
            "PRAGMA temp_store=MEMORY; PRAGMA journal_size_limit=16777216; BEGIN IMMEDIATE;"
            "PRAGMA application_id=1178883377;"
            "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY,v TEXT NOT NULL) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS nodes("
            "id INTEGER PRIMARY KEY, parent INTEGER NOT NULL, name TEXT NOT NULL, kind INTEGER NOT NULL,"
            "dev INTEGER NOT NULL, ino INTEGER NOT NULL, own_alloc INTEGER NOT NULL, own_size INTEGER NOT NULL,"
            "alloc INTEGER NOT NULL, size INTEGER NOT NULL, items INTEGER NOT NULL, UNIQUE(parent,name));"
            "CREATE INDEX IF NOT EXISTS dirs ON nodes(parent,name) WHERE kind=1;");
    {
        Stmt version(db,"PRAGMA user_version");
        version.step();
        bool migrate=version.num(0)<3;
        version.reset();
        if (migrate) db.exec("DROP INDEX IF EXISTS by_inode");
    }
    db.exec("CREATE INDEX IF NOT EXISTS by_inode ON nodes(dev,ino) WHERE kind<>1;"
            "PRAGMA user_version=3;");
    db.put("root",o.root);
    timeline_schema(db);
    db.exec("COMMIT");
}
} // namespace

int main(int argc, char** argv) {
    try {
        umask(0077);
        auto opt = parse(argc,argv);
        if (opt.command=="kernel") return kernel_command(opt);
        if (opt.command=="fleet" || opt.command=="hive") return fleet(opt);
        if (opt.command!="scan" && opt.command!="watch") {
            auto path = fs::absolute(opt.db);
            opt.db=(fs::canonical(path.parent_path()) / path.filename()).native();
            DB db(opt.db,true);
            db.exec("BEGIN");
            if (opt.command=="status" && !opt.require_live) return status(db,opt);
            if (opt.require_live && state_of(db)!="ready")
                throw std::runtime_error("live index required, check flashdu status");
            if (opt.command=="status") return status(db,opt);
            if (opt.command=="query") return query(db,opt);
            if (opt.command=="report" || opt.command=="metrics") return observe(db,opt);
            if (db.get("generation").empty()) throw std::runtime_error("no completed index");
            if (opt.command=="search") return search(db,opt);
            if (opt.command=="duplicates" || opt.command=="reclaim") return storage(db,opt);
            return timeline(db,opt);
        }
        auto path = fs::absolute(opt.db);
        fs::create_directories(path.parent_path());
        opt.db = (fs::canonical(path.parent_path()) / path.filename()).native();
        int lock = open(opt.db.c_str(), O_RDWR | O_CLOEXEC | O_CREAT | O_NOFOLLOW | O_NONBLOCK,0600);
        if (lock<0) throw std::runtime_error("open DB: " + string(std::strerror(errno)));
        struct stat st{};
        if (fstat(lock,&st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()
            || st.st_nlink != 1 || (st.st_mode & 0077))
            throw std::runtime_error("DB must be an owned private regular file (0600, no hard links)");
        if (flock(lock,LOCK_EX|LOCK_NB)) throw std::runtime_error("another writer has this DB locked");
        DB db(opt.db,false);
        db.writer=lock;
        init(db,opt);
        return index_fs(db,opt); // flock held until process exit, including DB close
    } catch (const std::exception& e) {
        std::fprintf(stderr,"flashdu: %s\n",e.what());
        return 1;
    }
}
