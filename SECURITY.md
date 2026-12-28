# Reporting a security issue

Please keep sensitive details out of public issues, pull requests and CI logs. Use **Security → Report a vulnerability** on GitHub if that option is available. Otherwise open a public issue requesting a private contact channel, with no technical details. Wait for a private channel before sharing the report.

Include the version or commit, distribution and kernel, whether the watcher ran as root, expected behavior, observed impact and a minimal reproduction with synthetic data. Omit credentials, live indexes, original filenames, host reports and private logs. Fixes target the current main branch first.

## Local data

- Use a private state directory owned by the watcher. The database and sidecars contain readable names, inode identifiers, sizes and history, including deleted directory names.
- Prefer a user service. The root service can see private metadata across the filesystem. Keep its database readable only by root. Never expose a watcher database through a web server.
- Ordinary indexing reads metadata. The duplicates command explicitly opens selected files. A digest or filename can itself reveal sensitive information.
- Review SSH host aliases and known host keys before fleet collection. Reports include node IDs and usage. Directory metrics include labels only if you request them.
- Reclaim estimates are advisory. Flashdu has no file cleanup command. Verify ownership, backups and retained links before deleting anything yourself.
