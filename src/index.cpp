#include "common.hpp"
#include "timeline.hpp"
#include "kernel.hpp"
#include "fs_events.hpp"
#include "live.hpp"
#include "service.hpp"
#include "sqlite_api.hpp"
#include <climits>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <map>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace {
using std::string;
using std::to_string;
using std::vector;
using ID = int64_t;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Stat = struct stat;
using IdSet = std::unordered_set<ID>;
using Changes = std::unordered_map<ID,std::unordered_map<string,uint32_t>>;

volatile sig_atomic_t stopping = 0;
volatile sig_atomic_t reload_index = 0;
void handle_signal(int sig) {
    if (sig==SIGHUP) reload_index = 1;
    else stopping = 1;
}
struct Interrupted {};
struct Retry { string reason; bool loss=false; };
[[noreturn]] void system_error(const string& context) {
    throw std::runtime_error(context + ": " + std::strerror(errno));
}
struct Fd {
    int fd;
    explicit Fd(int f=-1) : fd(f) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }
    void reset(int f=-1) { if (fd>=0) close(fd); fd=f; }
    int release() { int f=fd; fd=-1; return f; }
};

struct Usage {
    ID alloc=0, size=0, items=0;
    Usage operator-() const { return {-alloc,-size,-items}; }
    Usage& operator+=(Usage x) {
        if (__builtin_add_overflow(alloc,x.alloc,&alloc) ||
            __builtin_add_overflow(size,x.size,&size) ||
            __builtin_add_overflow(items,x.items,&items))
            throw std::overflow_error("usage exceeds signed 64-bit range");
        return *this;
    }
};
Usage measure(const Stat& st) {
    return {st.st_blocks*512, (S_ISREG(st.st_mode)||S_ISLNK(st.st_mode)) ? st.st_size : 0, 1};
}
int kind(const Stat& st) {
    return S_ISDIR(st.st_mode) ? 1 : S_ISLNK(st.st_mode) ? 2 : 0;
}
struct Directory {
    ID parent;
    string name;
    dev_t dev;
    ino_t ino;
    Usage own, total;
    int wd=-1;
    size_t slot=SIZE_MAX;
    // Shared inodes currently covered by this directory subtree (O(affected) moves/deletes).
    InodeSet shared_inos;
};
struct Entry {
    ID id=0, type=0;
    dev_t dev=0;
    ino_t ino=0;
    Usage own;
    InodeKey key() const { return {dev,ino}; }
};
struct Group {
    Usage own;
    // Number of names immediately in each parent and below each ancestor.
    std::unordered_map<ID,ID> parents, covered;
    ID names=0;
};
constexpr int OPEN_DIR = O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC;
constexpr uint32_t MASK = IN_CREATE|IN_DELETE|IN_MOVED_FROM|IN_MOVED_TO|IN_ATTRIB|
    IN_MODIFY|IN_CLOSE_WRITE|IN_DELETE_SELF|IN_MOVE_SELF|IN_ONLYDIR|IN_EXCL_UNLINK;

#include "live_store.hpp"

