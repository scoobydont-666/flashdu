// SPDX-License-Identifier: MIT
#pragma once

#include "common.hpp"
#include <unordered_map>

// One optional Linux filesystem mark. Directory handles are opaque identities,
// never opened or used as paths. Only IDs already admitted by the walker emit
// work. On loss, discard the batch and rebuild under inotify.
class FilesystemEvents {
    int group = -1, error = 0;
    bool silent = false;
    uint64_t filesystem = 0;
    int64_t events = 0, hits = 0, overflows = 0;
    std::unordered_map<std::string, int64_t> ids;
    std::unordered_map<int64_t, std::string> handles;

    void reset();
    bool fail(int err);

public:
    using Emit = std::function<void(int64_t, const std::string&, uint32_t)>;
    FilesystemEvents() = default;
    FilesystemEvents(const FilesystemEvents&) = delete;
    FilesystemEvents& operator=(const FilesystemEvents&) = delete;
    ~FilesystemEvents();
    bool start(int root_fd, bool requested, bool quiet=false);
    int error_code() const { return error; }
    int fd() const { return group; }
    bool track(int64_t id, int dir_fd);
    void forget(int64_t id);
    bool drain(const Emit& emit);
    void lost(int err) { fail(err); }
    void publish(DB& db) const;
};
