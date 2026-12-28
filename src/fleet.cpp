// SPDX-License-Identifier: MIT
#include "common.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <map>
#include <openssl/evp.h>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;

namespace {
using std::string;
using std::to_string;
using std::vector;
using std::runtime_error;
using I=int64_t;
using Clock=std::chrono::steady_clock;
constexpr size_t maximum=65536;
bool identifier(const string& s) {
    return !s.empty() && s.size()<=253 && s[0]!='-' &&
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")==string::npos;
}
struct FD {
    int fd;
    explicit FD(int value):fd(value) {}
    FD(const FD&)=delete;
    ~FD(){ close(); }
    void close(){ if (fd>=0) ::close(fd); fd=-1; }
};
string read_report(const string& path) {
    FD fd(open(path.c_str(),O_NOFOLLOW|O_RDONLY|O_NONBLOCK|O_CLOEXEC));
    struct stat st{};
    if (fd.fd<0 || fstat(fd.fd,&st) || !S_ISREG(st.st_mode) || st.st_size>I(maximum))
        throw runtime_error("expected a regular local report up to 64 KiB");
    string text(st.st_size,'\0');
    if (pread(fd.fd,text.data(),text.size(),0)!=st.st_size) throw runtime_error("short report");
    return text;
}
// No local shell, user-controlled remote command or exported filesystem paths.
// Only the configured SSH alias varies. Bound response size and child lifetime.
string capture(vector<string> args) {
    int pipefd[2];
    if (pipe2(pipefd,O_CLOEXEC)) throw runtime_error("cannot allocate pipe");
    FD input(pipefd[0]),output(pipefd[1]);
    vector<char*> pointers;
    for (auto& a:args) pointers.push_back(a.data());
    pointers.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) throw runtime_error("spawn setup failed");
    pid_t pid=-1;
    int err=posix_spawn_file_actions_adddup2(&actions,output.fd,STDOUT_FILENO);
    if (!err) err=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
    if (!err) err=posix_spawnp(&pid,pointers[0],&actions,nullptr,pointers.data(),environ);
    posix_spawn_file_actions_destroy(&actions);
    if (err) throw runtime_error("cannot start "+args.front());
    output.close();
    try {
        auto deadline=Clock::now()+std::chrono::seconds(15);
        string text;
        bool eof=false;
        while (Clock::now()<deadline) {
            if (eof) {
                int status=0;
                auto r=waitpid(pid,&status,WNOHANG);
                if (r==pid) {
                    pid=-1;
                    if (WIFEXITED(status) && WEXITSTATUS(status)==0) return text;
                    throw runtime_error(args.front()+" failed");
                }
                if (r<0 && errno!=EINTR) throw runtime_error("wait failed");
                poll(nullptr,0,5);
                continue;
            }
            pollfd file{input.fd,POLLIN,0};
            int ready=poll(&file,1,200);
            if (ready<0 && errno!=EINTR) throw runtime_error("poll failed");
            if (ready<=0) continue;
            char buf[4096];
            auto n=read(input.fd,buf,sizeof buf);
            if (n<0 && errno==EINTR) continue;
            if (n<0 || text.size()+size_t(n)>maximum) throw runtime_error("invalid or oversized response");
            if (!n) eof=true;
            else text.append(buf,size_t(n));
        }
        throw runtime_error("report timed out");
    } catch (...) {
        if (pid>0) { kill(pid,SIGKILL); while (waitpid(pid,nullptr,0)<0 && errno==EINTR) {} }
        throw;
    }
}
struct Report {
    string node,state;
    I at=0,generation=0,heartbeat=0,errors=0,allocated=0,apparent=0,items=0;
};
Report decode(DB& db,const string& text) {
    if (text.find('\0')!=string::npos || !Stmt(db,"SELECT 1 WHERE json_valid(?)").bind(1,text).step())
        throw runtime_error("invalid JSON");
    Stmt fields(db,"SELECT key,type,atom,typeof(atom) FROM json_each(?)");
    fields.bind(1,text);
    std::map<string,I> values;
    std::map<string,string> labels;
    std::set<string> keys;
    const std::set<string> strings={"node","state","schema"};
    const std::set<string> numbers={"generation","at_ms","errors","heartbeat","allocated","apparent","items"};
    const std::set<string> optional={"available_bytes","total_bytes","eta_seconds"};
    while (fields.step()) {
        auto key=fields.str(0),type=fields.str(1);
        if (!keys.insert(key).second) throw runtime_error("duplicate report field");
        if (strings.count(key) && type=="text") labels[key]=fields.str(2);
        else if (optional.count(key) && type=="null") continue;
        else if ((numbers.count(key)||optional.count(key)) && type=="integer" && fields.str(3)=="integer" && fields.num(2)>=0)
            values[key]=fields.num(2);
        else throw runtime_error("unexpected report field or type");
    }
    bool capacity=values.count("total_bytes"), available=values.count("available_bytes");
    if (capacity!=available || (!capacity && values.count("eta_seconds")) ||
        (capacity && values.at("total_bytes")==0)) throw runtime_error("inconsistent report capacity");
    const std::set<string> states={"ready","stopped","stale","degraded","scanning","repairing","snapshot"};
    if (keys.size()!=strings.size()+numbers.size()+optional.size() || labels["schema"]!="flashdu/v1" ||
        !identifier(labels["node"]) || !states.count(labels["state"]) || values["generation"]<=0 ||
        values["items"]<=0 || values["at_ms"]<=0 || values["available_bytes"]>values["total_bytes"])
        throw runtime_error("incomplete report or invalid identity");
    return {labels["node"],labels["state"],values["at_ms"],values["generation"],values["heartbeat"],
            values["errors"],values["allocated"],values["apparent"],values["items"]};
}
string digest(const string& data) {
    unsigned char bytes[EVP_MAX_MD_SIZE];
    unsigned n=0;
    if (EVP_Digest(data.data(),data.size(),bytes,&n,EVP_sha256(),nullptr)!=1 || n!=32)
        throw runtime_error("cannot fingerprint committed report");
    string out;
    for (unsigned i=0;i<n;++i) {
        const char* hex="0123456789abcdef";
        out+=hex[bytes[i]>>4]; out+=hex[bytes[i]&15];
    }
    return out;
}
int export_hive(DB& db,const Options& opt) {
    auto sha=opt.commit;
    if (!identifier(opt.repo) || (sha.size()!=40 && sha.size()!=64) ||
        sha.find_first_not_of("0123456789abcdef")!=string::npos || opt.paths.size()!=1)
        throw runtime_error("use hive --repo SLUG --commit FULL_SHA relative/report.json");
    auto path=opt.paths.front();
    auto p=std::filesystem::path(path);
    if (path.empty() || p.is_absolute() || p.lexically_normal()!=p || path.rfind("..",0)==0 ||
        path.find_first_of("\r\n:")!=string::npos || json_path_value(path)!=json_string(path))
        throw runtime_error("use a relative committed report path");
    if (capture({"git","--no-replace-objects","cat-file","-t",sha})!="commit\n")
        throw runtime_error("expected a commit object");
    auto text=capture({"git","--no-replace-objects","cat-file","blob",sha+":"+path});
    auto r=decode(db,text);
    string base="hive://repo/"+opt.repo+"/";
    string id=digest(opt.repo+"\n"+sha+"\n"+path+"\n"+r.node);
    auto end=std::count(text.begin(),text.end(),'\n')+(text.back()!='\n');
    auto detail="state="+r.state+" time_ms="+to_string(r.at)+" generation="+to_string(r.generation)+
                " allocated="+to_string(r.allocated)+" apparent="+to_string(r.apparent)+" items="+to_string(r.items);
    string json="{\"schema_version\":\"hive-graph/v1\",\"commit_sha\":\""+sha+
      "\",\"evidence_uri\":\""+base+"commit/"+sha+"\",\"deltas\":[{\"record\":\"entity\",\"id\":\""+id+
      "\",\"kind\":\"storage_observation\",\"name\":"+json_string(r.node)+
      ",\"language\":\"json\",\"file_path\":"+json_string(path)+",\"start_line\":1,\"end_line\":"+to_string(end)+
      ",\"signature\":\"flashdu/v1\",\"body_sha256\":\""+digest(text)+"\",\"docstring\":"+json_string(detail)+
      ",\"evidence_uri\":\""+base+"symbol/"+id+"@"+sha+"\"}]}";
    std::puts(json.c_str());
    return 0;
}
}
int fleet(const Options& opt) {
    DB db(":memory:",false);
    if (opt.command=="hive") return export_hive(db,opt);
    if (opt.paths.empty() && opt.hosts.empty()) throw runtime_error("fleet needs report files or --host SSH aliases");
    for (const auto& host:opt.hosts) if (!identifier(host)) throw runtime_error("expected an SSH config alias");
    std::map<string,std::pair<Report,string>> reports;
    vector<string> failures;
    std::set<string> ambiguous;
    auto ingest=[&](const string& text) {
        auto r=decode(db,text);
        if (ambiguous.count(r.node)) return;
        if (!reports.emplace(r.node,std::make_pair(r,text)).second) {
            reports.erase(r.node);
            ambiguous.insert(r.node);
            throw runtime_error("duplicate node identifier "+r.node);
        }
    };
    for (size_t i=0;i<opt.paths.size();++i) {
        try { ingest(read_report(opt.paths[i])); }
        catch (const std::exception& e) { failures.push_back("file "+to_string(i+1)+": "+e.what()); }
    }
    vector<std::future<string>> jobs;
    for (const auto& host:opt.hosts) {
        jobs.push_back(std::async(std::launch::async,[host]{
            return capture({"ssh","-oBatchMode=yes","-oStrictHostKeyChecking=yes","-oConnectTimeout=5",
                            "-oClearAllForwardings=yes","-oForwardAgent=no","-T","--",host,"flashdu report"});
        }));
    }
    for (size_t i=0;i<jobs.size();++i) {
        try { ingest(jobs[i].get()); }
        catch (const std::exception& e) { failures.push_back(opt.hosts[i]+": "+e.what()); }
    }
    I allocated=0,items=0,online=0;
    auto now=now_ms();
    string nodes;
    for (const auto& [node,entry]:reports) {
        const auto& r=entry.first;
        bool fresh=r.at<=now+5000 && now-r.at<=I(opt.max_age)*1000 &&
                   r.heartbeat<=r.at/1000+5 && r.heartbeat>=r.at/1000-30 && r.heartbeat>=now/1000-opt.max_age;
        bool use=fresh && r.state=="ready" && !r.errors;
        if (use) {
            if (__builtin_add_overflow(allocated,r.allocated,&allocated) ||
                __builtin_add_overflow(items,r.items,&items)) throw runtime_error("fleet sum overflow");
            ++online;
        } else failures.push_back(node+": "+(!fresh?"expired or clock skew":r.errors?"coverage errors":r.state));
        if (!nodes.empty()) nodes+=",";
        nodes+="{\"included\":"+string(use?"true":"false")+",\"report\":"+entry.second+"}";
    }
    string errors;
    for (auto& message:failures) { if (!errors.empty()) errors+=","; errors+=json_string(message); }
    string result="{\"schema\":\"flashdu-fleet/v1\",\"complete\":"+string(failures.empty()?"true":"false")+
        ",\"online\":"+to_string(online)+",\"allocated\":"+to_string(allocated)+",\"items\":"+to_string(items)+
        ",\"nodes\":["+nodes+"],\"errors\":["+errors+"]}";
    std::puts(result.c_str());
    return failures.empty()?0:2;
}
