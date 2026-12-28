// SPDX-License-Identifier: MIT
#include "timeline.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <map>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace {
using I = int64_t;
using std::string;
using std::to_string;
using std::vector;
constexpr I forever = std::numeric_limits<I>::max();
constexpr I minute = 60000, day = 1440 * minute;
constexpr I retention = 30 * day;

I metadata(DB& db, const char* name) {
    auto raw = db.get(name);
    return raw.empty() ? 0 : std::stoll(raw);
}

// One row per touched directory inode. The last operation wins, including
// remove + reinsert under a different node ID in the same batch.
void install_capture(DB& db) {
    db.exec(R"SQL(
        CREATE TEMP TRIGGER IF NOT EXISTS tl_insert AFTER INSERT ON main.nodes WHEN NEW.kind=1
        BEGIN INSERT OR REPLACE INTO tl_changed VALUES(NEW.dev,NEW.ino,NEW.id); END;
        CREATE TEMP TRIGGER IF NOT EXISTS tl_update AFTER UPDATE ON main.nodes WHEN NEW.kind=1
        BEGIN INSERT OR REPLACE INTO tl_changed VALUES(NEW.dev,NEW.ino,NEW.id); END;
        CREATE TEMP TRIGGER IF NOT EXISTS tl_delete AFTER DELETE ON main.nodes WHEN OLD.kind=1
        BEGIN INSERT OR REPLACE INTO tl_changed VALUES(OLD.dev,OLD.ino,0); END;
    )SQL");
}

void expire(DB& db, I when) {
    // Expire whole commits. Keeping a partial commit would fabricate missing
    // directories on historical reads. Never discard a currently open edge.
    I floor = std::max(metadata(db,"tl_floor_ms"), when - retention);
    Stmt oldest(db, "SELECT until_ms FROM tl_dirs WHERE until_ms<9223372036854775807 "
                    "ORDER BY until_ms DESC LIMIT 1 OFFSET 500000");
    if (oldest.step()) floor = std::max(floor,oldest.num(0));
    oldest.reset();
    Stmt(db, "DELETE FROM tl_dirs WHERE until_ms<9223372036854775807 AND until_ms<=?")
        .bind(1,floor).run();
    Stmt(db, "DELETE FROM tl_space WHERE at_ms<?").bind(1,when-retention).run();
    db.exec("DELETE FROM tl_space WHERE at_ms<=(SELECT at_ms FROM tl_space "
            "ORDER BY at_ms DESC LIMIT 1 OFFSET 43200)");
    db.put("tl_floor_ms",to_string(floor));
    db.put("tl_pruned_ms",to_string(when));
}

struct Reading {
    I at,dev,ino,fsid,total,available,root;
    bool valid;
};

Reading volume(DB& db,I when) {
    Stmt root(db,"SELECT dev,ino,alloc FROM nodes WHERE id=1");
    if (!root.step()) return {};
    I dev=root.num(0), ino=root.num(1), allocated=root.num(2);
    root.reset();
    struct statvfs space{};
    struct stat st{};
    int fd=open(db.get("root").c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    bool valid=fd>=0 && !fstat(fd,&st) && I(st.st_dev)==dev && I(st.st_ino)==ino &&
               !fstatvfs(fd,&space) && space.f_frsize && space.f_blocks &&
               space.f_blocks<=uint64_t(forever)/space.f_frsize &&
               space.f_bavail<=space.f_blocks && !metadata(db,"errors");
    if (fd>=0) close(fd);
    // f_bavail is what an unprivileged process can consume, excluding the
    // reserved blocks that f_bfree also counts.
    return {when,dev,ino,I(space.f_fsid),
            valid ? I(space.f_blocks*space.f_frsize) : 0,
            valid ? I(space.f_bavail*space.f_frsize) : 0,allocated,valid};
}

void sample(DB& db, I when, bool force) {
    Stmt latest(db,"SELECT at_ms FROM tl_space ORDER BY at_ms DESC LIMIT 1");
    if (latest.step()) {
        auto previous=latest.num(0);
        if (!force && when-previous<minute) return;
        when=std::max(when,previous+1);
    }
    latest.reset();
    auto r=volume(db,when);
    Stmt(db,"INSERT INTO tl_space(at_ms,dev,ino,fsid,total_bytes,available_bytes,"
            "root_allocated,valid) VALUES(?,?,?,?,?,?,?,?)")
        .bind(1,r.at).bind(2,r.dev).bind(3,r.ino).bind(4,r.fsid)
        .bind(5,r.total).bind(6,r.available).bind(7,r.root).bind(8,r.valid).run();
    if (when-metadata(db,"tl_pruned_ms")>=minute) expire(db,when);
}
} // namespace

