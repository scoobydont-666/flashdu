#pragma once
#include <cstdio>
#include <cstdint>
#include <cstddef>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <climits>
#include <cstring>
#include <ctime>

namespace live_api {
// Optional direct directory lookup. This file has a single owner, is valid
// only while the owner holds a write lock, and is never a recovery source.
constexpr uint64_t LegacyMagic = 0x4644554c49564501ULL;
constexpr uint64_t Magic = 0x4644554c49564502ULL;

struct AutoFd {
    int fd;
    explicit AutoFd(int n) : fd(n) {}
    AutoFd(const AutoFd&) = delete;
    AutoFd& operator=(const AutoFd&) = delete;
    ~AutoFd() { if (fd>=0) close(fd); }
};

inline int64_t monotonic_sec() {
    timespec ts{};
    return clock_gettime(CLOCK_MONOTONIC,&ts)==0 ? ts.tv_sec : -1;
}

// A moving POSIX record lock encodes a heartbeat entirely in the kernel.
// Use a region beyond SQLite's locking bytes and the live table. Locking
// past EOF does not change file size, dirty pages or update timestamps.
// Acquiring [now, EOF) then releasing the prefix leaves no unlocked gap.
// The kernel removes it on process exit, even after SIGKILL.
constexpr off_t PulseBase = off_t(1)<<42;
inline bool pulse(int fd) {
    auto now=monotonic_sec();
    if (now<0) return false;
    struct flock fl{};
    fl.l_type=F_WRLCK;
    fl.l_start=PulseBase+now;
    if (fcntl(fd,F_SETLK,&fl)) return false;
    if (!now) return true;
    fl.l_type=F_UNLCK;
    fl.l_start=PulseBase;
    fl.l_len=now;
    return !fcntl(fd,F_SETLK,&fl);
}

inline int64_t pulse_age(int fd, int64_t pid) {
    struct flock fl{};
    fl.l_type=F_RDLCK;
    fl.l_start=PulseBase;
    if (pid<=0 || fcntl(fd,F_GETLK,&fl) || fl.l_type!=F_WRLCK ||
        fl.l_pid!=pid || fl.l_start<PulseBase || fl.l_len!=0) return -1;
    auto now=monotonic_sec();
    auto then=fl.l_start-PulseBase;
    return now<then ? -1 : now-then;
}
struct Reply { int64_t allocated, apparent, items; };
struct Header {
    uint64_t magic, dev, ino, generation, slots;
    int64_t time, pid;
    Reply total;
    char root[PATH_MAX];
};
struct Slot {
    int64_t parent, id; // 0 is empty, -1 is a tombstone
    Reply total;
    char name[56];
};
static_assert(sizeof(Slot)==96);
inline uint64_t hash(int64_t parent, const char* name, size_t n) {
    uint64_t h=14695981039346656037ULL ^ (uint64_t)parent;
    for (size_t i=0;i<n;++i) h=(h ^ (unsigned char)name[i])*1099511628211ULL;
    return h ^ (h>>32);
}
inline bool private_file(int fd, struct stat& st) {
    return fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_uid==geteuid()
        && !(st.st_mode&0077) && st.st_nlink==1;
}
inline bool lookup(const char* database, const char* path, size_t length, Reply& reply) {
    struct stat db{}, st{};
    if (lstat(database,&db) || !S_ISREG(db.st_mode) || db.st_uid!=geteuid() ||
        (db.st_mode&0077) || db.st_nlink!=1) return false;
    char filename[PATH_MAX];
    int n=std::snprintf(filename,sizeof filename,"%s-live",database);
    if (n<=0 || n>=PATH_MAX) return false;
    AutoFd guard_fd(open(filename,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK));
    const int fd=guard_fd.fd;
    if (fd<0 || !private_file(fd,st)) return false;
    // Hold a shared read lock across the complete lookup. If the writer
    // cannot get its exclusive lock, it retires this cache instead of waiting.
    struct flock guard{};
    guard.l_type=F_RDLCK; guard.l_start=1; guard.l_len=1;
    if (fcntl(fd,F_SETLK,&guard)) return false;
    struct flock owner{};
    owner.l_type=F_RDLCK; owner.l_len=1;
    if (fcntl(fd,F_GETLK,&owner) || owner.l_type!=F_WRLCK) return false;
    Header h{};
    const auto age=pulse_age(fd,owner.l_pid);
    if (age<0 || age>30 || pread(fd,&h,sizeof h,0)!=sizeof h || h.magic!=Magic || h.dev!=db.st_dev ||
        h.ino!=db.st_ino || h.pid!=owner.l_pid || !h.generation || !h.slots ||
        (h.slots&(h.slots-1)) || h.slots>(uint64_t(st.st_size)-sizeof h)/sizeof(Slot) ||
        h.time<0 || h.time>monotonic_sec() ||
        h.root[0]!='/' || h.root[PATH_MAX-1]) return false;
    auto len=std::strlen(h.root);
    if (length<len || std::memcmp(h.root,path,len)) return false;
    reply=h.total;
    size_t pos=len;
    if (length>len && len>1 && path[pos++]!='/') return false;
    int64_t parent=1;
    while (pos<length) {
        size_t end=pos;
        while (end<length && path[end]!='/') ++end;
        size_t width=end-pos;
        if (!width || width>=sizeof(Slot::name)) return false;
        uint64_t key=hash(parent,path+pos,width);
        bool found=false;
        for (uint64_t step=0;step<64 && step<h.slots;++step) {
            Slot slot{};
            auto offset=sizeof(Header)+((key+step)&(h.slots-1))*sizeof slot;
            if (pread(fd,&slot,sizeof slot,offset)!=sizeof slot || !slot.id) return false;
            if (slot.id>0 && slot.parent==parent && !slot.name[width] &&
                !std::memcmp(slot.name,path+pos,width)) {
                parent=slot.id;
                reply=slot.total;
                found=true;
                break;
            }
        }
        if (!found) return false;
        pos=end+1;
    }
    return reply.allocated>=0 && reply.apparent>=0 && reply.items>=1;
}
inline int64_t units(int64_t n, int64_t unit) { return n/unit + (n%unit!=0); }
inline void format(char (&out)[40], int64_t n, int64_t unit, bool human) {
    if (!human || n<1024) {
        std::snprintf(out,sizeof out,"%lld",(long long)units(n,human?1:unit));
        return;
    }
    int64_t scale=1024;
    int level=0;
    while (level<5 && units(n,scale)>=1024) { scale*=1024; ++level; }
    auto whole=n/scale;
    auto tenths=units((n%scale)*5,scale/2);
    char suffix="KMGTPE"[level];
    if (whole<10 && whole*10+tenths<100)
        std::snprintf(out,sizeof out,"%lld.%lld%c",(long long)(whole+tenths/10),(long long)(tenths%10),suffix);
    else std::snprintf(out,sizeof out,"%lld%c",(long long)units(n,scale),suffix);
}
}
