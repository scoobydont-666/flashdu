#include "kernel.hpp"
#include "fs_events.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/bpf.h>
#include <sys/fanotify.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
struct FD {
    int fd;
    explicit FD(int n) : fd(n) {}
    FD(const FD&) = delete;
    FD& operator=(const FD&) = delete;
    ~FD() { if (fd >= 0) close(fd); }
};

struct Probe {
    const char* stage;
    int err;
    const char* flag() const { return err ? "false" : "true"; }
    void print(const char* feature) const {
        if (err) std::printf("%s unavailable at %s (%d, %s)\n", feature, stage, err, std::strerror(err));
        else std::printf("%s available\n", feature);
    }
};

constexpr uint64_t WRITE_EVENTS = FAN_MODIFY | FAN_CLOSE_WRITE;

// Use the same mark in the diagnostic and the live reader. Null path selects
// the already opened directory. No permission or content interception.
Probe mount_group(int root_fd, int& group) {
    FD f(fanotify_init(FAN_CLASS_NOTIF | FAN_CLOEXEC | FAN_NONBLOCK,
                       O_RDONLY | O_LARGEFILE | O_CLOEXEC | O_NONBLOCK));
    if (f.fd < 0) return {"fanotify_init", errno};
    if (fanotify_mark(f.fd, FAN_MARK_ADD | FAN_MARK_MOUNT, WRITE_EVENTS, root_fd, nullptr))
        return {"fanotify_mark", errno};
    group = f.fd;
    f.fd = -1;
    return {"fanotify_mark", 0};
}

Probe inotify_probe(int root_fd) {
    FD f(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (f.fd < 0) return {"inotify_init1", errno};
    std::string path = "/proc/self/fd/" + std::to_string(root_fd);
    int wd = inotify_add_watch(f.fd, path.c_str(), IN_ONLYDIR | IN_CREATE | IN_MODIFY);
    return {"inotify_add_watch", wd < 0 ? errno : 0};
}

// A zeroed bpf_attr is forward compatible with kernels having smaller unions.
// No pinned objects, loaded programs or tracepoint attachments in this probe.
Probe bpf_probe() {
#ifdef SYS_bpf
    uint32_t key = 0;
    uint64_t expected = 1, observed = 0;
    union bpf_attr attr{};
    attr.map_type = BPF_MAP_TYPE_ARRAY;
    attr.key_size = sizeof key;
    attr.value_size = sizeof expected;
    attr.max_entries = 1;
    FD f(static_cast<int>(syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof attr)));
    if (f.fd < 0) return {"BPF_MAP_CREATE", errno};
    attr = {};
    attr.map_fd = f.fd;
    attr.key = reinterpret_cast<uintptr_t>(&key);
    attr.value = reinterpret_cast<uintptr_t>(&expected);
    if (syscall(SYS_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof attr))
        return {"BPF_MAP_UPDATE_ELEM", errno};
    attr.value = reinterpret_cast<uintptr_t>(&observed);
    if (syscall(SYS_bpf, BPF_MAP_LOOKUP_ELEM, &attr, sizeof attr))
        return {"BPF_MAP_LOOKUP_ELEM", errno};
    return {"BPF_MAP_LOOKUP_ELEM", observed == expected ? 0 : EIO};
#else
    return {"SYS_bpf", ENOSYS};
#endif
}
} // namespace

bool MountBoundary::reset(int root_fd, const struct stat& st) {
    device = st.st_dev;
    known = false;
#ifdef STATX_MNT_ID
    struct statx sx{};
    if (statx(root_fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &sx) == 0) {
        known = (sx.stx_mask & STATX_MNT_ID) != 0;
        mount_id = sx.stx_mnt_id;
    } else if (errno != ENOSYS && errno != EINVAL) {
        return false;
    }
#else
    (void)root_fd;
#endif
    return true;
}

bool MountBoundary::contains(int fd, const char* name, const struct stat& st) const {
#ifdef STATX_MNT_ID
    if (known) {
        struct statx sx{};
        int flags = *name ? AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT : AT_EMPTY_PATH;
        if (statx(fd, name, flags, STATX_MNT_ID, &sx)) return false;
        if (!(sx.stx_mask & STATX_MNT_ID)) {
            errno = EOPNOTSUPP;
            return false;
        }
        errno = 0;
        return sx.stx_mnt_id == mount_id;
    }
#else
    (void)fd;
    (void)name;
#endif
    errno = 0;
    return !S_ISDIR(st.st_mode) || st.st_dev == device;
}

