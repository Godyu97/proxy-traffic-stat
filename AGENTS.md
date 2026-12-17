# AGENTS.md

This file provides guidance for AI coding and operations agents working with the `proxy-traffic-stat` repository and its deployed runtime.

## 1. Project Overview & Architecture

`proxy-traffic-stat` is a minimal-footprint C traffic collector and read-only CLI query tool for `sing-box` (`clash_api` `/connections`).

- [`Makefile`](Makefile): Builds `proxy-traffic-collector` (`-ldl`) and `proxy-traffic-stat` (`-ldl -lm`) with `CC ?= gcc` and `CFLAGS ?= -O2 -Wall -Wextra -Werror`.
- [`src/collector.c`](src/collector.c):
  - Polls `GET /connections` over HTTP/1.1 keep-alive (raw POSIX TCP socket, handles both `Content-Length` and chunked transfer encoding).
  - Tracks per-connection byte deltas in a fixed-size open-addressed hash table (`CONN_CAP = 16384`, swept on load > 65% for connections unseen for > 15 ticks).
  - Aggregates deltas into `(client_ip, user, target)` buckets (`AGG_CAP = 8192`).
  - Resolves `user` from `metadata.user`, falling back to `inbound_users.tsv` (`type/tag -> user`), then `metadata.type`.
  - Resolves `target` from `metadata.host`, falling back to `destinationIP:destinationPort` (bracketed for IPv6) or `unknown`.
  - Flushes `daily_staging` to SQLite every `FLUSH_SEC` (default `300`), on `>= 70%` table occupancy, on day rollover, or on `SIGTERM`/`SIGINT`. Reloads `inbound_users.tsv` on `SIGHUP`.
  - Supports `--archive-now` mode used by the daily systemd timer.
- [`src/db.c`](src/db.c) & [`src/db.h`](src/db.h):
  - SQLite schema: `daily_staging` (today's fine-grained rows), `daily_archive` (Top-10 per day per `view_type`), and `meta` (`updated_at`).
  - Uses `PRAGMA auto_vacuum=INCREMENTAL`, `journal_mode=TRUNCATE`, `synchronous=NORMAL`, and `PRAGMA incremental_vacuum(64)` after archiving.
  - Archives completed past days (`stat_date < today`) into `daily_archive` for views `pair`, `client`, and `target` (Top 10 each), purges archived dates from `daily_staging`, and prunes `daily_archive` older than 30 days.
- [`src/sqlite_dl.h`](src/sqlite_dl.h): Dynamically loads `libsqlite3.so.0` (or `libsqlite3.so`) via `dlopen`/`dlsym`. No `sqlite3.h` or `libsqlite3-dev` is required at build time.
- [`src/stat_cli.c`](src/stat_cli.c): Read-only CLI (`proxy-traffic-stat`) opening the DB with `SQLITE_OPEN_READONLY`. Defaults to single-line JSON output (including errors).
- [`scripts/install.sh`](scripts/install.sh) & [`scripts/uninstall.sh`](scripts/uninstall.sh): Deployment scripts targeting `/etc/v2ray-agent/sing-box`, `/etc/proxy-traffic-stat`, `/var/lib/proxy-traffic-stat`, `/usr/local/libexec/proxy-traffic-collector`, `/usr/local/bin/proxy-traffic-stat`, systemd units, and logrotate.

## 2. Coding & Build Rules for Agents

- **Target platform**: Linux (`_GNU_SOURCE` / `_POSIX_C_SOURCE 200809L`, POSIX sockets, `dlfcn.h`, `localtime_r`, `memmem`, `strcasestr`). Do not expect native Windows compilation.
- **Compiler strictness**: All C code must compile cleanly with `-Wall -Wextra -Werror`.
- **SQLite API additions**: If you need additional `sqlite3_*` functions, declare the function pointer in `sqlite_api_t` and bind it with `LOAD_SYM` in [`src/sqlite_dl.h`](src/sqlite_dl.h).
- **Memory budget**: `proxy-traffic-collector.service` enforces `MemoryMax=15M` and `MemoryHigh=12M`. Keep buffers bounded (note `MAX_HTTP_BODY = 8 MiB`) and avoid unbounded dynamic growth in hot loops.
- **Traffic direction convention**: `rx_bytes` maps to `download` (bytes sent to client), `tx_bytes` maps to `upload` (bytes sent from client).
- **CLI contract**:
  - Success and error responses on `stdout` must remain valid single-line JSON unless `--human` is explicitly passed.
  - Exit codes: `0` success, `1` runtime/DB/query error, `2` invalid CLI arguments.
  - Empty string fields (`client_ip`, `user`, `target`, `updated_at`) serialize as JSON `null` via `print_json_str`.
- **Secrets & hosts hygiene**: Never commit real server IP addresses, SSH hostnames, or `CLASH_SECRET` values into the repository.

## 3. Agent Operations & Query Reference

When querying a deployed server (replace `<HOST>` with the target host or SSH alias):

### Default JSON Queries (1d / 7d / 30d)

```bash
# Default: 1d (live today), pair view, JSON output
ssh root@<HOST> "proxy-traffic-stat"

# 7d archived Top-10, pair view
ssh root@<HOST> "proxy-traffic-stat --range 7d --view pair"

# 30d archived Top-10, client view
ssh root@<HOST> "proxy-traffic-stat --range 30d --view client"

# 1d target view, human-readable table
ssh root@<HOST> "proxy-traffic-stat --range 1d --view target --human"
```

### Interpreting Query Results

- **`1d` vs `7d`/`30d` semantics**:
  - `--range 1d` queries today's live `daily_staging` table (`stat_date = today`).
  - `--range 7d` and `--range 30d` aggregate `daily_archive` over completed past days (`stat_date >= date('now', 'localtime', '-7 days'|'-30 days') AND stat_date < today`), excluding today's unarchived traffic.
  - `days_counted` reports how many distinct dates had data in the queried table/window.
- **Units**: `rx_gb`, `tx_gb`, and `total_gb` are binary GiB (`bytes / 1073741824.0`), rounded to 2 decimal places (`%.2f`).
- **View fields**:
  - `pair`: `client_ip`, `user`, `target` populated.
  - `client`: `client_ip`, `user` populated; `target` is `null`.
  - `target`: `target` populated; `client_ip` and `user` are `null`.

### Resource & Health Checks

```bash
ssh root@<HOST> "systemctl show -p MemoryCurrent proxy-traffic-collector; ps -eo pid,rss,comm | grep -E 'proxy-traffic|sing-box'; du -sh /var/lib/proxy-traffic-stat /usr/local/bin/proxy-traffic-stat /usr/local/libexec/proxy-traffic-collector"
```

### Full Uninstall & `sing-box` Config Restoration

```bash
ssh root@<HOST> "bash /opt/proxy-traffic-stat/scripts/uninstall.sh"
```
