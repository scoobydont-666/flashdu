// Test-only watcher. Change the metadata returned to the indexer without
// loading a shim into the CLI, sanitizers, SQLite or other processes.
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

namespace {
int fixture_stat(int fd, const char* path, struct stat* st, int flags) {
    int rc = fstatat(fd, path, st, flags);
    if (rc) return rc;
    // Distinct hard-link groups with the same synthetic inode number.
    if (!std::strncmp(path, "red-", 4) || !std::strncmp(path, "blue-", 5) ||
        !std::strcmp(path, "fixture-link")) {
        st->st_dev = 0x7fffff00u + static_cast<unsigned char>(path[0]);
        st->st_ino = 123;
    }
    // Simulate delayed reclaim just before the second timer observation.
    // Only the metadata changes. No writes or additional events are issued.
    static unsigned reads = 0;
    if (!std::strcmp(path, "speculative") && ++reads <= 2)
        st->st_blocks = 64 * 1024 * 1024 / 512;
    return 0;
}

#ifdef STATX_MNT_ID
int fixture_statx(int fd, const char* name, int flags, unsigned mask, struct statx* sx) {
    const char* mode = std::getenv("FLASHDU_FIXTURE_MODE");
    if (mode && !std::strcmp(mode, "legacy")) {
        errno = ENOSYS;
        return -1;
    }
    if (mode && !std::strcmp(mode, "mount")) {
        if (!std::strcmp(name, "unreadable-mount")) {
            errno = EIO;
            return -1;
        }
        *sx = {};
        sx->stx_mask = STATX_MNT_ID;
        sx->stx_mnt_id = !std::strcmp(name, "other-mount") ? 43 : 42;
        return 0;
    }
    return statx(fd, name, flags, mask, sx);
}
#endif
}

// Keep these substitutions independent of glibc's large-file symbol aliases.
#ifdef STATX_MNT_ID
#define statx(...) fixture_statx(__VA_ARGS__)
#endif
#include "../src/kernel.cpp"
#undef statx
#define fstatat(...) fixture_stat(__VA_ARGS__)
#include "../src/index.cpp"
#undef fstatat