int kernel_command(const Options& opt) {
    if (opt.paths.size() > 1) throw std::runtime_error("kernel accepts at most one directory");
    const char* path = opt.paths.empty() ? "." : opt.paths.front().c_str();
    FD root(open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC));
    if (root.fd < 0)
        throw std::runtime_error(std::string("kernel probe directory: ") + std::strerror(errno));
    auto in = inotify_probe(root.fd);
    FD mark(-1);
    auto fan = mount_group(root.fd, mark.fd);
    FilesystemEvents fs;
    bool marked = fs.start(root.fd, true, true);
    if (marked) fs.track(1, root.fd);
    Probe fsprobe{marked ? "name_to_handle_at" : "filesystem_mark", fs.error_code()};
    auto bpf = bpf_probe();
    if (opt.json) {
        std::printf("{\"inotify\":%s,\"inotify_errno\":%d,\"inotify_stage\":\"%s\","
                    "\"fanotify_mount\":%s,\"fanotify_errno\":%d,\"fanotify_stage\":\"%s\","
                    "\"fanotify_filesystem\":%s,\"fanotify_fs_errno\":%d,\"fanotify_fs_stage\":\"%s\","
                    "\"ebpf_map\":%s,\"ebpf_errno\":%d,\"ebpf_stage\":\"%s\"}\n",
                    in.flag(), in.err, in.stage, fan.flag(), fan.err, fan.stage,
                    fsprobe.flag(), fsprobe.err, fsprobe.stage, bpf.flag(), bpf.err, bpf.stage);
    } else {
        in.print("inotify directory watch");
        fan.print("fanotify mount write notifications");
        fsprobe.print("fanotify directory handles on one filesystem");
        bpf.print("eBPF temporary array map");
        std::puts("The map probe does not test permission to load or attach tracing programs.");
    }
    if (std::fflush(stdout) || std::ferror(stdout)) throw std::runtime_error("cannot write output");
    return 0;
}

FanJournal::~FanJournal() { close_group(); }

void FanJournal::close_group() {
    if (group >= 0) close(group);
    group = -1;
}

bool FanJournal::disable(int err) {
    close_group();
    error = err;
    disabled = true;
    std::fprintf(stderr, "flashdu: fanotify disabled (%s), continuing with inotify\n",
                 std::strerror(err));
    return false;
}

void FanJournal::start(int root_fd, bool enabled) {
    close_group();
    if (!enabled || disabled) return;
    auto result = mount_group(root_fd, group);
    if (result.err) disable(result.err);
}

bool FanJournal::drain(DB& db, InodeSet& recheck) {
    if (group < 0) return true;
    if (!lookup) lookup = std::make_unique<Stmt>(db,
        "SELECT 1 FROM nodes WHERE ino=? AND kind<>1 AND dev=? LIMIT 1");

    // Bound transient descriptor use and leave time for authoritative inotify
    // processing. Close every valid record before any operation that can throw.
    using Record = fanotify_event_metadata;
    constexpr size_t count = 64;
    unsigned char data[count * sizeof(Record)];
    InodeKey candidates[count];
    const auto self = getpid();
    for (int pass = 0; pass < 8; ++pass) {
        auto n = read(group, data, sizeof data);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) return true;
            return disable(errno);
        }
        if (!n) return disable(EIO);
        size_t size = static_cast<size_t>(n), used = 0;
        int failure = 0;
        for (size_t off = 0; off < size;) {
            if (size - off < sizeof(Record)) return disable(EPROTO);
            Record e{};
            std::memcpy(&e, data + off, sizeof e);
            FD file(e.fd);
            if (e.event_len < sizeof e || e.event_len > size - off) return disable(EPROTO);
            off += e.event_len;
            if (e.vers != FANOTIFY_METADATA_VERSION || e.metadata_len < sizeof e ||
                e.metadata_len > e.event_len) {
                failure = EPROTO;
                continue;
            }
            if (e.mask & FAN_Q_OVERFLOW) {
                ++overflows;
                failure = EOVERFLOW;
                continue;
            }
            if (e.pid == self || !(e.mask & WRITE_EVENTS)) continue;
            ++events;
            struct stat st{};
            if (file.fd < 0 || fstat(file.fd, &st)) {
                failure = file.fd < 0 ? EIO : errno;
                continue;
            }
            // The mount mark already scopes events. Resolve synthetic devices
            // against the indexed identities rather than the root device.
            if (S_ISREG(st.st_mode))
                candidates[used++] = {st.st_dev, st.st_ino};
        }
        if (failure) return disable(failure);
        // Unrelated mount traffic must not trigger a transaction or publish
        // a generation. Resolve hints using only an already indexed identity.
        std::sort(candidates, candidates + used);
        for (size_t i = 0; i < used; ++i) {
            auto key = candidates[i];
            if ((i && key == candidates[i-1]) || recheck.count(key)) continue;
            bool indexed = lookup->bind(1, key.ino).bind(2, key.dev).step();
            lookup->reset();
            if (indexed && recheck.insert(key).second) ++hits;
        }
    }
    return true;
}

void FanJournal::publish(DB& db) const {
    db.put("fanotify_active", group >= 0 ? "1" : "0");
    db.put("fanotify_errno", std::to_string(error));
    db.put("fanotify_events", std::to_string(events));
    db.put("fanotify_hits", std::to_string(hits));
    db.put("fanotify_overflows", std::to_string(overflows));
}