class Index {
    DB& db;
    const Options& opt;
    const bool live;
    Stmt insert, update, fetch, erase, peers, refresh, children, clear, relink;
    Fd root, notify;
    FanJournal fan;
    FilesystemEvents fs_events;
    LiveStore cache;
    Service service;
    bool checkpoint_pending=false;
    Stat base{}, db_dir{};
    MountBoundary boundary;
    string db_name;
    std::unordered_map<ID,Directory> dirs;
    std::unordered_map<InodeKey,ID,InodeHash> by_ino;
    std::unordered_map<int,ID> watches;
    // Only multiply represented files need a persistent in-memory alias list.
    std::unordered_map<InodeKey,Group,InodeHash> shared;
    IdSet dirty, ignored;
    InodeSet recheck;
    Changes pending;
    // Keep one timer per inode, shared by all hard links. Ordered deadlines
    // avoid scanning the entire queue on each event loop iteration.
    struct Check { InodeKey key; bool final; };
    using Timers = std::multimap<Clock::time_point,Check>;
    Timers timers;
    std::unordered_map<InodeKey,Timers::iterator,InodeHash> scheduled;
    ID move_count=0, move_total_ns=0, last_move_ns=0, allocation_checks=0;
    ID next_id=0, entries=0, errors=0, skipped=0, overflows=0, events=0;
    ID generation=0, scan_ms=0;
    bool rebuilding=false, exhausted=false;
    string problem;
    Clock::time_point last_scan, last_pulse;
public:
    Index(DB& database, const Options& options)
        : db(database), opt(options), live(opt.command=="watch"),
          insert(db,"INSERT INTO nodes(id,parent,name,kind,dev,ino,own_alloc,own_size,alloc,size,items)"
                    " VALUES(?8,?1,?2,?3,?4,?5,?6,?7,?6,?7,1)"),
          update(db,"UPDATE nodes SET own_alloc=?,alloc=?,size=?,items=? WHERE id=?"),
          fetch(db,"SELECT id,kind,dev,ino,own_alloc,own_size FROM nodes WHERE parent=? AND name=?"),
          erase(db,"DELETE FROM nodes WHERE id=?"),
          peers(db,"SELECT parent,own_alloc,own_size FROM nodes WHERE dev=? AND ino=? AND kind<>1"),
          refresh(db,"UPDATE nodes SET alloc=?1,own_alloc=?1,size=?2,own_size=?2 WHERE dev=?3 AND ino=?4 AND kind<>1"),
          children(db,"SELECT id FROM nodes WHERE parent=? AND kind=1"),
          clear(db,"DELETE FROM nodes WHERE parent=?"),
          relink(db,"UPDATE nodes SET parent=?,name=? WHERE id=?") {
        const auto slash=opt.db.rfind('/');
        db_name=opt.db.substr(slash+1);
        if (stat(opt.db.substr(0,std::max<size_t>(1,slash)).c_str(),&db_dir)) system_error("database directory");
        auto old=db.get("generation");
        generation=old.empty() ? 0 : std::stoll(old);
    }
    int run();
private:
    bool internal(ID dir, const string& name) const {
        const auto& d=dirs.at(dir);
        if (d.dev!=db_dir.st_dev || d.ino!=db_dir.st_ino) return false;
        return name==db_name || name==db_name+"-wal" || name==db_name+"-shm" || name==db_name+"-journal" || name==db_name+"-live";
    }
    void issue(const string& what, int err) {
        ++errors;
        if (problem.empty()) {
            problem=what + ": " + std::strerror(err);
            std::fprintf(stderr,"flashdu: incomplete coverage: %s\n",problem.c_str());
        }
    }
    bool same_mount(int fd, const char* name, const Stat& st) {
        if (boundary.contains(fd,name,st)) return true;
        if (!errno) ++skipped;
        else if (errno!=ENOENT) issue("check mount ID",errno);
        return false;
    }
    // Filesystems can release speculative post-EOF blocks after close
    // without sending another event. Only a real observation can arm a
    // new pair of checks. A permanently preallocated file must go idle.
    void verify_allocation(const Stat& st, bool deferred=false) {
        if (!live || !S_ISREG(st.st_mode)) return;
        const bool excess=st.st_blocks > st.st_size/512 + 128;
        if (!excess && scheduled.empty()) return;
        InodeKey key{st.st_dev,st.st_ino};
        if (excess && deferred) return;
        auto it=scheduled.find(key);
        if (it!=scheduled.end()) {
            timers.erase(it->second);
            scheduled.erase(it);
        }
        if (excess) scheduled.emplace(key,timers.emplace(Clock::now()+250ms,Check{key,false}));
    }
    void adjust(ID id, Usage delta) {
        while (id) {
            auto& d=dirs.at(id);
            d.total+=delta;
            dirty.insert(id);
            id=d.parent;
        }
    }
    void apply(const Group& g, Usage delta) {
        for (auto pair:g.covered) {
            dirs.at(pair.first).total+=delta;
            dirty.insert(pair.first);
        }
    }
    void cover(InodeKey key, Group& g, ID parent, ID count, bool charge) {
        for (ID id=parent;id;id=dirs.at(id).parent) {
            auto& refs=g.covered[id];
            if (!refs) {
                dirs.at(id).shared_inos.insert(key);
                if (charge) {
                    dirs.at(id).total+=g.own;
                    dirty.insert(id);
                }
            }
            refs+=count;
        }
    }
    void sync_dir(ID id, const Stat& st) {
        auto& d=dirs.at(id);
        auto own=measure(st);
        if (own.alloc!=d.own.alloc) {
            adjust(id,{own.alloc-d.own.alloc,0,0});
            d.own=own;
        }
    }
    Entry get(ID parent, const string& name) {
        fetch.bind(1,parent).bind(2,name);
        Entry row;
        if (fetch.step())
            row={fetch.num(0),fetch.num(1),static_cast<dev_t>(fetch.num(2)),
                 static_cast<ino_t>(fetch.num(3)),{fetch.num(4),fetch.num(5),1}};
        fetch.reset();
        return row;
    }
    ID add(ID parent, const string& name, const Stat& st) {
        auto u=measure(st);
        insert.bind(1,parent).bind(2,name).bind(3,kind(st)).bind(4,static_cast<ID>(st.st_dev))
              .bind(5,static_cast<ID>(st.st_ino)).bind(6,u.alloc).bind(7,u.size).bind(8,++next_id).run();
        return db.rowid();
    }
    void add_file(ID parent, const string& name, const Stat& st);
    void remove_file(ID parent, const Entry& row);
    void change_dir(ID id, ID target=0, const string& name={});
    void walk(int fd, ID parent, const string& name);
    void listen(ID id, int fd);
    void drain();
    void checkpoint() {
        // A WAL reader may pin the previous generation. Do not wait for it
        // or retry forever after catch-up. Reclaim space once readers leave.
        sqlite3_busy_timeout(db.handle,0);
        Stmt result(db,"PRAGMA wal_checkpoint(TRUNCATE)");
        checkpoint_pending=!result.step() || result.num(0)!=0;
        result.reset();
        sqlite3_busy_timeout(db.handle,2500);
    }
    int open_dir(ID id);
    void reconcile(ID parent, int fd, const string& name, bool deferred=false);
    void process();
    void publish(const string& state, const string& reason);
    void flush(bool rebuilt=false);
    void rebuild(const string& reason);
    void loop();
    void check_root();
};

