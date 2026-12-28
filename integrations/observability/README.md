# Flashdu monitoring

Use the existing node_exporter endpoint to monitor one indexed root per
scrape target. A timer runs `flashdu metrics` every 15 seconds and atomically
publishes `flashdu.prom`. The dashboard and rules consume ordinary Prometheus
samples. Flashdu opens no network listener.

## 1. Check the local index

Run these commands as the index owner. The supplied service assumes the
packaged root watcher, its private database and a collector in the
`prometheus` group. Adjust the account, group and paths for your host before
installation. The collector only needs to read the metrics file.

```sh
flashdu --db /var/lib/flashdu/root.db status --json
flashdu --db /var/lib/flashdu/root.db metrics --since 24h
```

A healthy live index emits `flashdu_ready 1`. A stopped writer or a snapshot
can still export current health information with `flashdu_ready 0`. Keep
`--require-live` off the exporter command so a stopped writer remains visible.

## 2. Configure the textfile collector

From this directory, an administrator can install the following files on a
systemd host. The service expects `/usr/bin/flashdu`, `/usr/bin/python3` and
the existing `/var/lib/flashdu` state directory.

```sh
install -Dm755 flashdu-textfile /usr/local/libexec/flashdu-textfile
install -m644 flashdu-textfile.service flashdu-textfile.timer /etc/systemd/system/
systemctl daemon-reload
systemctl start flashdu-textfile.service
systemctl enable --now flashdu-textfile.timer
systemctl list-timers flashdu-textfile.timer
```

Set the following option on the existing node_exporter service and reload
its service configuration using your usual deployment process.

```text
--collector.textfile.directory=/run/flashdu-textfile
```

Verify that the collector can read `/run/flashdu-textfile/flashdu.prom`.
Check both `flashdu_ready` and `node_textfile_scrape_error` on the normal
scrape endpoint. If you already collect other textfiles, preserve the existing
directory configuration. Export one index per endpoint to avoid duplicate
unlabeled metrics.

* The index owner keeps its database at 0600 under a private directory. The
  service has a writable exception for SQLite sidecars. Keep the helper,
  unit files and binary under trusted administrative ownership.
* The service creates a dedicated 0750 runtime directory with the collector
  group and preserves it between invocations. The helper checks ownership,
  rejects symlink components and group or world writes, locks the directory,
  and publishes a 0640 file. For a manually managed directory, use the
  collector group as the effective group or set directory mode 2750. Keep
  the directory under trusted parent directories.
* Use the same OS user for the watcher and helper. For a non-root watcher,
  change `User=`, `Group=`, `ReadWritePaths=` and the database argument.
  The packaged unit hides home directories. Prefer a private state directory
  under `/var/lib` for a system service.
* A failed query keeps the previous successful file in place. Its embedded
  export time stops advancing. Check `journalctl -u flashdu-textfile.service`
  and run the same metrics command as the index owner to diagnose the failure.
* Directory names are private by default. To publish a selected directory,
  append `--path /srv/models` to the helper's `ExecStart`. Repeat the option
  only for approved, indexed directories. The resulting `path` labels are
  visible to monitoring users and retained with historical data. Removing a
  selected directory breaks export until the selection is updated. Keep the
  selection small and restrict access to the scrape endpoint.

## 3. Label the expected hosts

Add the target label `flashdu_enabled="true"` to each monitored node_exporter
in Prometheus or vmagent. This label must appear on both `up` and the Flashdu
samples. For example, adapt the existing scrape job with a target group like
the following. Replace the sample address with your real endpoint.

```yaml
scrape_configs:
  - job_name: node
    scrape_interval: 15s
    static_configs:
      - targets: ["storage-host.example.org:9100"]
        labels:
          flashdu_enabled: "true"
```

If using remote write, forward `up` along with the Flashdu metrics, preserving
the same target labels. A host removed from service discovery has no `up`
series. Detect that case separately against the expected inventory.

## 4. Import Grafana and enable rules

Import [grafana.json](grafana.json) through Grafana's dashboard import page.
Choose a Prometheus data source pointing to Prometheus or the VictoriaMetrics
query endpoint. Select the job, one or more instances, and optionally a
directory. No additional Grafana plugins or precomputed rules are required.

The top row separates failed scrapes, old textfiles, writer lag at export
and the percentage of live indexes. The next row shows the lowest available
space and shortest valid forecast among selected hosts. Use the time series
to identify individual hosts. A positive filesystem consumption rate with a
shrinking indexed root can indicate growth elsewhere on the volume. Directory
allocations overlap for nested trees or shared inodes. Do not add them.

Forecasts require a live writer and fresh, comparable capacity samples.
Flashdu needs three samples spanning at least two minutes to fit a trend.
It can report zero time remaining immediately on a full filesystem. Flat
or falling consumption can leave the ETA empty. An absent forecast is
unknown. The default export window is 24 hours and can be changed with
`--since`. The monitoring interval is separate from the watcher's event batch.

Use [flashdu.rules.yml](flashdu.rules.yml) in one evaluation engine.

* **Prometheus** — add the installed rule path to `rule_files`, run
  `promtool check rules flashdu.rules.yml` and reload the validated config.
* **VictoriaMetrics** — validate with
  `vmalert -rule=flashdu.rules.yml -dryRun`. Add the rule file to the existing
  evaluator with its configured datasource, Alertmanager notifier and
  remote-write destination for recording rules. Alerts use the original
  samples so they do not depend on immediate visibility of recorded values.

The starting thresholds assume a 15-second export and scrape cadence. Adjust
for collection delays, host clocks and local capacity requirements.

| Signal | Default condition | First check |
|---|---|---|
| Scrape down | Target down for 2 minutes | Network and node_exporter |
| Missing export | Healthy scrape lacks the timestamp for 2 minutes | Directory, group permissions, collector errors |
| Old export | Clock difference exceeds 90 seconds for 1 minute | Timer and export failures |
| Stale writer | At export, heartbeat lag exceeds 30 seconds for 2 minutes | Watcher process, long scans and repair |
| Incomplete index | Readiness or coverage problems for 2 minutes | Watch budget and directory access |
| Lost events | Overflow counter increased over 10 minutes | Reconciliation progress and event volume |
| Low space | Under 5% available for 5 minutes | Current filesystem free space |
| Forecast warning | Under 24 hours to full for 10 minutes | Compare root and filesystem growth |

## Verify and remove

Run `python3 tests/observable.py` from the project root after building.
The tests use disposable local indexes. If `promtool` is on PATH, the suite
also parses the rules and dashboard expressions with sample variables.

To retire monitoring, remove the target label and collector setting for
this integration, stop and disable `flashdu-textfile.timer`, then remove the
dedicated textfile and installed units. The indexer continues independently.

[Node exporter collector](https://github.com/prometheus/node_exporter#textfile-collector) ·
[Prometheus rules](https://prometheus.io/docs/prometheus/latest/configuration/recording_rules/) ·
[vmalert](https://docs.victoriametrics.com/victoriametrics/vmalert/)