void timeline_schema(DB& db) {
    string version=db.get("timeline_version");
    if (!version.empty() && version!="1" && version!="2")
        throw std::runtime_error("unsupported timeline schema");
    db.exec(R"SQL(
        CREATE TABLE IF NOT EXISTS tl_dirs(
            dev INTEGER NOT NULL, ino INTEGER NOT NULL, parent INTEGER NOT NULL,
            name TEXT NOT NULL, at_ms INTEGER NOT NULL, until_ms INTEGER NOT NULL,
            allocated INTEGER NOT NULL, apparent INTEGER NOT NULL, items INTEGER NOT NULL);
        CREATE UNIQUE INDEX IF NOT EXISTS tl_current ON tl_dirs(dev,ino)
            WHERE until_ms=9223372036854775807;
        CREATE INDEX IF NOT EXISTS tl_lookup ON tl_dirs(parent,name,until_ms);
        CREATE INDEX IF NOT EXISTS tl_expiry ON tl_dirs(until_ms)
            WHERE until_ms<9223372036854775807;
        CREATE TABLE IF NOT EXISTS tl_space(
            at_ms INTEGER PRIMARY KEY, dev INTEGER NOT NULL, ino INTEGER NOT NULL,
            fsid INTEGER NOT NULL, total_bytes INTEGER NOT NULL, available_bytes INTEGER NOT NULL,
            root_allocated INTEGER NOT NULL, valid INTEGER NOT NULL);
        CREATE TEMP TABLE IF NOT EXISTS tl_changed(
            dev INTEGER,ino INTEGER,node INTEGER,PRIMARY KEY(dev,ino)) WITHOUT ROWID;
    )SQL");
    if (version!="2") {
        // Earlier indexes admitted only directory edges on the root device.
        db.exec("ALTER TABLE tl_dirs ADD COLUMN parent_dev INTEGER NOT NULL DEFAULT 0;"
                "UPDATE tl_dirs SET parent_dev=dev WHERE parent<>0;");
    }
    db.put("timeline_version","2");
    install_capture(db);
}

void timeline_before_rebuild(DB& db) {
    // Keep SQLite's fast full table clear and avoid triggers on the bulk load.
    db.exec("DROP TRIGGER IF EXISTS temp.tl_insert; DROP TRIGGER IF EXISTS temp.tl_update;"
            "DROP TRIGGER IF EXISTS temp.tl_delete; DELETE FROM tl_changed");
}

