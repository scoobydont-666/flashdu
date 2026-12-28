# Contributing to Flashdu

Start with a small reproducer or a measurable use case. For a large design change, open a proposal describing what the current index cannot do. Use synthetic paths and data. Read the [conduct guide](CODE_OF_CONDUCT.md) and [private reporting instructions](SECURITY.md).

## Local checks

On Linux with the [build dependencies](docs/operations.md#build-from-source) installed, run the following from a clean checkout.

```sh
make
make test
python3 bench/bench.py --files 100000 --queries 40 --changes 25 --json
```

The test harness uses temporary directories, real watchers, GNU du and Git. Some tests exercise Linux-specific operations or compile small helpers. Check reported skips. To verify the amd64 package, run `packaging/build-deb.sh build/dist` and use the [installation guide](docs/operations.md). Neither system service is needed for the tests.

## Review

Fork the repository, branch from current main and open a focused pull request. Explain the observed failure, the change and how you checked it. Include a regression test for a bug. For performance changes report both absolute times, sample counts, initial build cost, filesystem, memory use, event lag and parity with GNU du. Include slow cases and known limits.

Keep the fast reader and the SQLite fallback consistent. Test link accounting, watcher recovery, byte-exact names and upgrades when relevant. Treat workflow permissions, state privacy and changes to privileged code as explicit review items.

Only the repository owner should merge, after independent approval, resolved discussions and a green build for the latest changes. Do not push directly to main. [Maintainer instructions](admin/README.md) describe how to verify enforcement. Changes are contributed under the [MIT license](LICENSE).

## Extended checks

Run `make test-asan` to build a separate instrumented client and engine under
`build/sanitized/`. Leak detection is enabled by default. Run `make fuzz` for
50 independent churn and crash-recovery seeds. Reproduce a particular trial
with `python3 tests/fuzz.py --start 8161 --seeds 1`. Use the
[workload guide](bench/README.md) for performance comparisons. The mount and
systemd lifecycle scripts are reserved for disposable GitHub-hosted VMs.

For releases, tag a reviewed main commit with `v` followed by the three-part
number in VERSION. The release workflow checks ancestry, retests, builds native
amd64 and arm64 packages and generates source and payload checksums and build
attestations. Creating a tag is a separate maintainer action.
