// SPDX-License-Identifier: MIT
#include "fs_events.hpp"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/fanotify.h>
#include <sys/inotify.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace {
#if defined(FAN_REPORT_DFID_NAME) && defined(FAN_MARK_FILESYSTEM)
constexpr uint64_t entries = FAN_CREATE | FAN_DELETE | FAN_MOVED_FROM | FAN_MOVED_TO;
constexpr uint64_t watch = entries | FAN_ONDIR | FAN_MODIFY | FAN_CLOSE_WRITE |
                           FAN_ATTRIB | FAN_MOVE_SELF | FAN_DELETE_SELF;
// The two Linux APIs share these event bits. The reader never emits
// permission, overflow or administrative bits to the directory reconciler.
static_assert(FAN_ONDIR == IN_ISDIR && FAN_CREATE == IN_CREATE && FAN_DELETE == IN_DELETE &&
              FAN_MOVED_FROM == IN_MOVED_FROM && FAN_MOVED_TO == IN_MOVED_TO &&
              FAN_MODIFY == IN_MODIFY && FAN_CLOSE_WRITE == IN_CLOSE_WRITE &&
              FAN_ATTRIB == IN_ATTRIB && FAN_MOVE_SELF == IN_MOVE_SELF &&
              FAN_DELETE_SELF == IN_DELETE_SELF);

std::string key(int type, const unsigned char* bytes, unsigned size) {
    std::string result(reinterpret_cast<const char*>(&type), sizeof type);
    result.append(reinterpret_cast<const char*>(bytes), size);
    return result;
}
#endif
} // namespace

FilesystemEvents::~FilesystemEvents() { reset(); }

void FilesystemEvents::reset() {
    if (group >= 0) close(group);
    group = -1;
    ids.clear();
    handles.clear();
}

bool FilesystemEvents::fail(int err) {
    if (!error) {
        error = err ? err : EIO;
        if (!silent)
            std::fprintf(stderr, "flashdu: filesystem fanotify unavailable (%s), switching to inotify\n",
                         std::strerror(error));
    }
    reset();
    return false;
}

bool FilesystemEvents::start(int root_fd, bool requested, bool quiet) {
    reset();
    silent = quiet;
    // Do not repeatedly attempt a broken source on every reconciliation.
    if (!requested || error) return false;
#if defined(FAN_REPORT_DFID_NAME) && defined(FAN_MARK_FILESYSTEM)
    struct statfs st{};
    if (fstatfs(root_fd, &st)) return fail(errno);
    static_assert(sizeof st.f_fsid == sizeof filesystem);
    std::memcpy(&filesystem, &st.f_fsid, sizeof filesystem);
    group = fanotify_init(FAN_CLOEXEC | FAN_NONBLOCK | FAN_CLASS_NOTIF | FAN_REPORT_DFID_NAME,
                          O_RDONLY | O_LARGEFILE | O_CLOEXEC);
    if (group < 0) return fail(errno);
    if (fanotify_mark(group, FAN_MARK_ADD | FAN_MARK_FILESYSTEM, watch, root_fd, nullptr))
        return fail(errno);
    return true;
#else
    (void)root_fd;
    return fail(ENOTSUP);
#endif
}

bool FilesystemEvents::track(int64_t id, int dir_fd) {
    if (group < 0) return false;
    alignas(file_handle) unsigned char storage[sizeof(file_handle) + MAX_HANDLE_SZ]{};
    auto* handle = new (storage) file_handle{};
    int mount = 0;
    auto capture = [&](int flags) {
        handle->handle_bytes = MAX_HANDLE_SZ;
        return name_to_handle_at(dir_fd, "", handle, &mount, AT_EMPTY_PATH | flags);
    };
#ifdef AT_HANDLE_FID
    int rc = capture(AT_HANDLE_FID);
    if (rc && errno == EINVAL) rc = capture(0); // Linux before 6.5
#else
    int rc = capture(0);
#endif
    if (rc) return fail(errno);
#if defined(FAN_REPORT_DFID_NAME) && defined(FAN_MARK_FILESYSTEM)
    if (!handle->handle_bytes || handle->handle_bytes > MAX_HANDLE_SZ) return fail(EOVERFLOW);
    auto identity = key(handle->handle_type, storage + sizeof(file_handle), handle->handle_bytes);
    if (!ids.emplace(identity, id).second || !handles.emplace(id, std::move(identity)).second)
        return fail(EEXIST);
    return true;
#else
    (void)id;
    return fail(ENOTSUP);
#endif
}

