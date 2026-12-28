#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu
umask 022
cd "$(dirname "$0")/.."
version=$(cat VERSION)
case $version in ''|*[!0-9.]*) echo 'Invalid VERSION' >&2; exit 1 ;; esac
printf '%s\n' "$version" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$'
arch=$(dpkg --print-architecture)
case $arch in
    amd64) machine='Advanced Micro Devices X86-64' ;;
    arm64) machine='AArch64' ;;
    *) echo "Unsupported Debian architecture $arch. Use make install." >&2; exit 1 ;;
esac
maintainer=${DEBMAINTAINER:-'Flashdu maintainers <262070388+scoobydont-666@users.noreply.github.com>'}
case "$maintainer" in *[[:cntrl:]]*) echo 'Invalid maintainer' >&2; exit 1 ;; esac
make flashdu
for program in ./flashdu ./flashdu-core; do
    LC_ALL=C readelf -h "$program" | grep -Eq "Machine: +$machine$"
    test "$("$program" --version)" = "flashdu $version"
done

dest=${1:-.}
mkdir -p "$dest"
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
make install PREFIX=/usr DESTDIR="$stage"
install -Dm644 packaging/flashdu.service "$stage/usr/lib/systemd/user/flashdu.service"
install -Dm644 packaging/flashdu-root.service "$stage/usr/lib/systemd/system/flashdu-root.service"
install -Dm644 README.md "$stage/usr/share/doc/flashdu/README.md"
install -Dm644 LICENSE "$stage/usr/share/doc/flashdu/copyright"
cp -R docs integrations extras "$stage/usr/share/doc/flashdu/"
mkdir -p "$stage/DEBIAN" "$stage/usr/share/man/man1"
gzip -n -9 -c packaging/flashdu.1 >"$stage/usr/share/man/man1/flashdu.1.gz"
# Preinst also covers upgrades from releases without a prerm hook.
for script in preinst prerm; do
    install -m755 packaging/stop-watchers "$stage/DEBIAN/$script"
done
for script in postinst postrm; do
    install -m755 packaging/reload-units "$stage/DEBIAN/$script"
done
cat >"$stage/DEBIAN/control" <<CONTROL
Package: flashdu
Version: $version
Section: utils
Priority: optional
Architecture: $arch
Maintainer: $maintainer
Homepage: https://github.com/scoobydont-666/flashdu
Installed-Size: $(du -sk "$stage/usr" | cut -f1)
Depends: libc6 (>= 2.38), libstdc++6 (>= 11), libgcc-s1, libsqlite3-0 (>= 3.38), libssl3t64 | libssl3, init-system-helpers (>= 1.66)
Description: Incremental local disk usage index and native query client
 Maintains directory totals with inotify and SQLite. Includes optional user
 and system services. Neither service starts during package installation.
CONTROL
chmod 755 "$stage"
if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    find "$stage" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
fi
dpkg-deb --root-owner-group --build "$stage" "$dest/flashdu_${version}_${arch}.deb"
