\newpage

# Command line interface

The **pgmoneta-cli** command line interface controls your interaction with **pgmoneta**.

**It is important that you only use the pgmoneta-cli command line interface to operate on your backup directory**

Using other commands on the backup directory could cause problems.

``` sh
pgmoneta-cli 0.22.0
  Command line utility for pgmoneta

Usage:
  pgmoneta-cli [ -c CONFIG_FILE ] [ COMMAND ]

Options:
  -c, --config CONFIG_FILE                        Set the path to the pgmoneta_cli.conf file
  -h, --host HOST                                 Set the host name
  -p, --port PORT                                 Set the port number
  -U, --user USERNAME                             Set the user name
  -P, --password PASSWORD                         Set the password
  -L, --logfile FILE                              Set the log file
  -v, --verbose                                   Output text string of result
  -V, --version                                   Display version information
  -F, --format text|json|raw                      Set the output format
  -C, --compress none|gz|zstd|lz4|bz2             Compress the wire protocol
  -E, --encrypt none|aes|aes256|aes192|aes128     Encrypt the wire protocol
  -s, --sort asc|desc                             Sort result (for list-backup)
      --cascade                                   Cascade a retain/expunge backup
      --force                                     Force delete a backup
      --async                                     Run a supported operation asynchronously
  -?, --help                                      Display help

Commands:
  annotate                 Annotate a backup with comments
  archive                  Archive a backup from a server
  backup                   Backup a server
  clear <what>             Clear data, with:
                           - 'prometheus' to reset the Prometheus statistics
  compress                 Compress a file using configured method
  conf <action>            Manage the configuration, with one of subcommands:
                           - 'get' to obtain information about a runtime configuration value
                             conf get <parameter_name>
                           - 'ls' to print the configurations used
                           - 'reload' to reload the configuration
                           - 'set' to modify a configuration value;
                             conf set <parameter_name> <parameter_value>;
  azure <action>           Manage Azure, with one of subcommands:
                           - 'ls' to list remote objects in Azure
                           - 'restore' to restore a backup from Azure
  s3  <action>             Manage S3, with one of subcommands:
                           - 'ls' to get the list of files in s3

  decompress               Decompress a file using configured method
  decrypt                  Decrypt a file using master-key
  delete                   Delete a backup from a server
  encrypt                  Encrypt a file using master-key
  expunge                  Expunge a backup from a server
  info                     Information about a backup
  job <action>             Retrieve, list, or remove jobs
  list-backup              List the backups for a server
  mode                     Switch the mode for a server
  ping                     Check if pgmoneta is alive
  progress                 Get progress for a command
  restore                  Restore a backup from a server
  retain                   Retain a backup from a server
  shutdown                 Shutdown pgmoneta
  status [details]         Status of pgmoneta, with optional details
  verify                   Verify a backup from a server

pgmoneta: https://pgmoneta.github.io/
Report bugs: https://github.com/pgmoneta/pgmoneta/issues
```

## Configuration file

The `-c` flag accepts a dedicated `pgmoneta_cli.conf` file — **not** the main `pgmoneta.conf` server configuration file.

Passing `pgmoneta.conf` directly to `pgmoneta-cli` via `-c` will cause the CLI to read the PostgreSQL server port (`5432`) instead of the management port, and the connection will fail.

To connect to a running pgmoneta instance, use one of the following methods:

**Option 1: Use a dedicated CLI config file (`pgmoneta_cli.conf`)**

``` ini
host = localhost
port = 5001
```

Then run:

``` sh
pgmoneta-cli -c pgmoneta_cli.conf status
```

**Option 2: Use `-h` and `-p` flags directly**

``` sh
pgmoneta-cli -h localhost -p 5001 status
```

**Option 3: Use Unix Domain Socket (local only)**

Set `unix_socket_dir` in `pgmoneta.conf` and run without any flags:

``` sh
pgmoneta-cli status
```

## backup

Backup a server

The command for a full backup is

``` sh
pgmoneta-cli backup <server>
```

Example

``` sh
pgmoneta-cli backup primary
```

The command for an incremental backup is

``` sh
pgmoneta-cli backup <server> <identifier>
```

where the `identifier` is the identifier for a backup.

Example

``` sh
pgmoneta-cli backup primary 20250101120000
```

## list-backup

List the backups for a server

Command

``` sh
pgmoneta-cli list-backup <server> [--sort asc|desc]
```

