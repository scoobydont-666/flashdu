#pragma once

#include "common.hpp"
#include <memory>
#include <sys/types.h>
#include <sys/stat.h>
#include <unordered_set>

struct InodeKey {
    dev_t dev;
    ino_t ino;
    bool operator==(const InodeKey& other) const noexcept {
        return dev == other.dev && ino == other.ino;
    }
    bool operator<(const InodeKey& other) const noexcept {
        return dev != other.dev ? dev < other.dev : ino < other.ino;
    }
};
struct InodeHash {
    size_t operator()(const InodeKey& key) const noexcept {
        return std::hash<uint64_t>{}(uint64_t(key.dev) * 0x9e3779b97f4a7c15ULL ^ key.ino);
    }
};
using InodeSet = std::unordered_set<InodeKey, InodeHash>;

// OverlayFS may synthesize distinct st_dev values within a single mount.
// On kernels without mount IDs, compare devices only at directory boundaries.
class MountBoundary {
    dev_t device = 0;
    uint64_t mount_id = 0;
    bool known = false;
public:
    bool reset(int root_fd, const struct stat& st);
    // Empty name checks an opened file descriptor. False with errno == 0
    // means an intentional boundary; nonzero errno reports a lookup failure.
    bool contains(int fd, const char* name, const struct stat& st) const;
};

int kernel_command(const Options& opt);

// Optional mount-level hints. Inotify and reconciliation remain authoritative.
class FanJournal {
    int group = -1;
    int error = 0;
    bool disabled = false;
    int64_t events = 0, hits = 0, overflows = 0;
    std::unique_ptr<Stmt> lookup;
    void close_group();
    bool disable(int err);
public:
    FanJournal() = default;
    FanJournal(const FanJournal&) = delete;
    FanJournal& operator=(const FanJournal&) = delete;
    ~FanJournal();
    void start(int root_fd, bool enabled);
    int fd() const { return group; }
    // False requests one repair after a live stream failure or overflow.
    bool drain(DB& db, InodeSet& recheck);
    void publish(DB& db) const;
};
