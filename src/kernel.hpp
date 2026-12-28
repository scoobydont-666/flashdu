#pragma once

#include "common.hpp"
#include <memory>
#include <sys/types.h>
#include <unordered_set>

int kernel_command(const Options& opt);

// Optional mount-level hints. Inotify and reconciliation remain authoritative.
class FanJournal {
    int group = -1;
    int error = 0;
    dev_t device = 0;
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
    bool drain(DB& db, std::unordered_set<ino_t>& recheck);
    void publish(DB& db) const;
};
