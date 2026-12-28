#include "common.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fcntl.h>
#include <linux/openat2.h>
#include <memory>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
using std::string;
using std::to_string;
using I = int64_t;
using Stat = struct stat;

struct Fd {
    int fd;
    explicit Fd(int n) : fd(n) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (fd >= 0) close(fd); }
};

string hex(const unsigned char* bytes, size_t n) {
    constexpr char digits[] = "0123456789abcdef";
    string result;
    result.reserve(n*2);
    for (size_t i=0; i<n; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}

void emit(const string& text) {
    if (std::fwrite(text.data(),1,text.size(),stdout) != text.size())
        throw std::runtime_error("cannot write report");
}

I checked(I a, I b) {
    I sum;
    if (__builtin_add_overflow(a,b,&sum)) throw std::overflow_error("byte count overflow");
    return sum;
}

struct File {
    I dev=0, ino=0, bytes=0, alloc=0, links=0;
    I msec=0, mnsec=0, csec=0, cnsec=0;
    string rel;
    bool same_id(const File& f) const { return dev == f.dev && ino == f.ino; }
    bool same_version(const File& f) const {
        return same_id(f) && bytes == f.bytes && alloc == f.alloc && links == f.links &&
               msec == f.msec && mnsec == f.mnsec && csec == f.csec && cnsec == f.cnsec;
    }
    string id() const { return to_string(uint64_t(dev)) + ":" + to_string(uint64_t(ino)); }
    bool inspect(int fd, bool* special=nullptr) {
        Stat st{};
        if (fd<0 || fstat(fd,&st) || !st.st_nlink || I(st.st_dev)!=dev || I(st.st_ino)!=ino)
            return false;
        if (!S_ISREG(st.st_mode)) {
            if (special) *special=!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode);
            return false;
        }
        if (st.st_size!=bytes || st.st_blocks<0 || __builtin_mul_overflow(st.st_blocks,512,&alloc))
            return false;
        links=I(st.st_nlink);
        msec=st.st_mtim.tv_sec; mnsec=st.st_mtim.tv_nsec;
        csec=st.st_ctim.tv_sec; cnsec=st.st_ctim.tv_nsec;
        return true;
    }
};

int open_path(int dir, const string& name) {
    if (name.empty() || name.find('\0')!=string::npos) return -1;
    struct open_how how{};
    how.flags = O_PATH | O_CLOEXEC;
    how.resolve = RESOLVE_NO_SYMLINKS;
    if (dir!=AT_FDCWD) how.resolve |= RESOLVE_BENEATH | RESOLVE_NO_XDEV;
    else how.flags |= O_DIRECTORY;
    return int(syscall(SYS_openat2,dir,name.c_str(),&how,sizeof how));
}

struct Scope {
    string root;
    Fd dir;
    I dev, ino;
    explicit Scope(DB& db) : root(db.get("root")), dir(open_path(AT_FDCWD,root)) {
        if (dir.fd<0 && errno==ENOSYS)
            throw std::runtime_error("storage reports require Linux openat2");
        Stmt row(db,"SELECT dev,ino FROM nodes WHERE id=1 AND kind=1");
        if (root.empty() || root.front()!='/' || !row.step())
            throw std::runtime_error("no indexed root");
        dev=row.num(0); ino=row.num(1);
        if (!matches(dir.fd)) throw std::runtime_error("indexed root changed or cannot be opened safely");
    }
    bool matches(int fd) const {
        Stat st{};
        return fd>=0 && !fstat(fd,&st) && dev==I(st.st_dev) && ino==I(st.st_ino);
    }
    bool current(const File& file) const {
        Fd path(open_path(dir.fd,file.rel));
        File now=file;
        return now.inspect(path.fd) && file.same_version(now);
    }
    string path(const File& f) const { return root=="/" ? root+f.rel : root+'/'+f.rel; }
};