// An inode contributes once to the union of the ancestor paths of its names.
// Ordinary files take a single insert during the initial scan. On live inserts
// the inode index also finds aliases whose previous link count used to be 1.
void Index::add_file(ID parent, const string& name, const Stat& st) {
    auto u=measure(st);
    InodeKey key{st.st_dev, st.st_ino};
    if (st.st_nlink>1 || !rebuilding) {
        auto found=shared.find(key);
        if (found==shared.end()) {
            peers.bind(1,static_cast<ID>(st.st_dev)).bind(2,static_cast<ID>(st.st_ino));
            while (peers.step()) {
                auto& g=shared[key];
                ID p=peers.num(0);
                ++g.parents[p];
                ++g.names;
                g.own={peers.num(1),peers.num(2),1};
                cover(key,g,p,1,false);
            }
            peers.reset();
            found=shared.find(key);
        }
        if (found!=shared.end()) {
            auto& g=found->second;
            if (g.own.alloc!=u.alloc || g.own.size!=u.size) {
                apply(g,{u.alloc-g.own.alloc,u.size-g.own.size,0});
                refresh.bind(1,u.alloc).bind(2,u.size)
                       .bind(3,static_cast<ID>(st.st_dev)).bind(4,static_cast<ID>(st.st_ino)).run();
                g.own=u;
            }
            ++g.parents[parent];
            ++g.names;
            cover(key,g,parent,1,true);
            add(parent,name,st);
            verify_allocation(st);
            return;
        }
    }
    add(parent,name,st);
    adjust(parent,u);
    verify_allocation(st);
}
void Index::remove_file(ID parent, const Entry& row) {
    InodeKey key=row.key();
    auto found=shared.find(key);
    if (found==shared.end()) adjust(parent,-row.own);
    else {
        auto& g=found->second;
        auto pos=g.parents.find(parent);
        if (pos==g.parents.end()) throw Retry{"alias changed during scan"};
        if (!--pos->second) g.parents.erase(pos);
        for (ID id=parent;id;id=dirs.at(id).parent) {
            auto it=g.covered.find(id);
            if (it==g.covered.end()) throw Retry{"missing shared ancestor"};
            if (!--it->second) {
                g.covered.erase(it);
                dirs.at(id).shared_inos.erase(key);
                dirs.at(id).total+=-g.own;
                dirty.insert(id);
            }
        }
        recheck.insert(key);
        if (--g.names<2) {
            for (auto& [anc,_]:g.covered) dirs.at(anc).shared_inos.erase(key);
            shared.erase(found);
        }
    }
    erase.bind(1,row.id).run();
}

