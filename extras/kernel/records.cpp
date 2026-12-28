// Deterministic fanotify record tests for hosts without mount mark permission.
// Only this test executable links the two wrappers. Real SQLite, fstat, read,
// descriptor lifetime and the production FanJournal implementation are used.
#include "kernel.hpp"

#include <cerrno>
#include <fcntl.h>
#include <sys/fanotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
int stream = -1;
bool deny = false;

void require(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

int emit(uint64_t mask, int file, int pid) {
    fanotify_event_metadata e{};
    e.event_len = sizeof e;
    e.metadata_len = sizeof e;
    e.vers = FANOTIFY_METADATA_VERSION;
    e.mask = mask;
    e.fd = file < 0 ? -1 : dup(file);
    e.pid = pid;
    require(file < 0 || e.fd >= 0, "dup");
    require(write(stream, &e, sizeof e) == sizeof e, "event write");
    return e.fd;
}
}

extern "C" int __wrap_fanotify_init(unsigned flags, unsigned fflags) {
    require(flags == (FAN_CLASS_NOTIF | FAN_CLOEXEC | FAN_NONBLOCK), "unexpected group");
    require((fflags & O_ACCMODE) == O_RDONLY, "event fds must be read only");
    if (deny) { errno = EPERM; return -1; }
    int pipefd[2];
    require(pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) == 0, "pipe");
    stream = pipefd[1];
    return pipefd[0];
}

extern "C" int __wrap_fanotify_mark(int, unsigned flags, uint64_t mask, int, const char* path) {
    require(flags == (FAN_MARK_ADD | FAN_MARK_MOUNT), "unexpected mark");
    require(mask == (FAN_MODIFY | FAN_CLOSE_WRITE), "unexpected event mask");
    require(!path, "must use already open root");
    return 0;
}

int main(int argc, char** argv) {
    require(argc == 4, "expected root, indexed and unrelated file");
    int root = open(argv[1], O_RDONLY | O_DIRECTORY);
    int inside = open(argv[2], O_RDONLY);
    int outside = open(argv[3], O_RDONLY);
    struct stat st{};
    require(root >= 0 && outside >= 0 && fstat(inside, &st) == 0, "fixture");
    DB db(":memory:", false);
    db.exec("CREATE TABLE nodes(ino INTEGER, dev INTEGER, kind INTEGER);"
            "CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT)");
    Stmt(db, "INSERT INTO nodes VALUES(?,?,0)").bind(1, st.st_ino).bind(2, st.st_dev).run();
    // A matching inode number on a different device must not produce a hint.
    struct stat external{};
    require(fstat(outside, &external) == 0, "outside fixture");
    Stmt(db, "INSERT INTO nodes VALUES(?,?,0)").bind(1, external.st_ino).bind(2, external.st_dev + 1).run();
    InodeSet recheck;
    FanJournal fan;
    fan.start(root, true);
    require(fan.fd() >= 0, "fixture start");
    int other = getpid() + 1;
    int a = emit(FAN_MODIFY, inside, getpid());
    int b = emit(FAN_CLOSE_WRITE, outside, other);
    int c = emit(FAN_MODIFY, root, other);
    require(fan.drain(db, recheck) && recheck.empty(), "unrelated traffic queued work");
    int d = emit(FAN_MODIFY, inside, other);
    int e = emit(FAN_CLOSE_WRITE, inside, other);
    require(fan.drain(db, recheck) && recheck.size() == 1 && recheck.count({st.st_dev, st.st_ino}),
            "expected one inode hint");
    fan.publish(db);
    require(db.get("fanotify_hits") == "1" && db.get("fanotify_active") == "1", "counters");
    emit(FAN_Q_OVERFLOW, -1, 0);
    int f = emit(FAN_MODIFY, inside, other);
    require(!fan.drain(db, recheck) && fan.fd() < 0, "overflow must request one repair");
    fan.start(root, true);
    require(fan.fd() < 0 && fan.drain(db, recheck), "overflow fallback must be stable");
    fan.publish(db);
    require(db.get("fanotify_overflows") == "1" && db.get("fanotify_active") == "0", "overflow counters");
    for (int file : {a,b,c,d,e,f})
        require(fcntl(file, F_GETFD) == -1 && errno == EBADF, "event fd leak");
    deny = true;
    FanJournal refused;
    refused.start(root, true);
    refused.publish(db);
    require(refused.fd() < 0 && refused.drain(db, recheck), "unexpected repair on startup");
    require(db.get("fanotify_errno") == std::to_string(EPERM), "missing errno");
    for (int file : {stream,root,inside,outside}) close(file);
}
