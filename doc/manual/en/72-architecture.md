## Architecture

### Overview

[**pgmoneta**][pgmoneta] use a process model (`fork()`), where each process handles one Write-Ahead Log (WAL) receiver to [PostgreSQL][postgresql].

The main process is defined in [main.c][main_c].

Backup is handled in [backup.h][backup_h] ([backup.c][backup_c]).

Restore is handled in [restore.h][restore_h] ([restore.c][restore_c]) with linking handled in [link.h][link_h] ([link.c][link_c]).

Archive is handled in [achv.h][achv_h] ([archive.c][archive_c]) backed by restore.

Write-Ahead Log is handled in [wal.h][wal_h] ([wal.c][wal_c]).

Backup information is handled in [info.h][info_h] ([info.c][info_c]).

Retention is handled in [retention.h][retention_h] ([retention.c][retention_c]).

### Remote backup staging

When `local` is omitted from `storage_engine` and a downloadable remote backend (`S3`, `Azure`, or `GCS`) is enabled, local backup `data/` directories are pruned after upload. Operations that require backup contents (`restore`, `archive`, `verify`, incremental backup parent metadata, and rollup in `delete`) stage missing files on demand through `storage.h` (`se_remote.c`):

* **Full chain staging:** `pgmoneta_storage_remote_stage_backup()` walks the parent chain (up to depth 256) via `pgmoneta_storage_remote_load_backup_info()`, selects the first configured `engines[]` entry with a `download` callback, downloads missing backups into `<workspace>/.tmp_stage_<server>_XXXXXX/<label>/`, and stores `NODE_STAGED` and `NODE_STAGED_ROOT` in workflow `nodes` (and updates `NODE_SERVER_BACKUP`, `NODE_BACKUP_BASE`, and `NODE_BACKUP_DATA` if the target itself was staged).
* **Explicit `staged_root` lookup:** `staged_root` is passed explicitly from `NODE_STAGED_ROOT` to existing helpers in `info`, `rfile`, `verify`, `extraction`, and `pg_control` so both direct and incremental ancestor reads fall back from the local catalog via `pgmoneta_storage_remote_resolve_backup_path()` without global mutable state.
* **Single-file staging:** `pgmoneta_storage_remote_stage_file()` downloads individual files such as `data/backup_label` or `data/backup_manifest` via `download_file` into `<workspace>/.tmp_file_<server>_XXXXXX/` for incremental backups.
* **Rollup and cleanup:** `wf_post_rollup()` runs `pgmoneta_storage_create_remote_delete()` before uploading the combined backup on `S3`, `Azure`, and `GCS` so stale `INCREMENTAL.*` objects under the child's label are cleared. `pgmoneta_storage_remote_unstage()` deletes staging directories on both success and error paths.

Compression is handled in [gzip_compression.h][gzip_compression.h] ([gzip_compression.c][gzip_compression.c]),
[lz4_compression.h][lz4_compression.h] ([lz4_compression.c][lz4_compression.c]),
[zstandard_compression.h][zstandard_compression.h] ([zstandard_compression.c][zstandard_compression.c]),
and [bzip2_compression.h][bzip2_compression.h] ([bzip2_compression.c][bzip2_compression.c]).

Encryption is handled in [aes.h][aes.h] ([aes.c][aes.c]).

### Shared memory

A memory segment ([shmem.h][shmem_h]) is shared among all processes which contains the [**pgmoneta**][pgmoneta] state containing the configuration and the list of servers.

The configuration of [**pgmoneta**][pgmoneta] (`struct configuration`) and the configuration of the servers (`struct server`) is initialized in this shared memory segment. These structs are all defined in [pgmoneta.h][pgmoneta_h].

The shared memory segment is created using the `mmap()` call.

### Network and messages

All communication is abstracted using the `struct message` data type defined in [message.h][message_h].

Reading and writing messages are handled in the [message.h][messge_h] ([message.c][message_c]) files.

Network operations are defined in [network.h][network_h] ([network.c][network_c]).

### Memory

Each process uses a fixed memory block for its network communication, which is allocated upon startup of the process.

That way we don't have to allocate memory for each network message, and more importantly free it after end of use.

The memory interface is defined in [memory.h][memory_h] ([memory.c][memory_c]).

### Management

[**pgmoneta**][pgmoneta] has a management interface which defines the administrator abilities that can be performed when it is running.
This include for example taking a backup. The `pgmoneta-cli` program is used for these operations ([cli.c][cli_c]).

The management interface is defined in [management.h][management_h]. The management interface
uses its own protocol which uses JSON as its foundation.

**Write**

The client sends a single JSON string to the server,

| Field         | Type   | Description                     |
| :------------ | :----- | :------------------------------ |
| `compression` | uint8  | The compression type            |
| `encryption`  | uint8  | The encryption type             |
| `length`      | uint32 | The length of the JSON document |
| `json`        | String | The JSON document               |

