#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Disposable loop devices on a dedicated Ubuntu hosted VM. Only the isolated mark test needs root.
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true && ${RUNNER_ENVIRONMENT:-} == github-hosted && $EUID != 0 ]] || {
    echo "This mount fixture requires a disposable GitHub-hosted runner." >&2
    exit 1
}
case "${1:-}" in test|test-asan) target=$1 ;; *) exit 2 ;; esac
base=$(mktemp -d "${RUNNER_TEMP:?}/flashdu-fs.XXXXXX")
mounts=()
cleanup() {
    local i
    for (( i=${#mounts[@]}-1; i>=0; i-- )); do
        sudo umount -- "${mounts[i]}" || exit 1
    done
    rm -rf -- "$base"
}
trap cleanup EXIT

# mkfs is given only fresh regular files. No existing block device is selected.
for fs in ext4 xfs; do
    mkdir "$base/$fs"
    truncate -s 2G "$base/$fs.img"
    "mkfs.$fs" -q "$base/$fs.img"
    sudo mount -t "$fs" -o loop,nodev,nosuid "$base/$fs.img" "$base/$fs"
    mounts+=("$base/$fs")
    sudo chown "$(id -u):$(id -g)" "$base/$fs"
done

# Use a normal OverlayFS mount for the whole suite. Also exercise a split
# backing store where non-directories deliberately have different st_dev.
for kind in overlay split; do
    upper="$base/ext4/$kind"
    if [[ $kind == split ]]; then upper="$base/xfs/$kind"; fi
    lower="$base/ext4/lower-$kind"
    mkdir -p "$upper/upper" "$upper/work" "$lower" "$base/$kind"
    printf abcd >"$lower/lower-file"
    sudo mount -t overlay overlay -o "nodev,nosuid,lowerdir=$lower,upperdir=$upper/upper,workdir=$upper/work,xino=off" "$base/$kind"
    mounts+=("$base/$kind")
done

for fs in ext4 xfs overlay; do
    test "$(findmnt -n -o FSTYPE --target "$base/$fs")" = "$fs"
    echo "::group::$target on $fs"
    mkdir "$base/$fs/tests"
    TMPDIR="$base/$fs/tests" make "$target"
    echo '::endgroup::'
done

if [[ $target == test ]]; then
    # Only these two fixtures use the extra privileges needed for a filesystem
    # mark. The watched root and the database live on a disposable volume.
    sudo env TMPDIR="$base/ext4/tests" FLASHDU_REQUIRE_FS_MARK=1 \
        python3 tests/kernel.py KernelTest.test_filesystem_watch KernelTest.test_requested_mode
    # GNU du -x implementations vary when non-directories have another dev.
    # This tree has no nested mounts, so compare with GNU du without -x.
    root="$base/split"
    printf 'payload' >"$root/upper-file"
    ln "$root/upper-file" "$root/other-name"
    ln -s lower-file "$root/link"
    test "$(stat -c %d "$root")" != "$(stat -c %d "$root/upper-file")"
    db="$base/state.db"
    ./flashdu --db "$db" scan "$root"
    compare_tree() {
        local bytes
        bytes=$(du -s -B1 "$root" | cut -f1)
        ./flashdu --db "$db" --json -s "$root" |
            jq -e --argjson bytes "$bytes" --argjson length "$1" \
                '.[0] | .items == 4 and .allocated == $bytes and .apparent == $length'
    }
    compare_tree 21 # 4-byte lower file + 7-byte upper inode + 10-byte symlink
    ./flashdu --db "$db" watch "$root" --rescan-sec 0 &
    watcher=$!
    trap 'kill "$watcher" 2>/dev/null || true; wait "$watcher" || true; cleanup' EXIT
    for _ in {1..100}; do
        if ./flashdu --db "$db" status --require-live >/dev/null 2>&1; then break; fi
        sleep .1
    done
    ./flashdu --db "$db" status --require-live
    printf xyz >>"$root/other-name"
    for _ in {1..100}; do
        if compare_tree 24 >/dev/null; then break; fi
        sleep .1
    done
    compare_tree 24
    kill "$watcher"
    wait "$watcher"
    trap cleanup EXIT
    TMPDIR="$base/xfs/tests" make fuzz
fi