The `--sort` option allows sorting backups by timestamp:
- `asc` for ascending order (oldest first)
- `desc` for descending order (newest first)

Example

``` sh
pgmoneta-cli list-backup primary
```

Example with sorting

``` sh
pgmoneta-cli list-backup primary --sort desc
```

## restore

Restore a backup from a server

Before restoring, the backup and the backups it is built on are checked against the hashes
recorded when they were taken. A file that is missing or different fails the restore, and the
log names it.

Command

``` sh
pgmoneta-cli restore <server> [<timestamp>|oldest|newest] [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>
```

where

* `current` means copy the Write-Ahead Log (WAL ), and restore to first stable checkpoint
* `name=X` means copy the Write-Ahead Log (WAL ), and restore to the label specified
* `xid=X` means copy the Write-Ahead Log (WAL ), and restore to the XID specified
* `time=X` means copy the Write-Ahead Log (WAL ), and restore to the timestamp specified
* `lsn=X` means copy the Write-Ahead Log (WAL ), and restore to the Log Sequence Number (LSN) specified
* `inclusive=X` means that the restore is inclusive of the specified information
* `timeline=X` means that the restore is done to the specified information timeline
* `action=X` means which action should be executed after the restore (pause, shutdown)

[More information](https://www.postgresql.org/docs/current/runtime-config-wal.html#RUNTIME-CONFIG-WAL-RECOVERY-TARGET)

Example

``` sh
pgmoneta-cli restore primary newest name=MyLabel,primary /tmp
```

### Automatic Backup Selection

When using recovery targets (`lsn=X`, `time=X`, or `timeline=X`), pgmoneta automatically selects the appropriate backup:

```sh
# Restore to a specific LSN (backup auto-selected)
pgmoneta-cli restore primary newest lsn=0/16B0938 /tmp

# Restore to a specific time (backup auto-selected)
pgmoneta-cli restore primary newest time=2025-01-15\ 10:30:00 /tmp

# Restore from a specific timeline (backup auto-selected)
pgmoneta-cli restore primary newest timeline=2 /tmp
```

## s3 restore

Restore a backup directly from S3 into a target directory

This subcommand stages a full backup from S3 in a temporary directory in the workspace and then runs the normal restore workflow. The local backup directory is not touched, and incremental backups are refused. The flow is:

* Download `backup.sha512`, `backup.info`, and `backup.manifest` from S3
* Verify `backup.info` integrity using the SHA512 checksum
* Download all data files listed in the manifest, applying the correct compression and encryption extensions
* Restore the staged backup into the requested target directory using the standard restore workflow
* Remove the staging directory once the restore finishes

Command

``` sh
pgmoneta-cli s3 restore <server> <timestamp> [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>
```

Example

``` sh
pgmoneta-cli s3 restore primary 20260316000957 /tmp
```

## verify

Verify a backup from a server

Each file is checked against the hash recorded when the backup was taken. If the cluster
was created with data checksums then the pages of its relation files are checked as well,
which catches a page that was already damaged when the backup was made rather than one
damaged since. The command fails if any file does not verify.

For an incremental backup the backups it is built on are checked against their hashes too,
and their failed files are listed with the others.

When `storage_engine` excludes `local` and uses a downloadable remote backend (`s3`, `azure`, or `gcs`), missing backup data along the verified chain is automatically staged into `workspace` and removed afterward.

Command

``` sh
pgmoneta-cli verify <server> <directory> [failed|all]
```

Example

``` sh
pgmoneta-cli verify primary oldest /tmp
```

## archive

Archive a backup from a server. If `storage_engine` excludes `local` and uses a downloadable remote backend (`s3`, `azure`, or `gcs`), missing backup data (including incremental parent chains) is automatically staged into `workspace` and cleaned up afterward.

Command

``` sh
pgmoneta-cli archive <server> [<timestamp>|oldest|newest] [[current|name=X|xid=X|lsn=X|time=X|inclusive=X|timeline=X|action=X|primary|replica],*] <directory>
```

Example

``` sh
pgmoneta-cli archive primary newest current /tmp
```

## delete

Delete a backup from a server. Deleting a parent backup that has an incremental child rolls the child forward; when `local` storage is disabled, missing parent/child backups are staged from a downloadable remote backend (`s3`, `azure`, or `gcs`), stale objects under the child's remote prefix are removed, and the combined backup is uploaded before cleaning up the staging directory.

Command

``` sh
pgmoneta-cli delete [--force] <server> [<timestamp>|oldest|newest]
```

Example

``` sh
pgmoneta-cli delete primary oldest
```

## retain

Retain a backup from a server. The backup will not be deleted by the retention policy

Command

``` sh
pgmoneta-cli retain [--cascade] <server> [<timestamp>|oldest|newest]
```

Example

``` sh
pgmoneta-cli retain primary oldest
```

## expunge

Expunge a backup from a server. The backup will be deleted by the retention policy

Command

``` sh
pgmoneta-cli expunge [--cascade] <server> [<timestamp>|oldest|newest]
```

Example

``` sh
pgmoneta-cli expunge primary oldest
```

## encrypt

Encrypt the file in place, remove unencrypted file after successful encryption.

Command

``` sh
pgmoneta-cli encrypt <file>
```

## decrypt

Decrypt the file in place, remove encrypted file after successful decryption.

Command

``` sh
pgmoneta-cli decrypt <file>
```

## compress

Compress the file in place, remove uncompressed file after successful compression.

Command

``` sh
pgmoneta-cli compress <file>
```

## decompress

Decompress the file in place, remove compressed file after successful decompression.

Command

``` sh
pgmoneta-cli decompress <file>
```

## info

Information about a backup.

Command

``` sh
pgmoneta-cli info <server> <timestamp|oldest|newest>
```

## ping

Verify if [**pgmoneta**][pgmoneta] is alive

Command

``` sh
pgmoneta-cli ping
```

Example

``` sh
pgmoneta-cli ping
```

## progress

Get progress for a command. Requires `progress = on` in the configuration.
Progress is reported for backup operations and restore operations, including
full backup restore and incremental backup restore.

Command

``` sh
pgmoneta-cli progress <server> backup
```

Example

``` sh
pgmoneta-cli progress primary backup
```

## mode

[**pgmoneta**][pgmoneta] detects when a server is down. You can bring a server online or offline
using the mode command.

Command

```
pgmoneta-cli mode <server> <online|offline>
```

Example

```
pgmoneta-cli mode primary offline
```

or

```
pgmoneta-cli mode primary online
```

[**pgmoneta**][pgmoneta] will keep basic services running for an offline server such that
you can verify a backup or do a restore.

## shutdown

Shutdown [**pgmoneta**][pgmoneta]

Command

``` sh
pgmoneta-cli shutdown
```

Example

``` sh
pgmoneta-cli shutdown
```

## status

Status of [**pgmoneta**][pgmoneta], with a `details` option

Command

``` sh
pgmoneta-cli status [details]
```

Example

``` sh
pgmoneta-cli status details
```

## conf

Manage the configuration

Command

```sh
pgmoneta-cli conf [reload | ls | get | set]
```

Subcommand

- `reload`: Reload configuration
- `ls` : To print the configurations used
- `get <config_key>` : To obtain information about a runtime configuration value
- `set <config_key> <config_value>` : To modify the runtime configuration value

Example

```sh
pgmoneta-cli conf reload
pgmoneta-cli conf ls
pgmoneta-cli conf get server.primary.host
pgmoneta-cli conf set encryption aes-256-gcm
```
**conf get**

Get the value of a runtime configuration key, or the entire configuration.

- If you provide a `<config_key>`, you get the value for that key.
  - For main section keys, you can use either just the key (e.g., `host`) or with the section (e.g., `pgmoneta.host`).
  - For server section keys, use the server name as the section (e.g., `server.primary.host`, `server.myserver.port`).
- If you run `pgmoneta-cli conf get` without any key, the complete configuration will be output.

Examples

```sh
pgmoneta-cli conf get
pgmoneta-cli conf get host
pgmoneta-cli conf get pgmoneta.host
pgmoneta-cli conf get server.primary.host
pgmoneta-cli conf get server.myserver.port
```
`
**conf set**

Set the value of a runtime configuration parameter.

**Syntax:**
```sh
pgmoneta-cli conf set <config_key> <config_value>
```

Examples

```sh
# Logging and monitoring
pgmoneta-cli conf set log_level debug5
pgmoneta-cli conf set metrics 5001
pgmoneta-cli conf set management 5002

# Performance tuning
pgmoneta-cli conf set workers 4
pgmoneta-cli conf set max_rate 1000000
pgmoneta-cli conf set compression zstd

# Retention policies
pgmoneta-cli conf set retention "14,2,6,1"
```

**Key Formats:**
- **Main section parameters**: `key` or `pgmoneta.key`
  - Examples: `log_level`, `pgmoneta.metrics`
- **Server section parameters**: `server.server_name.key` only
  - Examples: `server.primary.port`, `server.primary.host`

**Important Notes:**
- Setting `metrics=0` or `management=0` disables those services
- Invalid port numbers may show success but cause service failures (check server logs)
- Server configuration uses format `server.name.parameter` (not `name.parameter`)

**Response Types:**
- **Success (Applied)**: Configuration change applied to running instance immediately
- **Success (Restart Required)**: Configuration change validated but requires manual update of configuration files AND restart
- **Error**: Invalid key format, validation failure, or other errors

**Important: Restart Required Changes**
When a configuration change requires restart, the change is only validated and stored temporarily in memory. To make the change permanent:

1. **Manually edit the configuration file** (e.g., `/etc/pgmoneta/pgmoneta.conf`)
3. **Restart pgmoneta** using `systemctl restart pgmoneta` or equivalent

**Warning:** Simply restarting pgmoneta without updating the configuration files will **revert** the change back to the file-based configuration.

**Example of Restart Required Process:**
```sh
# 1. Attempt to change host (requires restart)
pgmoneta-cli conf set host 192.168.1.100
# Output: Configuration change requires manual restart
#         Current value: localhost (unchanged in running instance)
#         Requested value: 192.168.1.100 (cannot be applied to live instance)

# 2. Manually edit /etc/pgmoneta/pgmoneta.conf
sudo nano /etc/pgmoneta/pgmoneta.conf
# Change: host = localhost
# To:     host = 192.168.1.100

# 3. Restart pgmoneta
sudo systemctl restart pgmoneta

# 4. Verify the change
pgmoneta-cli conf get host
# Output: 192.168.1.100
```

**Why Manual File Editing is Required:**
- `pgmoneta-cli conf set` only validates and temporarily stores restart-required changes
- Configuration files are **not automatically updated** by the command
- On restart, pgmoneta always reads from the configuration files on disk
- Without file updates, restart will revert to the original file-based values

## s3 

Manage the s3 storage 

Command

```sh
pgmoneta-cli s3 <action> <arguments>
```

Subcommand

- `ls` : List all the files in s3
- `delete` : Delete the S3 copy of a backup
- `restore` : Restore a backup directly from S3 into a target directory

Example

```sh
pgmoneta-cli s3 ls primary
pgmoneta-cli s3 restore primary 20260316000957
```

### s3 ls

Get the list of server files/objects in the remote storage s3

- you can set the server or use the [pgmoneta] section in the config

Examples

```sh
pgmoneta-cli s3 ls primary
pgmoneta-cli s3 ls
```

### s3 restore

Restore a backup directly from S3 into a target directory.

- Downloads and verifies `backup.info` integrity via SHA512
- Downloads all data files with correct compression/encryption extensions
- Restores the staged backup into the requested directory

Examples

``` sh
pgmoneta-cli s3 restore primary 20260316000957 /tmp
```

### s3 delete

Delete the S3 copy of a backup.

- With `storage_engine = local, s3` only the S3 copy is removed; the local backup stays intact
- With `storage_engine = s3` the leftover local metadata is removed as well, so `list` stays clean
- Refuses to delete a backup that has a dependent live incremental child, regardless of the configured storage engines (use normal `delete` for chain-aware removal)
- Refuses unknown labels, retained backups, and unreadable catalogs
- If deletion fails partway, rerunning `s3 delete` finishes it

Examples

``` sh
pgmoneta-cli s3 delete primary 20260316000957
```

## azure

Manage the Azure storage

Command

``` sh
pgmoneta-cli azure <action> <arguments>
```

Subcommands

- `ls` : List objects in Azure under the server backup path (optionally filtered by prefix)
- `restore` : Restore a backup directly from Azure into a target directory

Examples

``` sh
pgmoneta-cli azure ls primary
pgmoneta-cli azure ls primary 20260316000957
pgmoneta-cli azure restore primary 20260316000957 /tmp
```

## clear

Clear data/statistics

Command

``` sh
pgmoneta-cli clear [prometheus]
```

Subcommand

- `prometheus`: Reset the Prometheus statistics

Example

``` sh
pgmoneta-cli clear prometheus
```

## Shell completions

There is a minimal shell completion support for `pgmoneta-cli`.

Please refer to the manual for detailed information about how to enable and use shell completions.