void timeline_record(DB& db, bool rebuilt) {
    const I when=std::max(metadata(db,"updated"),metadata(db,"tl_last_ms")+1);
    if (rebuilt) {
        // IDs in nodes can change on any rebuild. Compare durable inode edges.
        db.exec(R"SQL(
            INSERT OR REPLACE INTO tl_changed
              SELECT dev,ino,id FROM nodes INDEXED BY dirs WHERE kind=1;
            INSERT OR IGNORE INTO tl_changed
              SELECT dev,ino,0 FROM tl_dirs WHERE until_ms=9223372036854775807;
        )SQL");
        install_capture(db);
    }
    // CROSS JOIN keeps the tiny dirty set on the outside of both loops.
    // Closing and replacing only changed intervals preserves history across
    // restarts without copying unchanged subtrees on every directory rename.
    db.cached(R"SQL(
        UPDATE tl_dirs SET until_ms=? WHERE rowid IN (
            SELECT d.rowid FROM tl_changed c
            CROSS JOIN tl_dirs d INDEXED BY tl_current
            LEFT JOIN nodes n ON n.id=c.node
            LEFT JOIN nodes p ON p.id=n.parent
            WHERE d.dev=c.dev AND d.ino=c.ino AND d.until_ms=9223372036854775807
              AND (n.id IS NULL OR d.parent<>coalesce(p.ino,0) OR d.parent_dev<>coalesce(p.dev,0) OR d.name<>n.name
                   OR d.allocated<>n.alloc OR d.apparent<>n.size OR d.items<>n.items))
    )SQL").bind(1,when).run();
    db.cached(R"SQL(
        INSERT INTO tl_dirs(dev,ino,parent,name,at_ms,until_ms,allocated,apparent,items,parent_dev)
            SELECT n.dev,n.ino,coalesce(p.ino,0),n.name,?,9223372036854775807,n.alloc,n.size,n.items,coalesce(p.dev,0)
            FROM tl_changed c CROSS JOIN nodes n ON n.id=c.node
            LEFT JOIN nodes p ON p.id=n.parent
            WHERE NOT EXISTS (SELECT 1 FROM tl_dirs d WHERE d.dev=c.dev AND d.ino=c.ino
                              AND d.until_ms=9223372036854775807)
    )SQL").bind(1,when).run();
    db.cached("DELETE FROM tl_changed").run();
    if (!metadata(db,"tl_floor_ms")) db.put("tl_floor_ms",to_string(when));
    db.put("tl_last_ms",to_string(when));
    sample(db,when,rebuilt);
}

void timeline_pulse(DB& db) {
    // Cached snapshots must never see a partial retention sweep. A savepoint
    // also works if the caller already has an active writer transaction.
    db.exec("SAVEPOINT timeline_idle");
    sample(db,now_ms(),false);
    db.exec("RELEASE timeline_idle");
}