// Move a whole subtree by changing one edge. Remove shared contributions first
// so a file straddling the old and new parents is never double-counted.
// A zero target removes the subtree, without accessing deleted file paths.
void Index::change_dir(ID id, ID target, const string& name) {
    const auto started=Clock::now();
    auto& d=dirs.at(id);
    cache.forget(d);
    dirty.insert(id);
    if (target==d.parent && target) {
        relink.bind(1,target).bind(2,name).bind(3,id).run();
        d.name=name;
        return;
    }
    for (ID p=target;p;p=dirs.at(p).parent)
        if (p==id) throw Retry{"overlapping directory moves"};
    // Only inspect shared inodes covered by subtree `id` (O(affected) instead of O(|shared|)).
    vector<InodeKey> affected(d.shared_inos.begin(), d.shared_inos.end());
    for (auto key:affected) {
        auto& g=shared.at(key);
        apply(g,-g.own);
        for (auto& [anc,_]:g.covered) dirs.at(anc).shared_inos.erase(key);
        g.covered.clear();
    }
    adjust(d.parent,-d.total);
    if (target) {
        relink.bind(1,target).bind(2,name).bind(3,id).run();
        d.name=name;
        d.parent=target;
        adjust(target,d.total);
    } else {
        vector<ID> stack{id};
        while (!stack.empty()) {
            auto p=stack.back();
            stack.pop_back();
            children.bind(1,p);
            while (children.step()) stack.push_back(children.num(0));
            children.reset();
            clear.bind(1,p).run();
            auto& gone=dirs.at(p);
            cache.forget(gone);
            fs_events.forget(p);
            if (gone.wd>=0) {
                watches.erase(gone.wd);
                inotify_rm_watch(notify.fd,gone.wd);
            }
            by_ino.erase({gone.dev,gone.ino});
            dirty.erase(p);
            dirs.erase(p);
        }
        erase.bind(1,id).run();
    }
    for (auto key:affected) {
        auto& g=shared.at(key);
        ID original=g.names;
        for (auto it=g.parents.begin();it!=g.parents.end();) {
            if (!dirs.count(it->first)) {
                g.names-=it->second;
                it=g.parents.erase(it);
            } else {
                cover(key,g,it->first,it->second,true);
                ++it;
            }
        }
        if (g.names!=original && g.names) recheck.insert(key);
        if (g.names<2) {
            for (auto& [anc,_]:g.covered) dirs.at(anc).shared_inos.erase(key);
            shared.erase(key);
        }
    }
    if (target) {
        last_move_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-started).count();
        move_total_ns+=last_move_ns;
        ++move_count;
    }
}
void Index::listen(ID id, int fd) {
    if (!live || exhausted) return;
    if (fs_events.fd()>=0) {
        if (!fs_events.track(id,fd)) throw Retry{"filesystem mark cannot track directory",true};
        return;
    }
    // Watch the already opened inode before reading the first directory entry.
    string path="/proc/self/fd/"+to_string(fd);
    int wd=inotify_add_watch(notify.fd,path.c_str(),MASK);
    if (wd<0) {
        int err=errno;
        if (err==ENOSPC) exhausted=true;
        issue(exhausted ? "inotify watch limit reached" : "inotify_add_watch",err);
        return;
    }
    if (watches.count(wd)) throw Retry{"directory moved during traversal"};
    watches[wd]=id;
    dirs.at(id).wd=wd;
}

