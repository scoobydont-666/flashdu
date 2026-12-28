// SPDX-License-Identifier: MIT
// Link-only syscall wrappers exercise the real nonblocking stream parser
// without requiring filesystem mark privileges or changing kernel settings.
#include "fs_events.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/fanotify.h>
#include <sys/inotify.h>
#include <sys/vfs.h>
#include <tuple>
#include <unistd.h>

#if defined(FAN_REPORT_DFID_NAME) && defined(FAN_MARK_FILESYSTEM)
namespace {
using Packet = std::vector<unsigned char>;
using Meta = fanotify_event_metadata;
using Info = fanotify_event_info_fid;
using Message = std::tuple<int64_t,std::string,uint32_t>;
int stream = -1;
int init_error = 0, mark_error = 0, handle_error = 0;
uint64_t identity = 17;
struct statfs volume{};

void require(bool value, const char* what) {
    if (!value) throw std::runtime_error(what);
}

Packet record(uint64_t mask, const std::string& name, uint64_t id = 17, int type = 1) {
    Meta m{};
    m.vers = FANOTIFY_METADATA_VERSION;
    m.fd = FAN_NOFD;
    m.metadata_len = sizeof m;
    m.pid = getpid() + 1;
    m.mask = mask;
    Info info{};
    std::memcpy(&info.fsid, &volume.f_fsid, sizeof info.fsid);
    info.hdr.info_type = FAN_EVENT_INFO_TYPE_DFID_NAME;
    file_handle handle{};
    handle.handle_type = type;
    handle.handle_bytes = sizeof id;
    const size_t prefix = sizeof info + sizeof handle + sizeof id;
    info.hdr.len = (prefix + name.size() + 1 + 3) & ~size_t(3);
    m.event_len = m.metadata_len + info.hdr.len;
    Packet bytes(m.event_len);
    std::memcpy(bytes.data(), &m, sizeof m);
    auto* p = bytes.data() + sizeof m;
    std::memcpy(p, &info, sizeof info);
    std::memcpy(p + sizeof info, &handle, sizeof handle);
    std::memcpy(p + sizeof info + sizeof handle, &id, sizeof id);
    std::memcpy(p + prefix, name.c_str(), name.size() + 1);
    return bytes;
}

void send_packet(const Packet& bytes) {
    require(write(stream, bytes.data(), bytes.size()) == ssize_t(bytes.size()), "event write");
}

template<class T>
void put(Packet& bytes, size_t at, T value) {
    require(at + sizeof value <= bytes.size(), "bad test offset");
    std::memcpy(bytes.data() + at, &value, sizeof value);
}
} // namespace

extern "C" int __wrap_fanotify_init(unsigned flags, unsigned file_flags) {
    require(flags == (FAN_CLOEXEC | FAN_NONBLOCK | FAN_CLASS_NOTIF | FAN_REPORT_DFID_NAME),
            "group flags");
    require((file_flags & O_ACCMODE) == O_RDONLY, "read only");
    if (init_error) { errno = init_error; return -1; }
    if (stream >= 0) close(stream);
    int ends[2];
    require(pipe2(ends, O_NONBLOCK | O_CLOEXEC) == 0, "pipe");
    stream = ends[1];
    return ends[0];
}

extern "C" int __wrap_fanotify_mark(int, unsigned flags, uint64_t mask, int, const char* path) {
    require(flags == (FAN_MARK_ADD | FAN_MARK_FILESYSTEM) && !path, "wrong mark");
    constexpr uint64_t needed = FAN_ONDIR | FAN_MOVE | FAN_ATTRIB | FAN_MODIFY |
        FAN_CREATE | FAN_DELETE | FAN_CLOSE_WRITE | FAN_MOVE_SELF | FAN_DELETE_SELF;
    require(mask == needed, "wrong event mask");
    if (mark_error) { errno = mark_error; return -1; }
    return 0;
}

extern "C" int __wrap_name_to_handle_at(int, const char* name, file_handle* handle,
                                        int* mount, int flags) {
    require(name && !*name && (flags & AT_EMPTY_PATH), "must use pinned directory");
    require(handle->handle_bytes >= sizeof identity, "short handle buffer");
#ifdef AT_HANDLE_FID
    if (flags & AT_HANDLE_FID) { errno = EINVAL; return -1; } // legacy retry
#endif
    if (handle_error) { errno = handle_error; return -1; }
    *mount = 100;
    handle->handle_bytes = sizeof identity;
    handle->handle_type = 1;
    std::memcpy(reinterpret_cast<unsigned char*>(handle) + sizeof *handle, &identity, sizeof identity);
    return 0;
}