namespace {
struct Scope {
    string path;
    vector<string> parts{""};  // The root is a synthetic empty name.
    Scope(const string& base, const string& arg) {
        namespace fs=std::filesystem;
        // Prefer the historical namespace for paths already under the root.
        auto p=fs::absolute(arg).lexically_normal();
        if (p!=p.root_path() && p.filename().empty()) p=p.parent_path();
        path=p.native();
        if (base!="/" && path!=base && path.compare(0,base.size()+1,base+"/"))
            path=query_path(arg,base);
        if (path==base) return;
        const auto prefix=base=="/" ? base : base+"/";
        if (path.compare(0,prefix.size(),prefix)!=0)
            throw std::runtime_error("directory outside the indexed root");
        for (const auto& part:fs::path(path.substr(prefix.size()))) parts.push_back(part.native());
    }
};

struct Dir {
    I dev=0, ino=0, start=0, end=0;
    I allocated=0, apparent=0, items=0;
    bool same(const Dir& other) const { return dev==other.dev && ino==other.ino; }
};

// Resolve paths in historical namespace order. Intersect each edge's lifetime
// with its parent's. A whole subtree moves when one ancestor edge changes.
vector<Dir> resolve(DB& db,const Scope& scope,I start,I end) {
    vector<Dir> parents{{0,0,start,end}};
    const bool composite=db.get("timeline_version")=="2";
    Stmt edge(db,string("SELECT dev,ino,at_ms,until_ms,allocated,apparent,items,")+
                 (composite?"parent_dev":"dev")+" FROM tl_dirs "
                 "WHERE parent=? AND name=? AND until_ms>? AND at_ms<? ORDER BY until_ms");
    for (size_t i=0;i<scope.parts.size();++i) {
        vector<Dir> rows;
        for (const auto& p:parents) {
            edge.bind(1,p.ino).bind(2,scope.parts[i]).bind(3,p.start).bind(4,p.end);
            while (edge.step()) {
                if (i && edge.num(7)!=p.dev) continue;
                Dir d{edge.num(0),edge.num(1),std::max(p.start,edge.num(2)),
                      std::min(p.end,edge.num(3)),edge.num(4),edge.num(5),edge.num(6)};
                // Ancestor total changes alone don't change a descendant path.
                if (i+1<scope.parts.size() && !rows.empty() &&
                    rows.back().end==d.start && d.same(rows.back())) rows.back().end=d.end;
                else rows.push_back(d);
            }
            edge.reset();
        }
        parents.swap(rows);
        if (parents.empty()) break;
    }
    return parents;
}

struct Output {
    bool json, first=true;
    static void write(const string& s) {
        if (std::fwrite(s.data(),1,s.size(),stdout)!=s.size())
            throw std::runtime_error("cannot write timeline");
    }
    explicit Output(bool structured):json(structured) { if (json) write("["); }
    void add(const string& line) {
        if (json && !first) write(",");
        write(line);
        if (!json) write("\n");
        first=false;
    }
    void finish() {
        if (json) write("]\n");
        if (std::fflush(stdout)) throw std::runtime_error("cannot flush timeline");
    }
};

void history(DB& db,const Scope& scope,I from,int top,Output& out) {
    auto rows=resolve(db,scope,from,forever);
    // Emit explicit zero rows at removals, including when only an ancestor
    // was renamed. A reader never has to infer a deletion from a missing row.
    struct Event { I at; const char* state; const Dir* row; };
    vector<Event> events;
    const Dir empty{};
    for (size_t i=0;i<rows.size();++i) {
        const auto& d=rows[i];
        auto state=d.start==from ? "baseline" : !i || rows[i-1].end<d.start ? "added" :
                   d.same(rows[i-1]) ? "changed" : "replaced";
        events.push_back({d.start,state,&d});
        if (d.end!=forever && (i+1==rows.size() || rows[i+1].start>d.end))
            events.push_back({d.end,"removed",&empty});
    }
    auto begin=top && events.size()>size_t(top) ? events.size()-top : 0;
    for (auto i=begin;i<events.size();++i) {
        const auto& e=events[i];
        const auto& d=*e.row;
        if (out.json)
            out.add("{\"path\":"+json_path_value(scope.path)+",\"at_ms\":"+to_string(e.at)+
                    ",\"change\":\""+e.state+"\",\"allocated\":"+to_string(d.allocated)+
                    ",\"apparent\":"+to_string(d.apparent)+",\"items\":"+to_string(d.items)+"}");
        else
            out.add(to_string(e.at)+"\t"+e.state+"\t"+to_string(d.allocated)+" allocated\t"+
                    to_string(d.apparent)+" apparent\t"+to_string(d.items)+" items\t"+json_string(scope.path));
    }
}

struct Delta {
    string name;
    Dir before, after;
    I allocated() const { return after.allocated-before.allocated; }
    I apparent() const { return after.apparent-before.apparent; }
};

void growth(DB& db,const Scope& scope,I from,I to,const Options& opt,Output& out) {
    std::map<string,Delta> children;
    auto read=[&](I at,bool current) {
        auto parents=resolve(db,scope,at,at+1);
        if (parents.empty()) return;
        auto& p=parents.front();
        string device=db.get("timeline_version")=="2" ? "parent_dev" : "dev";
        Stmt q(db,"SELECT dev,ino,name,allocated,apparent,items FROM tl_dirs "
                  "WHERE parent=? AND "+device+"=? AND name<>'' AND at_ms<=? AND until_ms>?");
        q.bind(1,p.ino).bind(2,p.dev).bind(3,at).bind(4,at);
        while (q.step()) {
            auto& d=children[q.str(2)];
            (current ? d.after : d.before)=Dir{q.num(0),q.num(1),0,0,q.num(3),q.num(4),q.num(5)};
        }
    };
    read(from,false);
    read(to,true);
    vector<Delta> changes;
    for (auto& [name,d]:children) {
        if (d.allocated() || d.apparent() || d.before.items!=d.after.items || !d.before.same(d.after)) {
            d.name=name;
            changes.push_back(d);
        }
    }
    auto order=[&](const Delta& a,const Delta& b) {
        I x=opt.apparent ? a.apparent() : a.allocated();
        I y=opt.apparent ? b.apparent() : b.allocated();
        return x==y ? a.name<b.name : x>y;
    };
    if (opt.top && changes.size()>size_t(opt.top)) {
        std::partial_sort(changes.begin(),changes.begin()+opt.top,changes.end(),order);
        changes.resize(opt.top);
    } else std::sort(changes.begin(),changes.end(),order);
    for (const auto& d:changes) {
        auto path=(scope.path=="/" ? "/" : scope.path+"/")+d.name;
        auto state=!d.before.items ? "added" : !d.after.items ? "removed" :
                   d.before.same(d.after) ? "changed" : "replaced";
        if (out.json)
            out.add("{\"path\":"+json_path_value(path)+",\"from_ms\":"+to_string(from)+
                    ",\"to_ms\":"+to_string(to)+",\"change\":\""+state+
                    "\",\"allocated_before\":"+to_string(d.before.allocated)+
                    ",\"allocated_after\":"+to_string(d.after.allocated)+
                    ",\"delta_allocated\":"+to_string(d.allocated())+
                    ",\"delta_apparent\":"+to_string(d.apparent())+
                    ",\"delta_items\":"+to_string(d.after.items-d.before.items)+"}");
        else
            out.add(to_string(d.allocated())+" allocated\t"+to_string(d.apparent())+
                    " apparent\t"+state+"\t"+json_string(path));
    }
}

// Regress cumulative bytes against elapsed seconds. Centering the inputs
// avoids subtracting large products of Unix timestamps and disk capacities.
template<class Value>
long double slope(const vector<Reading>& data,Value value) {
    long double x=0,y=0,xx=0,xy=0;
    for (size_t i=0;i<data.size();++i) {
        long double t=(data[i].at-data.front().at)/1000.L;
        long double v=value(i);
        x+=t; y+=v; xx+=t*t; xy+=t*v;
    }
    return (xy-x*y/data.size())/(xx-x*x/data.size());
}

string rate(long double n) {
    std::ostringstream s;
    s.precision(12);
    s<<n;
    return s.str();
}

struct Forecast {
    string status="insufficient_data";
    I from=0,to=0,available=0,total=0;
    size_t samples=0;
    bool valid=false;
    string fs_rate="null",root_rate="null",dir_rate="null",eta="null",full_at="null";
    string json(const string& path) const {
        return "{\"path\":"+json_path_value(path)+",\"status\":\""+status+
               "\",\"samples\":"+to_string(samples)+",\"from_ms\":"+(samples?to_string(from):"null")+
               ",\"to_ms\":"+(samples?to_string(to):"null")+
               ",\"available_bytes\":"+(valid?to_string(available):"null")+
               ",\"total_bytes\":"+(valid?to_string(total):"null")+
               ",\"filesystem_bytes_per_second\":"+fs_rate+
               ",\"root_bytes_per_second\":"+root_rate+
               ",\"directory_bytes_per_second\":"+dir_rate+
               ",\"eta_seconds\":"+eta+",\"full_at_ms\":"+full_at+"}";
    }
    string text(const string& path) const {
        string out=status+"\t"+to_string(samples)+" samples";
        if (valid) out+="\t"+to_string(available)+" bytes available";
        if (fs_rate!="null") out+="\tfilesystem "+fs_rate+" B/s\troot "+root_rate+" B/s";
        if (dir_rate!="null" && dir_rate!=root_rate) out+="\tdirectory "+dir_rate+" B/s";
        if (eta!="null") out+="\t"+eta+" s to full";
        return out+"\t"+json_string(path);
    }
};

Forecast project(DB& db,const Scope& scope,I since) {
    Forecast f;
    if (db.get("timeline_version").empty()) { f.status="unavailable"; return f; }
    const I now=now_ms();
    Stmt q(db,"SELECT at_ms,dev,ino,fsid,total_bytes,available_bytes,root_allocated,valid "
              "FROM tl_space WHERE at_ms>=? ORDER BY at_ms");
    q.bind(1,since ? since : now-day);
    vector<Reading> data;
    bool reset=false;
    auto append=[&](Reading r) {
        if (!data.empty()) {
            auto& p=data.back();
            if (!p.valid || !r.valid || r.at-p.at>5*minute || p.dev!=r.dev ||
                p.ino!=r.ino || p.fsid!=r.fsid || p.total!=r.total) {
                data.clear();
                reset=true;
            }
        }
        data.push_back(r);
    };
    while (q.step())
        append({q.num(0),q.num(1),q.num(2),q.num(3),q.num(4),q.num(5),q.num(6),q.num(7)!=0});
    // The default watcher does not journal empty minutes. Refresh a live
    // volume on demand, without manufacturing a series for the idle period.
    if ((data.empty() || now-data.back().at>=minute) && since<=now && state_of(db)=="ready")
        append(volume(db,now));
    if (data.empty()) return f;
    const auto& first=data.front();
    const auto& last=data.back();
    f.samples=data.size();
    f.from=first.at;
    f.to=last.at;
    f.available=last.available;
    f.total=last.total;
    f.valid=last.valid;
    if (!last.valid) { f.status="unavailable"; return f; }
    if (now-last.at>3*minute || last.at>now+5000) { f.status="stale"; return f; }
    if (!last.available) {
        f.status="full"; f.eta="0"; f.full_at=to_string(last.at);
        return f;
    }
    if (data.size()<3 || last.at-first.at<2*minute) {
        if (reset) f.status="reset";
        return f;
    }
    const auto pace=slope(data,[&](size_t i){return first.available-data[i].available;});
    f.fs_rate=rate(pace);
    f.root_rate=rate(slope(data,[&](size_t i){return data[i].root-first.root;}));
    if (scope.parts.size()==1) f.dir_rate=f.root_rate;
    else if (first.at>=metadata(db,"tl_floor_ms")) {
        auto intervals=resolve(db,scope,first.at,last.at+1);
        bool continuous=!intervals.empty() && intervals.front().start==first.at &&
                        intervals.back().end>last.at;
        for (size_t i=1;i<intervals.size();++i)
            if (intervals[i-1].end!=intervals[i].start || !intervals[i-1].same(intervals[i]))
                continuous=false;
        if (continuous) {
            size_t cursor=0;
            f.dir_rate=rate(slope(data,[&](size_t i) {
                while (intervals[cursor].end<=data[i].at) ++cursor;
                return intervals[cursor].allocated-intervals.front().allocated;
            }));
        }
    }
    if (pace<=0 || last.available>=first.available) { f.status="no_growth"; return f; }
    f.status="growing";
    auto eta=std::ceil(last.available/pace);
    if (eta<=(forever-last.at)/1000) {
        f.eta=to_string(I(eta));
        f.full_at=to_string(last.at+I(eta)*1000);
    }
    return f;
}
} // namespace