void Index::walk(int fd, ID parent, const string& name) {
    Fd guard(fd);
    Stat st{};
    if (fstat(fd,&st)) { issue("stat directory",errno); return; }
    if (!same_mount(fd,"",st)) return;
    InodeKey dkey{st.st_dev, st.st_ino};
    if (by_ino.count(dkey)) {
        // A previous edge may be awaiting its deletion event when a move-in
        // contains a subtree we already watch. Never silently skip that edge.
        if (!rebuilding) throw Retry{"overlapping move-in"};
        // If its first edge disappeared, the destination might have been
        // created before its parent was watched. Only skip a stable alias.
        Fd original(open_dir(by_ino.at(dkey)));
        if (original.fd<0) throw Retry{"directory moved into an unvisited parent"};
        ++skipped;
        return;
    }
    ID id=add(parent,name,st);
    auto u=measure(st);
    dirs.emplace(id,Directory{parent,name,st.st_dev,st.st_ino,u,{},-1,SIZE_MAX,{}});
    by_ino[dkey]=id;
    adjust(id,u);
    listen(id,fd);
    struct CloseDir { void operator()(DIR* dir) const { closedir(dir); } };
    std::unique_ptr<DIR,CloseDir> stream(fdopendir(fd));
    if (!stream) { issue("open directory stream",errno); return; }
    guard.release();
    for (;;) {
        errno=0;
        auto* e=readdir(stream.get());
        if (!e) { if (errno) issue("readdir",errno); break; }
        if (e->d_name[0]=='.' && (!e->d_name[1] || (e->d_name[1]=='.' && !e->d_name[2]))) continue;
        if (stopping) throw Interrupted{};
        if (live && (++entries%256)==0) drain();
        string child(e->d_name);
        if (internal(id,child)) continue;
        Stat cs{};
        if (fstatat(fd,child.c_str(),&cs,AT_SYMLINK_NOFOLLOW)) {
            if (errno!=ENOENT) issue("stat entry",errno);
            continue;
        }
        if (!same_mount(fd,child.c_str(),cs)) continue;
        if (!S_ISDIR(cs.st_mode)) { add_file(id,child,cs); continue; }
        int sub=openat(fd,child.c_str(),OPEN_DIR);
        if (sub<0) {
            int err=errno;
            if (err==ENOENT || err==ENOTDIR || err==ELOOP) continue;
            issue("open subdirectory",err);
            InodeKey ckey{cs.st_dev, cs.st_ino};
            if (!by_ino.count(ckey)) {
                ID subid=add(id,child,cs);
                Usage own=measure(cs);
                dirs.emplace(subid,Directory{id,child,cs.st_dev,cs.st_ino,own,{},-1,SIZE_MAX,{}});
                by_ino[ckey]=subid;
                adjust(subid,own);
            }
        } else walk(sub,id,child);
    }
    if (!fstat(fd,&st)) sync_dir(id,st);
}

void Index::drain() {
    service.tick();
    if (!fan.drain(db,recheck)) throw Retry{"fanotify stream lost",true};
    if (fs_events.fd()>=0) {
        bool ok=fs_events.drain([&](ID dir,const string& name,uint32_t mask){
            if (name.empty()) {
                if (dir==1 && (mask & (IN_DELETE_SELF|IN_MOVE_SELF))) check_root();
                if (mask & IN_ATTRIB) pending[dir];
            } else if (!internal(dir,name)) {
                ++events;
                pending[dir][name]|=mask;
            }
        });
        if (!ok) throw Retry{"filesystem mark lost, rebuilding with inotify",true};
        return;
    }
    alignas(inotify_event) char buf[65536];
    // Limit each drain pass so a sustained producer cannot starve commits.
    for (int pass=0;pass<32 && !stopping;++pass) {
        auto n=read(notify.fd,buf,sizeof buf);
        if (n<0) {
            if (errno==EAGAIN || errno==EINTR) return;
            system_error("read inotify");
        }
        if (!n) throw Retry{"inotify stream ended",true};
        for (ssize_t off=0;off<n;) {
            auto* e=reinterpret_cast<const inotify_event*>(buf+off);
            off+=sizeof(*e)+e->len;
            if (e->mask & IN_Q_OVERFLOW) {
                ++overflows;
                throw Retry{"inotify overflow",true};
            }
            auto found=watches.find(e->wd);
            if (found==watches.end()) continue;
            ID dir=found->second;
            if (e->mask & IN_UNMOUNT) throw Retry{"filesystem unmounted"};
            if (e->mask & IN_IGNORED) { ignored.insert(dir); continue; }
            if (!e->len) {
                if (dir==1 && (e->mask & (IN_DELETE_SELF|IN_MOVE_SELF))) check_root();
                if (e->mask & IN_ATTRIB) pending[dir];
                continue;
            }
            if (internal(dir,e->name)) continue;
            ++events;
            pending[dir][e->name]|=e->mask;
        }
    }
}

// Reopen only touched parents. Follow directory IDs after renames, refuse
// symlink substitution at every component and verify the final inode.
int Index::open_dir(ID id) {
    vector<ID> chain;
    for (ID p=id;p!=1;p=dirs.at(p).parent) chain.push_back(p);
    Fd fd(dup(root.fd));
    if (fd.fd<0) system_error("dup");
    while (!chain.empty()) {
        const auto& part=dirs.at(chain.back());
        chain.pop_back();
        fd.reset(openat(fd.fd,part.name.c_str(),OPEN_DIR));
        if (fd.fd<0) return -1;
        Stat st{};
        if (fstat(fd.fd,&st) || st.st_dev!=part.dev || st.st_ino!=part.ino ||
            !boundary.contains(fd.fd,"",st)) return -1;
    }
    return fd.release();
}

