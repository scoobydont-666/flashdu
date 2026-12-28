// SPDX-License-Identifier: MIT
#include "common.hpp"
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

using std::string;
using std::vector;
namespace {
// FTS indexes basenames, so a directory move needs exactly one rename.
// No absolute path, extension, file body or external service is required.
using Terms=std::set<string>;
const vector<Terms> concepts={
    {"model","models","weights","weight","checkpoint","checkpoints","safetensors","gguf","ggml","ckpt","onnx","pt","pth","lora","adapter","nvfp4"},
    {"cache","caches","cached","temporary","tmp","temp","pycache","scratch","cachedata"},
    {"training","train","experiments","experiment","runs","run","tuning","finetune","finetuning","checkpoints","checkpoint","wandb","tensorboard"},
    {"failed","failure","failures","fail","error","errors","aborted","crash","crashed","broken","oom","killed"},
    {"archives","backup","backups","snapshot","snapshots","archive","tar","zip","gz","zst","bz2","bak","xz","tgz","7z"},
    {"logs","log","traces","trace","journal","diagnostics","out","stderr","stdout"},
    {"dataset","datasets","corpus","parquet","jsonl","csv","tsv","arrow","data"},
    {"build","builds","target","dist","artifacts","cmakefiles","obj","wheels"},
    {"video","videos","movies","movie","mp4","webm","mkv","mov","avi"},
    {"image","images","photos","photo","png","jpg","jpeg","heic","tiff","webp","avif"},
    {"containers","docker","containerd","podman","overlay2","kubelet","volumes"}
};
const Terms noise={"a","an","the","in","of","to","my","are","is","what","which","how","show","me",
                   "use","using","uses","take","taking","up","big","large","largest","biggest","most",
                   "disk","storage","space","files","file","find","consuming","consume","by","and","all"};
Terms tokens(const string& text) {
    Terms terms;
    string term;
    for (unsigned char c:text) {
        if (c>=128 || std::isalnum(c)) term+=static_cast<char>(std::tolower(c));
        else if (!term.empty()) { terms.insert(term); term.clear(); }
    }
    if (!term.empty()) terms.insert(term);
    return terms;
}
using Vec=vector<double>;
template<class Callback>
void vectors(const string& file,Callback accept) {
    std::ifstream in(file);
    if (!in) throw std::runtime_error("cannot read --vectors file");
    string line;
    size_t count=0, dims=0;
    if (!std::getline(in,line)) throw std::runtime_error("expected vector header: rows dimensions");
    std::istringstream header(line);
    string tail;
    if (!(header>>count>>dims) || (header>>tail) || !count || !dims || dims>16384)
        throw std::runtime_error("invalid word vector header");
    size_t actual=0;
    Vec values(dims);
    while (std::getline(in,line)) {
        std::istringstream row(line);
        string term;
        if (!(row>>term) || term.size()>256 || term.find('\0')!=string::npos)
            throw std::runtime_error("invalid word vector name");
        double norm=0;
        for (auto& v:values) {
            if (!(row>>v) || !std::isfinite(v)) throw std::runtime_error("invalid word vector");
            norm+=v*v;
        }
        if ((row>>tail) || !std::isfinite(norm) || norm<=0) throw std::runtime_error("invalid vector dimensions or length");
        for (auto& v:values) v/=std::sqrt(norm);
        accept(term,values);
        ++actual;
    }
    if (actual!=count || in.bad()) throw std::runtime_error("word vector row count mismatch");
}
using Groups=std::map<string,Terms>;
void expand(const string& file,Groups& groups) {
    std::map<string,Vec> targets;
    vectors(file,[&](const string& t,const Vec& v){ if (groups.count(t)) targets[t]=v; });
    if (targets.empty()) throw std::runtime_error("no query terms in word vector vocabulary");
    std::map<string,std::set<std::pair<double,string>>> best;
    vectors(file,[&](const string& t,const Vec& v){
        if (tokens(t)!=Terms{t}) return;
        for (const auto& [word,target]:targets) {
            if (target.size()!=v.size()) throw std::runtime_error("word vectors changed during search");
            if (word==t) continue;
            double score=0;
            for (size_t i=0;i<target.size();++i) score+=v[i]*target[i];
            if (score<0.65) continue;
            auto& candidates=best[word];
            candidates.emplace(score,t);
            if (candidates.size()>8) candidates.erase(candidates.begin());
        }
    });
    for (const auto& [word,neighbors]:best)
        for (const auto& candidate:neighbors) groups[word].insert(candidate.second);
}
struct Match {
    string path, reason;
    int64_t bytes, apparent, kind;
    int score;
};
struct Compare {
    bool largest;
    bool operator()(const Match& a,const Match& b) const {
        if (!largest && a.score!=b.score) return a.score>b.score;
        if (a.bytes!=b.bytes) return a.bytes>b.bytes;
        if (a.score!=b.score) return a.score>b.score;
        return a.path<b.path;
    }
};
}
void search_begin(DB& db) {
    db.exec("DROP TRIGGER IF EXISTS temp.search_add;DROP TRIGGER IF EXISTS temp.search_del;"
            "DROP TRIGGER IF EXISTS temp.search_move;");
}
void search_finish(DB& db, int64_t last, const std::function<void()>& pump) {
    // Use external content and a compact token index. Rebuild sequentially.
    db.exec("CREATE VIRTUAL TABLE IF NOT EXISTS names_fts USING fts5("
            "name,content='nodes',content_rowid='id',tokenize='ascii',detail=none,columnsize=0);"
            "INSERT INTO names_fts(names_fts) VALUES('delete-all');");
    Stmt fill(db,"INSERT INTO names_fts(rowid,name) SELECT id,name FROM nodes WHERE id>? AND id<=? ORDER BY id");
    for (int64_t cursor=0;cursor<last;cursor+=4096) {
        fill.bind(1,cursor).bind(2,cursor+4096).run();
        pump();
    }
    db.exec("CREATE TEMP TRIGGER search_add AFTER INSERT ON main.nodes BEGIN "
            "INSERT INTO names_fts(rowid,name) VALUES(new.id,new.name); END;"
            "CREATE TEMP TRIGGER search_del AFTER DELETE ON main.nodes BEGIN "
            "INSERT INTO names_fts(names_fts,rowid,name) VALUES('delete',old.id,old.name); END;"
            "CREATE TEMP TRIGGER search_move AFTER UPDATE OF name ON main.nodes BEGIN "
            "INSERT INTO names_fts(names_fts,rowid,name) VALUES('delete',old.id,old.name);"
            "INSERT INTO names_fts(rowid,name) VALUES(new.id,new.name); END;");
    db.put("search_index","1");
}