std::string timeline_forecast_json(DB& db,int64_t since_ms) {
    auto root=db.get("root");
    return project(db,Scope(root,root),since_ms).json(root);
}

int timeline(DB& db,const Options& opt) {
    if (db.get("timeline_version").empty() || !metadata(db,"tl_floor_ms"))
        throw std::runtime_error("no timeline yet, run watch or scan to start collecting history");
    auto root=db.get("root");
    vector<Scope> scopes;
    if (opt.paths.empty()) scopes.emplace_back(root,root);
    else for (const auto& arg:opt.paths) scopes.emplace_back(root,arg);
    auto from=std::max(opt.since_ms,metadata(db,"tl_floor_ms"));
    auto to=std::max(metadata(db,"tl_last_ms"),metadata(db,"heartbeat")*1000);
    auto state=state_of(db);
    if (state=="ready") to=std::max(to,now_ms());
    if (state!="ready" && state!="snapshot")
        std::fprintf(stderr,"flashdu: reading committed timeline (state %s)\n",state.c_str());
    Output out(opt.json);
    for (const auto& scope:scopes) {
        if (opt.command=="forecast") {
            auto f=project(db,scope,opt.since_ms);
            out.add(out.json ? f.json(scope.path) : f.text(scope.path));
        } else if (from<=to) {
            if (opt.command=="history") history(db,scope,from,opt.top,out);
            else if (opt.command=="growth") growth(db,scope,from,to,opt,out);
            else throw std::runtime_error("unknown timeline command");
        }
    }
    out.finish();
    return 0;
}