void Index::reconcile(ID parent, int fd, const string& name, bool deferred) {
    Stat st{};
    bool exists=fstatat(fd,name.c_str(),&st,AT_SYMLINK_NOFOLLOW)==0;
    if (!exists && errno!=ENOENT) { issue("refresh entry",errno); return; }
    if (exists && !same_mount(fd,name.c_str(),st)) exists=false;
    auto old=get(parent,name);
    InodeKey key{st.st_dev, st.st_ino};
    if (old.id && exists && old.key()==key && old.type==kind(st)) {
        if (old.type==1) { sync_dir(old.id,st); return; }
        Usage u=measure(st);
        verify_allocation(st,deferred);
        if (old.own.alloc==u.alloc && old.own.size==u.size) return;
        auto aliases=shared.find(key);
        Usage delta{u.alloc-old.own.alloc,u.size-old.own.size,0};
        if (aliases==shared.end()) adjust(parent,delta);
        else {
            apply(aliases->second,delta);
            aliases->second.own=u;
        }
        refresh.bind(1,u.alloc).bind(2,u.size)
               .bind(3,static_cast<ID>(st.st_dev)).bind(4,static_cast<ID>(st.st_ino)).run();
        return;
    }
    if (old.id) {
        if (old.type==1) change_dir(old.id);
        else remove_file(parent,old);
    }
    if (!exists) return;
    if (!S_ISDIR(st.st_mode)) { add_file(parent,name,st); return; }
    auto known=by_ino.find(key);
    if (known!=by_ino.end()) {
        ID id=known->second;
        if (id==1) throw Retry{"root reappeared below itself"};
        change_dir(id,parent,name);
        sync_dir(id,st);
        return;
    }
    int sub=openat(fd,name.c_str(),OPEN_DIR);
    if (sub>=0) walk(sub,parent,name);
    else if (errno!=ENOENT && errno!=ENOTDIR && errno!=ELOOP) issue("open new directory",errno);
}

void Index::process() {
    Changes batch;
    batch.swap(pending);
    IdSet lost;
    lost.swap(ignored);
    // Process directory destinations first so paired moves reparent an existing
    // subtree. A burst is reconciled against final metadata, not event counts.
    for (auto& [id,names]:batch) {
        if (!dirs.count(id)) continue;
        Fd dir;
        for (auto& [name,mask]:names) {
            if (!(mask&IN_MOVED_TO) || !(mask&IN_ISDIR)) continue;
            if (dir.fd<0) dir.reset(open_dir(id));
            if (dir.fd<0) break;
            reconcile(id,dir.fd,name);
            mask=0;
        }
    }
    vector<ID> unavailable;
    for (auto& [id,names]:batch) {
        if (stopping) throw Interrupted{};
        if (!dirs.count(id)) continue;
        Fd dir(open_dir(id));
        if (dir.fd<0) { unavailable.push_back(id); continue; }
        for (const auto& [name,mask]:names) {
            if (mask) reconcile(id,dir.fd,name);
        }
        Stat st{};
        if (!fstat(dir.fd,&st)) sync_dir(id,st);
        else issue("stat changed parent",errno);
    }
    // Promote checks after live name updates. An intervening write resets
    // its timer. Re-resolve a current name instead of retaining stale paths.
    InodeSet deferred;
    const auto now=Clock::now();
    while (!timers.empty() && timers.begin()->first<=now) {
        auto check=timers.begin()->second;
        timers.erase(timers.begin());
        if (check.final) scheduled.erase(check.key);
        else scheduled.at(check.key)=timers.emplace(now+1250ms,Check{check.key,true});
        if (recheck.insert(check.key).second) deferred.insert(check.key);
        ++allocation_checks;
    }
    // A write followed by unlink of the same name can be coalesced to
    // ENOENT. Recover the new size through one surviving alias of each inode.
    if (!recheck.empty()) {
        Stmt survivor(db,"SELECT parent,name FROM nodes WHERE dev=? AND ino=? AND kind<>1 LIMIT 1");
        auto affected=std::move(recheck);
        recheck.clear();
        for (auto key:affected) {
            survivor.bind(1,static_cast<ID>(key.dev)).bind(2,static_cast<ID>(key.ino));
            if (survivor.step()) {
                auto parent=survivor.num(0);
                auto name=survivor.str(1);
                survivor.reset();
                Fd dir(open_dir(parent));
                if (dir.fd<0) throw Retry{"alias parent unavailable"};
                reconcile(parent,dir.fd,name,deferred.count(key)!=0);
            } else survivor.reset();
        }
        if (!recheck.empty()) throw Retry{"alias changed while reconciling"};
    }
    for (auto id:unavailable)
        if (dirs.count(id)) throw Retry{"changed parent unavailable"};
    for (auto id:lost)
        if (dirs.count(id)) throw Retry{"watch invalidated"};
}