// Materialize one snapshot in temporary, spillable tables. Release main's
// snapshot before reading contents so a long hash job cannot pin the WAL.
void select_names(DB& db, const Options& opt, const Scope& scope) {
    db.exec("PRAGMA temp_store=FILE; PRAGMA temp.cache_size=-2048;"
            "CREATE TEMP TABLE selected(id INTEGER PRIMARY KEY,dev INTEGER,ino INTEGER,"
            "bytes INTEGER,rel TEXT NOT NULL)");
    I floor=opt.command=="duplicates" ? opt.min_bytes : 0;
    Stmt child(db,"SELECT id,kind FROM nodes WHERE parent=?1 AND name=?2");
    Stmt file(db,"INSERT OR IGNORE INTO selected SELECT id,dev,ino,own_size,?2 FROM nodes "
                 "WHERE id=?1 AND kind=0 AND own_size>=?3");
    Stmt tree(db,
        "WITH RECURSIVE dirs(id,prefix) AS (SELECT ?1,?2 UNION ALL "
        "SELECT n.id,d.prefix||n.name||'/' FROM dirs d JOIN nodes n ON n.parent=d.id WHERE n.kind=1) "
        "INSERT OR IGNORE INTO selected SELECT n.id,n.dev,n.ino,n.own_size,d.prefix||n.name "
        "FROM dirs d JOIN nodes n ON n.parent=d.id WHERE n.kind=0 AND n.own_size>=?3");
    auto take = [&](const string& input) {
        auto path=std::filesystem::absolute(input).lexically_normal();
        if (path!=path.root_path() && path.filename().empty()) path=path.parent_path();
        const string prefix=scope.root=="/" ? "/" : scope.root+'/';
        string rel;
        if (path.native()!=scope.root) {
            if (path.native().compare(0,prefix.size(),prefix))
                throw std::runtime_error("outside indexed root: " + json_string(input));
            rel=path.native().substr(prefix.size());
        }
        I id=1, kind=1;
        for (const auto& part:std::filesystem::path(rel)) {
            child.bind(1,id).bind(2,part.native());
            if (!child.step()) throw std::runtime_error("path not indexed: " + json_string(input));
            id=child.num(0); kind=child.num(1);
            child.reset();
        }
        if (kind==2) throw std::runtime_error("symlink selection refused: " + json_string(input));
        if (kind==1 && !rel.empty()) rel+='/';
        (kind==1 ? tree : file).bind(1,id).bind(2,rel).bind(3,floor).run();
    };
    if (opt.paths.empty()) take(scope.root);
    else for (const auto& path:opt.paths) take(path);
    db.exec("COMMIT");
}

struct Hasher {
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx{EVP_MD_CTX_new(),EVP_MD_CTX_free};
    std::array<unsigned char,256*1024> buffer;
    string digest(const Scope& scope,File& f,bool& special) {
        // First pin the exact inode using O_PATH. Only reopen a verified
        // regular file for reading, never a path that might now be a device.
        Fd handle(open_path(scope.dir.fd,f.rel));
        if (!f.inspect(handle.fd,&special)) return {};
        string name="/proc/self/fd/"+to_string(handle.fd);
        constexpr int flags=O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOCTTY;
        int fd=open(name.c_str(),flags|O_NOATIME);
        if (fd<0 && (errno==EPERM || errno==EINVAL)) fd=open(name.c_str(),flags);
        Fd data(fd);
        if (fd<0) return {};
        if (!ctx || EVP_DigestInit_ex(ctx.get(),EVP_sha256(),nullptr)!=1)
            throw std::runtime_error("cannot initialize SHA-256");
        for (I left=f.bytes;left>0;) {
            ssize_t n=read(fd,buffer.data(),std::min<size_t>(buffer.size(),size_t(left)));
            if (n<0 && errno==EINTR) continue;
            if (n<=0) return {};
            if (EVP_DigestUpdate(ctx.get(),buffer.data(),size_t(n))!=1)
                throw std::runtime_error("cannot update SHA-256");
            left-=n;
        }
        File after=f;
        if (!after.inspect(fd) || !f.same_version(after) || !scope.current(f)) return {};
        unsigned char result[EVP_MAX_MD_SIZE];
        unsigned int len=0;
        if (EVP_DigestFinal_ex(ctx.get(),result,&len)!=1 || len!=32)
            throw std::runtime_error("cannot finalize SHA-256");
        return hex(result,len);
    }
};