void FilesystemEvents::forget(int64_t id) {
    auto it = handles.find(id);
    if (it == handles.end()) return;
    ids.erase(it->second);
    handles.erase(it);
}

bool FilesystemEvents::drain(const Emit& emit) {
    if (group < 0) return true;
#if defined(FAN_REPORT_DFID_NAME) && defined(FAN_MARK_FILESYSTEM)
    // We requested only DFID_NAME. Exactly one name record should follow
    // each metadata header. Treat unknown or truncated data as lost coverage.
    using Meta = fanotify_event_metadata;
    using Info = fanotify_event_info_fid;
    static_assert(sizeof(Info::fsid) == sizeof filesystem);
    constexpr size_t prefix = sizeof(Info) + sizeof(file_handle);
    unsigned char buffer[65536];
    for (int pass = 0; pass < 32; ++pass) {
        auto count = read(group, buffer, sizeof buffer);
        if (count < 0) {
            if (errno == EINTR || errno == EAGAIN) return true;
            return fail(errno);
        }
        if (!count) return fail(EIO);
        auto total = static_cast<size_t>(count);
        for (size_t pos = 0; pos < total;) {
            Meta event{};
            if (total - pos < sizeof event) return fail(EPROTO);
            std::memcpy(&event, buffer + pos, sizeof event);
            if (event.fd >= 0) close(event.fd);
            if (event.vers != FANOTIFY_METADATA_VERSION || event.metadata_len != sizeof event ||
                event.event_len < sizeof event || event.event_len > total - pos ||
                event.fd != FAN_NOFD) return fail(EPROTO);
            if (event.mask & FAN_Q_OVERFLOW) {
                ++overflows;
                return fail(EOVERFLOW);
            }
            if (!(event.mask & ~uint64_t(FAN_ONDIR)) || (event.mask & ~watch)) return fail(EPROTO);
            const auto* info = buffer + pos + sizeof event;
            const auto length = event.event_len - sizeof event;
            pos += event.event_len;
            if (length < prefix + 1) return fail(EPROTO);
            Info fid{};
            file_handle handle{};
            std::memcpy(&fid, info, sizeof fid);
            std::memcpy(&handle, info + sizeof fid, sizeof handle);
            if (fid.hdr.info_type != FAN_EVENT_INFO_TYPE_DFID_NAME || fid.hdr.len != length ||
                std::memcmp(&fid.fsid, &filesystem, sizeof filesystem) != 0 ||
                !handle.handle_bytes || handle.handle_bytes > MAX_HANDLE_SZ ||
                handle.handle_bytes >= length - prefix) return fail(EPROTO);
            const auto* encoded = info + prefix;
            const char* name = reinterpret_cast<const char*>(encoded + handle.handle_bytes);
            const auto extent = length - prefix - handle.handle_bytes;
            const auto* end = static_cast<const char*>(std::memchr(name, 0, extent));
            if (!end || end == name || end - name > NAME_MAX ||
                extent - static_cast<size_t>(end - name) > 4 || std::memchr(name, '/', end - name) ||
                !std::strcmp(name, "..")) return fail(EPROTO);
            const bool self = !std::strcmp(name, ".");
            if (self && (event.mask & entries)) return fail(EPROTO);
            ++events;
            if (event.pid == getpid()) continue;
            auto it = ids.find(key(handle.handle_type, encoded, handle.handle_bytes));
            if (it == ids.end()) continue; // unrelated parent on the same filesystem
            ++hits;
            emit(it->second, self ? std::string{} : std::string(name, end),
                 static_cast<uint32_t>(event.mask));
        }
    }
    return true;
#else
    (void)emit;
    return fail(ENOTSUP);
#endif
}

void FilesystemEvents::publish(DB& db) const {
    db.put("fanotify_fs_active", group >= 0 ? "1" : "0");
    db.put("fanotify_fs_errno", std::to_string(error));
    db.put("fanotify_fs_events", std::to_string(events));
    db.put("fanotify_fs_hits", std::to_string(hits));
    db.put("fanotify_fs_overflows", std::to_string(overflows));
    db.put("fanotify_fs_directories", std::to_string(ids.size()));
}