The server sends a single JSON string to the client,

| Field         | Type   | Description                     |
| :------------ | :----- | :------------------------------ |
| `compression` | uint8  | The compression type            |
| `encryption`  | uint8  | The encryption type             |
| `length`      | uint32 | The length of the JSON document |
| `json`        | String | The JSON document               |

**Read**

The server sends a single JSON string to the client,

| Field         | Type   | Description                     |
| :------------ | :----- | :------------------------------ |
| `compression` | uint8  | The compression type            |
| `encryption`  | uint8  | The encryption type             |
| `length`      | uint32 | The length of the JSON document |
| `json`        | String | The JSON document               |

The client sends to the server a single JSON documents,

| Field         | Type   | Description                     |
| :------------ | :----- | :------------------------------ |
| `compression` | uint8  | The compression type            |
| `encryption`  | uint8  | The encryption type             |
| `length`      | uint32 | The length of the JSON document |
| `json`        | String | The JSON document               |

**Remote management**

The remote management functionality uses the same protocol as the standard management method.

However, before the management packet is sent the client has to authenticate using SCRAM-SHA-256 using the
same message format that PostgreSQL uses, e.g. StartupMessage, AuthenticationSASL, AuthenticationSASLContinue,
AuthenticationSASLFinal and AuthenticationOk. The SSLRequest message is supported.

The remote management interface is defined in [remote.h][remote_h] ([remote.c][remote_c]).

### libev usage

[libev][libev] is used to handle network interactions, which is "activated" upon an `EV_READ` event.

Each process has its own event loop, such that the process only gets notified when data related only to that process is ready. The main loop handles the system wide "services" such as idle timeout checks and so on.

### Signals

The main process of [**pgmoneta**][pgmoneta] supports the following signals `SIGTERM`, `SIGINT` and `SIGALRM` as a mechanism for shutting down. The `SIGABRT` is used to request a core dump (`abort()`).

The `SIGHUP` signal will trigger a reload of the configuration.

It should not be needed to use `SIGKILL` for [**pgmoneta**][pgmoneta]. Please, consider using `SIGABRT` instead, and share the core dump and debug logs with the [**pgmoneta**][pgmoneta] community.

### Reload

The `SIGHUP` signal will trigger a reload of the configuration.

However, some configuration settings requires a full restart of [**pgmoneta**][pgmoneta] in order to take effect. These are

* `hugepage`
* `direct_io`
* `libev`
* `log_path`
* `log_type`
* `unix_socket_dir`
* `pidfile`

The configuration can also be reloaded using `pgmoneta-cli -c pgmoneta.conf conf reload`. The command is only supported over the local interface, and hence doesn't work remotely.

The `SIGHUP` signal will trigger a full reload of the configuration. When `SIGHUP` is received, [**pgmoneta**](https://github.com/pgmoneta/pgmoneta) will re-read the configuration from the configuration files on disk and apply any changes that can be handled at runtime. This is the standard way to apply changes made to the configuration files.

In contrast, the `SIGUSR1` signal will trigger a service reload, but **does not** re-read the configuration files. Instead, `SIGUSR1` restarts specific services (metrics and management) using the current in-memory configuration. This signal is automatically triggered by `pgmoneta-cli conf set` when applying runtime configuration changes that don't require a full restart. Any changes made to the configuration files will **not** be picked up when using `SIGUSR1`; only the configuration already loaded in memory will be used.

**Services affected by SIGUSR1:**
- **Metrics service**: Restarted when `metrics` port is changed or enabled/disabled
- **Management service**: Restarted when `management` port is changed or enabled/disabled

### Prometheus

pgmoneta has support for [Prometheus][prometheus] when the `metrics` port is specified.

The module serves two endpoints

* `/` - Overview of the functionality (`text/html`)
* `/metrics` - The metrics (`text/plain`)

All other URLs will result in a 403 response.

The metrics endpoint supports `Transfer-Encoding: chunked` to account for a large amount of data.

The implementation is done in [prometheus.h][prometheus_h] and
[prometheus.c][prometheus_c].

### Logging

Simple logging implementation based on a `atomic_schar` lock.

The implementation is done in [logging.h][logging_h] and [logging.c][logging_c].

| Level | Description |
| :------- | :------ |
| TRACE | Information for developers including values of variables |
| DEBUG | Higher level information for developers - typically about flow control and the value of key variables |
| INFO | A user command was successful or general health information about the system |
| WARN | A user command didn't complete correctly so attention is needed |
| ERROR | Something unexpected happened - try to give information to help identify the problem |
| FATAL | We can't recover - display as much information as we can about the problem and `exit(1)` |


### Protocol

The protocol interactions can be debugged using [Wireshark][wireshark] or [pgprtdbg][pgprtdbg].