void Index::check_root() {
    Stat st{};
    if (lstat(opt.root.c_str(),&st) || !S_ISDIR(st.st_mode) ||
        st.st_dev!=base.st_dev || st.st_ino!=base.st_ino ||
        !boundary.contains(AT_FDCWD,opt.root.c_str(),st))
        throw Retry{"root moved, replaced or unavailable"};
}

void Index::publish(const string& state, const string& reason) {
    if (live && !live_api::pulse(db.writer)) system_error("publish writer heartbeat");
    fan.publish(db);
    fs_events.publish(db);
    db.put("state",state);
    db.put("reason",reason);
    db.put("pid",to_string(state!="snapshot" && state!="stopped" ? getpid() : 0));
    db.put("heartbeat",to_string(now_ms()/1000));
    db.put("errors",to_string(errors));
    db.put("overflows",to_string(overflows));
    db.put("skipped",to_string(skipped));
    db.put("events",to_string(events));
    db.put("move_count",to_string(move_count));
    db.put("move_total_ns",to_string(move_total_ns));
    db.put("last_move_ns",to_string(last_move_ns));
    db.put("allocation_checks",to_string(allocation_checks));
    db.put("watches",to_string(state=="stopped" ? 0 : watches.size()));
    last_pulse=Clock::now();
}
void Index::flush(bool rebuilt) {
    for (ID id:dirty) {
        auto& d=dirs.at(id);
        auto u=d.total;
        if (u.alloc<d.own.alloc || u.size<0 || u.items<1) throw Retry{"inconsistent totals"};
        update.bind(1,d.own.alloc).bind(2,u.alloc).bind(3,u.size).bind(4,u.items).bind(5,id).run();
    }
    db.put("updated",to_string(now_ms()));
    db.put("last_scan_ms",to_string(scan_ms));
    db.put("generation",to_string(++generation));
    publish(live ? (errors ? "degraded" : "ready") : "snapshot",problem);
    timeline_record(db,rebuilt);
    cache.pause();
    db.exec("COMMIT");
    if (live && !errors) cache.sync(opt,dirs,dirty,generation);
    else cache.reset();
    dirty.clear();
}

void Index::rebuild(const string& reason) {
    auto start=Clock::now();
    cache.reenable();
    dirs.clear(); by_ino.clear(); shared.clear(); watches.clear(); pending.clear();
    dirty.clear(); ignored.clear(); recheck.clear(); scheduled.clear(); timers.clear(); problem.clear();
    next_id=entries=errors=skipped=0;
    exhausted=false;
    rebuilding=true;
    db.exec("BEGIN IMMEDIATE");
    publish(generation ? "repairing" : "scanning",reason);
    db.exec("COMMIT");
    root.reset(open(opt.root.c_str(),OPEN_DIR));
    if (root.fd<0 && live && (errno==ENOENT || errno==ENOTDIR || errno==ELOOP))
        throw Retry{"waiting for root to reappear"};
    if (root.fd<0 || fstat(root.fd,&base)) system_error("open root");
    if (!boundary.reset(root.fd,base)) issue("probe root mount ID",errno);
    if (live) {
        fan.start(root.fd,opt.fanotify);
        notify.reset();
        if (!fs_events.start(root.fd,opt.fanotify_fs)) {
            notify.reset(inotify_init1(IN_NONBLOCK|IN_CLOEXEC));
            if (notify.fd<0) system_error("inotify_init1");
        }
    }
    db.exec("BEGIN IMMEDIATE");
    timeline_before_rebuild(db);
    search_begin(db);
    db.exec("DELETE FROM nodes");
    int fd=dup(root.fd);
    if (fd<0) system_error("dup");
    walk(fd,0,"");
    if (!dirs.count(1)) throw Retry{"root scan failed"};
    search_finish(db,next_id,[&]{
        if (stopping) throw Interrupted{};
        if (live) drain();
    });
    rebuilding=false;
    if (live) {
        drain();
        process();
    }
    if (stopping) throw Interrupted{};
    check_root();
    last_scan=Clock::now();
    scan_ms=std::chrono::duration_cast<std::chrono::milliseconds>(last_scan-start).count();
    flush(true);
    // Bound the steady-state WAL after a full traversal. A slow external
    // reader can keep old pages alive; normal incremental commits still work.
    checkpoint();
}

