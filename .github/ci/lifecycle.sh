#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Only use a fresh, disposable GitHub-hosted Ubuntu 24.04 VM with PID 1 systemd.
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true && ${RUNNER_ENVIRONMENT:-} == github-hosted &&
   $EUID != 0 && $(cat /proc/1/comm) == systemd && $(lsb_release -rs) == 24.04 ]] || {
    echo 'A disposable Ubuntu 24.04 GitHub-hosted runner with systemd is required.' >&2
    exit 1
}
if dpkg-query -W flashdu >/dev/null 2>&1 || command -v flashdu >/dev/null ||
   [[ -e /var/lib/flashdu || -e /run/systemd/system/flashdu-root.service.d ]]; then
    echo 'Refusing to modify an existing installation.' >&2
    exit 1
fi
version=$(cat VERSION)
package="build/dist/flashdu_${version}_$(dpkg --print-architecture).deb"
service=flashdu-root.service
dropin="/run/systemd/system/$service.d"
work=$(mktemp -d "${RUNNER_TEMP:?}/flashdu-lifecycle.XXXXXX")
cleanup() {
    if [[ $? != 0 ]]; then sudo journalctl --no-pager -u "$service" -n 60 || true; fi
    sudo systemctl stop "$service" 2>/dev/null || true
    sudo rm -f -- "$dropin/test.conf"
    sudo rmdir -- "$dropin" || true
    sudo systemctl daemon-reload
    rm -rf -- "$work"
}
trap cleanup EXIT
mkdir "$work/tree"
printf sample > "$work/tree/file"
sudo mkdir "$dropin"
# Keep the packaged unit's notification contract, isolation and state paths.
# Limit test indexing to the generated fixture and exercise rapid watchdog pings.
sudo tee "$dropin/test.conf" > /dev/null <<UNIT
[Service]
ExecStart=
ExecStart=/usr/bin/flashdu --db /var/lib/flashdu/root.db watch $work/tree
WatchdogSec=6s
TimeoutStartSec=30s
UNIT

# Exercise upgrades from a package predating maintainer scripts.
dpkg-deb --raw-extract "$package" "$work/old"
sed -i "s/^Version:.*/Version: $version~fixture/" "$work/old/DEBIAN/control"
rm "$work/old/DEBIAN/"{preinst,prerm,postinst,postrm}
dpkg-deb --root-owner-group --build "$work/old" "$work/previous.deb"
sudo dpkg -i "$work/previous.deb"
sudo systemctl daemon-reload
if systemctl is-active --quiet "$service"; then exit 1; fi
sudo systemctl start "$service"
sudo dpkg -i "$package"
if systemctl is-active --quiet "$service"; then exit 1; fi
test "$(flashdu --version)" = "flashdu $version"
sudo systemd-analyze verify --man=no /usr/lib/systemd/{user/flashdu,system/flashdu-root}.service
sudo systemctl start "$service"
test "$(systemctl show -p Type --value "$service")" = notify
pid=$(systemctl show -p MainPID --value "$service")
test "$pid" -gt 1
query=(sudo /usr/bin/flashdu --db /var/lib/flashdu/root.db)
"${query[@]}" status --json | jq -e '.state == "ready" and .errors == 0'
"${query[@]}" --require-live -sb "$work/tree" | grep -Eq '^6[[:space:]]'
printf more >> "$work/tree/file"
sleep 8
test "$(systemctl show -p MainPID --value "$service")" = "$pid"
test "$(systemctl show -p NRestarts --value "$service")" = 0
"${query[@]}" --require-live -sb "$work/tree" | grep -Eq '^10[[:space:]]'
sudo dpkg --purge flashdu
if systemctl is-active --quiet "$service" || [[ -e /usr/bin/flashdu ]]; then exit 1; fi
sudo test -f /var/lib/flashdu/root.db
