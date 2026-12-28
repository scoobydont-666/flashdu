#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Standalone comparison binaries for an ephemeral Linux amd64 runner only.
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true && ${RUNNER_ENVIRONMENT:-} == github-hosted && $EUID != 0 ]] || exit 1
work="${RUNNER_TEMP:?}/comparators"
mkdir -m 700 "$work"
cd "$work"
fetch() {
    local url=$1 digest=$2 tool=$3 member
    curl --proto '=https' --proto-redir '=https' --fail --silent --show-error --location --retry 3 \
      --output "$tool.tgz" "$url"
    printf '%s  %s.tgz\n' "$digest" "$tool" | sha256sum -c -
    # Extract just the expected file to stdout. Do not install on the host.
    member=$(tar -tzf "$tool.tgz" | grep -E "(^|/)$tool(_linux_amd64(_static)?)?$")
    test "$(printf '%s\n' "$member" | wc -l)" = 1
    tar -xzOf "$tool.tgz" -- "$member" > "$tool"
    chmod 700 "$tool"
    "./$tool" --version
}
fetch https://github.com/Byron/dua-cli/releases/download/v3.2.0/dua-v3.2.0-x86_64-unknown-linux-musl.tar.gz \
    063fc6dc41db74008445b79e4fe907afb6cbd93c2e00d5df987c8ae03d621398 dua
fetch https://github.com/dundee/gdu/releases/download/v6.0.0/gdu_linux_amd64_static.tgz \
    c0de68a7f58f69216804d46c3bc24c22a630e770e33081c833cb3a13a6e29d93 gdu
mkdir example
printf 'example\n' >example/file
./dua --format bytes aggregate --no-total "$PWD/example" /dev/null
./gdu -n -c -p -s --no-prefix "$PWD/example"
