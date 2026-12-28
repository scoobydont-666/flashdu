// Static C++ CLI front end. Keep the dynamic loader and SQLite startup out of
// one-path live directory summaries. On any ambiguity, use the full engine.
#include "../src/live.hpp"
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

#include <sys/uio.h>

namespace {
const char* env(const char* key) {
    const char* value=std::getenv(key);
    return value && *value ? value : nullptr;
}
bool fast(int argc, char** argv) {
    const char* database=env("FLASHDU_DB");
    const char* path=nullptr;
    int64_t block=1024;
    bool apparent=false, human=false, summary=false, raw=false, opts=true;
    for (int i=1;i<argc;++i) {
        const char* arg=argv[i];
        if (opts && !std::strcmp(arg,"--")) { opts=false; continue; }
        if (opts && !std::strcmp(arg,"--db") && i+1<argc) { database=argv[++i]; continue; }
        if (opts && !std::strncmp(arg,"--db=",5)) { database=arg+5; continue; }
        if (opts && !std::strcmp(arg,"--summarize")) { summary=true; continue; }
        if (opts && !std::strcmp(arg,"--apparent-size")) { apparent=true; continue; }
        if (opts && !std::strcmp(arg,"--bytes")) { apparent=true; block=1; human=false; continue; }
        if (opts && !std::strcmp(arg,"--human-readable")) { human=true; continue; }
        if (opts && !std::strcmp(arg,"--one-file-system")) continue;
        if (opts && !std::strcmp(arg,"--null")) { raw=true; continue; }
        if (opts && arg[0]=='-' && arg[1]) {
            for (++arg;*arg;++arg) {
                switch (*arg) {
                case 's': summary=true; break;
                case 'b': apparent=true; human=false; block=1; break;
                case 'h': human=true; break;
                case 'k': block=1024; human=false; break;
                case 'm': block=1024*1024; human=false; break;
                case '0': raw=true; break;
                case 'x': case 'a': break;
                case 'B': {
                    const char* value=arg+1;
                    if (!*value && i+1<argc) value=argv[++i];
                    if (!*value) return false;
                    block=0;
                    for (auto p=value;*p;++p) {
                        if (*p<'0' || *p>'9') return false;
                        block=10*block+(*p-'0');
                        if (block>INT_MAX) return false;
                    }
                    if (!block) return false;
                    human=false;
                    arg+=std::strlen(arg)-1;
                    break;
                }
                default: return false;
                }
            }
        } else {
            if (path || !*arg || !std::strcmp(arg,"watch") || !std::strcmp(arg,"scan") ||
                !std::strcmp(arg,"status") || !std::strcmp(arg,"query") ||
                !std::strcmp(arg,"search") || !std::strcmp(arg,"history") || !std::strcmp(arg,"growth") ||
                !std::strcmp(arg,"forecast") || !std::strcmp(arg,"duplicates") || !std::strcmp(arg,"reclaim") ||
                !std::strcmp(arg,"metrics") || !std::strcmp(arg,"report") || !std::strcmp(arg,"fleet") ||
                !std::strcmp(arg,"hive") || !std::strcmp(arg,"kernel")) return false;
            path=arg;
        }
    }
    if (!summary) return false;
    char db[PATH_MAX];
    if (!database) {
        const char* cache=env("XDG_CACHE_HOME");
        const char* home=env("HOME");
        if (!cache && !home) return false;
        int n=std::snprintf(db,sizeof db,"%s%s/flashdu/index.db",cache?cache:home,cache?"":"/.cache");
        if (n<0 || n>=PATH_MAX) return false;
        database=db;
    }
    char abs[PATH_MAX];
    if (!path || path[0]!='/') {
        if (!getcwd(abs,sizeof abs)) return false;
        if (path && std::strcmp(path,".")) {
            auto len=std::strlen(abs);
            if (len+std::strlen(path)+2>sizeof abs) return false;
            if (len>1) abs[len++]='/';
            std::strcpy(abs+len,path);
        }
        path=abs;
    }
    auto length=std::strlen(path);
    if (length>=PATH_MAX || std::strstr(path,"//") || std::strstr(path,"/./")
        || std::strstr(path,"/../") || (length>=2 && !std::strcmp(path+length-2,"/."))
        || (length>=3 && !std::strcmp(path+length-3,"/.."))) return false;
    if (length>1 && path[length-1]=='/') --length;
    if (!raw) for (size_t i=0;i<length;++i)
        if ((unsigned char)path[i]<32 || path[i]==127) return false;
    live_api::Reply reply{};
    if (!live_api::lookup(database,path,length,reply)) return false;
    char text[40];
    live_api::format(text,apparent ? reply.apparent : reply.allocated,block,human);
    char tab='\t', end=raw ? '\0' : '\n';
    iovec vec[]={{text,std::strlen(text)},{&tab,1},{const_cast<char*>(path),length},{&end,1}};
    if (writev(1,vec,4)!=ssize_t(vec[0].iov_len+length+2)) _exit(1);
    return true;
}
}
int main(int argc, char** argv) {
    if (fast(argc,argv)) return 0;
    // Resolve relative to this installed executable, independent of PATH.
    char exe[PATH_MAX];
    auto n=readlink("/proc/self/exe",exe,sizeof(exe)-1);
    if (n>0) {
        exe[n]=0;
        auto p=std::strrchr(exe,'/');
        if (p && (p-exe)+sizeof("/flashdu-core")<=sizeof exe) {
            std::strcpy(p,"/flashdu-core");
            execv(exe,argv);
        }
    }
    std::fprintf(stderr,"flashdu: cannot launch adjacent flashdu-core: %s\n",std::strerror(errno));
    return 1;
}