string describe(const File& f,const Scope& scope,bool json,I selected=0) {
    if (!json) {
        string detail=selected ? " ("+to_string(selected)+"/"+to_string(f.links)+" links)" : "";
        return "  "+to_string(f.alloc)+" allocated  "+f.id()+detail+"  "+json_string(scope.path(f))+"\n";
    }
    return "{\"path\":"+json_path_value(scope.path(f))+",\"file_id\":\""+f.id()+
           "\",\"links\":"+to_string(f.links)+",\"allocated\":"+to_string(f.alloc)+
           (selected ? ",\"selected_links\":"+to_string(selected) : "")+"}";
}

I duplicates(DB& db, const Scope& scope, bool json) {
    db.exec("CREATE INDEX temp.selected_size ON selected(bytes DESC,dev,ino,rel);"
            "CREATE TEMP TABLE fingerprints(bytes INTEGER,digest TEXT,dev INTEGER,ino INTEGER,"
            "rel TEXT,alloc INTEGER,links INTEGER,ms INTEGER,mn INTEGER,cs INTEGER,cn INTEGER); BEGIN");
    // Either half of the identity differs iff the size bucket contains
    // more than one inode. This avoids building another DISTINCT set.
    Stmt candidates(db,
        "SELECT dev,ino,bytes,rel FROM selected WHERE bytes IN ("
        "SELECT bytes FROM selected GROUP BY bytes HAVING MIN(ino)<>MAX(ino) OR MIN(dev)<>MAX(dev)) "
        "ORDER BY bytes DESC,dev,ino,rel");
    Stmt save(db,"INSERT INTO fingerprints VALUES(?,?,?,?,?,?,?,?,?,?,?)");
    Hasher hasher;
    I hashed=0,skipped=0;
    File prev;
    bool seen=false,done=false;
    while (candidates.step()) {
        File f;
        f.dev=candidates.num(0); f.ino=candidates.num(1); f.bytes=candidates.num(2);
        if (!seen || !prev.same_id(f) || prev.bytes!=f.bytes) {
            if (seen && !done) ++skipped;
            prev=f; done=false; seen=true;
        }
        if (done) continue;
        f.rel=candidates.str(3);
        bool special=false;
        auto digest=hasher.digest(scope,f,special);
        if (special) { done=true; continue; }
        if (digest.empty()) continue; // Try a different selected alias, if present.
        save.bind(1,f.bytes).bind(2,digest).bind(3,f.dev).bind(4,f.ino).bind(5,f.rel)
            .bind(6,f.alloc).bind(7,f.links).bind(8,f.msec).bind(9,f.mnsec)
            .bind(10,f.csec).bind(11,f.cnsec).run();
        done=true;
        ++hashed;
    }
    if (seen && !done) ++skipped;
    db.exec("COMMIT; CREATE INDEX temp.matches ON fingerprints(bytes DESC,digest,rel)");
    Stmt matches(db,
        "SELECT f.bytes,f.digest,f.dev,f.ino,f.rel,f.alloc,f.links,f.ms,f.mn,f.cs,f.cn FROM fingerprints f "
        "JOIN (SELECT bytes,digest FROM fingerprints GROUP BY bytes,digest HAVING COUNT(*)>1) m "
        "USING(bytes,digest) ORDER BY f.bytes DESC,f.digest,f.rel");
    I groups=0,copies=0,redundant=0;
    File first;
    string current;
    auto finish=[&] {
        if (copies>=2 && json) emit("],\"copies\":"+to_string(copies)+"}");
        copies=0;
    };
    if (json) emit(",\"groups\":[");
    while (matches.step()) {
        File f;
        f.bytes=matches.num(0); f.dev=matches.num(2); f.ino=matches.num(3); f.rel=matches.str(4);
        f.alloc=matches.num(5); f.links=matches.num(6);
        f.msec=matches.num(7); f.mnsec=matches.num(8); f.csec=matches.num(9); f.cnsec=matches.num(10);
        auto digest=matches.str(1);
        if (digest!=current || first.bytes!=f.bytes) { finish(); current=digest; }
        if (!scope.current(f)) { ++skipped; continue; }
        if (!copies) { first=f; copies=1; continue; }
        if (copies==1) {
            if (json) emit(string(groups ? "," : "")+"{\"size\":"+to_string(f.bytes)+
                           ",\"sha256\":\""+current+"\",\"files\":[");
            else emit(to_string(f.bytes)+" bytes each  SHA-256 "+current+"\n");
            emit(describe(first,scope,json));
            ++groups;
        }
        if (json) emit(",");
        emit(describe(f,scope,json));
        redundant=checked(redundant,f.bytes);
        ++copies;
    }
    finish();
    if (json) emit("],\"group_count\":"+to_string(groups)+",\"hashed_files\":"+to_string(hashed)+
                   ",\"redundant_apparent_bytes\":"+to_string(redundant));
    else emit(to_string(groups)+" groups, "+to_string(hashed)+" files hashed, "+
              to_string(redundant)+" redundant apparent bytes\n");
    return skipped;
}

