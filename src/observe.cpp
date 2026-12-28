// SPDX-License-Identifier: MIT
#include "common.hpp"
#include "timeline.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unistd.h>
#include <set>

namespace {
using std::string;
using std::to_string;
string metric(const char* name,const string& desc,const string& value,const char* type="gauge") {
    auto key=string("flashdu_")+name;
    return "# HELP "+key+" "+desc+"\n# TYPE "+key+" "+type+"\n"+key+" "+value+"\n";
}
string escape(const string& path) {
    string out;
    for (unsigned char c:path) {
        if (c=='\n') out+="\\n";
        else if (c<32 || c==127) throw std::runtime_error("control character in metric label");
        else {
            if (c=='\\' || c=='"') out+='\\';
            out+=c;
        }
    }
    if (json_path_value(path)!=json_string(path)) throw std::runtime_error("non-UTF8 metric label");
    return out;
}
string directory_metrics(DB& db,const Options& opt) {
    string out;
    auto root=db.get("root");
    std::set<string> seen;
    Stmt child(db,"SELECT id FROM nodes WHERE parent=? AND name=? AND kind=1");
    Stmt total(db,"SELECT alloc FROM nodes WHERE id=?");
    for (const auto& arg:opt.paths) {
        auto path=std::filesystem::absolute(arg).lexically_normal().native();
        while (path.size()>1 && path.back()=='/') path.pop_back();
        if (!seen.insert(path).second) continue;
        if (root!="/" && path!=root && path.compare(0,root.size()+1,root+"/"))
            throw std::runtime_error("metric path outside root");
        int64_t id=1;
        if (root!=path) {
            auto start=root=="/"?1:root.size()+1;
            for (const auto& name:std::filesystem::path(path.substr(start))) {
                if (!child.bind(1,id).bind(2,name.native()).step())
                    throw std::runtime_error("metric directory is not indexed");
                id=child.num(0);
                child.reset();
            }
        }
        if (!total.bind(1,id).step()) throw std::runtime_error("no committed generation");
        if (out.empty()) out="# HELP flashdu_directory_bytes Allocated bytes for explicitly selected directories.\n"
                             "# TYPE flashdu_directory_bytes gauge\n";
        out+="flashdu_directory_bytes{path=\""+escape(path)+"\"} "+to_string(total.num(0))+"\n";
        total.reset();
    }
    return out;
}
}
int observe(DB& db,const Options& opt) {
    auto state=state_of(db);
    auto val=[&](const string& key){ auto s=db.get(key);return s.empty()?0LL:std::stoll(s); };
    auto now=now_ms();
    Stmt row(db,"SELECT alloc,size,items FROM nodes WHERE id=1");
    bool present=row.step() && val("generation")>0;
    bool ready=state=="ready" && present && !val("errors");
    string forecast="{}";
    if (present && db.get("timeline_version")=="1") forecast=timeline_forecast_json(db,opt.since_ms);
    Stmt f(db,"SELECT json_extract(?1,'$.available_bytes'),json_extract(?1,'$.total_bytes'),"
              "json_extract(?1,'$.eta_seconds'),json_extract(?1,'$.root_bytes_per_second'),"
              "json_extract(?1,'$.filesystem_bytes_per_second'),json_extract(?1,'$.to_ms'),"
              "json_extract(?1,'$.status')");
    f.bind(1,forecast).step();
    string out;
    if (opt.command=="report") {
        if (!opt.paths.empty()) throw std::runtime_error("report does not accept a path");
        if (!present) throw std::runtime_error("no committed generation");
        string node=opt.node;
        if (node.empty()) {
            char name[256]={};
            if (gethostname(name,sizeof(name)-1)) throw std::runtime_error("set --node");
            node=name;
        }
        if (node.empty() || node.front()=='-' || node.size()>253 || node.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")!=string::npos)
            throw std::runtime_error("invalid --node");
        auto nullable=[&](int col){ return f.str(col).empty()?string("null"):f.str(col); };
        out="{\"schema\":\"flashdu/v1\",\"node\":"+json_string(node)+",\"at_ms\":"+to_string(now)+
            ",\"state\":"+json_string(state)+",\"generation\":"+to_string(val("generation"))+
            ",\"heartbeat\":"+to_string(val("heartbeat"))+",\"errors\":"+to_string(val("errors"))+
            ",\"allocated\":"+to_string(row.num(0))+",\"apparent\":"+to_string(row.num(1))+
            ",\"items\":"+to_string(row.num(2))+",\"available_bytes\":"+nullable(0)+
            ",\"total_bytes\":"+nullable(1)+",\"eta_seconds\":"+(ready?nullable(2):"null")+"}\n";
    } else {
        if (opt.json) throw std::runtime_error("metrics emits Prometheus text, use report for JSON");
        out=metric("ready","Live watcher with a complete index.",ready?"1":"0")
            +metric("export_timestamp_seconds","Wall clock at export.",to_string(now/1000))
            +metric("heartbeat_timestamp_seconds","Most recent heartbeat.",to_string(val("heartbeat")))
            +metric("generation","Committed index generation.",to_string(val("generation")))
            +metric("watches","Installed directory watches.",to_string(val("watches")))
            +metric("coverage_errors","Detected scan or watch errors.",to_string(val("errors")))
            +metric("last_scan_seconds","Last complete walk duration.",to_string(val("last_scan_ms")/1000.0))
            +metric("events_total","Inotify events observed by this watcher.",to_string(val("events")),"counter")
            +metric("overflows_total","Inotify queue overflows since start.",to_string(val("overflows")),"counter")
            +metric("fanotify_active","Optional mount watch is active.",to_string(val("fanotify_active")))
            +metric("fanotify_hits_total","Indexed mount write hints.",to_string(val("fanotify_hits")),"counter");
        if (present) {
            out+=metric("allocated_bytes","Indexed allocation.",to_string(row.num(0)))
                +metric("apparent_bytes","Indexed logical data.",to_string(row.num(1)))
                +metric("items","Distinct inodes.",to_string(row.num(2)));
        }
        if (!f.str(5).empty()) out+=metric("space_timestamp_seconds","Last capacity sample.",to_string(f.num(5)/1000));
        if (!f.str(0).empty()) out+=metric("available_bytes","File system bytes available to an ordinary user.",f.str(0));
        if (!f.str(1).empty()) out+=metric("capacity_bytes","File system capacity.",f.str(1));
        if (ready && !f.str(2).empty()) out+=metric("time_to_full_seconds","Estimated seconds until full.",f.str(2));
        if (ready && !f.str(3).empty()) out+=metric("growth_bytes_per_second","Indexed root growth rate.",f.str(3));
        if (ready && !f.str(4).empty()) out+=metric("consumption_bytes_per_second","File system consumption rate.",f.str(4));
        out+=directory_metrics(db,opt);
    }
    if (std::fwrite(out.data(),1,out.size(),stdout)!=out.size() || std::fflush(stdout))
        throw std::runtime_error("writing report");
    return 0;
}