void Index::loop() {
    Clock::time_point deadline{};
    while (!stopping && !reload_index) {
        service.tick();
        auto now=Clock::now();
        if (opt.rescan_sec && now-last_scan>=std::chrono::seconds(opt.rescan_sec)) return;
        bool queued=!pending.empty() || !ignored.empty() || !recheck.empty();
        if (queued && deadline==Clock::time_point{}) deadline=now+std::chrono::milliseconds(opt.batch_ms);
        if ((queued && now>=deadline) || (!timers.empty() && now>=timers.begin()->first)) {
            check_root();
            db.exec("BEGIN IMMEDIATE");
            process();
            flush();
            deadline={};
            continue;
        }
        if (now-last_pulse>=5s) {
            check_root();
            if (!live_api::pulse(db.writer)) system_error("refresh writer heartbeat");
            cache.heartbeat();
            if (opt.sample_idle) timeline_pulse(db);
            if (checkpoint_pending) checkpoint();
            last_pulse=Clock::now();
        }
        int timeout=service.timeout();
        if (queued) timeout=std::clamp<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline-now).count()+1,1,timeout);
        if (!timers.empty()) timeout=std::clamp<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(timers.begin()->first-now).count()+1,1,timeout);
        pollfd fds[]={{notify.fd,POLLIN,0},{fan.fd(),POLLIN,0},{fs_events.fd(),POLLIN,0}};
        int r=poll(fds,3,timeout);
        if (r<0 && errno!=EINTR) system_error("poll");
        if (r>0) {
            if (fds[0].revents&(POLLERR|POLLHUP|POLLNVAL)) throw Retry{"watch stream lost",true};
            if (fds[2].revents&(POLLERR|POLLHUP|POLLNVAL)) {
                fs_events.lost(EIO);
                throw Retry{"filesystem mark lost, rebuilding with inotify",true};
            }
            if ((fds[0].revents&POLLIN) || fds[1].revents || fds[2].revents) drain();
        }
    }
}
int Index::run() {
    string reason="startup";
    int delay_ms=100;
    if (live) sqlite3_progress_handler(db.handle,100000,[](void* context){
        static_cast<Service*>(context)->tick();
        return 0;
    },&service);
    struct Unregister {
        sqlite3* handle;
        ~Unregister() { sqlite3_progress_handler(handle,0,nullptr,nullptr); }
    } callback{db.handle};
    while (!stopping) {
        try {
            reload_index=0;
            rebuild(reason);
            if (!live) return errors ? 2 : 0;
            service.ready(errors!=0);
            loop();
            delay_ms=100;
            reason=reload_index ? "requested rescan" : "periodic reconciliation";
        } catch (const Interrupted&) {
            db.rollback();
            break;
        } catch (const Retry& e) {
            cache.reset();
            db.rollback();
            if (!live) throw std::runtime_error(e.reason);
            reason=e.reason;
            std::fprintf(stderr,"flashdu: reconciling: %s\n",reason.c_str());
            db.exec("BEGIN IMMEDIATE");
            publish("repairing",reason);
            db.exec("COMMIT");
            // Repeated loss during the walk or just after publishing can
            // otherwise keep the disk busy with uninterrupted full rebuilds.
            // A completed generation breaks the streak for unrelated rename
            // races. Keep the longer delay for repeated stream overflows.
            if (!rebuilding && (!e.loss || Clock::now()-last_scan>=5s)) delay_ms=100;
            if (reason=="waiting for root to reappear") delay_ms=std::max(1000,delay_ms);
            auto until=Clock::now()+std::chrono::milliseconds(delay_ms);
            while (!stopping && !reload_index && Clock::now()<until) {
                service.tick();
                auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(until-Clock::now());
                poll(nullptr,0,std::clamp<int64_t>(remaining.count(),1,service.timeout()));
            }
            delay_ms=std::min(5000,delay_ms*2);
        }
    }
    service.stop();
    cache.reset();
    db.exec("BEGIN IMMEDIATE");
    fan.start(-1,false);
    fs_events.start(-1,false);
    publish("stopped",problem);
    db.exec("COMMIT");
    return live ? 0 : 130;
}
} // namespace

int index_fs(DB& db, const Options& opt) {
    struct sigaction sa{};
    sa.sa_handler=handle_signal;
    sigemptyset(&sa.sa_mask);
    for (int signum:{SIGTERM,SIGINT,SIGHUP}) sigaction(signum,&sa,nullptr);
    return Index(db,opt).run();
}