I reclaim(DB& db, const Scope& scope, const Options& opt) {
    const bool json=opt.json;
    db.exec("CREATE INDEX temp.selected_inode ON selected(dev,ino,rel)");
    Stmt names(db,"SELECT dev,ino,bytes,rel FROM selected ORDER BY dev,ino,rel");
    I files=0,shared=0,allocated=0,retained=0,links=0,extra=0,skipped=0;
    I count=0;
    File first;
    bool bad=false;
    auto finish=[&] {
        if (!count) return;
        if (bad || count>first.links || (count>1 && !scope.current(first))) { ++skipped; return; }
        if (opt.all) {
            if (files && json) emit(",");
            emit(describe(first,scope,json,count));
        }
        ++files;
        links=checked(links,count);
        allocated=checked(allocated,first.alloc);
        if (count<first.links) {
            ++shared;
            retained=checked(retained,first.alloc);
            extra=checked(extra,first.links-count);
        }
    };
    if (json && opt.all) emit(",\"details\":[");
    while (names.step()) {
        File f;
        f.dev=names.num(0); f.ino=names.num(1); f.bytes=names.num(2); f.rel=names.str(3);
        if (count && !first.same_id(f)) { finish(); count=0; bad=false; }
        Fd path(open_path(scope.dir.fd,f.rel));
        bool special=false;
        if (!f.inspect(path.fd,&special)) {
            if (special) continue;
            bad=true;
        }
        if (!count) first=f;
        else if (!first.same_version(f)) bad=true;
        ++count;
    }
    finish();
    if (json) {
        if (opt.all) emit("]");
        emit(",\"files\":"+to_string(files)+",\"names\":"+to_string(links)+
             ",\"allocated_bytes\":"+to_string(allocated)+",\"shared_bytes\":"+to_string(retained)+
             ",\"reclaimable_bytes\":"+to_string(allocated-retained)+",\"shared_files\":"+to_string(shared)+
             ",\"outside_links\":"+to_string(extra));
    } else emit(to_string(files)+" regular files, "+to_string(links)+" selected names\n"+
                to_string(allocated)+" allocated bytes, "+to_string(retained)+" shared bytes\n"+
                to_string(allocated-retained)+" estimated reclaimable bytes (hard-link accounting only)\n");
    return skipped;
}
} // namespace

int storage(DB& db, const Options& opt) {
    auto generation=db.get("generation"), state=state_of(db), errors=db.get("errors");
    if (generation.empty() || std::stoll(generation)<=0) throw std::runtime_error("no completed index");
    Scope scope(db);
    select_names(db,opt,scope);
    if (state!="ready")
        std::fprintf(stderr,"flashdu: using indexed names from %s, checking live files\n",json_string(state).c_str());
    if (opt.json) emit("{\"command\":"+json_string(opt.command)+",\"index_state\":"+json_string(state)+
                       ",\"generation\":"+to_string(std::stoll(generation)));
    I skipped=opt.command=="duplicates" ? duplicates(db,scope,opt.json) : reclaim(db,scope,opt);
    Fd current(open_path(AT_FDCWD,scope.root));
    bool complete=scope.matches(current.fd) && skipped==0 && (errors.empty() || errors=="0") &&
                  (state=="snapshot" || state=="ready" || state=="stopped");
    if (opt.json) emit(",\"skipped\":"+to_string(skipped)+",\"complete\":"+(complete ? "true" : "false")+"}\n");
    if (std::fflush(stdout)) throw std::runtime_error("cannot flush report");
    if (!complete)
        std::fprintf(stderr,"flashdu: incomplete report (%lld identities skipped), check status and rescan\n",
                     static_cast<long long>(skipped));
    return complete ? 0 : 2;
}