int main(int argc, char** argv) {
    int root = open(argc > 1 ? argv[1] : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    require(root >= 0 && fstatfs(root, &volume) == 0, "directory fixture");
    DB db(":memory:", false);
    db.exec("CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT)");
    std::vector<Message> got;
    auto collect = [&](int64_t id, const std::string& name, uint32_t mask) {
        got.emplace_back(id, name, mask);
    };
    FilesystemEvents fs;
    require(!fs.start(root, false) && stream == -1, "must opt in");
    require(fs.start(root, true) && fs.track(1, root), "root mark");
    identity = 18;
    require(fs.track(7, root), "second handle");
    identity = 17;
    send_packet(record(FAN_CREATE, "unrelated", 99));
    send_packet(record(FAN_CREATE, "other-type", 17, 2));
    auto self = record(FAN_MODIFY, "own");
    put(self, offsetof(Meta, pid), int32_t(getpid()));
    send_packet(self);
    require(fs.drain(collect) && got.empty(), "outside tree or own event");
    send_packet(record(FAN_MOVED_FROM | FAN_ONDIR, "from"));
    send_packet(record(FAN_MOVED_TO | FAN_ONDIR, "to", 18));
    send_packet(record(FAN_ATTRIB | FAN_ONDIR, ".", 18));
    send_packet(record(FAN_MODIFY | FAN_CLOSE_WRITE, "payload\xff"));
    send_packet(record(FAN_MOVE_SELF | FAN_ONDIR, "."));
    require(fs.drain(collect), "valid batch");
    require(got == std::vector<Message>{{1, "from", IN_MOVED_FROM | IN_ISDIR},
            {7, "to", IN_MOVED_TO | IN_ISDIR}, {7, "", IN_ATTRIB | IN_ISDIR},
            {1, "payload\xff", IN_MODIFY | IN_CLOSE_WRITE}, {1, "", IN_MOVE_SELF | IN_ISDIR}},
            "event translation");
    fs.forget(7);
    send_packet(record(FAN_DELETE, "gone", 18));
    require(fs.drain(collect) && got.size() == 5, "retired handle");
    fs.publish(db);
    require(db.get("fanotify_fs_active") == "1" && db.get("fanotify_fs_hits") == "5" &&
            db.get("fanotify_fs_directories") == "1", "status counters");
    Meta overflow{};
    overflow.vers = FANOTIFY_METADATA_VERSION;
    overflow.metadata_len = overflow.event_len = sizeof overflow;
    overflow.mask = FAN_Q_OVERFLOW;
    overflow.fd = FAN_NOFD;
    Packet packet(sizeof overflow);
    put(packet, 0, overflow);
    send_packet(packet);
    require(!fs.drain(collect) && fs.fd() == -1 && !fs.start(root, true), "overflow fallback");
    fs.publish(db);
    require(db.get("fanotify_fs_overflows") == "1" && db.get("fanotify_fs_active") == "0" &&
            db.get("fanotify_fs_errno") == std::to_string(EOVERFLOW), "loss counters");

    got.clear();
    auto invalid = [&](const Packet& bytes) {
        FilesystemEvents bad;
        require(bad.start(root, true, true) && bad.track(1, root), "start parser");
        send_packet(bytes);
        require(!bad.drain(collect) && bad.fd() < 0 && got.empty(), "must reject bad data");
        require(!bad.start(root, true, true), "loss must switch to inotify");
    };
    invalid(Packet(3));
    invalid(record(FAN_CREATE, ""));
    invalid(record(FAN_CREATE, ".."));
    invalid(record(FAN_DELETE, "."));
    invalid(record(FAN_CREATE, "part/file"));
    invalid(record(FAN_OPEN_PERM, "unexpected"));
    auto missing = record(FAN_CREATE, "abc");
    missing.back() = 'd';
    invalid(missing);
    auto truncated = record(FAN_CREATE, "abc");
    truncated.pop_back();
    invalid(truncated);
    auto unknown = record(FAN_CREATE, "abc");
    unknown[sizeof(Meta)] = FAN_EVENT_INFO_TYPE_FID;
    invalid(unknown);
    auto mismatch = record(FAN_CREATE, "abc");
    mismatch[sizeof(Meta) + offsetof(Info, fsid)] ^= 1;
    invalid(mismatch);
    auto oversized = record(FAN_CREATE, "abc");
    put(oversized, sizeof(Meta) + sizeof(Info), UINT32_MAX);
    invalid(oversized);
    auto badfd = record(FAN_CREATE, "abc");
    int foreign = dup(root);
    require(foreign >= 0, "dup");
    put(badfd, offsetof(Meta, fd), int32_t(foreign));
    invalid(badfd);
    require(fcntl(foreign, F_GETFD) == -1 && errno == EBADF, "unexpected fd leaked");

    FilesystemEvents collision;
    require(collision.start(root, true) && collision.track(1, root) &&
            !collision.track(2, root) && collision.fd() < 0, "ambiguous directory");
    FilesystemEvents unsupported;
    handle_error = EOPNOTSUPP;
    require(unsupported.start(root, true, true) && !unsupported.track(1, root) &&
            unsupported.fd() < 0 && unsupported.error_code() == EOPNOTSUPP, "unsupported directory handles");
    FilesystemEvents unmarked;
    mark_error = ENODEV;
    require(!unmarked.start(root, true) && unmarked.fd() < 0, "unsupported mark");
    FilesystemEvents denied;
    init_error = EPERM;
    require(!denied.start(root, true, true) && denied.fd() < 0 && denied.error_code() == EPERM, "missing permissions");
    close(stream);
    close(root);
}
#else
int main() { return 0; } // Build supports only the fallback.
#endif
