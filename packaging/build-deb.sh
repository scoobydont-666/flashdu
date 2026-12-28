#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
make flashdu
test "$(dpkg --print-architecture)" = amd64 || { echo 'Use make install on other architectures.' >&2; exit 1; }
dest=${1:-.}
mkdir -p "$dest"
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
make install PREFIX=/usr DESTDIR="$stage"
install -Dm644 packaging/flashdu.service "$stage/usr/lib/systemd/user/flashdu.service"
install -Dm644 packaging/flashdu-root.service "$stage/usr/lib/systemd/system/flashdu-root.service"
install -Dm644 README.md "$stage/usr/share/doc/flashdu/README.md"
install -Dm644 LICENSE "$stage/usr/share/doc/flashdu/copyright"
cp -R docs "$stage/usr/share/doc/flashdu/"
cp -R integrations extras "$stage/usr/share/doc/flashdu/"
mkdir -p "$stage/DEBIAN" "$stage/usr/share/man/man1"
gzip -n -9 -c packaging/flashdu.1 >"$stage/usr/share/man/man1/flashdu.1.gz"
cat >"$stage/DEBIAN/control" <<CONTROL
Package: flashdu
Version: 1.1.0
Section: utils
Priority: optional
Architecture: amd64
Maintainer: Flashdu local build <local@localhost>
Installed-Size: $(du -sk "$stage/usr" | cut -f1)
Depends: libc6 (>= 2.38), libstdc++6 (>= 11), libgcc-s1, libsqlite3-0 (>= 3.38), libssl3t64 | libssl3
Description: Incremental local disk usage index and native query client
 Maintains directory totals with inotify and SQLite. Includes optional user
 and system services. Neither service starts during package installation.
CONTROL
chmod 755 "$stage"
dpkg-deb --root-owner-group --build "$stage" "$dest/flashdu_1.1.0_amd64.deb"