int search(DB& db,const Options& opt) {
    string question;
    for (auto& s:opt.paths) question+=s+" ";
    auto words=tokens(question);
    bool largest=words.count("largest") || words.count("biggest") || words.count("most");
    Groups groups;
    for (const auto& w:words) {
        if (noise.count(w)) continue;
        auto& terms=groups[w];
        terms.insert(w);
        for (const auto& g:concepts) if (g.count(w)) terms.insert(g.begin(),g.end());
    }
    if (groups.empty() || groups.size()>32) throw std::runtime_error("search needs 1 to 32 meaningful terms");
    if (!opt.vectors.empty()) {
        // Loading a local embedding vocabulary can take longer than a batch.
        // Keep its I/O off the live WAL and then acquire a fresh snapshot.
        db.exec("COMMIT");
        expand(opt.vectors,groups);
        db.exec("BEGIN");
    }
    if (db.get("search_index")!="1") throw std::runtime_error("run scan or watch with Flashdu 1.1 to enable search");
    auto state=state_of(db);
    if (state!="ready" && state!="snapshot")
        std::fprintf(stderr,"flashdu: searching cached totals (state %s)\n",json_string(state).c_str());
    if (opt.require_live && state!="ready") throw std::runtime_error("live index required");
    string expression;
    Terms unique;
    for (const auto& g:groups) unique.insert(g.second.begin(),g.second.end());
    for (const auto& term:unique) {
        if (!expression.empty()) expression+=" OR ";
        expression+='"'+term+'"';
    }
    const auto root=db.get("root");
    auto scope=opt.scope.empty()?root:std::filesystem::absolute(opt.scope).lexically_normal().native();
    while (scope.size()>1 && scope.back()=='/') scope.pop_back();
    if (scope!=root && root!="/" && scope.compare(0,root.size()+1,root+"/"))
        throw std::runtime_error("search scope outside index");
    Stmt rows(db,"SELECT n.id,n.parent,n.name,n.alloc,n.size,n.kind FROM names_fts f "
                 "JOIN nodes n ON n.id=f.rowid WHERE names_fts MATCH ? AND n.size>=?");
    rows.bind(1,expression).bind(2,opt.min_bytes);
    Stmt ancestor(db,"SELECT parent,name FROM nodes WHERE id=?");
    std::set<Match,Compare> results(Compare{largest});
    size_t limit=opt.top?opt.top:20;
    while (rows.step()) {
        auto parent=rows.num(1);
        string rel=rows.str(2);
        auto id=rows.num(0);
        size_t depth=0;
        while (parent!=1 && parent>0) {
            if (!ancestor.bind(1,parent).step() || ++depth>65536) throw std::runtime_error("invalid parent chain");
            parent=ancestor.num(0);
            rel=ancestor.str(1)+"/"+rel;
            ancestor.reset();
        }
        if (id==1) continue;
        auto path=(root=="/"?"/":root+"/")+rel;
        if (scope!="/" && scope!=path && path.compare(0,scope.size()+1,scope+"/")) continue;
        auto context=tokens(rel), own=tokens(rows.str(2));
        int score=0;
        string reason;
        bool matches=true;
        for (const auto& [word,terms]:groups) {
            int best=0;
            string hit;
            for (const auto& term:terms) if (context.count(term)) {
                int points=(own.count(term)?4:1)+(term==word?2:0);
                if (points>best) { hit=term; best=points; }
            }
            if (!best) { matches=false; break; }
            if (!reason.empty()) reason+=", ";
            reason+=word+"="+hit;
            score+=best;
        }
        if (!matches) continue;
        results.insert({path,reason,rows.num(3),rows.num(4),rows.num(5),score});
        if (results.size()>limit) results.erase(std::prev(results.end()));
    }
    if (opt.json) std::printf("[");
    bool first=true;
    for (const auto& r:results) {
        if (opt.json) {
            std::printf("%s{\"path\":%s,\"kind\":\"%s\",\"allocated\":%lld,\"apparent\":%lld,\"score\":%d,\"matched\":%s}",
                first?"":",",json_path_value(r.path).c_str(),r.kind==1?"directory":r.kind==2?"symlink":"file",
                (long long)r.bytes,(long long)r.apparent,r.score,json_string(r.reason).c_str());
        } else std::printf("%lld\t%s\t%s\n",(long long)r.bytes,json_string(r.path).c_str(),json_string(r.reason).c_str());
        first=false;
    }
    if (opt.json) std::puts("]");
    return 0;
}
