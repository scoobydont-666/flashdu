#include "common.hpp"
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
constexpr const char* help = R"(flashdu 1.0.0   Fast indexed disk usage for Linux
  flashdu [--db FILE] watch ROOT    index one filesystem, then follow changes
  flashdu [--db FILE] scan ROOT     create a point-in-time index and exit
  flashdu [--db FILE] status        show freshness, counters and coverage
  flashdu [--db FILE] [OPTIONS] [PATH ...]   read committed totals (default .)
  flashdu query [OPTIONS] [PATH ...]         explicit query form

  -s, --summarize          one line per path
  -d, --max-depth N        descend at most N levels
  -a, --all                also list files and symlinks
  -h, --human-readable     use base-1024 units
  -b, --bytes              apparent bytes, excluding directory bodies
      --apparent-size      logical length instead of allocated space
  -B, --block-size N       bytes per unit (default 1024)
  -k, -m                   use KiB or MiB
  -x, --one-file-system    always on, symlinks never followed within a root
  -0, --null               terminate raw paths with NUL
  -q, --quiet              suppress advisory cached/snapshot notices on stderr
      --top N              largest N immediate children, including files
      --json               byte counts and distinct item counts as JSON
      --db FILE            default $FLASHDU_DB or $XDG_CACHE_HOME/flashdu/index.db
      --batch-ms N         watch coalescing window (default 100, 1..60000)
      --rescan-sec N       reconciliation interval (default 3600, 0 disables timer)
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
Options parse(int argc, char** argv) {
    Options o;
    o.db = env("FLASHDU_DB");
    enum { OPT_DB=256, JSON, BATCH, RESCAN, APPARENT, TOP, HELP, VERSION };
    static const option longs[] = {
        {"db",1,nullptr,OPT_DB}, {"json",0,nullptr,JSON},
        {"batch-ms",1,nullptr,BATCH}, {"rescan-sec",1,nullptr,RESCAN},
        {"apparent-size",0,nullptr,APPARENT}, {"top",1,nullptr,TOP},
        {"help",0,nullptr,HELP}, {"version",0,nullptr,VERSION},
        {"summarize",0,nullptr,'s'}, {"max-depth",1,nullptr,'d'},
        {"human-readable",0,nullptr,'h'}, {"all",0,nullptr,'a'},
        {"bytes",0,nullptr,'b'}, {"block-size",1,nullptr,'B'},
        {"one-file-system",0,nullptr,'x'}, {"null",0,nullptr,'0'},
        {"quiet",0,nullptr,'q'}, {}
    };
    // Return non-options in order, including under POSIXLY_CORRECT.
    int c;
    while ((c=getopt_long(argc,argv,"-sd:ahbB:kmx0q",longs,nullptr)) != -1) {
        switch (c) {
        case 1: o.paths.emplace_back(optarg); break;
        case OPT_DB: o.db = optarg; break;
        case JSON: o.json = true; break;
        case BATCH: o.batch_ms = number(optarg,1,60000); break;
        case RESCAN: o.rescan_sec = number(optarg,0); break;
        case APPARENT: o.apparent = true; break;
        case TOP: o.top = number(optarg); break;
        case HELP: std::fputs(help,stdout); std::exit(0);
        case VERSION: std::puts("flashdu 1.0.0"); std::exit(0);
        case 's': o.depth = 0; break;
        case 'd': o.depth = number(optarg,0); break;
        case 'a': o.all = true; break;
        case 'h': o.human = true; break;
        case 'b': o.apparent = true; o.block = 1; o.human = false; break;
        case 'B': o.block = number(optarg); o.human = false; break;
        case 'k': o.block = 1024; o.human = false; break;
        case 'm': o.block = 1024*1024; o.human = false; break;
        case '0': o.zero = true; break;
        case 'q': o.quiet = true; break;
        case 'x': break;
        default: throw std::runtime_error("see flashdu --help");
        }
    }
    if (!o.paths.empty()) {
        string cmd = o.paths.front();
        if (cmd=="query" || cmd=="watch" || cmd=="scan" || cmd=="status") {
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
            if (version.num(0) != 1) throw std::runtime_error("unsupported schema version");
            if (db.get("root") != o.root) throw std::runtime_error("this DB belongs to another root, use --db FILE");
        }
    }
    db.exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA cache_size=-32768;"
            "PRAGMA temp_store=MEMORY; PRAGMA journal_size_limit=16777216; BEGIN IMMEDIATE;"
            "PRAGMA application_id=1178883377; PRAGMA user_version=1;"
            "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY,v TEXT NOT NULL) WITHOUT ROWID;"
            "CREATE TABLE IF NOT EXISTS nodes("
            "id INTEGER PRIMARY KEY, parent INTEGER NOT NULL, name TEXT NOT NULL, kind INTEGER NOT NULL,"
            "dev INTEGER NOT NULL, ino INTEGER NOT NULL, own_alloc INTEGER NOT NULL, own_size INTEGER NOT NULL,"
            "alloc INTEGER NOT NULL, size INTEGER NOT NULL, items INTEGER NOT NULL, UNIQUE(parent,name));"
            "CREATE INDEX IF NOT EXISTS dirs ON nodes(parent,name) WHERE kind=1;"
            "CREATE INDEX IF NOT EXISTS by_inode ON nodes(ino) WHERE kind<>1;");
    db.put("root",o.root);
    db.exec("COMMIT");
}
} // namespace

int main(int argc, char** argv) {
    try {
        umask(0077);
        auto opt = parse(argc,argv);
        if (opt.command == "query" || opt.command == "status") {
            auto path = fs::absolute(opt.db);
            opt.db=(fs::canonical(path.parent_path()) / path.filename()).native();
            DB db(opt.db,true);
            db.exec("BEGIN");
            return opt.command=="query" ? query(db,opt) : status(db,opt);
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
        init(db,opt);
        return index_fs(db,opt); // flock held until process exit, including DB close
    } catch (const std::exception& e) {
        std::fprintf(stderr,"flashdu: %s\n",e.what());
        return 1;
    }
}
