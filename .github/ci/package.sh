#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
version=$(cat VERSION)
arch=$(dpkg --print-architecture)
export SOURCE_DATE_EPOCH
SOURCE_DATE_EPOCH=$(git show -s --format=%ct HEAD)
packaging/build-deb.sh build/dist
package="build/dist/flashdu_${version}_${arch}.deb"
test "$(dpkg-deb --field "$package" Version)" = "$version"
test "$(dpkg-deb --field "$package" Architecture)" = "$arch"
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/flashdu-package.XXXXXX")
trap 'rm -rf "$work"' EXIT
packaging/build-deb.sh "$work"
cmp "$package" "$work/${package##*/}"
sha256sum "$package"
dpkg-deb --raw-extract "$package" "$work/extracted"
exe="$work/extracted/usr/bin/flashdu"
cmp ./flashdu "$exe"
cmp ./flashdu-core "$exe-core"
test "$("$exe" --version)" = "flashdu $version"
for script in preinst postinst prerm postrm; do
    hook="$work/extracted/DEBIAN/$script"
    test -x "$hook"
    sh -n "$hook"
done
mkdir "$work/tree"
printf 'flashdu' >"$work/tree/sample"
"$exe" --db "$work/usage.db" scan "$work/tree"
"$exe" --db "$work/usage.db" --json -s "$work/tree" |
    jq -e 'length == 1 and .[0].apparent == 7 and .[0].items == 2'
